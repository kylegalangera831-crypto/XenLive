// Collab relay server: rooms, permissions, join requests, shared level library.
// Setup:  npm init -y && npm i ws   then:  node server.js
const { WebSocketServer } = require('ws');
const crypto = require('crypto');
const fs = require('fs');
const path = require('path');

const PORT = process.env.PORT || 8080;
const PROTO = 1; // bump this whenever the message format changes (and in main.cpp)
const MAX_PLAYERS = 8;
const MAX_LEVEL_BYTES = 6 * 1024 * 1024;
const EXPIRE_MS = 30 * 24 * 3600 * 1000; // delete rooms untouched for 30 days
const PERMS = ['all', 'own', 'view'];     // edit everything / own objects only / view only
const DIR = path.join(__dirname, 'rooms');
fs.mkdirSync(DIR, { recursive: true });

const ALPHABET = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789';
const rooms = new Map();

// Room codes are never logged; files are named by a hash of the code.
const newCode = () => Array.from(crypto.randomBytes(10), b => ALPHABET[b % 32]).join('');
const fileFor = code =>
  path.join(DIR, crypto.createHash('sha256').update(code).digest('hex') + '.json');
const mid = uid => crypto.createHash('sha256').update(uid).digest('hex').slice(0, 10); // public id, safe to share
const cleanName = n => String(n || 'Player').slice(0, 20);

for (const f of fs.readdirSync(DIR)) {
  const p = path.join(DIR, f);
  if (Date.now() - fs.statSync(p).mtimeMs > EXPIRE_MS) fs.unlinkSync(p);
}

// ---------- saving ----------
function saveNow(room) {
  clearTimeout(room.timer);
  fs.writeFile(fileFor(room.code), JSON.stringify({
    header: room.header, objects: room.objects, owners: room.owners,
    mode: room.mode, hostUid: room.hostUid, hostName: room.hostName,
    members: room.members, library: room.library,
  }), () => {});
}
function saveSoon(room) {
  clearTimeout(room.timer);
  room.timer = setTimeout(() => saveNow(room), 2000);
}
function loadRoom(code) {
  if (rooms.has(code)) return rooms.get(code);
  const f = fileFor(code);
  if (!fs.existsSync(f)) return null;
  const s = JSON.parse(fs.readFileSync(f, 'utf8'));
  const room = {
    code, header: s.header || '', objects: s.objects || {}, owners: s.owners || {},
    mode: s.mode || 'all', hostUid: s.hostUid, hostName: s.hostName || '',
    members: s.members || {}, library: s.library || {},
    clients: new Map(), waiting: new Map(), timer: null,
  };
  rooms.set(code, room);
  return room;
}
function maybeCloseRoom(room) {
  if (room.clients.size === 0 && room.waiting.size === 0) {
    saveNow(room);
    rooms.delete(room.code); // reloaded from disk when someone comes back
  }
}

// ---------- helpers ----------
function randomColor() {
  const h = Math.random() * 360, s = 0.8, l = 0.55;
  const a = s * Math.min(l, 1 - l);
  const k = n => (n + h / 30) % 12;
  const f = n => l - a * Math.max(-1, Math.min(k(n) - 3, Math.min(9 - k(n), 1)));
  return [f(0), f(8), f(4)].map(v => Math.round(v * 255));
}
const send = (ws, msg) => ws.readyState === 1 && ws.send(JSON.stringify(msg));
const broadcast = (room, from, msg) => {
  for (const ws of room.clients.keys()) if (ws !== from) send(ws, msg);
};
const pub = p => ({ id: p.id, name: p.name, color: p.color }); // never send uid to others
const isHostUid = (room, uid) => uid === room.hostUid;

function permOf(room, me) {
  if (isHostUid(room, me.uid)) return 'all';
  const mem = room.members[me.uid];
  return (mem && mem.perm) || room.mode;
}

// Who may change what. The host can always do everything.
function canChange(room, me, uuid, kind) {
  if (isHostUid(room, me.uid)) return true;
  const perm = permOf(room, me);
  if (perm === 'view') return false;
  const exists = room.objects[uuid] !== undefined;
  if (perm === 'own' && (kind !== 'add' || exists)) return room.owners[uuid] === me.uid;
  return true;
}

function pushPerms(room) {
  for (const [ws, p] of room.clients) send(ws, { type: 'perm', perm: permOf(room, p) });
}
function pushMembers(room) {
  const online = new Set([...room.clients.values()].map(p => p.uid));
  const list = Object.entries(room.members)
    .filter(([u]) => u !== room.hostUid)
    .map(([u, m]) => ({
      mid: mid(u), name: m.name, status: m.status, perm: m.perm || 'default', online: online.has(u),
    }));
  for (const [ws, p] of room.clients) if (isHostUid(room, p.uid)) send(ws, { type: 'members', list });
}
function sendLibrary(ws, room, p) {
  const levels = Object.entries(room.library).map(([key, e]) => ({
    key, name: e.name, ownerName: e.ownerName, mine: e.owner === p.uid,
  }));
  send(ws, { type: 'library', levels });
}
function pushLibrary(room) {
  for (const [ws, p] of room.clients) sendLibrary(ws, room, p);
}
function dropUser(room, uid, message) {
  for (const [ws, p] of [...room.clients]) {
    if (p.uid === uid) { send(ws, { type: 'error', message }); ws.close(); }
  }
  const w = room.waiting.get(uid);
  if (w) { send(w, { type: 'error', message }); room.waiting.delete(uid); w.close(); }
}

// ---------- joining ----------
function joinRoom(ws, room, name, uid) {
  if (room.clients.size >= MAX_PLAYERS) return send(ws, { type: 'error', message: 'Room is full' });
  const me = { id: crypto.randomBytes(4).toString('hex'), uid, name: cleanName(name), color: randomColor() };
  room.clients.set(ws, me);
  ws.room = room;
  send(ws, {
    type: 'joined',
    code: room.code,
    you: { ...pub(me), host: isHostUid(room, uid) },
    mode: room.mode,
    perm: permOf(room, me),
    hostName: room.hostName,
    header: room.header,
    objects: room.objects,
    players: [...room.clients.values()].filter(p => p !== me).map(pub),
  });
  broadcast(room, ws, { type: 'player_join', player: pub(me) });
  sendLibrary(ws, room, me);
  pushMembers(room);
}

function requestJoin(ws, room, name, uid) {
  if (typeof uid !== 'string' || !uid) return send(ws, { type: 'error', message: 'Bad client id' });
  if (isHostUid(room, uid)) return joinRoom(ws, room, name, uid);
  const mem = room.members[uid];
  if (mem && mem.status === 'disabled') {
    return send(ws, { type: 'error', message: 'Your access was disabled by the host' });
  }
  if (mem && mem.status === 'approved') return joinRoom(ws, room, name, uid);
  // new person: the host has to accept them first
  room.members[uid] = { name: cleanName(name), status: 'pending', perm: mem ? mem.perm : null };
  room.waiting.set(uid, ws);
  ws.waitingRoom = room;
  ws.waitingUid = uid;
  send(ws, { type: 'pending' });
  saveSoon(room);
  pushMembers(room);
}

// ---------- server ----------
const wss = new WebSocketServer({ port: PORT, maxPayload: 12 * 1024 * 1024 });

wss.on('connection', ws => {
  ws.on('message', raw => {
    let m;
    try { m = JSON.parse(raw); } catch { return; }
    const room = ws.room;
    const me = room && room.clients.get(ws);

    switch (m.type) {
      case 'create': {
        if (m.proto !== PROTO) return send(ws, { type: 'error', message: 'Your Collab mod version does not match this server. Update the mod.' });
        if (room || ws.waitingRoom || typeof m.uid !== 'string' || !m.uid) return;
        const code = newCode();
        const objects = m.objects || {};
        const owners = {};
        for (const u of Object.keys(objects)) owners[u] = m.uid; // host owns the starting level
        const r = {
          code, header: m.header || '', objects, owners, mode: 'all',
          hostUid: m.uid, hostName: cleanName(m.name),
          members: { [m.uid]: { name: cleanName(m.name), status: 'approved', perm: null } },
          library: {}, clients: new Map(), waiting: new Map(), timer: null,
        };
        rooms.set(code, r);
        saveNow(r);
        joinRoom(ws, r, m.name, m.uid);
        break;
      }
      case 'join': {
        if (m.proto !== PROTO) return send(ws, { type: 'error', message: 'Your Collab mod version does not match this server. Update the mod.' });
        if (room || ws.waitingRoom) return;
        const r = loadRoom(String(m.code || '').toUpperCase().trim());
        if (!r) return send(ws, { type: 'error', message: 'Room not found' });
        requestJoin(ws, r, m.name, m.uid);
        break;
      }

      // ----- level edits -----
      case 'add':
      case 'edit':
        if (!me || typeof m.uuid !== 'string' || typeof m.data !== 'string') return;
        if (!canChange(room, me, m.uuid, m.type)) {
          return send(ws, { type: 'revert', uuid: m.uuid, data: room.objects[m.uuid] ?? null });
        }
        if (room.owners[m.uuid] === undefined) room.owners[m.uuid] = me.uid;
        room.objects[m.uuid] = m.data;
        saveSoon(room);
        broadcast(room, ws, { type: m.type, uuid: m.uuid, data: m.data, from: me.id });
        break;
      case 'delete':
        if (!me || typeof m.uuid !== 'string') return;
        if (!canChange(room, me, m.uuid, 'delete')) {
          return send(ws, { type: 'revert', uuid: m.uuid, data: room.objects[m.uuid] ?? null });
        }
        delete room.objects[m.uuid];
        delete room.owners[m.uuid];
        saveSoon(room);
        broadcast(room, ws, { type: 'delete', uuid: m.uuid, from: me.id });
        break;

      // ----- presence -----
      case 'cursor':
        if (!me) return;
        broadcast(room, ws, { type: 'cursor', id: me.id, x: Number(m.x) || 0, y: Number(m.y) || 0 });
        break;
      case 'ghost': // someone is playtesting
        if (!me) return;
        broadcast(room, ws, { type: 'ghost', id: me.id, x: Number(m.x) || 0, y: Number(m.y) || 0 });
        break;
      case 'ghost_stop':
        if (!me) return;
        broadcast(room, ws, { type: 'ghost_stop', id: me.id });
        break;

      // ----- host controls -----
      case 'set_mode': // default access for everyone without their own setting
        if (!me || !isHostUid(room, me.uid) || !PERMS.includes(m.mode)) return;
        room.mode = m.mode;
        saveSoon(room);
        broadcast(room, ws, { type: 'mode', mode: room.mode });
        pushPerms(room);
        break;
      case 'member_set': {
        if (!me || !isHostUid(room, me.uid)) return;
        const uid = Object.keys(room.members).find(u => mid(u) === m.mid);
        if (!uid || uid === room.hostUid) return;
        const mem = room.members[uid];
        if (m.remove) {
          dropUser(room, uid, 'You were removed from this room');
          delete room.members[uid];
          for (const k of Object.keys(room.library)) if (room.library[k].owner === uid) delete room.library[k];
        } else {
          if (m.status === 'approved' || m.status === 'disabled') mem.status = m.status;
          if (m.perm === 'default') mem.perm = null;
          else if (PERMS.includes(m.perm)) mem.perm = m.perm;
          if (mem.status === 'disabled') dropUser(room, uid, 'Your access was disabled by the host');
          if (mem.status === 'approved') {
            const w = room.waiting.get(uid);
            if (w) { room.waiting.delete(uid); w.waitingRoom = null; joinRoom(w, room, mem.name, uid); }
          }
        }
        saveSoon(room);
        pushPerms(room);
        pushMembers(room);
        pushLibrary(room);
        break;
      }

      // ----- shared level library (levels are hidden unless their owner shares them) -----
      case 'lib_share': {
        if (!me || typeof m.name !== 'string' || typeof m.data !== 'string') return;
        if (m.data.length > MAX_LEVEL_BYTES) return send(ws, { type: 'error_soft', message: 'Level is too big to share' });
        const name = cleanName(m.name);
        room.library[mid(me.uid) + '|' + name] = {
          owner: me.uid, ownerName: me.name, name, data: m.data,
        };
        saveSoon(room);
        pushLibrary(room);
        break;
      }
      case 'lib_unshare': {
        if (!me) return;
        const key = mid(me.uid) + '|' + cleanName(m.name);
        if (room.library[key]) { delete room.library[key]; saveSoon(room); pushLibrary(room); }
        break;
      }
      case 'lib_get': {
        if (!me) return;
        const e = room.library[m.key];
        if (!e) return send(ws, { type: 'error_soft', message: 'That level is no longer shared' });
        send(ws, { type: 'lib_data', name: e.name, data: e.data });
        break;
      }
    }
  });

  ws.on('close', () => {
    if (ws.waitingRoom) {
      const r = ws.waitingRoom;
      if (r.waiting.get(ws.waitingUid) === ws) r.waiting.delete(ws.waitingUid);
      maybeCloseRoom(r);
    }
    const room = ws.room;
    if (!room) return;
    const me = room.clients.get(ws);
    room.clients.delete(ws);
    if (me) broadcast(room, ws, { type: 'player_leave', id: me.id });
    pushMembers(room);
    maybeCloseRoom(room);
  });
});

console.log('Collab server running on port ' + PORT);
