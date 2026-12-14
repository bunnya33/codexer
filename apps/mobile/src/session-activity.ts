import { useCallback, useEffect, useLayoutEffect, useMemo, useRef, useState } from 'react';
import type { DeviceCatalog, DeviceSnapshot, InteractiveRequest } from '../../../packages/protocol/src/index';

const retentionMs = 10 * 60 * 1000;
export type SessionActivity = {
  id: string; title: string; project: string; requests: InteractiveRequest[];
  pending: number;
  turnId: string | null; state: 'waiting' | 'running' | 'finished'; expires: number;
};

export function requestLabel(request: InteractiveRequest) {
  if (request.kind === 'userInput') return '等你回答';
  return request.kind === 'unsupported' ? '待处理' : '等你批准';
}

function indexCatalog(catalog?: DeviceCatalog) {
  const summaries = new Map(catalog?.threads.map(thread => [thread.id, thread]));
  const projects = new Map(catalog?.projects.map(project => [project.id, project.name]));
  return { summaries, projects };
}

function collect(snapshot: DeviceSnapshot, { summaries, projects }: ReturnType<typeof indexCatalog>, previous: SessionActivity[], now: number) {
  const prior = new Map(previous.map((row, index) => [row.id, { row, index }]));
  const rows: SessionActivity[] = [];
  for (const thread of Object.values(snapshot.threads)) {
    const summary = summaries.get(thread.id);
    if (summary?.archived) continue;
    const turn = thread.summaryOnly ? thread.lastTurn : thread.turns.at(-1);
    const pending = thread.summaryOnly ? thread.pendingRequestCount ?? 0 : thread.requests.length;
    const state = pending ? 'waiting' : thread.status === 'active' ? 'running' : 'finished';
    const turnId = thread.activeTurnId || turn?.id || null;
    let expires = 0;
    if (state === 'finished') {
      if (turn?.status !== 'completed' || !turnId) continue;
      const last = prior.get(thread.id)?.row;
      const observed = last?.turnId === turnId ? last.state === 'finished' ? last.expires : now + retentionMs : 0;
      expires = turn.completedAtMs ? Math.min(now, turn.completedAtMs) + retentionMs : observed;
      if (expires <= now) continue;
    }
    rows.push({ id: thread.id, title: summary?.title || thread.title || thread.id,
      project: projects.get(summary?.projectId ?? '') || thread.cwd?.split(/[\\/]/).filter(Boolean).pop() || '未分组',
      requests: thread.requests, pending, turnId, state, expires });
  }
  // Keep existing rows in place when their status changes. Newly arriving
  // requests take priority over older results when the list is collapsed.
  return rows.sort((a, b) => {
    if (a.state === 'waiting' && b.state !== 'waiting') return -1;
    if (b.state === 'waiting' && a.state !== 'waiting') return 1;
    const ai = prior.get(a.id)?.index, bi = prior.get(b.id)?.index;
    if (ai !== undefined && bi !== undefined) return ai - bi;
    if (a.state !== b.state) return a.state === 'running' ? -1 : 1;
    return (ai ?? Infinity) - (bi ?? Infinity) || b.expires - a.expires;
  });
}

// Streaming text changes the snapshot, but usually not the activity list.
function sameEntries(current: SessionActivity[], next: SessionActivity[]) {
  return current.length === next.length && current.every((row, index) => {
    const other = next[index];
    return !!other && row.id === other.id && row.title === other.title && row.project === other.project &&
      row.turnId === other.turnId && row.state === other.state && row.expires === other.expires && row.pending === other.pending &&
      (row.requests === other.requests || (!row.requests.length && !other.requests.length));
  });
}

type Notice = { scope: string; threadId: string; key?: string };
type PendingRequests = Map<string, { count: number; keys: Set<string> }>;
const requestKey = (request: InteractiveRequest) => JSON.stringify([request.id, request.turnId, request.kind]);

export function useSessionActivity(account: string, deviceId: string, threadId: string, snapshot?: DeviceSnapshot, catalog?: DeviceCatalog) {
  const scope = JSON.stringify([account, deviceId]);
  const catalogIndex = useMemo(() => indexCatalog(catalog), [catalog]);
  const history = useMemo(() => new Map<string, SessionActivity[]>(), [account]);
  const reads = useMemo(() => new Map<string, number>(), [account]);
  const [entries, setEntries] = useState<SessionActivity[]>([]);
  const [clock, setClock] = useState(0);
  const previousRequests = useRef<{ scope: string; requests: PendingRequests } | null>(null);
  const [notice, setNotice] = useState<Notice | null>(null);
  useLayoutEffect(() => {
    if (!snapshot) { setEntries(current => current.length ? [] : current); setNotice(null); return; }
    const now = Date.now();
    const rows = collect(snapshot, catalogIndex, history.get(deviceId) ?? [], now);
    history.set(deviceId, rows);
    for (const [key, expires] of reads) if (expires <= now) reads.delete(key);
    const visible = rows.filter(row => row.state !== 'finished' || !reads.has(JSON.stringify([deviceId, row.id, row.turnId])));
    setEntries(current => sameEntries(current, visible) ? current : visible);
    const requests: PendingRequests = new Map();
    let latest: Notice | null = null;
    const previous = previousRequests.current?.scope === scope ? previousRequests.current.requests : null;
    for (const row of rows) {
      if (!row.pending) continue;
      const keys = new Set(row.requests.map(requestKey));
      requests.set(row.id, { count: row.pending, keys });
      if (row.id === threadId || !previous) continue;
      const prior = previous.get(row.id);
      // Expanding a summary reveals IDs, but does not create new requests.
      if (row.pending > (prior?.count ?? 0)) latest = { scope, threadId: row.id };
      else if (prior?.keys.size) {
        for (const key of keys) if (!prior.keys.has(key)) latest = { scope, threadId: row.id, key };
      }
    }
    previousRequests.current = { scope, requests };
    setNotice(current => {
      if (latest) return latest;
      if (current?.scope !== scope || current.threadId === threadId) return null;
      const pending = requests.get(current.threadId);
      return pending && (!current.key || pending.keys.has(current.key)) ? current : null;
    });
  }, [scope, deviceId, threadId, snapshot, catalogIndex, clock, history, reads]);
  useEffect(() => {
    if (!notice) return;
    const timer = setTimeout(() => setNotice(null), 6000);
    return () => clearTimeout(timer);
  }, [notice]);
  const nextExpiry = entries.reduce((time, row) => row.expires ? Math.min(time, row.expires) : time, Infinity);
  useEffect(() => {
    if (!Number.isFinite(nextExpiry)) return;
    const timer = setTimeout(() => setClock(value => value + 1), Math.max(1, nextExpiry - Date.now()));
    return () => clearTimeout(timer);
  }, [nextExpiry]);
  const markRead = useCallback((row: SessionActivity) => {
    if (row.state !== 'finished') return;
    reads.set(JSON.stringify([deviceId, row.id, row.turnId]), row.expires);
    setEntries(current => current.filter(item => item !== row));
  }, [reads, deviceId]);
  const pending = entries.reduce((n, row) => n + row.pending, 0);
  const banner = entries.find(row => row.id === notice?.threadId && notice.scope === scope);
  return { entries, pending, markRead, banner, dismissBanner: () => setNotice(null) };
}
