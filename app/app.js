import { FIREBASE_CONFIG } from './config.js';

const $ = s => document.querySelector(s);
const store = {
  get(k, d) { try { const v = localStorage.getItem(k); return v === null ? d : JSON.parse(v); } catch { return d; } },
  set(k, v) { try { localStorage.setItem(k, JSON.stringify(v)); } catch { /* storage blocked */ } },
};
const esc = s => String(s).replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

const SLOTS = [1, 2, 3, 4];

// LED colours (stored in Firebase as `color`, understood by the ESP32).
const COLORS = {
  red: '#dc2626', green: '#16a34a', blue: '#2563eb',
  yellow: '#eab308',
};
// Fallback for alarms saved before colour selection existed (same table is in ESP32.ino).
const SLOT_COLOR = ['red', 'green', 'blue', 'yellow'];
// Each compartment has one fixed colour.
const colorOf = x => SLOT_COLOR[(Number(x?.slot) || 1) - 1] || 'red';
const cap = s => s.charAt(0).toUpperCase() + s.slice(1);
const dot = x => `<span class="dot" style="--c:${COLORS[colorOf(x)]}"></span>`;

const RESPONSE_TIMEOUT_MS = 60_000;   // 'sent' with no 'received' for this long => ESP32 not responding
const HISTORY_DAYS = 7;               // history kept: today + the previous 6 days
const ONLINE_WINDOW_MS = 90_000;      // heartbeat newer than this => ESP32 online

/* ---------------- Backends: same tiny API, two implementations ---------------- */
function makeMockBackend() {
  const KEY = 'medminder:mockdb';
  const watchers = new Set();
  const load = () => store.get(KEY, {});
  const walk = (obj, path, create) => {
    const parts = path.split('/').filter(Boolean);
    let cur = obj;
    for (const p of parts) {
      if (cur == null || typeof cur !== 'object') return undefined;
      if (!(p in cur)) { if (!create) return undefined; cur[p] = {}; }
      cur = cur[p];
    }
    return cur;
  };
  const notify = () => watchers.forEach(w => w());
  window.addEventListener('storage', e => { if (e.key === KEY) notify(); });
  return {
    mock: true,
    async get(path) { return walk(load(), path, false) ?? null; },
    async set(path, val) {
      const db = load();
      const parts = path.split('/').filter(Boolean);
      const last = parts.pop();
      const parent = walk(db, parts.join('/'), true);
      if (val === null) delete parent[last]; else parent[last] = val;
      store.set(KEY, db); notify();
    },
    watch(path, cb) {
      const fire = () => cb(walk(load(), path, false) ?? null);
      watchers.add(fire); fire();
      return () => watchers.delete(fire);
    },
  };
}

async function makeFirebaseBackend(cfg) {
  const V = '10.12.2';
  const [{ initializeApp }, db] = await Promise.all([
    import(`https://www.gstatic.com/firebasejs/${V}/firebase-app.js`),
    import(`https://www.gstatic.com/firebasejs/${V}/firebase-database.js`),
  ]);
  const database = db.getDatabase(initializeApp(cfg));
  return {
    mock: false,
    async get(path) { return (await db.get(db.ref(database, path))).val(); },
    set(path, val) { return db.set(db.ref(database, path), val); },
    watch(path, cb) { return db.onValue(db.ref(database, path), s => cb(s.val())); },
  };
}

/* ---------------- App state ---------------- */
let backend;
// A shared link like  https://…/?code=my-code  sets the family code on that device.
const urlCode = new URLSearchParams(location.search).get('code');
let code = urlCode ? normalizeCode(urlCode) : store.get('code', 'demo');
if (urlCode) store.set('code', code);
let unsubs = [];
let alarms = {};      // id -> {medicine, slot, time}
let command = null;   // latest command (ESP32 updates .state)
let lastSeen = 0;
let log = {};         // id -> {medicine, slot, time, color, sentAt, state}
let sensor = null;    // esp/sensor, written by the ESP32

const root = () => `d/${code}`;

function normalizeCode(v) { return (v || '').toLowerCase().replace(/[^a-z0-9_-]/g, '').slice(0, 24) || 'demo'; }

function subscribe() {
  unsubs.forEach(u => u()); unsubs = [];
  unsubs.push(backend.watch(`${root()}/alarms`, v => { alarms = v || {}; renderAlarms(); }));
  unsubs.push(backend.watch(`${root()}/command`, v => { command = v; onCommand(); renderStatus(); autoStopRinging(); }));
  unsubs.push(backend.watch(`${root()}/esp/lastSeen`, v => { lastSeen = toMs(v); renderEsp(); }));
  unsubs.push(backend.watch(`${root()}/esp/sensor`, v => { sensor = v; renderStatus(); renderSensor(); autoStopRinging(); }));
  unsubs.push(backend.watch(`${root()}/log`, v => { log = v || {}; pruneLog(); renderLog(); }));
}

const toMs = v => { const n = Number(v) || 0; return n && n < 1e12 ? n * 1000 : n; }; // ESP32 may send seconds

/* Every phone mirrors command changes into the history log (idempotent). */
function onCommand() {
  if (!command || !command.id || !inHistory(command)) return; // never re-add an expired dose
  const prev = log[command.id];
  if (!prev || prev.state !== command.state) {
    backend.set(`${root()}/log/${command.id}`, logEntry(command));
  }
}

const logEntry = c => ({
  medicine: c.medicine, slot: c.slot, time: c.time || '', color: colorOf(c),
  sentAt: c.sentAt, state: c.state,
});

/* ---------------- One-week history ---------------- */
function historyStart(now = new Date()) {
  // Local midnight, HISTORY_DAYS - 1 calendar days ago.
  return new Date(now.getFullYear(), now.getMonth(), now.getDate() - (HISTORY_DAYS - 1)).getTime();
}
const inHistory = l => (l?.sentAt || 0) >= historyStart();

/* Delete expired records from the database. Only log/<id> is ever touched. */
const pruning = new Set();
function pruneLog() {
  for (const [id, l] of Object.entries(log)) {
    const path = `${root()}/log/${id}`;
    if (inHistory(l) || pruning.has(path)) continue;
    pruning.add(path);
    Promise.resolve(backend.set(path, null))
      .catch(err => console.warn('History cleanup failed', err))
      .finally(() => pruning.delete(path));
  }
}

/* ---------------- Rendering ---------------- */
function renderEsp() {
  const online = Date.now() - lastSeen < ONLINE_WINDOW_MS;
  const el = $('#esp');
  el.textContent = online ? 'ESP32 online' : 'ESP32 offline';
  el.className = 'pill ' + (online ? 'on' : 'off');
}

function stateView(c) {
  if (!c) return { cls: 'idle', big: 'No dose sent yet', sub: '' };
  const med = `${c.medicine} (compartment ${c.slot}, ${cap(colorOf(c))} light)`;
  const age = Date.now() - (c.sentAt || 0);
  const when = c.sentAt ? new Date(c.sentAt).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' }) : '';
  if (c.state === 'taken') return { cls: 'taken', big: '✅ Taken', sub: `${med} · medicine removed · ${when}` };
  if (c.state === 'missed') return { cls: 'missed', big: '⚠️ Missed', sub: `${med} · ${when}` };
  // "Interacting" = the sensor sees an object for THIS dose. It does not mean taken.
  if (sensor && sensor.commandId === c.id && sensor.lastEvent === 'object_detected')
    return { cls: 'interacting', big: '✋ Interacting', sub: `${med} · object detected, not yet removed` };
  if (sensor && sensor.commandId === c.id && sensor.lastEvent === 'wrong_compartment')
    return { cls: 'noresp', big: '⚠️ Wrong compartment', sub: `Compartment ${Number(sensor.wrongSlot)} opened · use compartment ${Number(c.slot)} (${cap(colorOf(c))})` };
  if (c.state === 'received') return { cls: 'received', big: '🔔 Reminder active', sub: `${med} · waiting for the user` };
  if (age > RESPONSE_TIMEOUT_MS) return { cls: 'noresp', big: '❌ ESP32 not responding', sub: `${med} · sent ${when}, no reply` };
  return { cls: 'sent', big: '📡 Pending, waiting for ESP32', sub: `${med} · ${when}` };
}

function renderSensor() {
  const t = sensor?.temperature;
  $('#temp').textContent = typeof t === 'number' ? `${t.toFixed(1)} °C` : '—';
  $('#slotList').innerHTML = SLOTS.map(n => {
    const v = sensor?.slots?.['s' + n];
    return `<li class="item">${dot({ slot: n })}<div class="t"><b>${n} · ${cap(SLOT_COLOR[n - 1])}</b>
      <span>${typeof v === 'boolean' ? (v ? 'Object detected' : 'Clear') : 'No data'}</span></div></li>`;
  }).join('');
  const at = toMs(sensor?.updatedAt);
  $('#sensorAt').textContent = at
    ? `Last update ${new Date(at).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' })}`
    : 'No sensor data yet';
}

function renderStatus() {
  const v = stateView(command);
  $('#statusBig').className = 'big ' + v.cls;
  $('#statusBig').textContent = v.big;
  $('#statusSub').textContent = v.sub;
}

function renderAlarms() {
  const items = Object.entries(alarms).sort((a, b) => (a[1].time || '').localeCompare(b[1].time || ''));
  $('#alarmList').innerHTML = items.map(([id, a]) => `
    <li class="item">${dot(a)}
      <div class="t"><b>${esc(a.medicine)}</b><span>${esc(a.time)} daily · compartment ${Number(a.slot)} · ${cap(colorOf(a))}</span></div>
      <button class="small ghost" data-send="${esc(id)}">Send now</button>
      <button class="small danger" data-del="${esc(id)}" aria-label="Delete ${esc(a.medicine)}">✕</button>
    </li>`).join('');
}

function renderLog() {
  const items = Object.entries(log).filter(([, l]) => inHistory(l)).sort((a, b) => b[1].sentAt - a[1].sentAt);
  const label = { taken: '✅ Taken', missed: '⚠️ Missed', received: '🔔 Active', sent: '📡 Pending' };
  $('#logList').innerHTML = items.map(([, l]) => `
    <li class="item">${dot(l)}
      <div class="t"><b>${esc(l.medicine)}</b><span>${new Date(l.sentAt || 0).toLocaleString([], { month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit' })}</span></div>
      <span>${label[l.state] || esc(l.state)}</span></li>`).join('');
}

/* ---------------- Alarm engine ---------------- */
const pad = n => String(n).padStart(2, '0');
const dayKey = d => `${d.getFullYear()}${pad(d.getMonth() + 1)}${pad(d.getDate())}`;

async function sendCommand(id, a) {
  const cur = await backend.get(`${root()}/command`);
  if (cur && cur.id === id) return false; // another phone already sent this dose
  const next = {
    id, medicine: a.medicine, slot: Number(a.slot), time: a.time || '',
    color: colorOf(a), sentAt: Date.now(), state: 'sent',
  };
  // Log first, so the ESP32 can update log/<id>/state even if no phone stays open.
  await backend.set(`${root()}/log/${id}`, logEntry(next));
  await backend.set(`${root()}/command`, next);
  return true;
}

let historyDay = historyStart();
function tick() {
  const now = new Date();
  if (historyStart(now) !== historyDay) { historyDay = historyStart(now); pruneLog(); renderLog(); } // new day
  const hm = `${pad(now.getHours())}:${pad(now.getMinutes())}`;
  for (const [aid, a] of Object.entries(alarms)) {
    if (a.time !== hm) continue;
    const id = `${aid}-${dayKey(now)}`;
    if (store.get('fired:' + id, false)) continue;
    store.set('fired:' + id, true);
    sendCommand(id, a).then(() => startRinging(a, id));
  }
  renderStatus(); renderEsp(); // keep timeout / online state fresh
}

let audioCtx, ringTimer, wakeLock;
let ringingId = null;   // command id the phone is currently ringing for
function startRinging(a, id) {
  ringingId = id;
  const colour = colorOf(a);
  $('#ringDot').style.setProperty('--c', COLORS[colour]);
  $('#ringTitle').textContent = `Time for ${a.medicine}`;
  $('#ringSub').textContent = `Compartment ${a.slot} · ${cap(colour)} light`;
  $('#ring').hidden = false;
  const beep = () => {
    try {
      audioCtx = audioCtx || new (window.AudioContext || window.webkitAudioContext)();
      const o = audioCtx.createOscillator(), g = audioCtx.createGain();
      o.frequency.value = 880; g.gain.value = 0.2;
      o.connect(g); g.connect(audioCtx.destination);
      o.start(); o.stop(audioCtx.currentTime + 0.35);
    } catch { /* audio blocked until first tap */ }
    try { navigator.vibrate && navigator.vibrate([300, 150, 300]); } catch { /* unsupported */ }
  };
  beep(); clearInterval(ringTimer); ringTimer = setInterval(beep, 1500);
  showNotification(`Time for ${a.medicine}`, `Compartment ${a.slot} · ${cap(colour)} light`)
    .then(() => { if (!ringingId) stopRinging(); });
  autoStopRinging();   // in case the box already reacted
}
function stopRinging() {
  ringingId = null;
  clearInterval(ringTimer); $('#ring').hidden = true;
  try { navigator.vibrate && navigator.vibrate(0); } catch { /* unsupported */ }
  navigator.serviceWorker?.ready.then(r => r.getNotifications()).then(ns => ns.forEach(n => n.close())).catch(() => {});
}

/* Silence the phone once the box reports a hand in the CORRECT compartment, or the dose is closed.
   A wrong compartment keeps it ringing. */
function autoStopRinging() {
  if (!ringingId) return;
  const handled = sensor?.commandId === ringingId && ['object_detected', 'medicine_taken'].includes(sensor.lastEvent);
  const closed = command?.id === ringingId && ['taken', 'missed'].includes(command.state);
  if (handled || closed) stopRinging();
}

async function showNotification(title, body) {
  try {
    if (Notification.permission !== 'granted') return;
    const reg = await navigator.serviceWorker.ready;
    await reg.showNotification(title, { body, icon: 'icon.svg', requireInteraction: true, vibrate: [300, 150, 300] });
  } catch { /* notifications unsupported */ }
}

async function keepAwake() {
  try { wakeLock = await navigator.wakeLock.request('screen'); } catch { /* unsupported or denied */ }
}

/* ---------------- Events ---------------- */
function bind() {
  $('#fSlot').innerHTML = SLOTS.map(n => `<option value="${n}">Compartment ${n} · ${cap(SLOT_COLOR[n - 1])}</option>`).join('');
  $('#code').value = code;

  $('#alarmForm').addEventListener('submit', async e => {
    e.preventDefault();
    const id = 'a' + Date.now().toString(36);
    await backend.set(`${root()}/alarms/${id}`, {
      medicine: $('#fMed').value.trim(), slot: Number($('#fSlot').value), time: $('#fTime').value, color: SLOT_COLOR[$('#fSlot').value - 1],
    });
    $('#fMed').value = '';
  });

  $('#alarmList').addEventListener('click', async e => {
    const send = e.target.closest('[data-send]'), del = e.target.closest('[data-del]');
    if (send) {
      const a = alarms[send.dataset.send];
      if (a) { const id = `manual-${Date.now()}`; await sendCommand(id, a); startRinging(a, id); }
    }
    if (del) await backend.set(`${root()}/alarms/${del.dataset.del}`, null);
  });

  $('#ringStop').addEventListener('click', stopRinging);

  $('#code').addEventListener('change', e => {
    code = normalizeCode(e.target.value); e.target.value = code; store.set('code', code);
    alarms = {}; command = null; log = {}; lastSeen = 0; sensor = null;
    subscribe(); renderAlarms(); renderStatus(); renderLog(); renderEsp(); renderSensor();
  });

  $('#notifBtn').addEventListener('click', async () => {
    try { await Notification.requestPermission(); } catch { /* unsupported */ }
    $('#notifBtn').textContent = Notification.permission === 'granted' ? 'Notifications on' : 'Notifications blocked';
    keepAwake();
  });

  // Demo-mode ESP32 simulator
  $('#mockCard').addEventListener('click', async e => {
    const b = e.target.closest('[data-sim]');
    if (b && command) await backend.set(`${root()}/command/state`, b.dataset.sim);
    const ir = e.target.closest('[data-ir]');
    if (ir && command) {
      const present = ir.dataset.ir === 'present';
      await backend.set(`${root()}/esp/sensor`, {
        commandId: command.id, irDetected: present, slots: { ['s' + command.slot]: present }, medicineTaken: !present, temperature: 27.5,
        lastEvent: present ? 'object_detected' : 'medicine_taken', updatedAt: Date.now(),
      });
      if (!present) await backend.set(`${root()}/command/state`, 'taken');
    }
    if (e.target.id === 'simOnline') {
      const on = Date.now() - lastSeen < ONLINE_WINDOW_MS;
      await backend.set(`${root()}/esp/lastSeen`, on ? 0 : Date.now());
    }
  });

  document.addEventListener('visibilitychange', () => { if (!document.hidden && wakeLock) keepAwake(); });
}

/* ---------------- Boot ---------------- */
(async function boot() {
  if ('serviceWorker' in navigator) navigator.serviceWorker.register('sw.js').catch(() => {});
  try {
    backend = FIREBASE_CONFIG ? await makeFirebaseBackend(FIREBASE_CONFIG) : makeMockBackend();
  } catch (err) {
    console.error('Firebase failed, falling back to demo mode', err);
    backend = makeMockBackend();
  }
  $('#mode').textContent = backend.mock ? 'Demo mode' : 'Live';
  $('#mockCard').hidden = !backend.mock;
  bind(); subscribe(); renderStatus(); renderEsp(); renderSensor();
  tick(); setInterval(tick, 1000);
})();
