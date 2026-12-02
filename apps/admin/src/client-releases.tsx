import { useEffect, useRef, useState } from "react";
import {
  CLIENT_TARGETS,
  MAX_CLIENT_RELEASE_BYTES,
} from "../../../packages/shared/src/client-release";
import type { ClientRelease, ClientTarget } from "../../../packages/shared/src/client-release";
import * as api from "./api";
import { Modal } from "./modal";
import { Copy, Download, Pencil, RefreshCw, Trash2 } from "lucide-react";
import { installerVersionFromFilename } from "./installer-version";
import { copyText } from "./clipboard";

const formatSize = (bytes: number) =>
  `${(bytes / 1024 / 1024).toLocaleString("zh-CN", { maximumFractionDigits: 1 })} MiB`;

export function ClientReleases() {
  const [releases, setReleases] = useState<Record<string, ClientRelease>>({}),
    [packages, setPackages] = useState<ClientRelease[]>([]),
    [downloadTokens, setDownloadTokens] = useState<Record<string, string>>({}),
    [copiedPackage, setCopiedPackage] = useState(""),
    [manualLink, setManualLink] = useState(""),
    [filter, setFilter] = useState("all"),
    [status, setStatus] = useState("all"),
    [deleting, setDeleting] = useState<ClientRelease | null>(null),
    [deleteError, setDeleteError] = useState(""),
    [editing, setEditing] = useState<ClientRelease | null>(null),
    [editVersion, setEditVersion] = useState(""),
    [editBuild, setEditBuild] = useState(""),
    [editError, setEditError] = useState(""),
    [target, setTarget] = useState<ClientTarget>("agent-windows-x64-setup");
  const [version, setVersion] = useState(""),
    [build, setBuild] = useState(""),
    [notes, setNotes] = useState(""),
    [file, setFile] = useState<File | null>(null);
  const [busy, setBusy] = useState(false),
    [uploading, setUploading] = useState(false),
    [loading, setLoading] = useState(true),
    [progress, setProgress] = useState(0),
    [message, setMessage] = useState("");
  const task = useRef<AbortController | null>(null),
    live = useRef(true),
    input = useRef<HTMLInputElement>(null);
  const refresh = async () => {
    setLoading(true);
    try {
      const value = await api.clientReleases();
      if (live.current) {
        setReleases(value.releases);
        setPackages(value.packages);
        setDownloadTokens(value.downloadTokens);
      }
    } catch {
      if (live.current) setMessage("客户端版本读取失败，请重试");
    } finally {
      if (live.current) setLoading(false);
    }
  };
  useEffect(() => {
    live.current = true;
    void refresh();
    return () => {
      live.current = false;
      task.current?.abort();
    };
  }, []);
  const release = releases[target],
    extension = target.includes("windows")
      ? ".exe"
      : target === "control-android"
        ? ".apk"
        : ".dmg";
  const isCurrent = (value: ClientRelease) => releases[value.target]?.id === value.id;
  const visiblePackages = packages.filter(
    (value) =>
      (filter === "all" || value.target === filter) &&
      (status === "all" || isCurrent(value) === (status === "current")),
  );
  const selectFile = (next: File | null) => {
    setFile(next);
    const detected = next && installerVersionFromFilename(next.name);
    setVersion(detected ?? "");
    setMessage(detected ? `已从文件名识别版本 ${detected}，可手动修改。` : next ? "文件名中没有明确的唯一版本号，请填写安装包实际版本。" : "");
  };
  const remove = async () => {
    if (!deleting || task.current) return;
    const value = deleting;
    task.current = new AbortController();
    setBusy(true);
    setDeleteError("");
    try {
      await api.deleteClientRelease(value);
      if (!live.current) return;
      setPackages((current) => current.filter((item) => item.id !== value.id));
      setReleases((current) => {
        const next = { ...current };
        if (next[value.target]?.id === value.id) delete next[value.target];
        return next;
      });
      setDeleting(null);
      setMessage(`已删除 ${value.name}，释放 ${formatSize(value.size)}。`);
      await refresh();
    } catch (error) {
      if (live.current) setDeleteError(error instanceof Error ? error.message : "删除失败，请重试");
    } finally {
      task.current = null;
      if (live.current) setBusy(false);
    }
  };
  const saveVersion = async () => {
    if (!editing || task.current) return;
    if (!/^\d+\.\d+\.\d+$/.test(editVersion) || editVersion.length > 80) {
      setEditError("版本格式须为 0.2.12");
      return;
    }
    if (
      editing.target === "control-android" &&
      (!/^\d+$/.test(editBuild) || Number(editBuild) < 1 || Number(editBuild) > 2147483647)
    ) {
      setEditError("请填写 APK 实际的 versionCode（1–2147483647 的整数）");
      return;
    }
    const abort = new AbortController();
    task.current = abort;
    setBusy(true);
    setEditError("");
    try {
      const value = await api.updateClientRelease(
        editing,
        editVersion,
        editing.target === "control-android" ? Number(editBuild) : editing.buildNumber,
        abort.signal,
      );
      if (!live.current) return;
      setPackages((current) => current.map((item) => (item.id === value.id ? value : item)));
      setReleases((current) =>
        current[value.target]?.id === value.id ? { ...current, [value.target]: value } : current,
      );
      setEditing(null);
      setMessage("版本信息已保存。当前发布的修改将在客户端下次检查更新时生效。");
      await refresh();
    } catch (error) {
      if (live.current) setEditError(error instanceof Error ? error.message : "保存失败，请重试");
    } finally {
      task.current = null;
      if (live.current) setBusy(false);
    }
  };
  const downloadActions = (value: ClientRelease) => {
    const token = downloadTokens[value.id];
    if (!/^[a-f0-9]{64}$/.test(token ?? "")) return null;
    const downloadUrl = new URL(
      `/v1/client-package-downloads/${value.target}/${value.id}/${token}`,
      window.location.origin,
    ).href;
    return (
      <>
        <a
          className="package-download"
          href={downloadUrl}
          download={value.name}
          aria-label={`下载 ${value.name} ${value.version}`}
        >
          <Download size={14} />
          下载
        </a>
        <button
          type="button"
          aria-label={`复制下载链接 ${value.name} ${value.version}`}
          onClick={async () => {
            setCopiedPackage("");
            const copied = await copyText(downloadUrl);
            if (!live.current) return;
            if (copied) setCopiedPackage(value.id);
            else setManualLink(downloadUrl);
          }}
        >
          <Copy size={14} />
          <span aria-live="polite">
            {copiedPackage === value.id ? "已复制" : "复制链接"}
          </span>
        </button>
      </>
    );
  };
  return (
    <>
      <section className="card client-package-library" aria-label="客户端安装包管理">
        <div className="page-head">
          <div>
            <h2>安装包管理</h2>
            <p className="muted">查看当前发布与历史版本，修正版本信息或删除不再需要的安装包。</p>
          </div>
          <button
            disabled={busy || loading}
            onClick={() => {
              setMessage("");
              void refresh();
            }}
          >
            <RefreshCw size={16} />
            刷新列表
          </button>
        </div>
        <div className="package-toolbar">
          <p className="muted">
            共 {packages.length} 个安装包 ·{" "}
            {formatSize(packages.reduce((sum, value) => sum + value.size, 0))}
          </p>
          <div className="package-filters">
            <label>
              平台
              <select
                aria-label="筛选客户端平台"
                value={filter}
                onChange={(event) => setFilter(event.target.value)}
              >
                <option value="all">全部平台</option>
                {Object.entries(CLIENT_TARGETS).map(([key, label]) => (
                  <option key={key} value={key}>
                    {label}
                  </option>
                ))}
              </select>
            </label>
            <label>
              状态
              <select
                aria-label="筛选安装包状态"
                value={status}
                onChange={(event) => setStatus(event.target.value)}
              >
                <option value="all">全部版本</option>
                <option value="current">当前发布</option>
                <option value="history">历史版本</option>
              </select>
            </label>
          </div>
        </div>
        <div className="table-scroll">
          <table className="package-table">
            <thead>
              <tr>
                <th>客户端 / 安装包</th>
                <th>版本</th>
                <th>大小 / 上传时间</th>
                <th>状态</th>
                <th className="align-right">操作</th>
              </tr>
            </thead>
            <tbody>
              {visiblePackages.map((value) => (
                <tr key={value.id}>
                  <td>
                    <strong>{CLIENT_TARGETS[value.target]}</strong>
                    <span className="package-filename muted">{value.name}</span>
                    <details>
                      <summary>安装包详情</summary>
                      <div className="package-details">
                        <span>SHA-256</span>
                        <code>{value.sha256}</code>
                        {value.notes && <p>{value.notes}</p>}
                      </div>
                    </details>
                  </td>
                  <td>
                    <strong>{value.version}</strong>
                    {value.buildNumber > 0 && (
                      <small className="package-filename muted">构建 {value.buildNumber}</small>
                    )}
                  </td>
                  <td>
                    {formatSize(value.size)}
                    <small className="package-filename muted">
                      {new Date(value.uploadedAt).toLocaleString("zh-CN")}
                    </small>
                  </td>
                  <td>
                    <span className={`badge ${isCurrent(value) ? "" : "disabled"}`}>
                      {isCurrent(value) ? "当前发布" : "历史版本"}
                    </span>
                  </td>
                  <td>
                    <div className="row-actions">
                      {downloadActions(value)}
                      <button
                        aria-label={`修改版本信息 ${value.name} ${value.version}`}
                        disabled={busy || loading}
                        onClick={() => {
                          setEditing(value);
                          setEditVersion(value.version);
                          setEditBuild(String(value.buildNumber));
                          setEditError("");
                        }}
                      >
                        <Pencil size={14} />
                        修改版本
                      </button>
                      <button
                        className="danger"
                        aria-label={`删除 ${value.name} ${value.version}`}
                        disabled={busy || loading}
                        onClick={() => {
                          setDeleting(value);
                          setDeleteError("");
                        }}
                      >
                        <Trash2 size={14} />
                        删除
                      </button>
                    </div>
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
        {!visiblePackages.length && (
          <p className="empty">
            {loading
              ? "正在读取安装包…"
              : packages.length
                ? "没有符合筛选条件的安装包"
                : "尚未上传客户端安装包"}
          </p>
        )}
        {!!message && <p role="status">{message}</p>}
        <p className="footnote">
          当前版和历史版都可分享给他人免登录下载。删除安装包后，对应链接失效。
        </p>
      </section>
      <section className="card agent-installer">
        <h2>上传并发布客户端</h2>
        <p className="muted">
          按产品和平台发布。客户端从所连接的 Relay 检查更新；桌面托盘、Android
          设置按钮显示红点，升级后清除。
        </p>
        <label>
          发布目标
          <select
            aria-label="客户端发布目标"
            value={target}
            disabled={busy}
            onChange={(e) => {
              setTarget(e.target.value as ClientTarget);
              setVersion("");
              setBuild("");
              setNotes("");
              setFile(null);
              setMessage("");
              if (input.current) input.current.value = "";
            }}
          >
            {Object.entries(CLIENT_TARGETS).map(([key, label]) => (
              <option key={key} value={key}>
                {label}
              </option>
            ))}
          </select>
        </label>
        <p>
          {loading
            ? "正在读取…"
            : release
              ? `已发布 ${release.version}${release.buildNumber ? `（构建 ${release.buildNumber}）` : ""} · ${release.name}`
              : "尚未发布此客户端"}
        </p>
        <form
          onSubmit={(e) => {
            e.preventDefault();
            if (task.current || !file) return;
            if (!/^\d+\.\d+\.\d+$/.test(version)) {
              setMessage("版本格式须为 0.2.12");
              return;
            }
            if (
              !file.name.toLowerCase().endsWith(extension) ||
              file.size < 128 ||
              file.size > MAX_CLIENT_RELEASE_BYTES
            ) {
              setMessage(`请选择不超过 512 MiB 的 ${extension} 安装包`);
              return;
            }
            if (
              target === "control-android" &&
              (!/^\d+$/.test(build) || Number(build) < 1 || Number(build) > 2147483647)
            ) {
              setMessage("请填写 APK 实际的 versionCode");
              return;
            }
            const abort = new AbortController();
            task.current = abort;
            setBusy(true);
            setUploading(true);
            setMessage("");
            setProgress(0);
            void api
              .uploadClientRelease(
                target,
                file,
                version,
                target === "control-android" ? Number(build) : 0,
                notes,
                abort.signal,
                (value) => {
                  if (live.current) setProgress(value);
                },
              )
              .then((value) => {
                if (live.current) {
                  setReleases((current) => ({ ...current, [target]: value }));
                  setPackages((current) => [value, ...current]);
                  setMessage("已发布。对应客户端将在下次检查时收到更新提示。");
                  setFile(null);
                  if (input.current) input.current.value = "";
                  return refresh();
                }
              })
              .catch((error) => {
                if (live.current) setMessage(abort.signal.aborted ? "上传已取消" : error.message);
              })
              .finally(() => {
                task.current = null;
                if (live.current) {
                  setBusy(false);
                  setUploading(false);
                }
              });
          }}
        >
          <div className="installer-fields">
            <label>
              客户端版本
              <input
                aria-label="客户端版本"
                value={version}
                onChange={(e) => setVersion(e.target.value)}
                maxLength={80}
                required
                disabled={busy}
              />
            </label>
            {target === "control-android" && (
              <label>
                Android versionCode
                <input
                  aria-label="Android versionCode"
                  type="number"
                  min="1"
                  max="2147483647"
                  required
                  value={build}
                  onChange={(e) => setBuild(e.target.value)}
                  disabled={busy}
                />
              </label>
            )}
            <label
              className="installer-dropzone"
              onDragOver={(event) => { event.preventDefault(); }}
              onDrop={(event) => {
                event.preventDefault();
                if (busy) return;
                if (event.dataTransfer.files.length !== 1) {
                  setMessage("请一次拖入一个安装包。");
                  return;
                }
                if (input.current) input.current.value = "";
                selectFile(event.dataTransfer.files[0] ?? null);
              }}
            >
              安装包
              <input
                aria-label="客户端安装包"
                ref={input}
                type="file"
                accept={extension}
                onChange={(e) => selectFile(e.target.files?.[0] ?? null)}
                disabled={busy}
              />
              <span className="footnote">可拖入安装包；文件名含明确版本号时自动填入，可手动修改。</span>
              {file && <span className="package-filename">已选择：{file.name}</span>}
            </label>
          </div>
          <label>
            更新说明
            <textarea
              aria-label="客户端更新说明"
              value={notes}
              maxLength={2000}
              onChange={(e) => setNotes(e.target.value)}
              disabled={busy}
            />
          </label>
          <div className="actions">
            <button className="primary" disabled={busy || loading || !file}>
              {uploading ? `上传中 ${Math.floor(progress * 100)}%` : "上传并发布客户端"}
            </button>
            {uploading ? (
              <button type="button" onClick={() => task.current?.abort()}>
                取消上传
              </button>
            ) : (
              <button type="button" disabled={busy || loading} onClick={() => void refresh()}>
                刷新
              </button>
            )}
          </div>
          {uploading && <progress max={1} value={progress} />}
        </form>
        <p className="footnote">
          文件名版本仅用于自动填写，请核对安装包实际版本；Android 沿用原应用 ID 和签名，并填写实际 versionCode。
        </p>
      </section>
      {manualLink && (
        <Modal title="下载链接" close={() => setManualLink("")}>
          <p>浏览器未允许自动复制。请点击链接输入框后手动复制。</p>
          <input
            aria-label="下载链接"
            readOnly
            value={manualLink}
            onFocus={(event) => event.currentTarget.select()}
          />
        </Modal>
      )}
      {editing && (
        <Modal
          title="修改版本信息"
          close={() => {
            if (!busy) setEditing(null);
          }}
        >
          <p className="package-delete-name">
            {CLIENT_TARGETS[editing.target]} · {editing.name}
          </p>
          <p className="muted">
            请填写安装包内的实际版本。保存后无需重新上传；安装包内容、签名及当前发布状态保持不变。
          </p>
          <form
            onSubmit={(event) => {
              event.preventDefault();
              void saveVersion();
            }}
          >
            <label>
              客户端版本
              <input
                aria-label="修改客户端版本"
                value={editVersion}
                maxLength={80}
                disabled={busy}
                onChange={(event) => setEditVersion(event.target.value)}
              />
            </label>
            {editing.target === "control-android" && (
              <label>
                Android versionCode
                <input
                  aria-label="修改 Android versionCode"
                  inputMode="numeric"
                  value={editBuild}
                  disabled={busy}
                  onChange={(event) => setEditBuild(event.target.value)}
                />
              </label>
            )}
            {editError && (
              <p role="alert" className="error">
                {editError}
              </p>
            )}
            <div className="actions">
              <button type="button" disabled={busy} onClick={() => setEditing(null)}>
                取消
              </button>
              <button className="primary" disabled={busy}>
                {busy ? "正在保存…" : "保存版本信息"}
              </button>
            </div>
          </form>
        </Modal>
      )}
      {deleting && (
        <Modal
          title={isCurrent(deleting) ? "删除当前发布版本？" : "删除历史安装包？"}
          close={() => {
            if (!busy) setDeleting(null);
          }}
        >
          <p className="package-delete-name">
            {CLIENT_TARGETS[deleting.target]} · {deleting.version}
            <br />
            {deleting.name}
          </p>
          <p>将永久删除服务器上的安装包，释放 {formatSize(deleting.size)}，此操作无法撤销。</p>
          {isCurrent(deleting) ? (
            <p className="update-warning">
              此版本正在发布。删除后，该平台将不再提供更新或下载，不会自动回退到历史版本。已安装的客户端可继续使用。
            </p>
          ) : (
            <p className="muted">当前发布版本和已安装的客户端可继续使用。</p>
          )}
          {deleteError && (
            <p role="alert" className="error">
              {deleteError}
            </p>
          )}
          <div className="actions">
            <button disabled={busy} onClick={() => setDeleting(null)}>
              取消
            </button>
            <button className="danger" disabled={busy} onClick={() => void remove()}>
              {busy ? "正在删除…" : "确认删除"}
            </button>
          </div>
        </Modal>
      )}
    </>
  );
}
