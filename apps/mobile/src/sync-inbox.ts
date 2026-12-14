import { snapshotSchema, type DeviceSnapshot } from '../../../packages/protocol/src/index';
import { MAX_SYNC_THREADS } from '../../../packages/shared/src/agent-settings';

type Frame = Record<string, unknown>;
const sliceMs = 5;
const sliceChars = 128 * 1024;
const maxQueuedChars = 16 * 1024 * 1024;

// A snapshot is only published after every thread and its record key have
// passed the same validation as an unfragmented snapshot.
class SnapshotParts {
  readonly snapshot: DeviceSnapshot;
  private received = 0;

  constructor(header: unknown, private readonly count: number) {
    this.snapshot = snapshotSchema.parse(header);
    if (Object.keys(this.snapshot.threads).length || !Number.isInteger(count) || count < 0 || count > MAX_SYNC_THREADS)
      throw new Error('invalid-snapshot-header');
  }

  check(frame: Frame) {
    const { deviceId, epoch, lastSeq } = this.snapshot;
    if (frame.deviceId !== deviceId || frame.epoch !== epoch || frame.lastSeq !== lastSeq)
      throw new Error('snapshot-mismatch');
  }

  add(raw: unknown) {
    const threads = snapshotSchema.shape.threads.parse(raw);
    const ids = Object.keys(threads);
    if (!ids.length || this.received + ids.length > this.count) throw new Error('invalid-snapshot-part');
    for (const id of ids) {
      if (Object.prototype.hasOwnProperty.call(this.snapshot.threads, id)) throw new Error('duplicate-snapshot-thread');
      this.snapshot.threads[id] = threads[id]!;
    }
    this.received += ids.length;
  }

  finish() {
    if (this.received !== this.count) throw new Error('incomplete-snapshot');
    return this.snapshot;
  }
}

// Older relays and offline HTTP reads still return a whole device. Yield
// between small groups of threads instead of validating all 30 in one task.
export async function readSnapshot(raw: unknown, current: () => boolean): Promise<DeviceSnapshot | undefined> {
  const threads = (raw as Frame | null)?.threads;
  if (!threads || typeof threads !== 'object' || Array.isArray(threads)) return snapshotSchema.parse(raw);
  const ids = Object.keys(threads);
  if (ids.length < 2) return snapshotSchema.parse(raw);
  const parts = new SnapshotParts({ ...raw as Frame, threads: {} }, ids.length);
  let start = Date.now();
  for (const [index, id] of ids.entries()) {
    if (index && (index % 3 === 0 || Date.now() - start >= sliceMs)) {
      await new Promise<void>(resolve => setTimeout(resolve, 0));
      if (!current()) return;
      start = Date.now();
    }
    parts.add({ [id]: (threads as Frame)[id] });
  }
  return parts.finish();
}

// One inbox per socket. Keep replay, snapshot and sync.ready in wire order
// while giving touch events and paints a turn during large deliveries.
export class SyncInbox {
  private frames: string[] = [];
  private chars = 0;
  private parts?: SnapshotParts;
  private timer?: ReturnType<typeof setTimeout>;
  private closed = false;
  private busy = false;
  private workMs = 0;
  private workChars = 0;
  private lastRun = 0;

  constructor(private readonly callbacks: {
    message(frame: Frame): void;
    snapshot(value: DeviceSnapshot): void;
    progress(deviceId: string): void;
    failed(): void;
  }) {}

  close() {
    this.closed = true;
    clearTimeout(this.timer);
    this.frames = [];
    this.parts = undefined;
  }

  push(text: string) {
    if (this.closed) return;
    if (this.frames.length >= 256 || this.chars + text.length > maxQueuedChars) {
      this.fail();
      return;
    }
    this.frames.push(text);
    this.chars += text.length;
    if (!this.busy && this.timer === undefined) this.drain();
  }

  private fail() {
    if (this.closed) return;
    this.close();
    this.callbacks.failed();
  }

  private drain() {
    if (this.closed) return;
    this.busy = true;
    if (Date.now() - this.lastRun > 16) this.workMs = this.workChars = 0;
    while (this.frames.length && !this.closed) {
      // Keep a few tiny authentication/control frames together even on a
      // cold JS runtime, where the first callback alone may cost a slice.
      if (this.workChars >= sliceChars || (this.workChars >= 16 * 1024 && this.workMs >= sliceMs)) {
        this.timer = setTimeout(() => {
          this.timer = undefined;
          this.workMs = this.workChars = 0;
          this.drain();
        }, 0);
        break;
      }
      const text = this.frames.shift()!;
      this.chars -= text.length;
      const start = Date.now();
      try {
        const frame: Frame = JSON.parse(text);
        if (!this.parts && frame.type === 'device.snapshot' && text.length > sliceChars) {
          void readSnapshot(frame.snapshot, () => !this.closed).then(snapshot => {
            if (this.closed || !snapshot) return;
            this.callbacks.snapshot(snapshot);
            this.drain();
          }).catch(() => this.fail());
          return;
        }
        this.dispatch(frame);
      } catch {
        this.fail();
        return;
      }
      this.lastRun = Date.now();
      this.workMs += this.lastRun - start;
      this.workChars += text.length;
    }
    this.busy = false;
  }

  private dispatch(frame: Frame) {
    if (this.parts) {
      this.parts.check(frame);
      if (frame.type === 'sync.snapshot.end') {
        const snapshot = this.parts.finish();
        this.parts = undefined;
        this.callbacks.snapshot(snapshot);
        return;
      }
      if (frame.type !== 'sync.snapshot.part') throw new Error('interrupted-snapshot');
      this.parts.add(frame.threads);
      this.callbacks.progress(this.parts.snapshot.deviceId);
    } else if (frame.type === 'sync.snapshot.begin') {
      this.parts = new SnapshotParts(frame.snapshot, frame.threadCount as number);
      this.parts.check(frame);
    } else if (frame.type === 'sync.snapshot.part' || frame.type === 'sync.snapshot.end') {
      throw new Error('unexpected-snapshot-part');
    } else {
      this.callbacks.message(frame);
    }
  }
}
