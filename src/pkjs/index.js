// Mirepoix for Pebble, the phone half (PebbleKit JS, in the Pebble mobile app).
//
// The watch can't reach the network, so this script is its only link to Mirepoix: it calls the
// agent API (`POST /api/v1/@<kitchen>/<op>` with a bearer token), the same contract the iPhone
// app's Apple Watch relay uses, and passes the grocery list to the watch as text.
//
// - Settings: the server URL and a read-and-change token, from the settings page below. The
//   kitchen comes from `GET /api/v1/token`, so the member never types a slug.
// - To the watch: the list as lines, `A\t<aisle>` then `I\t<checked 0|1>\t<name>\t<quantity>\t<id>`
//   per item (id empty when it equals the name), in `Chunk` messages numbered by `ChunkIndex`, the
//   last marked `ChunkLast`. `Status` is a one-line note for the watch's footer.
// - `Ready` 1 goes to the watch first; the watch sends nothing until it arrives. Both halves send
//   one message at a time and retry a failed one with a growing delay.
// - From the watch: `Cmd` 1 refreshes; `Cmd` 2 checks (`Checked` 1) or unchecks item `ItemId`.
// - A check the network refused is kept in localStorage and replayed on the next launch, oldest
//   first, with `intent_at` set to when it was made, so a partner's later change wins (#8819).
//   Reads send `store: "all"`, as the iPhone app does.

var CHUNK = 900;
var CMD_REFRESH = 1;
var CMD_SET = 2;

function settings() {
  try { return JSON.parse(localStorage.getItem('settings') || 'null'); } catch (e) { return null; }
}

function pending() {
  try { return JSON.parse(localStorage.getItem('pending') || '[]'); } catch (e) { return []; }
}

function savePending(list) { localStorage.setItem('pending', JSON.stringify(list)); }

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
      sending = false;
      return;
    }
    setTimeout(function () { attempt(tries + 1); }, RETRY_FIRST_MS * Math.pow(2, tries));
  });
}

function status(text) { send({ Status: text }); }

function clean(s) {
  return String(s == null ? '' : s).replace(/[\t\n\r]/g, ' ').replace(/\u00a0/g, ' ');
}

function encode(list) {
  var lines = [];
  var lastAisle = null;
  (list.items || []).forEach(function (item) {
    if (item.aisle !== lastAisle) {
      lines.push('A\t' + clean(item.aisle));
      lastAisle = item.aisle;
    }
    lines.push(['I', item.checked ? '1' : '0', clean(item.name), clean(item.quantity),
      item.id === item.name ? '' : clean(item.id)].join('\t'));
  });
  return lines.join('\n');
}

function pushList(list, note) {
  var text = encode(list);
  localStorage.setItem('lastList', text);
  var count = Math.max(1, Math.ceil(text.length / CHUNK));
  for (var i = 0; i < count; i++) {
    send({ Chunk: text.substr(i * CHUNK, CHUNK), ChunkIndex: i, ChunkLast: i === count - 1 ? 1 : 0 });
  }
  status(note);
}

// --- Mirepoix API ---

function request(method, path, body, done) {
  var s = settings();
  var xhr = new XMLHttpRequest();
  xhr.open(method, s.server.replace(/\/+$/, '') + path, true);
  xhr.setRequestHeader('Authorization', 'Bearer ' + s.token);
  if (body) xhr.setRequestHeader('Content-Type', 'application/json');
  xhr.onload = function () {
    var json = null;
    try { json = JSON.parse(xhr.responseText); } catch (e) { /* not Mirepoix */ }
    done(xhr.status, json);
  };
  xhr.onerror = function () { done(0, null); };
  xhr.send(body ? JSON.stringify(body) : null);
}

function withKitchen(done) {
  var s = settings();
  if (s.kitchen) return done(s.kitchen);
  request('GET', '/api/v1/token', null, function (code, json) {
    if (code === 200 && json && json.kitchen) {
      s.kitchen = json.kitchen.slug;
      localStorage.setItem('settings', JSON.stringify(s));
      done(s.kitchen);
    } else {
      done(null, code);
    }
  });
}

function op(name, input, done) {
  withKitchen(function (kitchen, code) {
    if (!kitchen) return done(code || 0, null);
    request('POST', '/api/v1/@' + encodeURIComponent(kitchen) + '/' + name, { input: input }, done);
  });
}

function timeNow() {
  var d = new Date();
  var m = d.getMinutes();
  return d.getHours() + ':' + (m < 10 ? '0' : '') + m;
}

function failure(code) {
  if (code === 0) return 'No connection';
  if (code === 401) return 'Token revoked: open settings';
  if (code === 403) return 'Not allowed: check token';
  if (code === 429) return 'Too many requests';
  return 'Server error ' + code;
}

function refresh() {
  if (!settings()) return status('Set up in the Pebble app');
  op('groceries.list', { store: 'all' }, function (code, json) {
    if (code === 200 && json && json.result) {
      pushList(json.result, 'Updated ' + timeNow());
    } else {
      status(failure(code) + ' - saved list');
    }
  });
}

// Replays writes the network refused earlier, then refreshes. A refused write that the server
// answered (a 4xx other than 429) is dropped: sending it again would get the same answer.
function drain() {
  var list = pending();
  if (!list.length || !settings()) return refresh();
  var next = list[0];
  op(next.checked ? 'groceries.check' : 'groceries.uncheck',
    { items: [{ id: next.id }], store: 'all', intent_at: next.at },
    function (code) {
      if (code === 0 || code === 429 || code >= 500) return refresh();
      savePending(pending().slice(1));
      drain();
    });
}

function setChecked(id, checked) {
  if (!settings()) return status('Set up in the Pebble app');
  var at = new Date().toISOString();
  op(checked ? 'groceries.check' : 'groceries.uncheck', { items: [{ id: id }], store: 'all' },
    function (code, json) {
      if (code === 200 && json && json.result && json.result.list) {
        pushList(json.result.list, json.outcome === 'done' ? 'Saved ' + timeNow() : clean(json.summary));
      } else if (code === 0 || code === 429 || code >= 500) {
        var list = pending();
        list.push({ id: id, checked: checked, at: at });
        savePending(list);
        status('Offline: saved on phone');
      } else {
        status(json && json.summary ? clean(json.summary) : failure(code));
        refresh();
      }
    });
}

Pebble.addEventListener('ready', function () {
  send({ Ready: 1 });
  drain();
});

Pebble.addEventListener('appmessage', function (e) {
  var p = e.payload;
  if (p.Cmd === CMD_REFRESH) {
    drain();
  } else if (p.Cmd === CMD_SET && typeof p.ItemId === 'string') {
    setChecked(p.ItemId, !!p.Checked);
  }
});

// --- Settings page: embedded as a data: URL, so it needs no hosting. ---

var PAGE = '<!doctype html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">' +
  '<title>Mirepoix</title><style>' +
  'body{font:17px -apple-system,system-ui,sans-serif;margin:0;padding:20px;background:#faf7f2;color:#2b2622}' +
  'h1{font-size:24px;margin:0 0 4px}p{color:#6b625a;margin:0 0 20px;line-height:1.4}' +
  'label{display:block;font-weight:600;margin:16px 0 6px}' +
  'input{width:100%;box-sizing:border-box;font:inherit;padding:12px;border:1px solid #d8cfc4;border-radius:10px;background:#fff}' +
  'button{margin-top:24px;width:100%;font:inherit;font-weight:600;padding:14px;border:0;border-radius:12px;background:#c2410c;color:#fff}' +
  '</style></head><body><h1>Mirepoix</h1>' +
  '<p>Create a token in Mirepoix under Settings, Apps and tokens, with Read and change, then paste it here.</p>' +
  '<form id="f"><label for="server">Server</label><input id="server" type="url" required value="__SERVER__">' +
  '<label for="token">Token</label><input id="token" required autocomplete="off" autocapitalize="off" placeholder="mrp_…">' +
  '<button>Save</button></form><script>' +
  'document.getElementById("f").onsubmit=function(e){e.preventDefault();' +
  'var d=encodeURIComponent(JSON.stringify({server:document.getElementById("server").value.trim(),' +
  'token:document.getElementById("token").value.trim()}));' +
  'var m=/[?&#]return_to=([^&#]*)/.exec(location.search+location.hash);' +
  'location.href=(m?decodeURIComponent(m[1]):"pebblejs://close#")+d;};' +
  '</script></body></html>';

Pebble.addEventListener('showConfiguration', function () {
  var s = settings();
  var server = s ? s.server : 'https://mirepoix.recipes';
  Pebble.openURL('data:text/html;charset=utf-8,' + encodeURIComponent(PAGE.replace('__SERVER__', server)));
});

Pebble.addEventListener('webviewclosed', function (e) {
  if (!e.response) return;
  var data;
  try { data = JSON.parse(decodeURIComponent(e.response)); } catch (err) {
    try { data = JSON.parse(e.response); } catch (err2) { return; }
  }
  if (!data.server || !data.token) return;
  localStorage.setItem('settings', JSON.stringify({ server: data.server, token: data.token }));
  status('Connecting…');
  drain();
});
