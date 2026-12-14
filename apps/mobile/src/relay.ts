import { clearCredentials as clearSavedCredentials, randomId, readCredentials, saveCredentials } from './runtime';
import { previewClientId } from './preview-client';
import { readSnapshot, SyncInbox } from './sync-inbox';
import { clearOtaUpdateSource } from './ota-update-source';
import { catalogSchema, eventSchema, historyPageSchema, imageRefSchema, MAX_IMAGE_BYTES, queuedMessageDetailsSchema, reduceEvent, snapshotSchema } from '../../../packages/protocol/src/index';
import type { CommandResult, DeviceCatalog, DeviceSnapshot, HistoryTurn, ImageRef, RemoteCommand } from '../../../packages/protocol/src/index';
import type { WeixinLogin, WeixinStatus } from '../../../packages/protocol/src/weixin';
import { threadNotificationSchema } from '../../../packages/protocol/src/weixin';
import type { ThreadNotification } from '../../../packages/protocol/src/weixin';
import { mergeTurnHistory } from '../../../packages/client-shared/src/activity';
import { agentErrorMessage } from '../../../packages/client-shared/src/agent-errors';
import { previewFileInfoSchema, previewFilePayloadSchema } from '../../../packages/client-shared/src/file-preview';
import type { PreviewFileInfo } from '../../../packages/client-shared/src/file-preview';
import { projectPageSchema, projectQuerySchema } from '../../../packages/protocol/src/project-files';
import type { ProjectQuery, ProjectPage } from '../../../packages/protocol/src/project-files';
import { projectTransferCreateSchema, projectTransferSchema } from '../../../packages/protocol/src/project-transfers';
import type { ProjectTransfer, ProjectTransferCreate } from '../../../packages/protocol/src/project-transfers';
import type { WidgetState } from '../../../packages/client-shared/src/previews';
import { attachmentSchema, attachmentByteLimit, UPLOAD_CHUNK_BYTES } from '../../../packages/protocol/src/uploads';
import type { Attachment } from '../../../packages/protocol/src/uploads';
import type { AttachmentAsset } from './attachment-picker';
import {agentReleaseSchema} from '../../../packages/shared/src/agent-release';
import type {AgentRelease} from '../../../packages/shared/src/agent-release';
import {agentResourcesSchema, type AgentResources} from '../../../packages/protocol/src/agent-resources';
import { versionedModelPricingSchema, type VersionedModelPricing } from '../../../packages/shared/src/model-pricing';
export type PreviewShare = { id: string; url: string; enabled: boolean; kind: 'html' | 'server' | 'audio'; expiresAt:number; durationMinutes:number };

export type Device = { id: string; name: string; platform: string; online: boolean; agentVersion?: string; snapshotChunks?: boolean; focusedSync?: boolean; owner_user_id?: string | null; last_seen_at?: number | string | null };
export type HistoryState = { turns: HistoryTurn[]; nextCursor: string | null; loading: boolean; error?: string };
export type RelayView = {
  phase: 'locked' | 'connecting' | 'connected' | 'reconnecting';
  url: string;
  role: 'admin' | 'user' | null;
  userId: string | null;
  devicesReady: boolean;
  devices: Device[];
  catalogs: Record<string, DeviceCatalog>;
  snapshots: Record<string, DeviceSnapshot>;
  histories: Record<string, HistoryState>;
  syncing: Record<string, boolean>;
  notice: string;
  weixin: WeixinStatus | null;
  threadNotifications: Record<string, ThreadNotification>;
  modelPricing?: VersionedModelPricing;
};

const emptyView = (): RelayView => ({ phase: 'locked', url: '', role: null, userId: null, devicesReady: false, devices: [], catalogs: {}, snapshots: {}, histories: {}, syncing: {}, notice: '', weixin: null, threadNotifications: {}, modelPricing: undefined });
const SOCKET_AUTH_TIMEOUT_MS = 12000;
const SOCKET_HEALTH_INTERVAL_MS = 15000;
const SOCKET_IDLE_PROBE_MS = 30000;
const SOCKET_SYNC_IDLE_TIMEOUT_MS = 60000;
const NOTICE_DURATION_MS = 5000;
class ApiError extends Error { constructor(readonly status: number, message: string) { super(message); } }
export const historyKey = (deviceId: string, threadId: string) => `${deviceId}:${threadId}`;

// RN Windows provides AbortController but not AbortSignal.timeout.
async function requestWithTimeout<T>(operation: (signal: AbortSignal) => Promise<T>): Promise<T> {
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), 10000);
  try { return await operation(controller.signal); }
  finally { clearTimeout(timer); }
}

export function normalizeRelayUrl(value: string): string {
  const url = new URL(value.trim());
  if (!['http:', 'https:'].includes(url.protocol) || url.username || url.password || url.pathname !== '/' || url.search || url.hash) throw new Error('请输入 Relay 的完整根地址，例如 http://192.0.2.10:8899');
  return url.origin;
}

export class RelayClient {
  private view = emptyView();
  private listeners = new Set<() => void>();
  private token = '';
  private socket: WebSocket | null = null;
  private inbox?: SyncInbox;
  private notifyTimer?: ReturnType<typeof setTimeout>;
  private generation = 0;
  private connectionRevision = 0;
  private socketAttempt = 0;
  private socketTimeout?: ReturnType<typeof setTimeout>;
  private socketProbeTimeout?: ReturnType<typeof setTimeout>;
  private socketHealthTimer?: ReturnType<typeof setInterval>;
  private reconnectTimer?: ReturnType<typeof setTimeout>;
  private refreshTimer?: ReturnType<typeof setInterval>;
  private noticeTimer?: ReturnType<typeof setTimeout>;
  private foreground = true;
  private initialization?: { generation: number; revision: number };
  private historyLoading = new Map<string, AbortController>();
  private catalogLoading = new Map<string, number>();
  private catalogReloads = new Set<string>();
  private watched = new Map<string, number>();
  private activeThread?: { deviceId: string; threadId: string };
  private readyFocus = new Map<string, string | null>();
  private subscribed = new Set<string>();
  private resyncing = new Set<string>();
  private syncProgress = new Map<string, {
    at: number; epoch?: string; lastSeq?: number; focusThreadId?: string | null;
    target?: { epoch: string; lastSeq: number };
  }>();
  private presenceVersions = new Map<string, number>();
  private notificationVersions = new Map<string, number>();
  private deviceVersions = new Map<string, number>();
  private removedDevices = new Set<string>();
  private devicesRequest = 0;
  private previewClient = previewClientId();
  private previewSessions = new Map<string, { base: string; session: string; leased: boolean }>();
  private weixinVersion = 0;
  private pending = new Map<string, { resolve: (result: CommandResult) => void; reject: (error: Error) => void; timer: ReturnType<typeof setTimeout>; deviceId: string }>();

  getSnapshot = () => this.view;
  subscribe = (listener: () => void) => { this.listeners.add(listener); return () => { this.listeners.delete(listener); }; };
  private notify = () => {
    clearTimeout(this.notifyTimer);
    this.notifyTimer = undefined;
    for (const listener of this.listeners) listener();
  };
  private set(patch: Partial<RelayView>, coalesce = false) {
    this.view = { ...this.view, ...patch };
    if (patch.notice !== undefined) {
      clearTimeout(this.noticeTimer);
      this.noticeTimer = patch.notice && this.view.phase !== 'locked'
        ? setTimeout(() => this.clearNotice(), NOTICE_DURATION_MS)
        : undefined;
    }
    // Apply every sequence number immediately, but render bursts of deltas once.
    if (coalesce) this.notifyTimer ??= setTimeout(this.notify, 16);
    else this.notify();
  }
  private notice(message: string) { this.set({ notice: message }); }
  private forgetDevice(id: string) {
    this.deviceVersions.set(id, (this.deviceVersions.get(id) ?? 0) + 1);
    this.removedDevices.add(id);
    this.devicesRequest++;
    this.subscribed.delete(id); this.resyncing.delete(id); this.syncProgress.delete(id);
    this.readyFocus.delete(id);
    if (this.activeThread?.deviceId === id) this.activeThread = undefined;
    this.catalogLoading.delete(id); this.catalogReloads.delete(id);
    for (const [key, request] of this.historyLoading) if (key.startsWith(id + ':')) {
      request.abort();
      this.historyLoading.delete(key);
    }
    for (const key of this.watched.keys()) if (key.startsWith(id + ':')) this.watched.delete(key);
    for (const key of this.notificationVersions.keys()) if (key.startsWith(id + ':')) this.notificationVersions.set(key, (this.notificationVersions.get(key) ?? 0) + 1);
    const withoutDevice = <T,>(values: Record<string, T>, threads = false) => Object.fromEntries(Object.entries(values).filter(([key]) => threads ? !key.startsWith(id + ':') : key !== id));
    for (const [key, pending] of this.pending) if (pending.deviceId === id) {
      clearTimeout(pending.timer); this.pending.delete(key); pending.reject(new Error('设备已删除'));
    }
    this.set({ devices: this.view.devices.filter(device => device.id !== id), catalogs: withoutDevice(this.view.catalogs), snapshots: withoutDevice(this.view.snapshots), histories: withoutDevice(this.view.histories, true), syncing: withoutDevice(this.view.syncing), threadNotifications: withoutDevice(this.view.threadNotifications, true) });
  }
  showNotice(message: string) { if (this.view.phase !== 'locked') this.notice(agentErrorMessage(message)); }
  clearNotice() { if (this.view.phase !== 'locked' && this.view.notice) this.notice(''); }

  async restore(): Promise<boolean> {
    try {
      const saved = await readCredentials();
      if (!saved) return false;
      const value = JSON.parse(saved) as { url?: string; session?: string };
      if (!value.url || !value.session) { await clearSavedCredentials(); return false; }
      normalizeRelayUrl(value.url);
      await this.resume(value.url, value.session, false);
      return this.view.phase !== 'locked';
    } catch (error) {
      if (!(error instanceof ApiError)) await clearSavedCredentials().catch(() => undefined);
      return false;
    }
  }

  async connect(rawUrl: string, username: string, password: string, remember = true): Promise<void> {
    clearOtaUpdateSource();
    this.disconnect(false);
    const generation = this.generation;
    try {
      const url = normalizeRelayUrl(rawUrl);
      const result = await requestWithTimeout(async signal => {
        const response = await fetch(url + '/v1/auth/login', { method: 'POST', headers: { 'content-type': 'application/json' }, body: JSON.stringify({ username: username.trim(), password }), signal });
        if (!response.ok) throw new Error(response.status === 429 ? '登录尝试过多，请稍后重试' : response.status === 401 ? '账号或密码错误' : '登录失败：HTTP ' + response.status);
        return response.json() as Promise<{ session: string }>;
      });
      if (generation !== this.generation) return;
      await this.resume(url, result.session, remember);
    } catch (error) { if (generation === this.generation || this.view.phase === 'locked') this.notice(error instanceof Error ? error.message : '登录失败'); throw error; }
  }

  private async resume(rawUrl: string, session: string, remember: boolean): Promise<void> {
    const url = normalizeRelayUrl(rawUrl);
    this.disconnect(false);
    this.token = session;
    this.set({ ...emptyView(), phase: 'connecting', url });
    const generation = this.generation;
    await this.initializeSession(generation, remember);
  }

  private async initializeSession(generation: number, remember: boolean): Promise<void> {
    const revision = this.connectionRevision;
    if (!this.foreground || generation !== this.generation || this.initialization?.generation === generation && this.initialization.revision === revision) return;
    const initialization = { generation, revision };
    this.initialization = initialization;
    const current = () => this.foreground && generation === this.generation && revision === this.connectionRevision;
    try {
      const me = await this.api<{ role: 'admin' | 'user'; userId: string }>('/v1/me');
      if (!current()) return;
      this.set({ role: me.role, userId: me.userId });
      if (remember) {
        try { await saveCredentials(JSON.stringify({ url: this.view.url, session: this.token })); }
        catch { this.notice('登录已完成，但当前环境无法保存登录状态'); }
      }
      if (!current()) return;
      if (this.foreground) await this.touchLogin();
      if (!current()) return;
      await this.refreshDevices();
      if (!current()) return;
      await this.openSocket(generation, revision);
      if (!current()) return;
      if (this.refreshTimer) clearInterval(this.refreshTimer);
      this.refreshTimer = setInterval(() => {
        if (!this.foreground) return;
        void this.touchLogin().then(() => this.refreshDevices()).catch(() => undefined);
      }, 30000);
    } catch (error) {
      if (!current()) return;
      if (this.view.phase === 'locked') throw error;
      this.set({phase: 'reconnecting', notice: '网络暂不可用，正在恢复连接'});
      if (this.reconnectTimer) clearTimeout(this.reconnectTimer);
      this.reconnectTimer = setTimeout(() => { if (current()) void this.initializeSession(generation, remember).catch(() => undefined); }, 3000);
    } finally { if (this.initialization === initialization) this.initialization = undefined; }
  }

  private async touchLogin(): Promise<void> {
    try { await this.api('/v1/auth/active', undefined, 'POST', true); }
    catch (error) { if (!(error instanceof ApiError && error.status === 404)) throw error; }
  }

  setAppState(state: string | null): void {
    // iOS inactive also covers permission dialogs and Control Center.
    if (state === 'active') this.setForeground(true);
    else if (state === 'background') this.setForeground(false);
  }

  setForeground(active: boolean): void {
    const previous = this.foreground;
    this.foreground = active;
    if (!this.token || this.view.phase === 'locked' || previous === active) return;
    // Suspend immediately: iOS may freeze JS timers and deliver expired socket
    // deadlines before its foreground event. Background callbacks must not retry.
    this.connectionRevision++;
    this.socketAttempt++;
    if (this.socketTimeout) clearTimeout(this.socketTimeout);
    if (this.socketProbeTimeout) clearTimeout(this.socketProbeTimeout);
    if (this.socketHealthTimer) clearInterval(this.socketHealthTimer);
    if (this.refreshTimer) clearInterval(this.refreshTimer);
    const oldSocket = this.socket;
    this.inbox?.close();
    this.inbox = undefined;
    this.socket = null;
    oldSocket?.close();
    this.subscribed.clear(); this.resyncing.clear(); this.syncProgress.clear();
    if (this.reconnectTimer) clearTimeout(this.reconnectTimer);
    if (!active) { void this.touchLogin().catch(() => undefined); return; }
    this.set({phase: 'reconnecting', syncing: {}});
    void this.initializeSession(this.generation, false).catch(() => undefined);
  }

  async logout(): Promise<void> {
    try { await this.api('/v1/auth/logout', undefined, 'POST'); }
    finally { this.disconnect(true); }
  }
  async weixinStatus() {
    const generation = this.generation, version = this.weixinVersion;
    const status = await this.api<WeixinStatus>('/v1/weixin');
    if (generation === this.generation && version === this.weixinVersion) this.acceptWeixin(status);
    return status;
  }
  weixinLogin() { return this.api<WeixinLogin>('/v1/weixin/login',{},'POST'); }
  weixinPoll(loginId:string,verifyCode?:string) { return this.api<WeixinLogin>(`/v1/weixin/login/${encodeURIComponent(loginId)}/poll`,verifyCode?{verifyCode}:{},'POST'); }
  async weixinSettings(notifications:boolean,replies:boolean) {
    const generation = this.generation, version = this.weixinVersion;
    const status = await this.api<WeixinStatus>('/v1/weixin',{notifications,replies},'PUT');
    if (generation === this.generation && version === this.weixinVersion) this.acceptWeixin(status);
    return status;
  }
  weixinUnbind() { return this.api('/v1/weixin',undefined,'DELETE'); }
  weixinTest() { return this.api('/v1/weixin/test',{},'POST'); }

  private acceptWeixin(status: WeixinStatus) {
    this.weixinVersion++;
    this.set({ weixin: status, threadNotifications: Object.fromEntries(Object.entries(this.view.threadNotifications).map(([key, value]) => [key, { ...value, allEnabled: status.bound && status.notifications, bound: status.bound, available: status.available }])) });
  }

  private async threadNotification(deviceId: string, threadId: string, enabled?: boolean) {
    const generation = this.generation, key = historyKey(deviceId, threadId), version = this.notificationVersions.get(key), weixinVersion = this.weixinVersion, deviceVersion = this.deviceVersions.get(deviceId);
    const notification = threadNotificationSchema.parse(await this.api<unknown>(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/weixin-notification`, enabled === undefined ? undefined : { enabled }, enabled === undefined ? 'GET' : 'PUT'));
    if (generation !== this.generation || version !== this.notificationVersions.get(key) || deviceVersion !== this.deviceVersions.get(deviceId) || this.removedDevices.has(deviceId)) return;
    if (weixinVersion !== this.weixinVersion && this.view.weixin) {
      notification.allEnabled = this.view.weixin.bound && this.view.weixin.notifications;
      notification.bound = this.view.weixin.bound;
      notification.available = this.view.weixin.available;
    }
    this.set({ threadNotifications: { ...this.view.threadNotifications, [key]: notification } });
  }
  loadThreadNotification(deviceId: string, threadId: string) { return this.threadNotification(deviceId, threadId); }
  setThreadNotification(deviceId: string, threadId: string, enabled: boolean) { return this.threadNotification(deviceId, threadId, enabled); }

  disconnect(clearCredentials = false): void {
    this.generation++;
    this.connectionRevision++;
    this.socketAttempt++;
    if (this.reconnectTimer) clearTimeout(this.reconnectTimer);
    if (this.refreshTimer) clearInterval(this.refreshTimer);
    if (this.socketTimeout) clearTimeout(this.socketTimeout);
    if (this.socketProbeTimeout) clearTimeout(this.socketProbeTimeout);
    if (this.socketHealthTimer) clearInterval(this.socketHealthTimer);
    this.inbox?.close();
    this.inbox = undefined;
    this.socket?.close();
    this.socket = null;
    for (const request of this.historyLoading.values()) request.abort();
    this.historyLoading.clear(); this.catalogLoading.clear(); this.catalogReloads.clear(); this.watched.clear(); this.subscribed.clear(); this.resyncing.clear(); this.syncProgress.clear(); this.presenceVersions.clear();
    this.activeThread = undefined;
    this.readyFocus.clear();
    this.notificationVersions.clear();
    this.deviceVersions.clear(); this.removedDevices.clear(); this.devicesRequest++;
    this.weixinVersion++;
    for (const pending of this.pending.values()) { clearTimeout(pending.timer); pending.reject(new Error('连接已断开，请核对操作结果')); }
    this.pending.clear();
    if (clearCredentials) {
      clearOtaUpdateSource();
      this.token = '';
      void clearSavedCredentials().catch(() => undefined);
    }
    this.set(emptyView());
  }

  private async api<T>(path: string, body?: unknown, method = body === undefined ? 'GET' : 'POST', keepalive = false, signal?: AbortSignal): Promise<T> {
    const generation = this.generation;
    if (!this.view.url || !this.token) throw new Error('连接已断开');
    const controller = new AbortController();
    const abort = () => controller.abort();
    signal?.addEventListener('abort', abort, {once: true});
    if (signal?.aborted) abort();
    const timer = setTimeout(() => controller.abort(), 40000);
    try {
      const response = await fetch(`${this.view.url}${path}`, {
        method, headers: { authorization: `Bearer ${this.token}`, ...(body === undefined ? {} : { 'content-type': 'application/json' }) },
        ...(body === undefined ? {} : { body: JSON.stringify(body) }), signal: controller.signal, ...(keepalive ? {keepalive: true} : {}),
      });
      if (!response.ok) {
        const result = await response.json().catch(() => ({})) as { error?: string };
        if (response.status === 401 && generation === this.generation) { this.disconnect(true); this.notice('登录已过期，请重新登录'); }
        throw new ApiError(response.status, result.error ?? `HTTP ${response.status}`);
      }
      return response.json() as Promise<T>;
    } finally { clearTimeout(timer); signal?.removeEventListener('abort', abort); }
  }

  async refreshDevices(): Promise<void> {
    const generation = this.generation;
    const request = ++this.devicesRequest;
    const presenceVersions = new Map(this.presenceVersions);
    const revision = this.view.modelPricing?.revision ?? '';
    const response = await this.api<{ devices: Device[]; modelPricing?: unknown; focusedSync?: boolean }>(`/v1/devices?modelPricingRevision=${revision}`);
    if (generation !== this.generation || request !== this.devicesRequest) return;
    const devices = response.devices.filter(device => typeof device.id === 'string' && typeof device.name === 'string').map(device => {
      const current = this.view.devices.find(value => value.id === device.id);
      const value = response.focusedSync === true ? { ...device, focusedSync: true } : device;
      return current && presenceVersions.get(device.id) !== this.presenceVersions.get(device.id) ? { ...value, online: current.online } : value;
    });
    for (const old of this.view.devices) if (!devices.some(device => device.id === old.id)) this.forgetDevice(old.id);
    for (const device of devices) this.removedDevices.delete(device.id);
    const pricing = versionedModelPricingSchema.safeParse(response.modelPricing);
    this.set({ devices, devicesReady: true, ...(pricing.success ? { modelPricing: pricing.data } : {}) });
    for (const device of devices) {
      if (!this.view.catalogs[device.id] && !this.catalogLoading.has(device.id)) void this.loadCatalog(device.id);
      if (!this.subscribed.has(device.id) && !this.view.snapshots[device.id] && !(device.snapshotChunks && device.online))
        void this.loadSnapshot(device.id);
    }
    this.subscribeAvailable();
  }

  async loadCatalog(deviceId: string): Promise<void> {
    if (this.view.phase === 'locked' || this.removedDevices.has(deviceId)) return;
    if (this.catalogLoading.has(deviceId)) { this.catalogReloads.add(deviceId); return; }
    const generation = this.generation;
    const version = this.deviceVersions.get(deviceId) ?? 0;
    this.catalogLoading.set(deviceId, version);
    try {
      const response = await this.api<{ catalog: unknown }>(`/v1/devices/${encodeURIComponent(deviceId)}/catalog`);
      if (generation !== this.generation || version !== (this.deviceVersions.get(deviceId) ?? 0) || this.removedDevices.has(deviceId)) return;
      const catalog = catalogSchema.parse(response.catalog);
      if (!this.catalogReloads.has(deviceId)) this.set({ catalogs: { ...this.view.catalogs, [deviceId]: catalog } });
    } catch (error) { if (generation === this.generation && version === (this.deviceVersions.get(deviceId) ?? 0) && !this.removedDevices.has(deviceId)) this.notice(`项目目录暂不可用：${error instanceof Error ? error.message : String(error)}`); }
    finally {
      if (generation === this.generation && this.catalogLoading.get(deviceId) === version) {
        this.catalogLoading.delete(deviceId);
        if (this.catalogReloads.delete(deviceId)) void this.loadCatalog(deviceId);
      }
    }
  }

  async loadSnapshot(deviceId: string): Promise<void> {
    if (this.view.phase === 'locked' || this.removedDevices.has(deviceId)) return;
    const generation = this.generation;
    const version = this.deviceVersions.get(deviceId);
    const presenceVersion = this.presenceVersions.get(deviceId);
    try {
      const focus = this.focusFor(deviceId);
      const query = focus === undefined ? 'syncThreads=30' : 'summaryOnly=1' + (focus ? '&focusThreadId=' + encodeURIComponent(focus) : '');
      const response = await this.api<{ snapshot: unknown; online: boolean }>(`/v1/devices/${encodeURIComponent(deviceId)}/snapshot?${query}`);
      const current = () => generation === this.generation && version === this.deviceVersions.get(deviceId) && !this.removedDevices.has(deviceId)
        && (focus === undefined || !this.subscribed.has(deviceId) && focus === this.focusFor(deviceId));
      if (!current()) return;
      const snapshot = await readSnapshot(response.snapshot, current);
      if (!current() || snapshot?.deviceId !== deviceId) return;
      this.acceptSnapshot(snapshot);
      if (!this.subscribed.has(deviceId)) this.subscribeAvailable();
      if (this.view.phase !== 'connected' && presenceVersion === this.presenceVersions.get(deviceId)) this.set({ devices: this.view.devices.map(device => device.id === deviceId ? { ...device, online: response.online } : device) });
    } catch { /* The agent may not have published its first snapshot yet. */ }
  }

  private focusFor(deviceId: string): string | null | undefined {
    if (!this.view.devices.find(d => d.id === deviceId)?.focusedSync) return undefined;
    return this.activeThread?.deviceId === deviceId ? this.activeThread.threadId : null;
  }

  setActiveThread(deviceId: string, threadId: string): void {
    const previous = this.activeThread;
    if (previous?.deviceId === deviceId && previous.threadId === threadId) return;
    this.activeThread = deviceId && threadId ? { deviceId, threadId } : undefined;
    if (previous) {
      const key = historyKey(previous.deviceId, previous.threadId);
      const request = this.historyLoading.get(key);
      if (request) {
        request.abort();
        this.historyLoading.delete(key);
        const history = this.view.histories[key];
        if (history) this.set({ histories: { ...this.view.histories, [key]: { ...history, loading: false } } });
      }
    }
    this.subscribeAvailable();
    // An offline device can still have a cached preview but no usable socket.
    if (deviceId && threadId && this.focusFor(deviceId) && !this.subscribed.has(deviceId) &&
        !this.view.devices.find(d => d.id === deviceId)?.online) void this.loadSnapshot(deviceId);
  }

  private noteSyncProgress(deviceId: string, start = false): void {
    const previous = start ? undefined : this.syncProgress.get(deviceId);
    if (!start && !previous) return;
    const snapshot = this.view.snapshots[deviceId];
    this.syncProgress.set(deviceId, { at: Date.now(), epoch: snapshot?.epoch, lastSeq: snapshot?.lastSeq,
      target: previous?.target, focusThreadId: start ? this.focusFor(deviceId) : previous?.focusThreadId });
  }

  private subscribeAvailable(): void {
    if (this.view.phase !== 'connected' || this.socket?.readyState !== WebSocket.OPEN) return;
    const active = this.activeThread?.deviceId;
    const pending = this.view.devices.filter(d => {
      if (!this.subscribed.has(d.id)) return this.view.snapshots[d.id] || d.snapshotChunks && d.online;
      return d.focusedSync && !this.syncProgress.has(d.id) && this.readyFocus.get(d.id) !== this.focusFor(d.id);
    });
    if (active) pending.sort((a, b) => Number(b.id === active) - Number(a.id === active));
    // Older chunk-capable relays can queue several multi-MiB snapshots.
    // Focused subscriptions only include one body across all devices.
    const waiting: Record<string, boolean> = {};
    for (const device of pending) {
      if (device.snapshotChunks && !device.focusedSync && this.syncProgress.size) {
        if (!this.view.syncing[device.id]) waiting[device.id] = true;
      } else this.subscribeDevice(device.id);
    }
    if (Object.keys(waiting).length) this.set({ syncing: { ...this.view.syncing, ...waiting } });
  }

  private subscribeDevice(deviceId: string, resume = true, quiet = false): void {
    if (this.removedDevices.has(deviceId) || this.view.phase !== 'connected' || this.socket?.readyState !== WebSocket.OPEN) return;
    const focusThreadId = this.focusFor(deviceId);
    // A cursor is valid only for the projection that was acknowledged. A
    // switch must fetch the newly visible body even when no event was emitted.
    const sameFocus = focusThreadId === this.readyFocus.get(deviceId);
    const snapshot = resume && sameFocus ? this.view.snapshots[deviceId] : undefined;
    if (!sameFocus) this.readyFocus.delete(deviceId);
    this.socket.send(JSON.stringify({ type: 'client.subscribe', deviceId, focusThreadId,
      ...(snapshot ? { epoch: snapshot.epoch, lastSeq: snapshot.lastSeq } : {}) }));
    this.subscribed.add(deviceId);
    if (!quiet) {
      this.noteSyncProgress(deviceId, true);
      this.set({ syncing: { ...this.view.syncing, [deviceId]: true } });
    }
  }

  private acceptSnapshot(snapshot: DeviceSnapshot): void {
    if (this.removedDevices.has(snapshot.deviceId)) return;
    const current = this.view.snapshots[snapshot.deviceId];
    if (current && (current.epoch === snapshot.epoch ? current.lastSeq > snapshot.lastSeq : current.generatedAt > snapshot.generatedAt)) return;
    this.set({ snapshots: { ...this.view.snapshots, [snapshot.deviceId]: snapshot }, histories: this.retainActivity(snapshot) });
  }

  private retainActivity(snapshot: DeviceSnapshot, threadId?: string): RelayView['histories'] {
    const histories = {...this.view.histories};
    for (const thread of Object.values(snapshot.threads)) {
      if (thread.summaryOnly || threadId && thread.id !== threadId) continue;
      const key = historyKey(snapshot.deviceId, thread.id), prior = histories[key];
      if (!prior) continue;
      histories[key] = {...prior, turns: mergeTurnHistory(prior?.turns ?? [], thread.turns, 'latest', thread.activeTurnId), nextCursor: prior?.nextCursor ?? null, loading: prior?.loading ?? false};
    }
    return histories;
  }

  private reconcile(deviceId: string): void {
    if (this.removedDevices.has(deviceId) || this.resyncing.has(deviceId) || this.socket?.readyState !== WebSocket.OPEN) return;
    this.resyncing.add(deviceId);
    this.subscribeDevice(deviceId, false);
  }

  private async openSocket(generation: number, revision = this.connectionRevision): Promise<void> {
    if (!this.foreground || generation !== this.generation || revision !== this.connectionRevision || this.socket) return;
    const attempt = ++this.socketAttempt;
    const currentAttempt = () => this.foreground && generation === this.generation && revision === this.connectionRevision && attempt === this.socketAttempt;
    const retry = (delay: number) => {
      if (!currentAttempt()) return;
      if (this.reconnectTimer) clearTimeout(this.reconnectTimer);
      this.reconnectTimer = setTimeout(() => {
        if (currentAttempt() && !this.socket) void this.openSocket(generation, revision);
      }, delay);
    };
    try {
      const { ticket } = await this.api<{ ticket: string }>('/v1/ws/tickets', undefined, 'POST');
      if (!currentAttempt()) return;
      const ws = new WebSocket(`${this.view.url.replace(/^http/, 'ws')}/v1/ws/client?syncThreads=30&syncChunks=1`);
      this.socket = ws;
      if (this.reconnectTimer) clearTimeout(this.reconnectTimer);
      const currentSocket = () => currentAttempt() && this.socket === ws;
      let lastMessageAt = Date.now();
      let probeDevice: string | undefined;
      const recover = (notice: string) => {
        if (!currentSocket()) return;
        // Detach first: close/error callbacks can be delayed or never arrive through a proxy.
        this.inbox?.close();
        this.inbox = undefined;
        this.socket = null;
        if (this.socketTimeout) clearTimeout(this.socketTimeout);
        if (this.socketProbeTimeout) clearTimeout(this.socketProbeTimeout);
        if (this.socketHealthTimer) clearInterval(this.socketHealthTimer);
        this.subscribed.clear(); this.resyncing.clear(); this.syncProgress.clear();
        this.set({ phase: 'reconnecting', notice });
        retry(3000);
        ws.close();
      };
      this.socketTimeout = setTimeout(() => {
        recover('实时连接超时，正在重试；请检查 VPN 或代理设置');
      }, SOCKET_AUTH_TIMEOUT_MS);
      this.socketHealthTimer = setInterval(() => {
        if (!currentSocket() || this.view.phase !== 'connected') return;
        const now = Date.now();
        // Only an advancing cursor or a verified snapshot chunk counts as progress
        // for this device. Catalog traffic can keep the socket busy indefinitely.
        for (const [id, progress] of this.syncProgress) {
          const current = this.view.snapshots[id];
          // Once the announced cursor is reached, later live events cannot
          // substitute for the missing sync.ready acknowledgement.
          const reached = progress.target && progress.epoch === progress.target.epoch &&
            progress.lastSeq !== undefined && progress.lastSeq >= progress.target.lastSeq;
          if (!reached && (current?.epoch !== progress.epoch || current?.lastSeq !== progress.lastSeq)) {
            this.noteSyncProgress(id);
            continue;
          }
          const stalled = now - progress.at;
          if (stalled < SOCKET_IDLE_PROBE_MS) continue;
          if (this.resyncing.has(id) || stalled >= SOCKET_SYNC_IDLE_TIMEOUT_MS) {
            recover('会话同步无响应，正在恢复连接');
            return;
          }
          // On a completely silent socket keep the existing idle deadline.
          if (lastMessageAt > progress.at) {
            try { this.reconcile(id); }
            catch { recover('会话同步失败，正在恢复连接'); return; }
          }
        }
        if (this.syncProgress.size || probeDevice || now - lastMessageAt < SOCKET_IDLE_PROBE_MS) return;
        const device = this.view.devices.find(value => this.subscribed.has(value.id) && this.view.snapshots[value.id] && !this.view.syncing[value.id]);
        if (!device) return;
        // Browser/RN sockets expose no ping/pong. Resume the existing subscription
        // to request a bounded replay and an application-level acknowledgement.
        probeDevice = device.id;
        this.socketProbeTimeout = setTimeout(() => {
          probeDevice = undefined;
          if (this.subscribed.has(device.id)) recover('实时连接无响应，正在恢复同步');
        }, SOCKET_AUTH_TIMEOUT_MS);
        try { this.subscribeDevice(device.id, true, true); }
        catch { recover('实时连接失败，正在恢复同步'); }
      }, SOCKET_HEALTH_INTERVAL_MS);
      ws.onopen = () => {
        if (!currentSocket()) return;
        try { ws.send(JSON.stringify({ type: 'client.authenticate', ticket })); }
        catch { recover('实时连接失败，正在重试'); }
      };
      const inbox = this.inbox = new SyncInbox({
        failed: () => recover('同步数据接收失败，正在重新连接'),
        progress: deviceId => { lastMessageAt = Date.now(); this.noteSyncProgress(deviceId); },
        snapshot: snapshot => { lastMessageAt = Date.now(); this.acceptSnapshot(snapshot); },
        message: message => {
          lastMessageAt = Date.now();
          if (message.type === 'client.authenticated') {
            if (this.socketTimeout) clearTimeout(this.socketTimeout);
          }
          this.handle(message, probeDevice);
          if (probeDevice && (!this.subscribed.has(probeDevice) ||
              message.deviceId === probeDevice && (message.type === 'sync.begin' || message.type === 'sync.ready'))) {
            // A matching response hands a slow replay to the per-device watchdog.
            if (this.socketProbeTimeout) clearTimeout(this.socketProbeTimeout);
            probeDevice = undefined;
          }
        },
      });
      ws.onmessage = event => {
        if (currentSocket()) inbox.push(String(event.data));
      };
      ws.onerror = () => recover('实时连接失败，正在重试；请检查 VPN 或代理设置');
      ws.onclose = event => {
        if (!currentSocket()) return;
        if (event?.code === 4003 && event.reason !== 'device-reassigned') { this.disconnect(true); this.notice('登录已过期，请重新登录'); return; }
        recover(event?.code === 1008 ? '实时连接认证未完成，正在重试' : '实时连接中断，正在重试');
      };
    } catch {
      if (!currentAttempt()) return;
      this.set({ phase: 'reconnecting', notice: '实时连接暂不可用，正在重试' });
      retry(5000);
    }
  }

  private handle(message: Record<string, unknown>, probeDevice?: string): void {
    const deviceId = typeof message.deviceId === 'string' ? message.deviceId : '';
    if (message.type === 'client.authenticated') {
      const reconnecting = this.view.phase === 'reconnecting';
      this.set({ phase: 'connected', notice: '' });
      if (this.view.role === 'user') void this.weixinStatus().catch(() => undefined);
      this.subscribeAvailable();
      for (const device of this.view.devices) {
        if ((reconnecting || !this.view.catalogs[device.id]) && !this.catalogLoading.has(device.id)) void this.loadCatalog(device.id);
      }
      if (reconnecting && this.activeThread && this.view.histories[historyKey(this.activeThread.deviceId, this.activeThread.threadId)])
        void this.loadHistory(this.activeThread.deviceId, this.activeThread.threadId);
      for (const [id, pending] of this.pending) void this.api<{ result: CommandResult | null }>(`/v1/devices/${encodeURIComponent(pending.deviceId)}/commands/${encodeURIComponent(id)}`).then(response => { if (response.result) this.finishCommand(response.result); }).catch(() => undefined);
    } else if (message.type === 'device.removed' && deviceId) {
      this.forgetDevice(deviceId);
      this.subscribeAvailable();
      void this.refreshDevices().catch(() => undefined);
    } else if (message.type === 'devices.changed') {
      void this.refreshDevices().catch(() => undefined);
    } else if (deviceId && this.removedDevices.has(deviceId)) return;
    else if (message.type === 'weixin.settings') {
      const status = message.status as WeixinStatus | undefined;
      if (status && typeof status.notifications === 'boolean' && typeof status.bound === 'boolean') this.acceptWeixin(status);
    } else if (message.type === 'weixin.thread-notification' && deviceId && typeof message.threadId === 'string') {
      const parsed = threadNotificationSchema.safeParse(message.notification);
      if (!parsed.success) return;
      const key = historyKey(deviceId, message.threadId);
      this.notificationVersions.set(key, (this.notificationVersions.get(key) ?? 0) + 1);
      this.set({ threadNotifications: { ...this.view.threadNotifications, [key]: parsed.data } });
    } else if (message.type === 'catalog.updated' && deviceId) void this.loadCatalog(deviceId);
    else if (message.type === 'sync.begin' && deviceId) {
      if (this.syncProgress.has(deviceId) && 'focusThreadId' in message && message.focusThreadId !== this.syncProgress.get(deviceId)?.focusThreadId) return;
      if (!this.syncProgress.has(deviceId) && this.subscribed.has(deviceId)) this.noteSyncProgress(deviceId, true);
      const progress = this.syncProgress.get(deviceId);
      if (progress && !progress.target && typeof message.epoch === 'string' && typeof message.lastSeq === 'number')
        progress.target = { epoch: message.epoch, lastSeq: message.lastSeq };
      if (deviceId !== probeDevice || message.mode !== 'replay') this.set({ syncing: { ...this.view.syncing, [deviceId]: true } });
    }
    else if (message.type === 'sync.ready' && deviceId) {
      const progress = this.syncProgress.get(deviceId);
      if (progress && 'focusThreadId' in message && message.focusThreadId !== progress.focusThreadId) return;
      const current = this.view.snapshots[deviceId];
      if (!current || current.epoch !== message.epoch || typeof message.lastSeq !== 'number' || current.lastSeq < message.lastSeq) { this.reconcile(deviceId); return; }
      this.resyncing.delete(deviceId);
      this.syncProgress.delete(deviceId);
      if (progress?.focusThreadId !== undefined) this.readyFocus.set(deviceId, progress.focusThreadId);
      const switched = this.readyFocus.get(deviceId) !== this.focusFor(deviceId);
      if (!switched) this.set({ syncing: { ...this.view.syncing, [deviceId]: false } });
      this.subscribeAvailable();
    } else if (message.type === 'device.presence' && deviceId) {
      this.presenceVersions.set(deviceId, (this.presenceVersions.get(deviceId) ?? 0) + 1);
      if (this.view.devices.some(device => device.id === deviceId && device.online !== (message.online === true))) this.set({ devices: this.view.devices.map(device => device.id === deviceId ? { ...device, online: message.online === true } : device) });
    }
    else if (message.type === 'device.snapshot') {
      const parsed = snapshotSchema.safeParse(message.snapshot);
      if (parsed.success) this.acceptSnapshot(parsed.data);
    } else if (message.type === 'device.event') {
      const parsed = eventSchema.safeParse(message.event);
      if (!parsed.success) return;
      const event = parsed.data, previous = this.view.snapshots[event.deviceId];
      if (this.removedDevices.has(event.deviceId)) return;
      if (previous?.epoch === event.epoch && event.seq <= previous.lastSeq) return;
      if (this.resyncing.has(event.deviceId)) return;
      if (!previous) { this.reconcile(event.deviceId); return; }
      try {
        const snapshot = reduceEvent(previous, event);
        const updated = event.change.type === 'thread.updated' && !event.change.thread.summaryOnly ? event.change.thread : undefined;
        this.set({ snapshots: { ...this.view.snapshots, [event.deviceId]: snapshot }, ...(updated ? { histories: this.retainActivity(snapshot, updated.id) } : {}) }, true);
        if (updated && previous.threads[updated.id]?.status === 'active' && updated.status === 'idle' &&
            (this.focusFor(event.deviceId) === undefined || this.focusFor(event.deviceId) === updated.id)) void this.loadHistory(event.deviceId, updated.id);
      } catch { this.reconcile(event.deviceId); }
    } else if (message.type === 'command.result') {
      const result = message.result as CommandResult;
      if (result && typeof result.commandId === 'string') this.finishCommand(result);
    } else if (message.type === 'error') this.notice(`同步失败：${String(message.code ?? 'server-error')}`);
  }

  private finishCommand(result: CommandResult): void {
    const pending = this.pending.get(result.commandId);
    if (!pending) return;
    clearTimeout(pending.timer); this.pending.delete(result.commandId);
    pending.resolve(result);
  }

  async loadHistory(deviceId: string, threadId: string, earlier = false): Promise<void> {
    if (this.view.phase === 'locked' || this.removedDevices.has(deviceId)) return;
    const focus = this.focusFor(deviceId);
    if (focus !== undefined && focus !== threadId) return;
    const key = historyKey(deviceId, threadId);
    if (this.historyLoading.has(key) || earlier && !this.view.histories[key]?.nextCursor) return;
    const generation = this.generation;
    const version = this.deviceVersions.get(deviceId) ?? 0;
    const request = new AbortController();
    this.historyLoading.set(key, request);
    const prior = this.view.histories[key];
    let continueItems = false;
    this.set({ histories: { ...this.view.histories, [key]: { turns: prior?.turns ?? [], nextCursor: prior?.nextCursor ?? null, loading: true } } });
    try {
      const cursor = earlier && prior?.nextCursor ? `?cursor=${encodeURIComponent(prior.nextCursor)}` : '';
      const raw = await this.api<unknown>(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/turns${cursor}`, undefined, 'GET', false, request.signal);
      if (this.historyLoading.get(key) !== request) return;
      const page = historyPageSchema.parse(raw);
      if (page.threadId !== threadId) throw new Error('history-thread-mismatch');
      const incoming = [...page.turns].reverse();
      const current = this.view.histories[key];
      const old = current?.turns ?? [];
      const active = this.view.snapshots[deviceId]?.threads[threadId]?.activeTurnId;
      const turns = mergeTurnHistory(old, incoming, earlier ? 'earlier' : 'latest', active);
      continueItems = !!page.nextCursor?.startsWith('codexer-items-v1:') && page.nextCursor !== (earlier ? prior?.nextCursor : null);
      this.set({ histories: { ...this.view.histories, [key]: { turns, nextCursor: continueItems || earlier || old.length <= incoming.length ? page.nextCursor : current?.nextCursor ?? page.nextCursor, loading: false } } });
    } catch (error) {
      if (this.historyLoading.get(key) !== request) return;
      const current = this.view.histories[key];
      this.set({ histories: { ...this.view.histories, [key]: { turns: current?.turns ?? [], nextCursor: current?.nextCursor ?? null, loading: false, error: error instanceof Error ? error.message : '历史读取失败' } } });
    } finally { if (this.historyLoading.get(key) === request) this.historyLoading.delete(key); }
    // Finish a split turn from its durable history before paging older turns.
    // Each request remains bounded; a failure leaves the existing records visible.
    if (continueItems && generation === this.generation && version === (this.deviceVersions.get(deviceId) ?? 0)) await this.loadHistory(deviceId, threadId, true);
  }

  watchThread(deviceId: string, threadId: string, force = false): void {
    if (this.focusFor(deviceId) === undefined) this.activeThread = { deviceId, threadId };
    else if (this.focusFor(deviceId) !== threadId) return;
    const snapshot = this.view.snapshots[deviceId];
    if (this.view.phase !== 'connected' || this.view.syncing[deviceId] || !snapshot || !this.view.devices.find(device => device.id === deviceId)?.online || !force && snapshot.threads[threadId]?.ownerAvailable) return;
    const key = historyKey(deviceId, threadId);
    if (Date.now() - (this.watched.get(key) ?? 0) < 15000) return;
    this.watched.set(key, Date.now());
    void this.sendCommand(deviceId, { type: 'thread.watch', threadId }).catch(() => undefined);
  }

  async sendCommand(deviceId: string, payload: RemoteCommand['payload']): Promise<CommandResult> {
    const snapshot = this.view.snapshots[deviceId];
    if (this.view.phase !== 'connected' || this.socket?.readyState !== WebSocket.OPEN || !snapshot || !this.view.devices.find(device => device.id === deviceId)?.online || this.view.syncing[deviceId]) throw new Error('设备暂不可操作');
    const timeout = 'attachments' in payload && payload.attachments?.length ? 300000 : 60000;
    const command: RemoteCommand = { commandId: randomId(), deviceId, expectedEpoch: snapshot.epoch, expiresAt: Date.now() + timeout, payload };
    const completed = new Promise<CommandResult>((resolve, reject) => {
      const timer = setTimeout(() => { this.pending.delete(command.commandId); reject(new Error('操作结果未确认，请刷新会话核对')); }, timeout + 5000);
      this.pending.set(command.commandId, { resolve, reject, timer, deviceId });
    });
    try {
      const response = await this.api<{ type: string; result?: CommandResult }>(`/v1/devices/${encodeURIComponent(deviceId)}/commands`, command);
      if (response.type === 'command.result' && response.result) this.finishCommand(response.result);
    } catch (error) {
      const pending = this.pending.get(command.commandId);
      if (pending) { clearTimeout(pending.timer); this.pending.delete(command.commandId); pending.reject(error instanceof Error ? error : new Error(String(error))); }
    }
    return completed;
  }

  async uploadImage(deviceId: string, threadId: string, value: { name: string; mimeType: string; base64: string }): Promise<ImageRef> {
    if (Math.ceil(value.base64.length * 3 / 4) > MAX_IMAGE_BYTES) throw new Error('图片不能超过 4 MB');
    const result = await this.api<unknown>(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/images`, value);
    return imageRefSchema.parse(result);
  }

  async serverVersion(signal: AbortSignal): Promise<string> {
    const result = await this.api<{ version?: unknown }>('/health', undefined, 'GET', false, signal);
    if (typeof result.version !== 'string' || !result.version || result.version.length > 100) throw new Error('invalid-version');
    return result.version;
  }

  async mobileOtaVersion(signal: AbortSignal): Promise<string | null> {
    try {
      const result = await this.api<{ relayVersion?: unknown }>('/v1/mobile-ota/status', undefined, 'GET', false, signal);
      if (typeof result.relayVersion !== 'string' || !/^\d{1,10}\.\d{1,10}\.\d{1,10}$/.test(result.relayVersion))
        throw new Error('invalid-version');
      return result.relayVersion;
    } catch (error) {
      if (error instanceof ApiError && error.status === 404) return null;
      throw error;
    }
  }

  async agentResources(deviceId: string, signal: AbortSignal): Promise<AgentResources> {
    return agentResourcesSchema.parse(await this.api(`/v1/devices/${encodeURIComponent(deviceId)}/resources`, undefined, 'GET', false, signal));
  }

  async uploadAttachment(deviceId: string, threadId: string, file: AttachmentAsset, signal: AbortSignal): Promise<Attachment> {
    const limit = attachmentByteLimit(file);
    if (!Number.isSafeInteger(file.size) || file.size < 0 || file.size > limit) throw new Error(`文件不能超过 ${limit / 1024 / 1024} MB`);
    const generation = this.generation, base = this.view.url, token = this.token;
    const path = `/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/attachments`;
    let id = '', completed = false;
    const check = () => { if (signal.aborted || generation !== this.generation) throw new Error('上传已取消'); };
    try {
      check();
      const started = await this.api<{ id: string }>(path, { name: file.name, mimeType: file.mimeType, size: file.size }, 'POST', false, signal);
      id = started.id; check();
      let offset = 0;
      do {
        const length = Math.min(UPLOAD_CHUNK_BYTES, file.size - offset), base64 = await file.readChunk(offset, length);
        check();
        const result = await this.api<{ offset: number; attachment?: unknown }>(`${path}/${id}`, { offset, base64 }, 'PUT', false, signal);
        check();
        if (result.offset !== offset + length || result.offset > file.size) throw new Error('上传未完成，请重试');
        offset = result.offset;
        if (offset === file.size) { const attachment = attachmentSchema.parse(result.attachment); completed = true; return attachment; }
      } while (offset < file.size);
      throw new Error('上传未完成，请重试');
    } finally {
      if (id && !completed) void requestWithTimeout(signal => fetch(`${base}${path}/${id}`, { method: 'DELETE', headers: { authorization: `Bearer ${token}` }, signal })).catch(() => {});
    }
  }

  async removeAttachment(deviceId: string, threadId: string, id: string): Promise<void> {
    await this.api(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/attachments/${id}`, undefined, 'DELETE');
  }

  async queuedMessage(deviceId: string, threadId: string, queueId: string) {
    const result = await this.sendCommand(deviceId, { type: 'turn.queue.read', threadId, queueId });
    if (result.status !== 'succeeded') throw new Error(result.code);
    return queuedMessageDetailsSchema.parse(result.result);
  }

  imageSource(deviceId: string, threadId: string, imageId: string) {
    return { uri: `${this.view.url}/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/images/${imageId}`, headers: { authorization: `Bearer ${this.token}` } };
  }

  async fileInfo(deviceId: string, threadId: string, path: string, signal: AbortSignal): Promise<PreviewFileInfo> {
    const result = await this.api<unknown>(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/files/info?path=${encodeURIComponent(path)}`, undefined, 'GET', false, signal);
    return previewFileInfoSchema.parse(result);
  }

  async projectFiles(deviceId: string, projectId: string, query: ProjectQuery, signal: AbortSignal): Promise<ProjectPage> {
    const result=await this.api<unknown>(`/v1/devices/${encodeURIComponent(deviceId)}/projects/${encodeURIComponent(projectId)}/files`,projectQuerySchema.parse(query),'POST',false,signal);
    return projectPageSchema.extend({file: previewFilePayloadSchema.optional()}).parse(result);
  }
  async projectTransfers(signal?: AbortSignal): Promise<ProjectTransfer[]> {
    const result = await this.api<{transfers: unknown[]}>('/v1/project-transfers', undefined, 'GET', false, signal);
    return projectTransferSchema.array().max(100).parse(result.transfers);
  }
  async prepareProjectTransfer(value: ProjectTransferCreate): Promise<ProjectTransfer> {
    return projectTransferSchema.parse(await this.api('/v1/project-transfers', projectTransferCreateSchema.parse(value)));
  }
  async projectTransferAction(id: string, action: 'start' | 'cancel'): Promise<ProjectTransfer> {
    return projectTransferSchema.parse(await this.api(`/v1/project-transfers/${encodeURIComponent(id)}/${action}`, {}));
  }
  projectFileSource(deviceId: string,projectId: string,rootIndex: number,path: string,version: string) {
    if(!this.view.url || !this.token)throw new Error('device-offline');
    return {uri:`${this.view.url}/v1/devices/${encodeURIComponent(deviceId)}/projects/${encodeURIComponent(projectId)}/files/content?rootIndex=${rootIndex}&path=${encodeURIComponent(path)}&version=${encodeURIComponent(version)}`,headers:{authorization:`Bearer ${this.token}`}};
  }

  fileSource(deviceId: string, threadId: string, path: string, version: string) {
    if (!this.view.url || !this.token) throw new Error('连接已断开');
    return { uri: `${this.view.url}/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/files/content?path=${encodeURIComponent(path)}&version=${encodeURIComponent(version)}`, headers: { authorization: `Bearer ${this.token}` } };
  }

  downloadSource(remote: { relayUrl: string; userId: string; path: string }) {
    if (!this.token || this.view.phase === 'locked' || this.view.url !== remote.relayUrl || this.view.userId !== remote.userId)
      throw new Error('请登录下载时使用的服务器和账号后继续。');
    if (!/^\/v1\/(?:devices\/[^?#]+\/files\/content\?|client-releases\/[^/?#]+\/[^/?#]+\/download$)/.test(remote.path) || /[\r\n\\]/.test(remote.path))
      throw new Error('下载地址无效。');
    return { uri: remote.relayUrl + remote.path, headers: { Authorization: `Bearer ${this.token}` } };
  }

  async openMediaSource(kind: "audio" | "video", deviceId: string, threadId: string, path: string, version: string, signal: AbortSignal) {
    if (signal.aborted) throw new Error('file-cancelled');
    const base = this.view.url, session = this.token;
    // Let this metadata request finish so closing during creation can revoke
    // the returned playback capability instead of leaving it until expiry.
    const endpoint = `/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/files/${kind}`;
    const result = await this.api<{ path: string; expiresAt: number }>(endpoint, { path, version }).catch(error => {
      if (kind === 'video' && error instanceof ApiError && [404, 405].includes(error.status) && ['HTTP 404', 'HTTP 405', 'not-found'].includes(error.message)) {
        throw new Error('video-server-update-required');
      }
      throw error;
    });
    const prefix = `/v1/${kind}/`;
    if (typeof result?.path !== 'string' || !result.path.startsWith(prefix) || !/^[a-f0-9]{64}$/.test(result.path.slice(prefix.length))) {
      throw new Error(kind === 'video' ? '视频播放地址无效，请重新加载' : '音频地址无效');
    }
    const uri = base + result.path;
    const release = async () => {
      await requestWithTimeout(signal => fetch(uri, { method: 'DELETE', headers: { authorization: `Bearer ${session}` }, signal }));
    };
    if (signal.aborted) {
      await release().catch(() => {});
      throw new Error('file-cancelled');
    }
    return { uri, release };
  }

  previewStateKey(deviceId: string, threadId: string, source: string): string {
    // Separate saved previews by login session without writing a credential into storage keys.
    let hash = 2166136261;
    for (const char of this.token) hash = Math.imul(hash ^ char.charCodeAt(0), 16777619);
    return JSON.stringify([this.view.url, (hash >>> 0).toString(16), deviceId, threadId, source]);
  }

  async openPreview(deviceId: string, threadId: string, sourcePath: string, channel: string, state: WidgetState | null, signal: AbortSignal, kind: 'server' | 'html' = 'server'): Promise<string> {
    const owner = { base: this.view.url, session: this.token };
    const entry = kind === 'html' ? {filePath: sourcePath} : {url: sourcePath};
    const result = await this.api<{ path: string; expiresAt: number; leaseSeconds?: number }>(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/previews`, {...entry, channel, state, clientId: this.previewClient}, 'POST', false, signal);
    if (!/^\/v1\/previews\/[a-f0-9]{64}\//.test(result.path)) throw new Error('预览地址无效');
    const source = owner.base + result.path;
    this.previewSessions.set(source, { ...owner, leased: result.leaseSeconds === 90 });
    // Opening a file capability already checks the entry with its owning Agent.
    if (kind === 'html') return source;
    try {
      const response = await fetch(source, { signal });
      if (!response.ok) {
        const error = await response.json().catch(() => ({})) as { error?: string };
        throw new Error(error.error ?? '本地网页暂不可用');
      }
      await response.body?.cancel();
      return source;
    } catch (error) { void this.closePreview(source).catch(() => {}); throw error; }
  }

  async closePreview(source: string): Promise<void> {
    await this.previewSessionRequest(source, 'DELETE');
  }

  async renewPreview(source: string): Promise<void> {
    if (!this.previewSessions.get(source)?.leased) return;
    await this.previewSessionRequest(source, 'PUT');
  }

  private async previewSessionRequest(source: string, method: 'DELETE' | 'PUT'): Promise<void> {
    const owner = this.previewSessions.get(source);
    if (!owner) return;
    if (method === 'DELETE') this.previewSessions.delete(source);
    const url=new URL(source);
    if (url.origin!==new URL(owner.base).origin) return;
    const match=url.pathname.match(/^\/v1\/previews\/([a-f0-9]{64})\//);
    if (match) await requestWithTimeout(async signal => {
      const response = await fetch(owner.base + `/v1/previews/${match[1]}`, { method, headers: { authorization: `Bearer ${owner.session}` }, signal, ...(method === 'DELETE' ? { keepalive: true } : {}) });
      if (!response.ok && !(method === 'DELETE' && [404, 410].includes(response.status))) throw new ApiError(response.status, (await response.json().catch(() => ({})) as {error?:string}).error ?? 'preview-expired');
    });
  }

  private previewShareResult(value: {id:string; path:string; enabled:boolean; kind:'html'|'server'|'audio';expiresAt:number;durationMinutes:number}): PreviewShare {
    if (!/^\/share\/[a-f0-9]{64}$/.test(value.path)) throw new Error('分享地址无效');
    if (!Number.isSafeInteger(value.expiresAt)||value.expiresAt<=0||!Number.isInteger(value.durationMinutes)||value.durationMinutes<1||value.durationMinutes>525600) throw new Error('服务器尚不支持分享有效期，请更新服务器');
    return {id:value.id,url:this.view.url+value.path,enabled:value.enabled,kind:value.kind,expiresAt:value.expiresAt,durationMinutes:value.durationMinutes};
  }
  async clientRelease(target:import('../../../packages/shared/src/client-release').ClientTarget,signal?:AbortSignal){return this.api<{release:unknown}>('/v1/client-releases/'+target,undefined,'GET',false,signal);}
  clientInstallerSource(target:string,id:string){return {uri:this.view.url+'/v1/client-releases/'+encodeURIComponent(target)+'/'+encodeURIComponent(id)+'/download',headers:{Authorization:'Bearer '+this.token}};}
  async agentRelease(signal?:AbortSignal):Promise<AgentRelease|null>{
    const value=await this.api<{release:AgentRelease|null}>('/v1/pc-agent/release',undefined,'GET',false,signal);
    return value.release===null?null:agentReleaseSchema.parse(value.release);
  }
  agentInstallerSource(id:string):{uri:string;headers:Record<string,string>}{
    return {uri:this.view.url+`/v1/pc-agent/releases/${encodeURIComponent(id)}/download`,headers:{Authorization:`Bearer ${this.token}`}};
  }
  async previewShare(deviceId: string, threadId: string, kind: 'html'|'server'|'audio', source: string): Promise<PreviewShare|null> {
    const query=new URLSearchParams({kind,source});
    const result=await this.api<{share:{id:string;path:string;enabled:boolean;kind:'html'|'server'|'audio';expiresAt:number;durationMinutes:number}|null}>(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/preview-shares?${query}`);
    return result.share ? this.previewShareResult(result.share) : null;
  }
  async createPreviewShare(deviceId: string, threadId: string, kind: 'html'|'server'|'audio', source: string, rotate=false, durationMinutes=30): Promise<PreviewShare> {
    const result=await this.api<{id:string;path:string;enabled:boolean;kind:'html'|'server'|'audio';expiresAt:number;durationMinutes:number}>(`/v1/devices/${encodeURIComponent(deviceId)}/threads/${encodeURIComponent(threadId)}/preview-shares`,{kind,source,rotate,durationMinutes});
    return this.previewShareResult(result);
  }
  async disablePreviewShare(deviceId: string, id: string): Promise<void> {
    await this.api(`/v1/devices/${encodeURIComponent(deviceId)}/preview-shares/${encodeURIComponent(id)}`,undefined,'DELETE');
  }
  async revokeDevice(id: string) { await this.api(`/v1/devices/${encodeURIComponent(id)}`, undefined, 'DELETE'); await this.refreshDevices(); }
  async removeDevice(id: string) {
    const generation = this.generation;
    try { await this.api(`/v1/devices/${encodeURIComponent(id)}/data`, undefined, 'DELETE'); }
    catch (error) {
      if (error instanceof ApiError && error.status === 409 && error.message === 'device-online') throw new Error('设备已上线，请等待离线后再删除');
      throw error;
    }
    if (generation !== this.generation) return;
    this.forgetDevice(id);
    await this.refreshDevices().catch(() => undefined);
  }
}

export const relay = new RelayClient();
