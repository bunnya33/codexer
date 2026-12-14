import { afterEach, beforeEach, expect, it, vi } from 'vitest';
import { event, snapshot } from './helpers.js';
import { RelayClient } from '../apps/mobile/src/relay.js';

vi.mock('../apps/mobile/src/runtime', () => ({
  randomId: () => '00000000-0000-4000-8000-000000000001',
  readCredentials: async () => null, saveCredentials: async () => {}, clearCredentials: async () => {},
}));

const target = 'device-test', other = 'device-other';
const ready = (deviceId: string, lastSeq = 0) => ({ type: 'sync.ready', deviceId, epoch: 'epoch-test', lastSeq });
class Socket {
  static OPEN = 1;
  static latest: Socket;
  sent: Record<string, unknown>[] = [];
  readyState = 0;
  onopen?: () => void;
  onmessage?: (event: { data: string }) => void;
  onclose?: () => void;
  constructor() { Socket.latest = this; }
  authenticate() {
    this.readyState = 1;
    this.onopen?.();
    this.receive({ type: 'client.authenticated' });
  }
  send(data: string) { this.sent.push(JSON.parse(data)); }
  receive(message: unknown) { this.onmessage?.({ data: JSON.stringify(message) }); }
  close() { this.readyState = 3; this.onclose?.(); }
}

let client: RelayClient;
let socket: Socket;
beforeEach(() => {
  vi.useFakeTimers();
  vi.stubGlobal('WebSocket', Socket);
  client = new RelayClient();
});
async function connectDevices(snapshotChunks = false) {
  vi.stubGlobal('fetch', async (url: string) => {
    const path = new URL(url).pathname;
    const id = path.split('/')[3]!;
    if (path === '/v1/auth/login') return Response.json({ session: 't'.repeat(40) });
    if (path === '/v1/me') return Response.json({ role: 'user', userId: 'user-test' });
    if (path === '/v1/ws/tickets') return Response.json({ ticket: 'one-use-test-ticket-xxxxxxxx' });
    if (path === '/v1/devices') return Response.json({ devices: [target, other].map(id => ({ id, name: id, online: true, snapshotChunks })) });
    if (path.endsWith('/snapshot')) return Response.json({ snapshot: snapshot(id), online: true });
    if (path.endsWith('/catalog')) return Response.json({ catalog: { protocolVersion: 1, deviceId: id, generatedAt: 1, projects: [], threads: [] } });
    return Response.json({});
  });
  await client.connect('https://relay.test', 'test', 'test-password-12345');
  socket = Socket.latest;
  socket.authenticate();
  await vi.advanceTimersByTimeAsync(0);
  if (snapshotChunks) return;
  socket.receive(ready(other));
  expect(client.getSnapshot().syncing).toMatchObject({ [target]: true, [other]: false });
}
afterEach(() => {
  client.disconnect();
  vi.useRealTimers();
  vi.unstubAllGlobals();
});

async function busyFor(seconds: number) {
  for (let i = 0; i < seconds; i += 5) {
    await vi.advanceTimersByTimeAsync(5000);
    socket.receive({ type: 'catalog.updated', deviceId: target });
    socket.receive({ type: 'device.presence', deviceId: other, online: true });
  }
}

it('requests one full snapshot for the stalled device, then reconnects despite unrelated traffic', async () => {
  await connectDevices();
  const sent = socket.sent.length;
  await busyFor(30);
  expect(socket.sent.slice(sent)).toEqual([{ type: 'client.subscribe', deviceId: target }]);
  socket.receive({ type: 'sync.begin', deviceId: target, mode: 'snapshot' });
  socket.receive(ready(target, 5));
  await busyFor(30);
  expect(socket.sent).toHaveLength(sent + 1);
  expect(client.getSnapshot().phase).toBe('reconnecting');
  expect(socket.readyState).toBe(3);
  await vi.advanceTimersByTimeAsync(3000);
  const replacement = Socket.latest;
  expect(replacement).not.toBe(socket);
  replacement.authenticate();
  socket.receive(ready(target));
  expect(client.getSnapshot().syncing[target]).toBe(true);
  replacement.receive(ready(target));
  replacement.receive(ready(other));
  expect(client.getSnapshot().syncing[target]).toBe(false);
  expect(replacement.sent.every(m => m.type === 'client.subscribe' || m.type === 'client.authenticate')).toBe(true);
});

it('keeps a healthy connection after the full snapshot catches up', async () => {
  await connectDevices();
  await busyFor(30);
  socket.receive({ type: 'device.snapshot', snapshot: { ...snapshot(), lastSeq: 8 } });
  socket.receive(ready(target, 8));
  await busyFor(75);
  expect(client.getSnapshot()).toMatchObject({ phase: 'connected', syncing: { [target]: false } });
  expect(Socket.latest).toBe(socket);
});

it('does not allow repeated mismatched ready or begin frames to extend a failed resync', async () => {
  await connectDevices();
  const sent = socket.sent.length;
  socket.receive(ready(target, 1));
  await busyFor(20);
  socket.receive({ type: 'sync.begin', deviceId: target, mode: 'snapshot' });
  socket.receive(ready(target, 1));
  await busyFor(10);
  expect(socket.sent.slice(sent)).toEqual([{ type: 'client.subscribe', deviceId: target }]);
  expect(client.getSnapshot().phase).toBe('reconnecting');
});

it('allows a slow replay that keeps advancing the device sequence', async () => {
  await connectDevices();
  const sent = socket.sent.length;
  socket.receive({ type: 'sync.begin', deviceId: target, epoch: 'epoch-test', lastSeq: 5, mode: 'replay' });
  for (let i = 0; i < 5; i++) {
    await vi.advanceTimersByTimeAsync(14000);
    socket.receive({ type: 'device.event', event: event({ ...snapshot(), lastSeq: i }) });
  }
  socket.receive(ready(target, 5));
  expect(client.getSnapshot()).toMatchObject({ phase: 'connected', syncing: { [target]: false } });
  expect(socket.sent).toHaveLength(sent);
});

it('does not let new live events hide a missing ready after reaching the replay target', async () => {
  await connectDevices();
  const sent = socket.sent.length;
  socket.receive({ type: 'sync.begin', deviceId: target, epoch: 'epoch-test', lastSeq: 1, mode: 'replay' });
  for (let i = 0; i < 5; i++) {
    socket.receive({ type: 'device.event', event: event({ ...snapshot(), lastSeq: i }) });
    await vi.advanceTimersByTimeAsync(10000);
  }
  expect(socket.sent.slice(sent)).toEqual([{ type: 'client.subscribe', deviceId: target }]);
});

it('allows verified snapshot parts to extend the initial sync before the cursor advances', async () => {
  await connectDevices();
  const sent = socket.sent.length;
  const base = snapshot();
  const cursor = { deviceId: target, epoch: base.epoch, lastSeq: 3 };
  socket.receive({ type: 'sync.begin', ...cursor, mode: 'snapshot' });
  socket.receive({ type: 'sync.snapshot.begin', ...cursor, snapshot: { ...base, ...cursor, threads: {} }, threadCount: 3 });
  for (const id of ['thread-1', 'thread-2', 'thread-3']) {
    await vi.advanceTimersByTimeAsync(20000);
    socket.receive({ type: 'sync.snapshot.part', ...cursor, threads: { [id]: { ...base.threads['thread-test'], id } } });
  }
  socket.receive({ type: 'sync.snapshot.end', ...cursor });
  socket.receive(ready(target, 3));
  expect(client.getSnapshot()).toMatchObject({ phase: 'connected', syncing: { [target]: false } });
  expect(socket.sent).toHaveLength(sent);
});

async function slowSnapshot(deviceId: string) {
  const base = snapshot(deviceId);
  const cursor = { deviceId, epoch: base.epoch, lastSeq: 3 };
  const previous = client.getSnapshot().snapshots[deviceId];
  socket.receive({ type: 'sync.snapshot.begin', ...cursor, snapshot: { ...base, ...cursor, threads: {} }, threadCount: 12 });
  for (let index = 0; index < 12; index++) {
    await vi.advanceTimersByTimeAsync(5000);
    const id = 'thread-' + index;
    socket.receive({ type: 'sync.snapshot.part', ...cursor, threads: { [id]: { ...base.threads['thread-test'], id } } });
    expect(client.getSnapshot().snapshots[deviceId]).toBe(previous);
    expect(socket.readyState).toBe(Socket.OPEN);
  }
  socket.receive({ type: 'sync.snapshot.end', ...cursor });
  expect(client.getSnapshot().snapshots[deviceId]?.lastSeq).toBe(3);
}

it('waits for the first chunked device to be ready before starting the next cold subscription', async () => {
  await connectDevices(true);
  const subscriptions = () => socket.sent.filter(frame => frame.type === 'client.subscribe').map(frame => frame.deviceId);
  expect(subscriptions()).toEqual([target]);
  expect(client.getSnapshot().syncing).toMatchObject({ [target]: true, [other]: true });
  socket.receive({ type: 'sync.begin', deviceId: target, epoch: 'epoch-test', lastSeq: 3, mode: 'snapshot' });
  await slowSnapshot(target);
  expect(subscriptions()).toEqual([target]);
  socket.receive(ready(target, 3));
  expect(subscriptions()).toEqual([target, other]);
  socket.receive({ type: 'device.snapshot', snapshot: snapshot(other) });
  socket.receive(ready(other));
  expect(client.getSnapshot()).toMatchObject({ phase: 'connected', syncing: { [target]: false, [other]: false } });
  expect(Socket.latest).toBe(socket);
});

it('counts live snapshot parts without a sync.begin as activity and probes only after they finish', async () => {
  await connectDevices(true);
  for (const id of [target, other]) {
    socket.receive({ type: 'device.snapshot', snapshot: snapshot(id) });
    socket.receive(ready(id));
  }
  const sent = socket.sent.length;
  await slowSnapshot(other);
  expect(socket.sent).toHaveLength(sent);
  expect(client.getSnapshot()).toMatchObject({ phase: 'connected', syncing: { [target]: false, [other]: false } });
  await vi.advanceTimersByTimeAsync(30000);
  expect(socket.sent.slice(sent)).toEqual([expect.objectContaining({ type: 'client.subscribe', epoch: 'epoch-test' })]);
});

it('does not let unrelated traffic postpone a probe acknowledgement forever', async () => {
  await connectDevices();
  socket.receive(ready(target));
  await vi.advanceTimersByTimeAsync(30000);
  expect(socket.sent.at(-1)).toMatchObject({ type: 'client.subscribe', epoch: 'epoch-test' });
  await busyFor(15);
  expect(socket.readyState).toBe(3);
});

it.each(['background', 'logout'])('cancels pending recovery on %s', async action => {
  await connectDevices();
  await busyFor(30);
  if (action === 'background') client.setForeground(false);
  else await client.logout();
  await vi.advanceTimersByTimeAsync(90000);
  expect(Socket.latest).toBe(socket);
  expect(vi.getTimerCount()).toBe(0);
});
