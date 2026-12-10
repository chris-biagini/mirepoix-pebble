// Mirepoix for Pebble, the plugin: the only code that talks to Mirepoix.
//
// It runs on the phone inside the Pebble app, started fresh for each request (a source read, an
// action, or the settings page while it is open). The watch app's PebbleKit JS reads the list
// from it, and Index adds items through it.
//
// - Settings: the API token is in `Pebble.secureStorage`, which only this plugin can read. The
//   server, kitchen slug and whether setup is done are in the `settings` entry of localStorage,
//   which PebbleKit JS shares. Schema 2; schema 1 (0.1.0) kept the token in `settings` too, and
//   the first request moves it.
// - `groceries/item`: the list, one instance per item in Mirepoix's order, with `name`,
//   `quantity`, `aisle` and `checked`. Before each read it replays the check-offs the network
//   refused earlier (`pending` in localStorage, oldest first, with `intent_at` set to when each
//   was made, so a partner's later change wins: Mirepoix #8819).
// - `set_checked` checks an item off or back on. A write the network refused is queued and
//   answered ok with QUEUED as its text.
// - Index: `create_reminder` with `reminders/configured` and `reminders/list` make Mirepoix a
//   Lists destination in the Pebble app. A reminder with a due time is refused.
// - Undo, when the settings page turns it on (`undo` in `settings`, off by default because each
//   add buzzes the watch): after an add, a notification on the watch with an Undo button, a
//   `pluginAction` that puts the list back. An item `groceries.add` made new comes off with
//   `remove_item`; one it `restored` (crossed off within the hour, so put back unchecked; Mirepoix
//   API 1.33) is checked off again with `set_checked`, so the row the kitchen had stays.
// - Errors: a source error is `AUTH_REQUIRED` until setup is done or when Mirepoix revokes the
//   token, else `UNKNOWN` with a footer-sized message for the watch.

var SCHEMA = 2;
var QUEUED = 'Saved on the phone; it will be sent when Mirepoix can be reached.';
var LIST_NAME = 'Groceries';
// A write's answer carries the whole list. Serving that for a read right after it saves the
// re-read an action's `refreshed` causes.
var FRESH_MS = 5000;

function load(key, fallback) {
  try { return JSON.parse(localStorage.getItem(key)) || fallback; } catch (e) { return fallback; }
}

function save(key, value) { localStorage.setItem(key, JSON.stringify(value)); }

// Moves a schema 1 token into secure storage. Returns the token, or null before setup.
async function token() {
  var s = load('settings', null);
  if (s && s.token) {
    await Pebble.secureStorage.setItem('token', s.token);
    save('settings', { server: s.server, kitchen: s.kitchen, configured: true, undo: false, schema: SCHEMA });
    return s.token;
  }
  return (s && s.configured && await Pebble.secureStorage.getItem('token')) || null;
}

function Failure(code, message) {
  this.code = code;
  this.message = message;
}

function failure(status) {
  if (status === 0) return new Failure('UNKNOWN', 'No connection');
  if (status === 401) return new Failure('AUTH_REQUIRED', 'Token revoked: open settings');
  if (status === 403) return new Failure('UNKNOWN', 'Not allowed: check token');
  if (status === 429) return new Failure('RATE_LIMITED', 'Too many requests');
  return new Failure('UNKNOWN', 'Server error ' + status);
}

// Resolves to { status, json }; status 0 when the request never got an answer.
async function request(server, bearer, method, path, body) {
  try {
    var response = await fetch(server.replace(/\/+$/, '') + path, {
      method: method,
      headers: body
        ? { Authorization: 'Bearer ' + bearer, 'Content-Type': 'application/json' }
        : { Authorization: 'Bearer ' + bearer },
      body: body ? JSON.stringify(body) : undefined,
    });
    var json = null;
    try { json = JSON.parse(await response.text()); } catch (e) { /* not Mirepoix */ }
    return { status: response.status, json: json };
  } catch (e) {
    return { status: 0, json: null };
  }
}

// Calls an agent API operation. Throws a Failure before setup or when it never got an answer.
async function op(name, input) {
  var bearer = await token();
  if (!bearer) throw new Failure('AUTH_REQUIRED', 'Set up in the Pebble app');
  var s = load('settings', {});
  if (!s.kitchen) {
    var who = await request(s.server, bearer, 'GET', '/api/v1/token');
    if (who.status !== 200 || !who.json || !who.json.kitchen) throw failure(who.status);
    s.kitchen = who.json.kitchen.slug;
    save('settings', s);
  }
  return request(s.server, bearer, 'POST', '/api/v1/@' + encodeURIComponent(s.kitchen) + '/' + name,
    { input: input });
}

function remember(list) { save('listCache', { at: Date.now(), list: list }); }

// Sends the queued check-offs, oldest first, until one doesn't get an answer.
async function drain() {
  for (var next = load('pending', [])[0]; next; next = load('pending', [])[0]) {
    var answer = await op(next.checked ? 'groceries.check' : 'groceries.uncheck',
      { items: [{ id: next.id }], store: 'all', intent_at: next.at });
    if (answer.status === 0 || answer.status === 429 || answer.status >= 500) return;
    // Mirepoix answered, so sending it again would get the same answer.
    save('pending', load('pending', []).slice(1));
    if (answer.status === 200 && answer.json && answer.json.result) remember(answer.json.result.list);
  }
}

async function readList() {
  var cached = load('listCache', null);
  if (cached && Date.now() - cached.at < FRESH_MS && !load('pending', []).length) return cached.list;
  await drain();
  var answer = await op('groceries.list', { store: 'all' });
  if (answer.status !== 200 || !answer.json || !answer.json.result) throw failure(answer.status);
  return answer.json.result;
}

function text(value) { return { longText: { text: String(value) } }; }

function itemInstance(item) {
  var properties = {
    name: text(item.name),
    aisle: text(item.aisle || ''),
    checked: { boolean: { value: !!item.checked } },
  };
  if (item.quantity) properties.quantity = text(item.quantity);
  return { instanceId: String(item.id), properties: properties };
}

Pebble.registerSourceHandler(async function (request, respond) {
  try {
    var key = request.category + '/' + request.item;
    if (key === 'groceries/item') {
      var list = await readList();
      respond.data({ instances: (list.items || []).slice(0, request.limit || 200).map(itemInstance) });
    } else if (key === 'reminders/configured') {
      var configured = !!(await token());
      respond.data({ instances: [{ instanceId: 'mirepoix', properties: {
        name: { shortText: { text: 'Mirepoix' } },
        configured: { boolean: { value: configured }, shortText: { text: configured ? 'Yes' : 'No' } },
      } }] });
    } else if (key === 'reminders/list') {
      respond.data({ instances: [{ instanceId: 'groceries', properties: {
        name: { shortText: { text: LIST_NAME } },
      } }] });
    } else {
      respond.error('INVALID_REQUEST', 'Mirepoix has no ' + key);
    }
  } catch (e) {
    if (!(e instanceof Failure)) throw e;
    respond.error(e.code, e.message);
  }
});

async function setChecked(args, respond) {
  var at = args.intent_at || new Date().toISOString();
  var answer = await op(args.checked ? 'groceries.check' : 'groceries.uncheck',
    { items: [{ id: String(args.id) }], store: 'all' });
  if (answer.status === 0 || answer.status === 429 || answer.status >= 500) {
    var pending = load('pending', []);
    pending.push({ id: String(args.id), checked: !!args.checked, at: at });
    save('pending', pending);
    return respond.ok({ text: QUEUED });
  }
  var json = answer.json;
  if (answer.status === 200 && json && json.result && json.result.list) remember(json.result.list);
  if (answer.status === 200 && json && json.outcome === 'done') {
    return respond.ok({ text: json.summary, refreshed: ['groceries/item'] });
  }
  respond.error(answer.status === 401 ? 'AUTH_REQUIRED' : 'INVALID_ARGS',
    json && json.summary ? json.summary : failure(answer.status).message);
}

// Index's list tool sends one item per call, in the user's words; Mirepoix decides what it is.
async function addItem(args, respond) {
  if (args.due_iso) {
    return respond.error('INVALID_ARGS', 'Mirepoix keeps groceries, not timed reminders.');
  }
  var answer = await op('groceries.add', { items: [String(args.title)], store: 'all' });
  var json = answer.json;
  var item = json && json.result && json.result.items && json.result.items[0];
  if (answer.status !== 200 || !item) {
    return respond.error(answer.status === 401 ? 'AUTH_REQUIRED' : 'UNKNOWN',
      json && json.summary ? json.summary : failure(answer.status).message);
  }
  remember(json.result.list);
  var name = item.name || item.input;
  if (item.status === 'already_listed') {
    return respond.ok({ text: name + ' is already on ' + LIST_NAME + '.' });
  }
  if (item.status === 'added' || item.status === 'restored') {
    var text = 'Added ' + name + ' to ' + LIST_NAME + '.';
    // The item is on the list either way, so a notification that can't be shown (the optional
    // permission refused, or a host without it) doesn't fail the add.
    if (load('settings', {}).undo) {
      try { offerUndo(text, item); } catch (e) { console.log('Undo not offered: ' + e); }
    }
    return respond.ok({ text: text, refreshed: ['groceries/item'] });
  }
  respond.error('INVALID_ARGS', item.reason || json.summary || 'Mirepoix didn\'t add it.');
}

function offerUndo(text, item) {
  var undo = item.status === 'restored'
    ? { action: 'set_checked', args: { id: String(item.id), checked: true } }
    : { action: 'remove_item', args: { id: String(item.id) } };
  Pebble.showNotification({
    layout: { type: 'genericNotification', title: 'Mirepoix', body: text, tinyIcon: 'system://images/NOTIFICATION_FLAG' },
    actions: [{ title: 'Undo', type: 'pluginAction', action: undo.action, args: undo.args }],
  });
}

async function removeItem(args, respond) {
  var answer = await op('groceries.remove', { items: [{ id: String(args.id) }], store: 'all' });
  var json = answer.json;
  if (answer.status === 200 && json && (json.outcome === 'done' || json.outcome === 'not_found')) {
    if (json.result && json.result.list) remember(json.result.list);
    return respond.ok({ text: json.summary, refreshed: ['groceries/item'] });
  }
  respond.error(answer.status === 401 ? 'AUTH_REQUIRED' : 'UNKNOWN',
    json && json.summary ? json.summary : failure(answer.status).message);
}

Pebble.registerActionHandler(async function (request, respond) {
  try {
    if (request.action === 'set_checked') return await setChecked(request.args || {}, respond);
    if (request.action === 'create_reminder') return await addItem(request.args || {}, respond);
    if (request.action === 'remove_item') return await removeItem(request.args || {}, respond);
    respond.error('INVALID_REQUEST', 'Mirepoix has no action ' + request.action);
  } catch (e) {
    if (!(e instanceof Failure)) throw e;
    respond.error(e.code, e.message);
  }
});

// The settings page: `get` describes the setup, `save` checks a token with Mirepoix and keeps it,
// and `undo` turns the Undo notification on or off.
Pebble.registerConfigHandler(async function (message, respond) {
  var s = load('settings', {});
  if (message.type === 'get') {
    var configured = !!(await token());
    s = load('settings', {});
    return respond({ server: s.server || 'https://mirepoix.recipes', configured: configured,
      kitchen: s.kitchen || null, undo: !!s.undo });
  }
  if (message.type === 'undo') {
    s.undo = !!message.on;
    save('settings', s);
    return respond({ ok: true, undo: s.undo });
  }
  if (message.type !== 'save') return respond({ error: 'Unknown request' });
  var server = String(message.server || '').trim();
  var bearer = String(message.token || '').trim();
  if (!/^https:\/\/[^/]+/.test(server) || !bearer) return respond({ error: 'Enter the server and a token.' });
  var who = await request(server, bearer, 'GET', '/api/v1/token');
  if (who.status === 0) return respond({ error: 'Couldn\'t reach ' + server + '.' });
  if (who.status === 401) return respond({ error: 'Mirepoix doesn\'t know that token.' });
  if (who.status !== 200 || !who.json || !who.json.kitchen) return respond({ error: failure(who.status).message });
  await Pebble.secureStorage.setItem('token', bearer);
  save('settings', { server: server, kitchen: who.json.kitchen.slug, configured: true, undo: !!s.undo, schema: SCHEMA });
  localStorage.removeItem('listCache');
  Pebble.refreshSources(['groceries/item', 'reminders/configured']);
  respond({ ok: true, kitchen: who.json.kitchen.slug });
});
