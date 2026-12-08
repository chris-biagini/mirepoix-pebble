// Mirepoix for Pebble, the watch half: the grocery list, aisle by aisle, on Pebble Time 2 (emery).
//
// The phone half (src/pkjs/index.js) talks to Mirepoix and sends the list as text; its header
// gives the line format and the message keys. This half only draws, checks off and caches.
//
// - Battery: no polling, and no timers except a bounded retry after a failed send. The screen
//   redraws only when a button is pressed or a message arrives, and the radio wakes only when
//   the app opens, an item is toggled or the member asks for a refresh (long press on Select).
//   While the app is open the phone polls Mirepoix and sends a list only when it changed; it
//   stops polling after 10 minutes without a command, so a press after WAKE_S of silence sends
//   a refresh, which resumes it (see Live updates in src/pkjs/index.js).
// - A toggle flips the row at once and asks the phone to write it; the list the phone sends
//   back is the truth and replaces the local copy. Commands wait for the phone's `Ready`, go
//   one at a time, and are retried with a growing delay (see Messages below).
// - The last list is kept in persistent storage (versioned; see PERSIST_SCHEMA), so it shows at
//   once on launch and stays readable when the phone isn't nearby.

#include <pebble.h>

#define MAX_TEXT 8192
#define MAX_ITEMS 160
#define MAX_AISLES 32

// Storage schema 2: the list's length at PERSIST_KEY_LEN, its text in PERSIST_PIECE-byte pieces
// from PERSIST_KEY_FIRST up. Schema 1 (0.1.0) had no schema key and 240-byte pieces at keys 10-25.
#define PERSIST_SCHEMA 2
#define PERSIST_KEY_LEN 1
#define PERSIST_KEY_SCHEMA 2
#define PERSIST_KEY_FIRST 10
#define PERSIST_PIECE PERSIST_DATA_MAX_LENGTH
#define PERSIST_V1_PIECES 16
#define PERSIST_RESERVE 512  // of persist_get_max_size(), left for the two ints and overhead

#define CMD_REFRESH 1
#define CMD_SET 2

#define QUEUE_MAX 16
#define ID_MAX 256
#define RETRY_FIRST_MS 1000
#define RETRY_ATTEMPTS 5
#define WAKE_S (5 * 60)  // half the phone's IDLE_MS, so a member reading the list keeps it polling

#define HEADER_H 30
#define FOOTER_H 20

typedef struct {
  const char *name;
  const char *quantity;
  const char *id;  // the name when the line left it empty
  uint8_t aisle;
  bool checked;
} Item;

typedef struct {
  uint8_t cmd;
  bool checked;
  char id[ID_MAX];  // a copy: a new list replaces the text Items point into
} Command;

static Window *s_window;
static Layer *s_header;
static MenuLayer *s_menu;
static TextLayer *s_footer;

// Allo (resources/fonts, SIL OFL; see Allo-OFL.txt), loaded with the window. The quantity line
// is 15 px rather than the 18 px Core Devices suggests for secondary text: at 18 a two-line row
// no longer fits three items and an aisle on screen.
static GFont s_font_title, s_font_count, s_font_aisle, s_font_name, s_font_checked, s_font_qty, s_font_footer;

static char s_text[MAX_TEXT + 1];      // the parsed list: Items point into it
static char s_incoming[MAX_TEXT + 1];  // chunks being received
static size_t s_incoming_len;
static Item s_items[MAX_ITEMS];
static int s_item_count;
static const char *s_aisles[MAX_AISLES];
static int s_aisle_first[MAX_AISLES + 1];  // index of each aisle's first item
static int s_aisle_count;
static bool s_have_list;
static char s_status[64] = "Connecting…";
static char s_count_text[24];

static Command s_queue[QUEUE_MAX];  // s_queue[0] is in flight when s_in_flight
static int s_queue_len;
static bool s_in_flight;
static bool s_js_ready;
static AppTimer *s_retry_timer;
static int s_attempts;
static time_t s_last_command_at;  // when a command was last queued, or the app opened
static bool s_reloading;          // menu_layer_reload_data can move the selection itself

#define ACCENT PBL_IF_COLOR_ELSE(GColorOrange, GColorBlack)
#define ACCENT_DARK PBL_IF_COLOR_ELSE(GColorWindsorTan, GColorBlack)
#define AISLE_BG PBL_IF_COLOR_ELSE(GColorPastelYellow, GColorLightGray)
#define MUTED PBL_IF_COLOR_ELSE(GColorDarkGray, GColorBlack)

// --- The list ---

static int to_buy(void) {
  int n = 0;
  for (int i = 0; i < s_item_count; i++) {
    if (!s_items[i].checked) n++;
  }
  return n;
}

static char *next_field(char **cursor) {
  char *start = *cursor;
  if (!start) return "";
  char *tab = strchr(start, '\t');
  if (tab) {
    *tab = '\0';
    *cursor = tab + 1;
  } else {
    *cursor = NULL;
  }
  return start;
}

// Parses s_text in place: `A\t<aisle>` and `I\t<checked>\t<name>\t<quantity>\t<id>` lines.
static void parse_list(void) {
  s_item_count = 0;
  s_aisle_count = 0;
  char *line = s_text;
  while (line && *line) {
    char *end = strchr(line, '\n');
    if (end) *end = '\0';
    char *cursor = line;
    char *kind = next_field(&cursor);
    if (kind[0] == 'A' && s_aisle_count < MAX_AISLES) {
      s_aisles[s_aisle_count] = next_field(&cursor);
      s_aisle_first[s_aisle_count] = s_item_count;
      s_aisle_count++;
    } else if (kind[0] == 'I' && s_aisle_count > 0 && s_item_count < MAX_ITEMS) {
      Item *item = &s_items[s_item_count++];
      item->checked = next_field(&cursor)[0] == '1';
      item->name = next_field(&cursor);
      item->quantity = next_field(&cursor);
      item->id = next_field(&cursor);
      if (!item->id[0]) item->id = item->name;
      item->aisle = s_aisle_count - 1;
    }
    line = end ? end + 1 : NULL;
  }
  s_aisle_first[s_aisle_count] = s_item_count;
}

// Written when a list arrives, which the user asked for. The length goes last, so a list cut off
// by a full store or a crash is never read back.
static void save_list(const char *text, size_t len) {
  persist_delete(PERSIST_KEY_LEN);
  if (len > MAX_TEXT || len + PERSIST_RESERVE > persist_get_max_size()) return;
  for (size_t off = 0, key = PERSIST_KEY_FIRST; off < len; off += PERSIST_PIECE, key++) {
    size_t n = len - off < PERSIST_PIECE ? len - off : PERSIST_PIECE;
    if (persist_write_data(key, text + off, n) != (int)n) return;
  }
  persist_write_int(PERSIST_KEY_LEN, (int32_t)len);
}

// Schema 1 data is discarded rather than migrated: the phone sends the list again on launch.
static void migrate_storage(void) {
  if (persist_exists(PERSIST_KEY_SCHEMA) && persist_read_int(PERSIST_KEY_SCHEMA) == PERSIST_SCHEMA) return;
  persist_delete(PERSIST_KEY_LEN);
  for (uint32_t key = PERSIST_KEY_FIRST; key < PERSIST_KEY_FIRST + PERSIST_V1_PIECES; key++) {
    persist_delete(key);
  }
  persist_write_int(PERSIST_KEY_SCHEMA, PERSIST_SCHEMA);
}

static void load_list(void) {
  migrate_storage();
  if (!persist_exists(PERSIST_KEY_LEN)) return;
  size_t len = (size_t)persist_read_int(PERSIST_KEY_LEN);
  if (len > MAX_TEXT) return;
  for (size_t off = 0, key = PERSIST_KEY_FIRST; off < len; off += PERSIST_PIECE, key++) {
    size_t n = len - off < PERSIST_PIECE ? len - off : PERSIST_PIECE;
    if (persist_read_data(key, s_text + off, n) != (int)n) return;
  }
  s_text[len] = '\0';
  parse_list();
  s_have_list = true;
  snprintf(s_status, sizeof(s_status), "Saved list");
}

static void refresh_ui(void) {
  int n = to_buy();
  if (n == 0) {
    snprintf(s_count_text, sizeof(s_count_text), s_item_count ? "All done" : "");
  } else {
    snprintf(s_count_text, sizeof(s_count_text), "%d to buy", n);
  }
  layer_mark_dirty(s_header);
  text_layer_set_text(s_footer, s_status);
  s_reloading = true;
  menu_layer_reload_data(s_menu);
  s_reloading = false;
}

// --- Messages ---

// Commands to the phone wait in a queue and go one at a time: the next is sent from the previous
// one's outbox_sent. A failed send is retried after 1, 2, 4, 8 and 16 s; after that the queue
// waits for the next press or reconnection instead of retrying while the user isn't watching.
// Nothing is sent before PebbleKit JS says Ready, or while the phone is disconnected.

static void set_status(const char *text) {
  snprintf(s_status, sizeof(s_status), "%s", text);
  text_layer_set_text(s_footer, s_status);
}

static void pump(void);

static void retry_fired(void *context) {
  s_retry_timer = NULL;
  pump();
}

static void schedule_retry(void) {
  if (s_attempts >= RETRY_ATTEMPTS) {
    s_attempts = 0;
    set_status("Phone not reachable");
    return;
  }
  s_retry_timer = app_timer_register(RETRY_FIRST_MS << s_attempts, retry_fired, NULL);
  s_attempts++;
}

static void pump(void) {
  if (s_in_flight || s_retry_timer || !s_queue_len || !s_js_ready) return;
  if (!connection_service_peek_pebble_app_connection()) return;  // connection_changed resumes
  const Command *c = &s_queue[0];
  DictionaryIterator *out;
  if (app_message_outbox_begin(&out) != APP_MSG_OK) {
    schedule_retry();
    return;
  }
  dict_write_int32(out, MESSAGE_KEY_Cmd, c->cmd);
  if (c->cmd == CMD_SET) {
    dict_write_cstring(out, MESSAGE_KEY_ItemId, c->id);
    dict_write_int32(out, MESSAGE_KEY_Checked, c->checked ? 1 : 0);
  }
  if (app_message_outbox_send() != APP_MSG_OK) {
    schedule_retry();
    return;
  }
  s_in_flight = true;
}

// Queues a command, merging it with a queued one for the same item (or a queued refresh).
// Returns false when it can't be queued.
static bool enqueue(int cmd, const Item *item) {
  for (int i = s_in_flight ? 1 : 0; i < s_queue_len; i++) {
    Command *c = &s_queue[i];
    if (c->cmd != cmd) continue;
    if (cmd == CMD_REFRESH) return true;
    if (strcmp(c->id, item->id) == 0) {
      c->checked = item->checked;
      return true;
    }
  }
  if (s_queue_len == QUEUE_MAX) return false;
  Command *c = &s_queue[s_queue_len];
  c->cmd = cmd;
  if (item) {
    if (strlen(item->id) >= ID_MAX) return false;
    strcpy(c->id, item->id);
    c->checked = item->checked;
  }
  s_queue_len++;
  s_attempts = 0;
  s_last_command_at = time(NULL);
  pump();
  return true;
}

// After WAKE_S without a command the phone may have stopped polling: refresh on this press.
static void wake_phone(void) {
  if (time(NULL) - s_last_command_at >= WAKE_S) enqueue(CMD_REFRESH, NULL);
}

static void outbox_sent(DictionaryIterator *iter, void *context) {
  s_in_flight = false;
  s_attempts = 0;
  s_queue_len--;
  memmove(&s_queue[0], &s_queue[1], s_queue_len * sizeof(Command));
  pump();
}

static void outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  s_in_flight = false;
  if (!connection_service_peek_pebble_app_connection()) {
    set_status("Phone not connected");
    return;
  }
  set_status("Retrying…");
  schedule_retry();
}

static void connection_changed(bool connected) {
  if (s_retry_timer) {
    app_timer_cancel(s_retry_timer);
    s_retry_timer = NULL;
  }
  s_attempts = 0;
  if (connected) {
    set_status("Phone connected");
    enqueue(CMD_REFRESH, NULL);  // also sends anything queued while disconnected
  } else {
    set_status("Phone not connected");
  }
}

static void inbox_received(DictionaryIterator *iter, void *context) {
  if (dict_find(iter, MESSAGE_KEY_Ready)) {
    s_js_ready = true;
    pump();
  }
  Tuple *chunk = dict_find(iter, MESSAGE_KEY_Chunk);
  if (chunk) {
    Tuple *index = dict_find(iter, MESSAGE_KEY_ChunkIndex);
    Tuple *last = dict_find(iter, MESSAGE_KEY_ChunkLast);
    if (index && index->value->int32 == 0) s_incoming_len = 0;
    size_t len = strlen(chunk->value->cstring);
    if (s_incoming_len + len <= MAX_TEXT) {
      memcpy(s_incoming + s_incoming_len, chunk->value->cstring, len);
      s_incoming_len += len;
    }
    if (last && last->value->int32) {
      memcpy(s_text, s_incoming, s_incoming_len);
      s_text[s_incoming_len] = '\0';
      save_list(s_text, s_incoming_len);
      parse_list();
      s_have_list = true;
      refresh_ui();
    }
  }
  Tuple *status = dict_find(iter, MESSAGE_KEY_Status);
  if (status) {
    strncpy(s_status, status->value->cstring, sizeof(s_status) - 1);
    text_layer_set_text(s_footer, s_status);
  }
}

// --- Menu ---

static uint16_t num_sections(MenuLayer *menu, void *ctx) {
  return s_aisle_count ? s_aisle_count : 1;
}

static uint16_t num_rows(MenuLayer *menu, uint16_t section, void *ctx) {
  if (!s_aisle_count) return 1;  // the empty-state row
  return s_aisle_first[section + 1] - s_aisle_first[section];
}

static int16_t header_height(MenuLayer *menu, uint16_t section, void *ctx) {
  return s_aisle_count ? 22 : 0;
}

static const Item *item_at(MenuIndex *index) {
  if (!s_aisle_count) return NULL;
  return &s_items[s_aisle_first[index->section] + index->row];
}

static int16_t cell_height(MenuLayer *menu, MenuIndex *index, void *ctx) {
  const Item *item = item_at(index);
  if (!item) return 80;
  return item->quantity[0] ? 50 : 36;
}

static void draw_header(GContext *ctx, const Layer *cell, uint16_t section, void *data) {
  GRect b = layer_get_bounds(cell);
  graphics_context_set_fill_color(ctx, AISLE_BG);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  graphics_context_set_text_color(ctx, ACCENT_DARK);
  graphics_draw_text(ctx, s_aisles[section], s_font_aisle, GRect(8, 3, b.size.w - 16, 19),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
}

static void draw_row(GContext *ctx, const Layer *cell, MenuIndex *index, void *data) {
  GRect b = layer_get_bounds(cell);
  bool selected = menu_cell_layer_is_highlighted(cell);
  const Item *item = item_at(index);
  if (!item) {
    graphics_context_set_text_color(ctx, selected ? GColorWhite : MUTED);
    const char *msg = s_have_list ? "Nothing to buy." : "Open the Pebble app, then Mirepoix's settings, to connect.";
    graphics_draw_text(ctx, msg, s_font_checked, GRect(10, 6, b.size.w - 20, b.size.h - 8),
                       GTextOverflowModeWordWrap, GTextAlignmentCenter, NULL);
    return;
  }

  GColor fg = selected ? GColorWhite : (item->checked ? MUTED : GColorBlack);

  // The checkbox: a ring, filled with a tick once checked.
  GPoint c = GPoint(17, b.size.h / 2);
  graphics_context_set_stroke_width(ctx, 2);
  if (item->checked) {
    graphics_context_set_fill_color(ctx, selected ? GColorWhite : ACCENT);
    graphics_fill_circle(ctx, c, 9);
    graphics_context_set_stroke_color(ctx, selected ? ACCENT : GColorWhite);
    graphics_draw_line(ctx, GPoint(c.x - 4, c.y), GPoint(c.x - 1, c.y + 3));
    graphics_draw_line(ctx, GPoint(c.x - 1, c.y + 3), GPoint(c.x + 4, c.y - 3));
  } else {
    graphics_context_set_stroke_color(ctx, selected ? GColorWhite : ACCENT);
    graphics_draw_circle(ctx, c, 8);
  }

  int x = 34;
  int w = b.size.w - x - 6;
  bool two = item->quantity[0];
  GFont name_font = item->checked ? s_font_checked : s_font_name;
  GRect name_box = GRect(x, two ? 3 : 7, w, 26);
  graphics_context_set_text_color(ctx, fg);
  graphics_draw_text(ctx, item->name, name_font, name_box, GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentLeft, NULL);
  if (item->checked) {
    // No strikethrough font on the watch: draw the line over the name's width.
    GSize size = graphics_text_layout_get_content_size(item->name, name_font, name_box,
                                                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
    graphics_context_set_stroke_color(ctx, fg);
    graphics_context_set_stroke_width(ctx, 1);
    int y = name_box.origin.y + 12;
    graphics_draw_line(ctx, GPoint(x, y), GPoint(x + size.w, y));
  }
  if (two) {
    graphics_context_set_text_color(ctx, selected ? GColorWhite : MUTED);
    graphics_draw_text(ctx, item->quantity, s_font_qty, GRect(x, 28, w, 20),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  }
}

static void select_click(MenuLayer *menu, MenuIndex *index, void *ctx) {
  Item *item = (Item *)item_at(index);
  if (!item) {
    enqueue(CMD_REFRESH, NULL);
    return;
  }
  // No vibration: the row flips on screen, which is the feedback (Core Devices' haptics guidance).
  item->checked = !item->checked;
  if (enqueue(CMD_SET, item)) {
    snprintf(s_status, sizeof(s_status), "Saving…");
  } else {
    item->checked = !item->checked;
    snprintf(s_status, sizeof(s_status), "Can't save: phone unreachable");
  }
  refresh_ui();
}

static void selection_changed(MenuLayer *menu, MenuIndex new_index, MenuIndex old_index, void *ctx) {
  if (!s_reloading) wake_phone();
}

static void select_long_click(MenuLayer *menu, MenuIndex *index, void *ctx) {
  snprintf(s_status, sizeof(s_status), "Refreshing…");
  text_layer_set_text(s_footer, s_status);
  enqueue(CMD_REFRESH, NULL);
}

// --- Window ---

static void draw_title(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, ACCENT);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, "Groceries", s_font_title, GRect(8, 2, 110, 28),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_draw_text(ctx, s_count_text, s_font_count, GRect(b.size.w - 96, 6, 88, 22),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
}

static void window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect b = layer_get_bounds(root);

  s_font_title = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_ALLO_BOLD_22));
  s_font_count = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_ALLO_SEMIBOLD_16));
  s_font_aisle = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_ALLO_BOLD_14));
  s_font_name = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_ALLO_SEMIBOLD_18));
  s_font_checked = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_ALLO_REGULAR_18));
  s_font_qty = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_ALLO_REGULAR_15));
  s_font_footer = fonts_load_custom_font(resource_get_handle(RESOURCE_ID_ALLO_REGULAR_14));

  s_header = layer_create(GRect(0, 0, b.size.w, HEADER_H));
  layer_set_update_proc(s_header, draw_title);
  layer_add_child(root, s_header);

  s_menu = menu_layer_create(GRect(0, HEADER_H, b.size.w, b.size.h - HEADER_H - FOOTER_H));
  menu_layer_set_callbacks(s_menu, NULL, (MenuLayerCallbacks){
    .get_num_sections = num_sections,
    .get_num_rows = num_rows,
    .get_header_height = header_height,
    .get_cell_height = cell_height,
    .draw_header = draw_header,
    .draw_row = draw_row,
    .select_click = select_click,
    .select_long_click = select_long_click,
    .selection_changed = selection_changed,
  });
  menu_layer_set_highlight_colors(s_menu, ACCENT_DARK, GColorWhite);
  menu_layer_set_click_config_onto_window(s_menu, window);
  layer_add_child(root, menu_layer_get_layer(s_menu));

  s_footer = text_layer_create(GRect(0, b.size.h - FOOTER_H, b.size.w, FOOTER_H));
  text_layer_set_background_color(s_footer, GColorBlack);
  text_layer_set_text_color(s_footer, GColorWhite);
  text_layer_set_font(s_footer, s_font_footer);
  text_layer_set_text_alignment(s_footer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_footer));

  refresh_ui();
}

static void window_unload(Window *window) {
  menu_layer_destroy(s_menu);
  layer_destroy(s_header);
  text_layer_destroy(s_footer);
  GFont fonts[] = {s_font_title, s_font_count, s_font_aisle, s_font_name, s_font_checked, s_font_qty, s_font_footer};
  for (size_t i = 0; i < ARRAY_LENGTH(fonts); i++) fonts_unload_custom_font(fonts[i]);
}

static void init(void) {
  s_last_command_at = time(NULL);  // the phone starts polling when the app opens
  load_list();
  s_window = window_create();
  window_set_window_handlers(s_window, (WindowHandlers){.load = window_load, .unload = window_unload});
  window_stack_push(s_window, true);

  app_message_register_inbox_received(inbox_received);
  app_message_register_outbox_sent(outbox_sent);
  app_message_register_outbox_failed(outbox_failed);
  app_message_open(2048, 512);
  connection_service_subscribe((ConnectionHandlers){.pebble_app_connection_handler = connection_changed});
  if (!connection_service_peek_pebble_app_connection()) set_status("Phone not connected");
}

static void deinit(void) {
  connection_service_unsubscribe();
  window_destroy(s_window);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
