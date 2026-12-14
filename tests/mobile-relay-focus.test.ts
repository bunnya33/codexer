import { afterEach, beforeEach, expect, it, vi } from 'vitest';
import { historyKey, RelayClient } from '../apps/mobile/src/relay.js';
import type { DeviceSnapshot, RemoteThread } from '../packages/protocol/src/index.js';
import { event, snapshot } from './helpers.js';

vi.mock('../apps/mobile/src/runtime', () => ({
  randomId: () => '00000000-0000-4000-8000-000000000001',
  readCredentials: async () => null, saveCredentials: async () => {}, clearCredentials: async () => {},
}));

const deviceId = 'device-test', a = 'thread-a', b = 'thread-b';
const subscription = (focusThreadId: string | null) => ({ type: 'client.subscribe', deviceId, focusThreadId });

function projection(focus: string | null, completed = false): DeviceSnapshot {
  const state = snapshot(deviceId);
  const base = state.threads['thread-test']!;
  function thread(id: string): RemoteThread {
    const running = id === b && !completed;
    const turnId = 'turn-' + id;
    const common: RemoteThread = {
      ...base, id, title: id, status: running ? 'active' : 'idle', activeTurnId: running ? turnId : null,
      turns: [], requests: [], tokenUsage: null,
    };
    if (focus !== id) return { ...common, summaryOnly: true, pendingRequestCount: id === a ? 1 : 0 };
    return { ...common, turns: [{
      id: turnId, status: running ? 'inProgress' : 'completed', plan: [], diff: '', truncated: false,
      items: [{ id: 'item-' + id, type: 'agentMessage', text: running ? 'Working' : 'Finished ' + id, truncated: false }],
    }] };
  }
  return { ...state, lastSeq: completed ? 1 : 0, threads: { [a]: thread(a), [b]: thread(b) } };
}

class Socket {
  static OPEN = 1;
  static latest: Socket;
  readyState = 0;
  onopen?: () => void;
  onmessage?: (event: { data: string }) => void;
  onclose?: () => void;
  subscriptions: Record<string, unknown>[] = [];
  constructor() { Socket.latest = this; }
  send(data: string) {
    const message = JSON.parse(data);
    if (message.type === 'client.subscribe') this.subscriptions.push(message);
  }
  receive(message: unknown) { this.onmessage?.({ data: JSON.stringify(message) }); }
  authenticate() {
    this.readyState = Socket.OPEN;
    this.onopen?.();
    this.receive({ type: 'client.authenticated' });
  }
  sync(focusThreadId: string | null, completed = false) {
    const state = projection(focusThreadId, completed);
    const cursor = { deviceId, epoch: state.epoch, lastSeq: state.lastSeq };
    this.receive({ type: 'sync.begin', mode: 'snapshot', ...cursor, focusThreadId });
    this.receive({ type: 'sync.snapshot.begin', ...cursor, snapshot: { ...state, threads: {} }, threadCount: 2 });
    for (const [id, thread] of Object.entries(state.threads))
      this.receive({ type: 'sync.snapshot.part', ...cursor, threads: { [id]: thread } });
    this.receive({ type: 'sync.snapshot.end', ...cursor });
    this.receive({ type: 'sync.ready', ...cursor, focusThreadId });
  }
  close() { this.readyState = 3; this.onclose?.(); }
}

let client: RelayClient;
let requests: URL[];
const snapshotReads = () => requests.filter(url => url.pathname.endsWith('/snapshot'));
const historyReads = (id: string) => requests.filter(url => url.pathname.endsWith('/threads/' + id + '/turns'));
const threads = () => client.getSnapshot().snapshots[deviceId]!.threads;

beforeEach(() => {
  vi.useFakeTimers();
  vi.stubGlobal('WebSocket', Socket);
  requests = [];
  client = new RelayClient();
});
afterEach(() => {
  client.disconnect();
  vi.useRealTimers();
  vi.unstubAllGlobals();
});

async function connect(online = true) {
  vi.stubGlobal('fetch', async (input: string) => {
    const url = new URL(input), path = url.pathname;
    requests.push(url);
    if (path === '/v1/auth/login') return Response.json({ session: 't'.repeat(40) });
    if (path === '/v1/me') return Response.json({ role: 'user', userId: 'user-test' });
    if (path === '/v1/ws/tickets') return Response.json({ ticket: 'one-use-test-ticket-xxxxxxxx' });
    if (path === '/v1/devices') return Response.json({
      focusedSync: true, devices: [{ id: deviceId, name: 'PC', online, snapshotChunks: true, focusedSync: true }],
    });
    if (path.endsWith('/snapshot')) return Response.json({ snapshot: projection(null), online });
    if (path.endsWith('/catalog')) return Response.json({ catalog: { protocolVersion: 1, deviceId, generatedAt: 1, projects: [], threads: [] } });
    if (path.endsWith('/turns')) return Response.json({
      threadId: path.split('/').at(-2), generatedAt: 1, nextCursor: null,
      turns: [{ id: 'already-read', status: 'completed', items: [], truncated: false }],
    });
    return Response.json({});
  });
  await client.connect('https://relay.test', 'test', 'test-password-12345');
  const socket = Socket.latest;
  socket.authenticate();
  await vi.advanceTimersByTimeAsync(0);
  return socket;
}

it('cold starts in list mode without requesting full snapshots or conversation history', async () => {
  const socket = await connect();
  expect(socket.subscriptions).toEqual([subscription(null)]);
  socket.sync(null);
  await client.refreshDevices();
  expect(socket.subscriptions).toHaveLength(1);
  expect(snapshotReads()).toHaveLength(0);
  expect(requests.some(url => url.pathname.endsWith('/turns'))).toBe(false);
  expect(threads()[a]).toMatchObject({ summaryOnly: true, pendingRequestCount: 1, turns: [], requests: [], tokenUsage: null });
  expect(threads()[b]).toMatchObject({ summaryOnly: true, status: 'active', turns: [] });
  expect(client.getSnapshot().syncing[deviceId]).toBe(false);
});

it('keeps the read history of B, skips its background completion fetch and receives its result on return', async () => {
  const socket = await connect();
  socket.sync(null);
  client.setActiveThread(deviceId, b);
  socket.sync(b);
  await client.loadHistory(deviceId, b);
  await vi.advanceTimersByTimeAsync(0);
  const cached = () => client.getSnapshot().histories[historyKey(deviceId, b)]?.turns.map(turn => turn.id);
  expect(cached()).toContain('already-read');
  expect(threads()[b]?.turns[0]?.status).toBe('inProgress');

  client.setActiveThread(deviceId, a);
  socket.sync(a);
  expect(socket.subscriptions).toEqual([subscription(null), subscription(b), subscription(a)]);
  const before = historyReads(b).length;
  expect(before).toBeGreaterThan(0);
  const idle = projection(a, true).threads[b]!;
  socket.receive({ type: 'device.event', event: { ...event(projection(a)), change: { type: 'thread.updated', thread: idle } } });
  await vi.advanceTimersByTimeAsync(0);
  expect(threads()[b]).toMatchObject({ summaryOnly: true, status: 'idle', turns: [] });
  expect(historyReads(b)).toHaveLength(before);
  expect(cached()).toContain('already-read');

  client.setActiveThread(deviceId, b);
  expect(socket.subscriptions.at(-1)).toEqual(subscription(b));
  socket.sync(b, true);
  expect(cached()).toContain('already-read');
  expect(threads()[b]?.turns[0]).toMatchObject({ status: 'completed', items: [{ text: 'Finished ' + b }] });
  expect(threads()[a]?.summaryOnly).toBe(true);
});

it('coalesces rapid selections until ready and returns to list mode when the conversation closes', async () => {
  const socket = await connect();
  socket.sync(null);
  client.setActiveThread(deviceId, a);
  client.setActiveThread(deviceId, '');
  client.setActiveThread(deviceId, b);
  client.setActiveThread(deviceId, b);
  expect(socket.subscriptions).toEqual([subscription(null), subscription(a)]);
  socket.sync(a);
  expect(socket.subscriptions).toEqual([subscription(null), subscription(a), subscription(b)]);
  expect(client.getSnapshot().syncing[deviceId]).toBe(true);
  socket.sync(b);
  expect(threads()[b]?.turns).toHaveLength(1);
  expect(threads()[a]?.summaryOnly).toBe(true);
  expect(client.getSnapshot().syncing[deviceId]).toBe(false);
  client.setActiveThread(deviceId, '');
  expect(socket.subscriptions).toEqual([subscription(null), subscription(a), subscription(b), subscription(null)]);
  socket.sync(null);
  expect(threads()[b]?.summaryOnly).toBe(true);
});

it('cancels an abandoned page and ignores a late response even after reopening the same thread', async () => {
  const socket = await connect();
  socket.sync(null);
  client.setActiveThread(deviceId, b);
  socket.sync(b);
  const originalFetch = globalThis.fetch;
  let finish!: (response: Response) => void;
  let signal: AbortSignal | null | undefined;
  vi.stubGlobal('fetch', (_input: string, init: RequestInit) => {
    signal = init.signal;
    return new Promise<Response>(resolve => { finish = resolve; });
  });
  const abandoned = client.loadHistory(deviceId, b);
  client.setActiveThread(deviceId, a);
  expect(signal?.aborted).toBe(true);
  expect(client.getSnapshot().histories[historyKey(deviceId, b)]?.loading).toBe(false);
  socket.sync(a);
  client.setActiveThread(deviceId, b);
  socket.sync(b, true);
  vi.stubGlobal('fetch', originalFetch);
  await client.loadHistory(deviceId, b);
  const fresh = client.getSnapshot().histories[historyKey(deviceId, b)];
  finish(Response.json({ threadId: b, generatedAt: 1, turns: [], nextCursor: 'codexer-items-v1:obsolete' }));
  await abandoned;
  expect(client.getSnapshot().histories[historyKey(deviceId, b)]).toBe(fresh);
  expect(historyReads(b)).toHaveLength(1);
});

it('does not complete the new selection when a previous idle probe is acknowledged', async () => {
  const socket = await connect();
  socket.sync(null);
  client.setActiveThread(deviceId, a);
  socket.sync(a);
  await vi.advanceTimersByTimeAsync(30000);
  const cursor = { deviceId, epoch: 'epoch-test', lastSeq: 0, focusThreadId: a };
  expect(socket.subscriptions.at(-1)).toEqual({ type: 'client.subscribe', ...cursor });
  client.setActiveThread(deviceId, b);
  socket.receive({ type: 'sync.begin', mode: 'replay', ...cursor });
  socket.receive({ type: 'sync.ready', ...cursor });
  expect(socket.subscriptions.slice(3)).toEqual([subscription(b)]);
  expect(client.getSnapshot().syncing[deviceId]).toBe(true);
  socket.sync(b);
  await vi.advanceTimersByTimeAsync(15000);
  expect(client.getSnapshot()).toMatchObject({ phase: 'connected', syncing: { [deviceId]: false } });
  expect(threads()[b]?.turns).toHaveLength(1);
});

it('restores only the selected thread on reconnect and ignores the abandoned socket', async () => {
  const socket = await connect();
  socket.sync(null);
  client.setActiveThread(deviceId, b);
  socket.sync(b);
  socket.close();
  await vi.advanceTimersByTimeAsync(3000);
  const next = Socket.latest;
  expect(next).not.toBe(socket);
  next.authenticate();
  await vi.advanceTimersByTimeAsync(0);
  expect(next.subscriptions).toEqual([expect.objectContaining(subscription(b))]);
  next.sync(b, true);
  socket.sync(a, true);
  expect(threads()[b]?.turns[0]?.status).toBe('completed');
  expect(threads()[a]?.summaryOnly).toBe(true);
  expect(historyReads(a)).toHaveLength(0);
  expect(snapshotReads()).toHaveLength(0);
});

it('requests only summary snapshots over HTTP for an offline device', async () => {
  await connect(false);
  expect(snapshotReads().map(url => url.searchParams.get('summaryOnly'))).toEqual(['1']);
  expect(threads()[a]?.summaryOnly).toBe(true);
  expect(threads()[b]?.summaryOnly).toBe(true);
});
