import { afterEach, beforeEach, expect, it, vi } from 'vitest';
import { event, snapshot } from './helpers.js';
import { RelayClient } from '../apps/mobile/src/relay.js';
import { readSnapshot, SyncInbox } from '../apps/mobile/src/sync-inbox.js';
import { snapshotSchema } from '../packages/protocol/src/index.js';

vi.mock('../apps/mobile/src/runtime', () => ({
  randomId: () => '00000000-0000-4000-8000-000000000001',
  readCredentials: async () => null, saveCredentials: async () => {}, clearCredentials: async () => {},
}));

const base = snapshot();
const meta = { deviceId: base.deviceId, epoch: base.epoch, lastSeq: base.lastSeq };
const begin = { type: 'sync.snapshot.begin', ...meta, snapshot: { ...base, threads: {} }, threadCount: 30 };
const end = { type: 'sync.snapshot.end', ...meta };
const ready = { type: 'sync.ready', ...meta };
const thread = base.threads['thread-test']!;
const large = Array.from({ length: 30 }, (_, i) => ({
  ...thread, id: 'thread-' + i, turns: [{
    ...thread.turns[0]!, items: Array.from({length: 20}, (_, j) => ({
      id: 'item-' + j, type: 'commandExecution', output: 'x'.repeat(8000), truncated: false,
    })),
  }],
}));
const parts = large.map(value => ({ type: 'sync.snapshot.part', ...meta, threads: { [value.id]: value } }));

beforeEach(() => vi.useFakeTimers());
afterEach(() => { vi.useRealTimers(); vi.unstubAllGlobals(); });

function fixture() {
  const seen: string[] = [];
  const callbacks = {
    snapshot: vi.fn(() => { seen.push('commit'); }),
    progress: vi.fn(),
    message: vi.fn((frame: Record<string, unknown>) => { seen.push(String(frame.type)); }),
    failed: vi.fn(),
  };
  const inbox = new SyncInbox(callbacks);
  return { ...callbacks, seen, inbox, send: (m: unknown) => inbox.push(JSON.stringify(m)) };
}

it('gives UI tasks a turn during a 30-thread snapshot and publishes only the complete state before ready', async () => {
  const f = fixture();
  setTimeout(() => f.seen.push('touch'), 0);
  [begin, ...parts, end, ready, { type: 'device.event' }].forEach(f.send);
  expect(f.snapshot).not.toHaveBeenCalled();
  expect(f.progress.mock.calls.length).toBeLessThan(30);
  await vi.runAllTimersAsync();
  expect(f.failed).not.toHaveBeenCalled();
  expect(f.seen).toEqual(['touch', 'commit', 'sync.ready', 'device.event']);
  expect(f.progress).toHaveBeenCalledTimes(30);
  expect(f.snapshot).toHaveBeenCalledWith({ ...base, threads: Object.fromEntries(large.map(t => [t.id, t])) });
});

it('validates legacy WS and HTTP snapshots incrementally without letting later frames overtake them', async () => {
  const old = { ...base, threads: Object.fromEntries(large.slice(0, 5).map(t => [t.id, t])) };
  const f = fixture();
  f.send({ type: 'device.snapshot', snapshot: old });
  f.send(ready);
  expect(f.seen).toEqual([]);
  await vi.runAllTimersAsync();
  expect(f.seen).toEqual(['commit', 'sync.ready']);
  expect(f.snapshot).toHaveBeenCalledWith(snapshotSchema.parse(old));
  const stale = readSnapshot(old, () => false);
  await vi.runAllTimersAsync();
  expect(await stale).toBeUndefined();
});

it.each([
  ['truncated', [begin, parts[0], end]],
  ['duplicate', [begin, parts[0], parts[0]]],
  ['wrong epoch', [begin, { ...parts[0], epoch: 'wrong' }]],
  ['unexpected ready', [begin, ready]],
  ['mismatched key', [begin, { ...parts[0], threads: { wrong: thread } }]],
  ['unbounded count', [{ ...begin, threadCount: 31 }]],
  ['unannounced', [parts[0]]],
] as const)('rejects %s batches without applying partial data', async (_, frames) => {
  const f = fixture();
  frames.forEach(f.send);
  f.send(ready);
  await vi.runAllTimersAsync();
  expect(f.failed).toHaveBeenCalledTimes(1);
  expect(f.seen).toEqual([]);
});

it('discards deferred work when the socket is replaced or the queue overflows', async () => {
  const f = fixture();
  [begin, ...parts, end, ready].forEach(f.send);
  f.inbox.close();
  await vi.runAllTimersAsync();
  expect(f.seen).toEqual([]);
  expect(f.failed).not.toHaveBeenCalled();
  const slow = fixture();
  slow.send(begin);
  slow.send(parts[0]);
  for (let i = 0; i < 260; i++) slow.send(ready);
  expect(slow.failed).toHaveBeenCalledTimes(1);
  expect(slow.seen).toEqual([]);
});

it('subscribes once on cold start without a parallel HTTP snapshot, and coalesces replay notifications', async () => {
  class Socket {
    static OPEN = 1;
    static current: Socket;
    readyState = 1;
    sent: unknown[] = [];
    constructor(readonly url: string) { Socket.current = this; }
    onmessage?: (e: {data: string}) => void;
    deliver(m: unknown) { this.onmessage?.({ data: JSON.stringify(m) }); }
    send(data: string) { this.sent.push(JSON.parse(data)); }
    close() { this.readyState = 3; }
  }
  vi.stubGlobal('WebSocket', Socket);
  const paths: string[] = [];
  vi.stubGlobal('fetch', async (url: string) => {
    const path = new URL(url).pathname;
    paths.push(path);
    if (path === '/v1/auth/login') return Response.json({ session: 'a'.repeat(40) });
    if (path === '/v1/me') return Response.json({ role: 'user', userId: 'test' });
    if (path === '/v1/devices') return Response.json({ devices: [{ id: base.deviceId, name: 'pc', online: true, snapshotChunks: true }] });
    if (path === '/v1/ws/tickets') return Response.json({ ticket: 'test-ticket' });
    if (path.endsWith('/catalog')) return Response.json({ catalog: { protocolVersion: 1, deviceId: base.deviceId, generatedAt: 1, projects: [], threads: [] } });
    return Response.json({});
  });
  const client = new RelayClient();
  try {
    await client.connect('https://relay.test', 'test', 'test');
    const ws = Socket.current;
    expect(new URL(ws.url).searchParams.get('syncChunks')).toBe('1');
    ws.deliver({type: 'client.authenticated'});
    await client.refreshDevices();
    expect(paths.some(p => p.endsWith('/snapshot'))).toBe(false);
    expect(ws.sent).toEqual([{ type: 'client.subscribe', deviceId: base.deviceId }]);
    [begin, ...parts, end, ready].forEach(m => ws.deliver(m));
    expect(client.getSnapshot().syncing[base.deviceId]).toBe(true);
    await vi.advanceTimersByTimeAsync(100);
    expect(client.getSnapshot().syncing[base.deviceId]).toBe(false);
    expect(Object.keys(client.getSnapshot().snapshots[base.deviceId]!.threads)).toHaveLength(30);
    const notify = vi.fn();
    const off = client.subscribe(notify);
    for (let seq = 1; seq <= 32; seq++) ws.deliver({ type: 'device.event', event: { ...event(base), seq } });
    expect(client.getSnapshot().snapshots[base.deviceId]!.lastSeq).toBe(32);
    await vi.advanceTimersByTimeAsync(17);
    expect(notify).toHaveBeenCalledTimes(1);
    off();
  } finally { client.disconnect(); }
});
