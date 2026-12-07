// Mirepoix for Pebble, the watch half: the grocery list, aisle by aisle, on Pebble Time 2 (emery).
//
// The phone half (src/pkjs/index.js) talks to Mirepoix and sends the list as text; its header
// gives the line format and the message keys. This half only draws, checks off and caches.
//
// - Battery: no timers and no polling. The screen redraws only when a button is pressed or a
//   message arrives, and the radio wakes only when the app opens, an item is toggled or the
//   member asks for a refresh (long press on Select).
// - A toggle flips the row at once and asks the phone to write it; the list the phone sends
//   back is the truth and replaces the local copy.
// - The last list is kept in persistent storage (4 KB per app, written in 240-byte pieces), so
//   it shows at once on launch and stays readable when the phone isn't nearby.

#include <pebble.h>

#define MAX_TEXT 8192
#define MAX_ITEMS 160
#define MAX_AISLES 32
#define PERSIST_PIECE 240
#define PERSIST_KEY_LEN 1
#define PERSIST_KEY_FIRST 10
#define PERSIST_MAX (PERSIST_PIECE * 16)

#define CMD_REFRESH 1
#define CMD_SET 2

#define HEADER_H 30
#define FOOTER_H 20

typedef struct {
  const char *name;
  const char *quantity;
  const char *id;  // the name when the line left it empty
  uint8_t aisle;
  bool checked;
} Item;

static Window *s_window;
static Layer *s_header;
static MenuLayer *s_menu;
static TextLayer *s_footer;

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

static void save_list(const char *text, size_t len) {
  if (len > PERSIST_MAX) {
    persist_delete(PERSIST_KEY_LEN);  // too big to keep: don't show a truncated list later
    return;
  }
  for (size_t off = 0, key = PERSIST_KEY_FIRST; off < len; off += PERSIST_PIECE, key++) {
    size_t n = len - off < PERSIST_PIECE ? len - off : PERSIST_PIECE;
    persist_write_data(key, text + off, n);
  }
  persist_write_int(PERSIST_KEY_LEN, (int32_t)len);
}

static void load_list(void) {
  if (!persist_exists(PERSIST_KEY_LEN)) return;
  size_t len = (size_t)persist_read_int(PERSIST_KEY_LEN);
  if (len > PERSIST_MAX) return;
  for (size_t off = 0, key = PERSIST_KEY_FIRST; off < len; off += PERSIST_PIECE, key++) {
    size_t n = len - off < PERSIST_PIECE ? len - off : PERSIST_PIECE;
    persist_read_data(key, s_text + off, n);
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
  menu_layer_reload_data(s_menu);
}

// --- Messages ---

static void send_cmd(int cmd, const Item *item) {
  DictionaryIterator *out;
  if (app_message_outbox_begin(&out) != APP_MSG_OK) return;
  dict_write_int32(out, MESSAGE_KEY_Cmd, cmd);
  if (item) {
    dict_write_cstring(out, MESSAGE_KEY_ItemId, item->id);
    dict_write_int32(out, MESSAGE_KEY_Checked, item->checked ? 1 : 0);
  }
  app_message_outbox_send();
}

static void inbox_received(DictionaryIterator *iter, void *context) {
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

static void outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  snprintf(s_status, sizeof(s_status), "Phone not nearby");
  text_layer_set_text(s_footer, s_status);
}

static void connection_changed(bool connected) {
  snprintf(s_status, sizeof(s_status), connected ? "Phone connected" : "Phone not nearby");
  text_layer_set_text(s_footer, s_status);
  if (connected) send_cmd(CMD_REFRESH, NULL);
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
  return item->quantity[0] ? 46 : 34;
}

static void draw_header(GContext *ctx, const Layer *cell, uint16_t section, void *data) {
  GRect b = layer_get_bounds(cell);
  graphics_context_set_fill_color(ctx, AISLE_BG);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  graphics_context_set_text_color(ctx, ACCENT_DARK);
  graphics_draw_text(ctx, s_aisles[section], fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD),
                     GRect(8, 2, b.size.w - 16, 18), GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentLeft, NULL);
}

static void draw_row(GContext *ctx, const Layer *cell, MenuIndex *index, void *data) {
  GRect b = layer_get_bounds(cell);
  bool selected = menu_cell_layer_is_highlighted(cell);
  const Item *item = item_at(index);
  if (!item) {
    graphics_context_set_text_color(ctx, selected ? GColorWhite : MUTED);
    const char *msg = s_have_list ? "Nothing to buy." : "Open the Pebble app, then Mirepoix's settings, to connect.";
    graphics_draw_text(ctx, msg, fonts_get_system_font(FONT_KEY_GOTHIC_18), GRect(10, 6, b.size.w - 20, b.size.h - 8),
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
  GFont name_font = fonts_get_system_font(item->checked ? FONT_KEY_GOTHIC_18 : FONT_KEY_GOTHIC_18_BOLD);
  GRect name_box = GRect(x, two ? 2 : 6, w, 22);
  graphics_context_set_text_color(ctx, fg);
  graphics_draw_text(ctx, item->name, name_font, name_box, GTextOverflowModeTrailingEllipsis,
                     GTextAlignmentLeft, NULL);
  if (item->checked) {
    // No strikethrough font on the watch: draw the line over the name's width.
    GSize size = graphics_text_layout_get_content_size(item->name, name_font, name_box,
                                                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
    graphics_context_set_stroke_color(ctx, fg);
    graphics_context_set_stroke_width(ctx, 1);
    int y = name_box.origin.y + 13;
    graphics_draw_line(ctx, GPoint(x, y), GPoint(x + size.w, y));
  }
  if (two) {
    graphics_context_set_text_color(ctx, selected ? GColorWhite : MUTED);
    graphics_draw_text(ctx, item->quantity, fonts_get_system_font(FONT_KEY_GOTHIC_14), GRect(x, 24, w, 18),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  }
}

static void select_click(MenuLayer *menu, MenuIndex *index, void *ctx) {
  Item *item = (Item *)item_at(index);
  if (!item) {
    send_cmd(CMD_REFRESH, NULL);
    return;
  }
  item->checked = !item->checked;
  vibes_short_pulse();
  send_cmd(CMD_SET, item);
  snprintf(s_status, sizeof(s_status), "Saving…");
  refresh_ui();
}

static void select_long_click(MenuLayer *menu, MenuIndex *index, void *ctx) {
  snprintf(s_status, sizeof(s_status), "Refreshing…");
  text_layer_set_text(s_footer, s_status);
  send_cmd(CMD_REFRESH, NULL);
}

// --- Window ---

static void draw_title(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, ACCENT);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, "Groceries", fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD), GRect(8, -2, 110, 28),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  graphics_draw_text(ctx, s_count_text, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD),
                     GRect(b.size.w - 96, 3, 88, 22), GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
}

static void window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect b = layer_get_bounds(root);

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
  });
  menu_layer_set_highlight_colors(s_menu, ACCENT_DARK, GColorWhite);
  menu_layer_set_click_config_onto_window(s_menu, window);
  layer_add_child(root, menu_layer_get_layer(s_menu));

  s_footer = text_layer_create(GRect(0, b.size.h - FOOTER_H, b.size.w, FOOTER_H));
  text_layer_set_background_color(s_footer, GColorBlack);
  text_layer_set_text_color(s_footer, GColorWhite);
  text_layer_set_font(s_footer, fonts_get_system_font(FONT_KEY_GOTHIC_14));
  text_layer_set_text_alignment(s_footer, GTextAlignmentCenter);
  layer_add_child(root, text_layer_get_layer(s_footer));

  refresh_ui();
}

static void window_unload(Window *window) {
  menu_layer_destroy(s_menu);
  layer_destroy(s_header);
  text_layer_destroy(s_footer);
}

static void init(void) {
  load_list();
  s_window = window_create();
  window_set_window_handlers(s_window, (WindowHandlers){.load = window_load, .unload = window_unload});
  window_stack_push(s_window, true);

  app_message_register_inbox_received(inbox_received);
  app_message_register_outbox_failed(outbox_failed);
  app_message_open(2048, 512);
  connection_service_subscribe((ConnectionHandlers){.pebble_app_connection_handler = connection_changed});
  if (!connection_service_peek_pebble_app_connection()) {
    snprintf(s_status, sizeof(s_status), "Phone not nearby");
    text_layer_set_text(s_footer, s_status);
  }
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
