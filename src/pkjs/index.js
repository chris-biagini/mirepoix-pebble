// Mirepoix for Pebble, the phone half (PebbleKit JS, in the Pebble mobile app).
//
// The watch can't reach the network. This script passes the grocery list to the watch as text,
// and reads it from this app's own plugin (src/plugin/index.js), the only code that talks to
// Mirepoix and the only code that can read the API token.
//
// - From the plugin: the `groceries/item` source (one instance per item, in Mirepoix's order)
//   and the `set_checked` action. Settings are the plugin's, on the bundled settings page.
// - To the watch: the list as lines, `A\t<aisle>` then `I\t<checked 0|1>\t<name>\t<quantity>\t<id>`
//   per item (id empty when it equals the name), in `Chunk` messages numbered by `ChunkIndex`, the
//   last marked `ChunkLast`. `Status` is a one-line note for the watch's footer.
// - `Ready` 1 goes to the watch first; the watch sends nothing until it arrives. Both halves send
//   one message at a time and retry a failed one with a growing delay.
// - From the watch: `Cmd` 1 refreshes; `Cmd` 2 checks (`Checked` 1) or unchecks item `ItemId`.
// - Live updates: while the app is open the subscription re-reads the list every 30 s (the
//   source's suggestedRefreshIntervalSec) and the watch gets it only when it changed. It ends
//   IDLE_MS (10 min) after the last command from the watch; the watch sends a refresh on a button
//   press once it has sent nothing for WAKE_S (5 min, half of IDLE_MS), which subscribes again.

var PLUGIN = '6ec34c6a-b918-47c9-96e3-c81e36c69830';  // this pbw's uuid: its own plugin
var CHUNK = 900;
var CMD_REFRESH = 1;
var CMD_SET = 2;
var QUEUED = 'Saved on the phone; it will be sent when Mirepoix can be reached.';

// --- Outbound to the watch: one message at a time, each sent after the last is acked. ---
// A failed message is retried after 1, 2, 4 and 8 s. If it still fails, the rest of the queue is
// dropped too (a list missing a chunk is useless); the next refresh sends a whole list again.

var RETRY_FIRST_MS = 1000;
var RETRY_ATTEMPTS = 5;
var queue = [];
var sending = false;

function send(dict) {
  queue.push(dict);
  pump();
}

function pump() {
  if (sending || !queue.length) return;
  sending = true;
  attempt(0);
}

function attempt(tries) {
  Pebble.sendAppMessage(queue[0], function () {
    queue.shift();
    sending = false;
    pump();
  }, function () {
    if (tries + 1 >= RETRY_ATTEMPTS) {
      console.log('Watch unreachable: dropped ' + queue.length + ' messages');
      queue = [];
      shownList = shownStatus = null;  // the watch may lack what was dropped
      sending = false;
      return;
    }
    setTimeout(function () { attempt(tries + 1); }, RETRY_FIRST_MS * Math.pow(2, tries));
  });
}

// What the watch shows from this session, so a poll that finds nothing new sends nothing.
var shownList = null;
var shownStatus = null;

function status(text) {
  shownStatus = text;
  send({ Status: text });
}

function clean(s) {
  return String(s == null ? '' : s).replace(/[\t\n\r]/g, ' ').replace(/\u00a0/g, ' ');
}

function text(property) {
  return property && property.longText ? property.longText.text : '';
}

function encode(instances) {
  var lines = [];
  var lastAisle = null;
  instances.forEach(function (instance) {
    var p = instance.properties;
    var aisle = text(p.aisle);
    var name = text(p.name);
    if (aisle !== lastAisle) {
      lines.push('A\t' + clean(aisle));
      lastAisle = aisle;
    }
    lines.push(['I', p.checked && p.checked.boolean.value ? '1' : '0', clean(name), clean(text(p.quantity)),
      instance.instanceId === name ? '' : clean(instance.instanceId)].join('\t'));
  });
  return lines.join('\n');
}

function pushList(list, note) {
  shownList = list;
  var count = Math.max(1, Math.ceil(list.length / CHUNK));
  for (var i = 0; i < count; i++) {
    send({ Chunk: list.substr(i * CHUNK, CHUNK), ChunkIndex: i, ChunkLast: i === count - 1 ? 1 : 0 });
  }
  status(note);
}

function timeNow() {
  var d = new Date();
  var m = d.getMinutes();
  return d.getHours() + ':' + (m < 10 ? '0' : '') + m;
}

// --- The list, from the plugin ---
// A refresh the watch asked for answers even when nothing changed; a timed re-read sends the
// watch nothing then, so its Bluetooth stays in its low-power state, and repeats an error only
// when it differs.

var subscription = null;
var SAVED_MS = 5000;
var loud = true;         // the next answer was asked for: say so even if nothing changed
var readFailed = false;  // the footer shows a read error, which the next good read replaces
var savedAt = 0;         // when Mirepoix last took a check-off from this watch

function onData(envelope) {
  if (sending && !loud) return;  // the watch is still receiving the last list; the next read catches up
  var list = encode(envelope.instances || []);
  // The action's answer and the plugin's re-read after it arrive in either order.
  var note = (Date.now() - savedAt < SAVED_MS ? 'Saved ' : 'Updated ') + timeNow();
  if (loud || list !== shownList) {
    pushList(list, note);
  } else if (readFailed) {
    status(note);
  }
  loud = readFailed = false;
}

function onError(err) {
  // Before setup the watch shows its own setup screen; this says it in the footer as well.
  var note = err.code === 'AUTH_REQUIRED' || !shownList ? err.message : err.message + ' - saved list';
  if (loud || note !== shownStatus) status(note);
  loud = false;
  readFailed = true;
}

function subscribe() {
  if (subscription) subscription.unsubscribe();
  loud = true;
  subscription = Pebble.subscribeToSource({
    category: 'groceries', item: 'item', plugin: PLUGIN, onData: onData, onError: onError,
  });
}

function setChecked(id, checked) {
  Pebble.invokeAction({
    plugin: PLUGIN, action: 'set_checked', args: { id: id, checked: checked, intent_at: new Date().toISOString() },
  }).then(function (result) {
    if (!result.ok) {
      status(clean(result.message || result.code));
      subscribe();  // the watch flipped the row: put back what Mirepoix has
    } else if (result.text === QUEUED) {
      status('Offline: saved on phone');
    } else {
      savedAt = Date.now();  // the plugin re-reads the list, and the subscription brings it
      status('Saved ' + timeNow());
    }
  });
}

// --- Idle stop ---
// Core Devices' guidance wants network use predictable and started by the user: the list is
// re-read only while the app is open (PebbleKit JS stops when it closes) and stops IDLE_MS after
// the user's last press that reached the phone. 30 s is 120 reads an hour at most, a tenth of
// the kitchen's hourly allowance shared by all its tokens.

var IDLE_MS = 10 * 60 * 1000;
var idleTimer = null;

function awake() {
  if (!subscription) subscribe();
  clearTimeout(idleTimer);
  idleTimer = setTimeout(function () {
    if (subscription) subscription.unsubscribe();
    subscription = null;
  }, IDLE_MS);
}

Pebble.addEventListener('ready', function () {
  send({ Ready: 1 });
  awake();
});

Pebble.addEventListener('appmessage', function (e) {
  var p = e.payload;
  if (p.Cmd === CMD_REFRESH) {
    subscribe();
  } else if (p.Cmd === CMD_SET && typeof p.ItemId === 'string') {
    setChecked(p.ItemId, !!p.Checked);
  }
  awake();
});
