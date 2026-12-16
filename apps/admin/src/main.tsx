import { useEffect, useState } from 'react';
import { createRoot } from 'react-dom/client';
import { Activity, ArrowRight, Check, ChevronRight, Coins, Download, ExternalLink, LayoutDashboard, LogOut, Menu, Monitor, RefreshCw, Search, Settings, ShieldCheck, UserRoundPlus, Users, X } from 'lucide-react';
import { newerVersion, nextGitAction, nextReleaseAction, updateRunning } from '../../../packages/shared/src/server-update';
import * as api from './api';
import { AgentSessionSettings } from './agent-session-settings';
import { LoginTimeoutSettings } from './login-timeout-settings';
import { AgentSyncSettings } from './agent-sync-settings';
import { PreviewSettings } from './preview-settings';
import { ModelPricingPanel } from './model-pricing';
import type { Account, Role, UpdateAction, VersionInfo } from './api';
import './style.css';
import {ClientUpdates} from './mobile-ota-releases';
import { Modal } from './modal';
import { ServerResourcesPanel } from './server-resources';
import { ServerLogsPanel } from './server-logs';
import { ServerUpdateUpload } from './server-update-upload';
import {PublishingPanel, PublishingApproval} from './publishing';

type Page = 'overview' | 'users' | 'admins' | 'clients' | 'logs' | 'publishing' | 'pricing' | 'settings';
const pages = [
  {id:'overview' as const, title:'仪表盘', subtitle:'系统概览与服务状态', icon:LayoutDashboard},
  {id:'users' as const, title:'控制端账号', subtitle:'管理 Web、App 与 PC Agent 的登录账号', icon:Users},
  {id:'admins' as const, title:'后台管理员', subtitle:'独立管理后台访问权限', icon:ShieldCheck},
  {id:'clients' as const, title:'客户端更新', subtitle:'管理安装包和手机热更新', icon:Download},
  {id:'logs' as const, title:'服务器日志', subtitle:'设备连接、协议拒绝与异常诊断', icon:Activity},
  {id:'publishing' as const, title:'发布授权', subtitle:'授权发布工具与审计记录', icon:ShieldCheck},
  {id:'pricing' as const, title:'模型费率', subtitle:'管理控制端的 Token 费用估算', icon:Coins},
  {id:'settings' as const, title:'系统设置', subtitle:'登录策略与服务器更新', icon:Settings},
];
const phases: Record<string,string> = {queued:'已加入更新队列，更新服务将在约 30 秒内开始',fetching:'正在拉取指定 tag…',fetched:'代码已拉取，等待确认构建',building:'正在服务器构建 Relay、Web 和 Admin…',built:'构建完成，等待确认重启',downloading:'正在下载服务器更新包…',verifying:'正在校验更新包…',installing:'正在准备新服务器程序…',restarting:'正在重启服务器，连接将短暂中断…',succeeded:'服务器更新完成',failed:'更新失败，请检查更新服务日志','rolled-back':'更新未通过检查，已恢复之前的版本'};
const warnings: Record<string,string> = {'no-published-release':'GitHub 暂无可安装的服务器 Release','release-assets-missing':'最新 Release 缺少服务器包或校验文件','github-rate-limited':'GitHub 请求额度已用完，请稍后重试','no-stable-tags':'仓库暂无 vX.Y.Z 稳定 tag','tag-check-failed':'GitHub tag 检查失败，请重试'};
const running = (v: VersionInfo | null) => Boolean(v?.uploading) || updateRunning(v?.job);

function VersionPopover({version, checking, busy, close, check, update, tag, setTag}: {version: VersionInfo | null; checking: boolean; busy: boolean; close: () => void; check: () => void; update: () => void; tag:string; setTag:(tag:string)=>void}) {
  const git = version?.method === 'git' && !(version.job?.source==='upload' && nextReleaseAction(version.job)==='restart'), action = git ? nextGitAction(version?.job,tag) : nextReleaseAction(version?.job);
  const available = version?.tags.filter(item => newerVersion(item.version,version.currentVersion)) ?? [];
  useEffect(() => {const key=(e: KeyboardEvent) => {if(e.key==='Escape') close();};document.addEventListener('keydown',key);return () => document.removeEventListener('keydown',key);},[close]);
  return <><button className="popover-scrim" aria-label="关闭版本信息" onClick={close}/><section className="version-popover" role="dialog" aria-label="服务器版本"><div className="popover-head"><span>当前版本</span><button className="icon-button" aria-label="重新检查更新" disabled={checking || running(version)} onClick={check}><RefreshCw size={19} className={checking?'spinning':''}/></button></div><div className="version-body"><strong className="large-version">v{version?.currentVersion || '…'}</strong><p className="muted">最新版本：{version?.latestVersion?'v'+version.latestVersion:'暂未获取'}</p>
    {version?.hasUpdate && <div className="update-callout"><span><Download size={23}/></span><div><strong>有新版本可用！</strong><p>v{version.latestVersion}</p></div></div>}
    {!version?.hasUpdate && !version?.warning && version && <div className="up-to-date"><Check size={18}/>已是最新版本</div>}
    {version?.warning && <p className="update-warning" role="status">{warnings[version.warning] || '检查更新失败，请重试。之前的版本信息仅供参考。'}</p>}
    {version?.job && <p className={'job-status '+(['failed','rolled-back'].includes(version.job.phase)?'error':'')} role="status">{version.job.tag} · {version.job.phase==='built' && version.job.method!=='git'?'更新包已准备好，等待确认重启':phases[version.job.phase]}{version.job.code && <small>错误代码：{version.job.code}</small>}</p>}
    {git && <><label className="tag-field">目标 tag<select aria-label="目标 tag" value={tag} disabled={busy || running(version)} onChange={event => setTag(event.target.value)}><option value="">选择稳定版本</option>{available.map(item => <option key={item.tag} value={item.tag}>{item.tag}</option>)}{tag && !available.some(item => item.tag === tag) && <option value={tag}>{tag}</option>}</select></label><ol className="update-steps" aria-label="Git 更新步骤"><li className={action==='update'?'current':''}>1 拉取</li><li className={action==='build'?'current':''}>2 构建</li><li className={action==='restart'?'current':''}>3 重启</li></ol><p className="muted">拉取与构建不会中断服务；构建、重启分别确认。</p></>}
    {(version?.hasUpdate || git && tag || action==='restart') && <button className="primary update-now" disabled={busy || checking || running(version) || !version?.supported || git && (!version.gitSupported || !tag) || Boolean(version?.warning) && action==='update'} onClick={update}><Download size={19}/>{running(version)?'正在处理…':action==='restart'?'立即重启':git?{update:'更新',build:'构建',restart:'立即重启'}[action]:'立即更新'}</button>}
    {!git && <p className="muted">更新先准备服务器包，完成后需手动确认重启。</p>}
    {git && !version?.gitSupported && <p className="update-warning">请运行新版安装器，启用 Git 构建更新服务。</p>}
    {version && !version.supported && <p className="muted">此部署需通过安装器或 Docker 在服务器上更新。</p>}
    {version?.release && <a className="changelog-link" href={version.release.url} target="_blank" rel="noreferrer">查看更新日志<ExternalLink size={14}/></a>}
    {version?.release?.notes && <details className="release-notes"><summary>发布说明</summary><pre>{version.release.notes}</pre></details>}
    <p className="check-time">{checking?'正在检查…':version?.checkedAt?'上次检查 '+new Date(version.checkedAt).toLocaleTimeString('zh-CN'):'等待版本检查'}</p></div></section></>;
}
function App() {
  const [publishCode,setPublishCode]=useState(()=>new URLSearchParams(window.location.search).get('publish')||'');
  const closePublishing=()=>{setPublishCode('');const url=new URL(window.location.href);url.searchParams.delete('publish');window.history.replaceState(null,'',url);};
  const [loggedIn,setLoggedIn]=useState(false), [restoring,setRestoring]=useState(true);
  const [username,setUsername]=useState(''), [password,setPassword]=useState('');
  const [page,setPage]=useState<Page>('overview'), [sidebar,setSidebar]=useState(false), [search,setSearch]=useState('');
  const [accounts,setAccounts]=useState<Account[]>([]), [admins,setAdmins]=useState<Account[]>([]), [currentId,setCurrentId]=useState('');
  const [stats,setStats]=useState<api.Overview | null>(null), [version,setVersion]=useState<VersionInfo | null>(null);
  const [busy,setBusy]=useState(false), [notice,setNotice]=useState(''), [versionOpen,setVersionOpen]=useState(false), [checking,setChecking]=useState(false), [updateConfirm,setUpdateConfirm]=useState<{tag:string;action:UpdateAction;jobId?:string;git:boolean} | null>(null), [updateTag,setUpdateTag]=useState('');
  useEffect(() => {
    if (version?.method !== 'git') {setUpdateTag('');return;}
    const tags = version.tags.filter(item => newerVersion(item.version,version.currentVersion));
    const preparedTag = version.job?.method==='git' && nextGitAction(version.job,version.job.tag)!=='update' ? version.job.tag : '';
    setUpdateTag(current => current && (tags.some(item => item.tag===current) || current===preparedTag) ? current : preparedTag || tags[0]?.tag || '');
  },[version?.method,version?.latestVersion,version?.job?.id]);
  const [editing,setEditing]=useState<{account: Account | null; role: Role} | null>(null), [newName,setNewName]=useState(''), [newPassword,setNewPassword]=useState('');
  const [statusTarget,setStatusTarget]=useState<Account | null>(null);
  const enabling = statusTarget?.revoked_at != null;
  const [savedMinutes,setSavedMinutes]=useState<number | null>(null);
  const [savedAgentDays,setSavedAgentDays]=useState(7);
  const refresh = async () => {const [users,administrators,overview]=await Promise.all([api.listAccounts(),api.listAdmins(),api.overview()]);setAccounts(users);setAdmins(administrators.users);setCurrentId(administrators.currentUserId);setStats(overview);};
  const loadSettings = async () => {const settings=await api.authSettings();setSavedMinutes(settings.idleTimeoutMinutes);setSavedAgentDays(settings.agentSessionDays);};
  const checkVersion = async (force=false) => {setChecking(true);try{setVersion(await api.versionInfo(force));}catch(error){setNotice(error instanceof Error?error.message:'检查更新失败');if(error instanceof api.ApiError && error.status===401) setLoggedIn(false);}finally{setChecking(false);}};
  useEffect(() => {
    let cancelled=false, timer: ReturnType<typeof setTimeout>;
    const restore=async () => {try{const valid=await api.restore();if(cancelled) return;if(valid){if(document.visibilityState==='visible') await api.touchLogin();await Promise.all([refresh(),loadSettings()]);}if(!cancelled){setLoggedIn(valid);setNotice('');setRestoring(false);}}catch(error){if(cancelled) return;if(error instanceof api.ApiError && error.status===401 || !api.hasSession()){setLoggedIn(false);setRestoring(false);}else{setNotice('网络暂不可用，正在恢复登录…');timer=setTimeout(() => void restore(),3000);}}};
    void restore();return () => {cancelled=true;clearTimeout(timer);};
  },[]);
  useEffect(() => {
    if(!loggedIn) return;void checkVersion();
    const active=async () => {try{if(document.visibilityState!=='visible') return;await api.touchLogin();await refresh();}catch(error){if(error instanceof api.ApiError && error.status===401) setLoggedIn(false);}};
    const changed=() => {if(document.visibilityState==='visible'){void active();void checkVersion();}else void api.touchLogin().catch(() => undefined);};
    const leaving=() => {void api.touchLogin().catch(() => undefined);};
    document.addEventListener('visibilitychange',changed);window.addEventListener('pageshow',changed);window.addEventListener('pagehide',leaving);
    const timer=setInterval(() => void active(),30000), versionTimer=setInterval(() => {if(document.visibilityState==='visible') void checkVersion();},20*60000);
    return () => {clearInterval(timer);clearInterval(versionTimer);document.removeEventListener('visibilitychange',changed);window.removeEventListener('pageshow',changed);window.removeEventListener('pagehide',leaving);};
  },[loggedIn]);
  useEffect(() => {if(!running(version) || !loggedIn) return;const timer=setInterval(() => {void api.versionInfo().then(setVersion).catch(() => undefined);},2500);return () => clearInterval(timer);},[version?.job?.phase,loggedIn]);
  const run=async (action: () => Promise<void>) => {if(busy) return;setBusy(true);setNotice('');try{await action();}catch(error){setNotice(error instanceof Error?error.message:'操作失败');if(error instanceof api.ApiError && error.status===401) setLoggedIn(false);}finally{setBusy(false);}};
  const navigate=(id: Page) => {setPage(id);setSidebar(false);setSearch('');setNotice('');};
  const openCreate=(role: Role) => {setEditing({account:null,role});setNewName('');setNewPassword('');setNotice('');};
  const openStatusChange = (account: Account) => {setNotice('');setStatusTarget(account);};
  const confirmStatusChange = async () => {
    if (!statusTarget) return;
    const {id,role,login_enabled} = statusTarget;
    if (enabling) await api.enableAccount(id,role);
    else await api.disableAccount(id,role);
    setStatusTarget(null);
    await refresh();
    setNotice(!enabling ? '账号已禁用。' : login_enabled ? '账号已启用，请重新登录。' : '账号已启用，请先为该账号设置密码。');
  };
  const me=admins.find(a => a.id===currentId), selected=pages.find(p => p.id===page)!;
  const rows=(page==='admins'?admins:accounts).filter(a => a.name.toLowerCase().includes(search.toLowerCase()));
  if(restoring) return <main className="login-shell"><p role="status">{notice || '正在检查登录状态…'}</p></main>;
  if(!loggedIn) return <main className="login-shell"><form className="login-panel" onSubmit={e => {e.preventDefault();const submitted=password;setPassword('');void run(async () => {await api.login(username.trim(),submitted);await Promise.all([refresh(),loadSettings()]);setLoggedIn(true);});}}><div className="brand"><span className="brand-mark"><ShieldCheck size={25}/></span><strong>Codexer</strong></div><h1>管理员登录</h1><p className="muted">使用独立的后台管理员账号登录。</p><label>管理员账号<input autoComplete="username" value={username} onChange={e => setUsername(e.target.value)} required maxLength={100}/></label><label>密码<input type="password" autoComplete="current-password" value={password} onChange={e => setPassword(e.target.value)} required maxLength={128}/></label>{notice && <p className="error" role="alert">{notice}</p>}<button className="primary" disabled={busy || !username.trim() || !password}>{busy?'正在登录…':'登录管理后台'}</button><p className="login-footnote">控制端账号请在 <a href="/">Web 控制端</a> 登录</p></form></main>;
  return <div className="admin-app">
    {sidebar && <button className="sidebar-scrim" aria-label="关闭导航" onClick={() => setSidebar(false)}/>}
    <aside className={'sidebar '+(sidebar?'open':'')}><div className="brand-area"><span className="brand-mark"><ShieldCheck size={27}/></span><div><strong>Codexer</strong><button className={'version-badge '+(version?.warning || !version?'unknown':version.hasUpdate?'available':'current')} aria-label="服务器版本与更新" aria-expanded={versionOpen} onClick={() => {setVersionOpen(!versionOpen);if(!version) void checkVersion();}}>v{version?.currentVersion || '…'}<span className="version-dot"/></button></div></div><nav aria-label="管理导航"><div className="nav-caption">管理控制台</div>{pages.map(p => <button key={p.id} className={page===p.id?'active':''} onClick={() => navigate(p.id)}><p.icon size={20}/>{p.title}{page===p.id && <ChevronRight size={15}/>}</button>)}</nav><div className="sidebar-bottom"><span className="tiny-dot"/>Relay &amp; Web<span className="muted">统一服务</span></div></aside>
    <div className="workspace"><header className="topbar"><button className="icon-button mobile-menu" aria-label="打开导航" onClick={() => setSidebar(true)}><Menu size={22}/></button><div className="topbar-title"><h1>{selected.title==='仪表盘'?'管理控制台':selected.title}</h1><span className="muted">{selected.subtitle}</span></div><div className="admin-profile"><span className="avatar">{(me?.name || 'A').slice(0,2).toUpperCase()}</span><div><strong>{me?.name || '管理员'}</strong><span className="muted">后台管理员</span></div><button className="icon-button" aria-label="退出登录" title="退出登录" disabled={busy} onClick={() => void run(async () => {await api.logout();setLoggedIn(false);setVersion(null);setAccounts([]);})}><LogOut size={18}/></button></div></header>
    <main className="content">{notice && <div className="notice" role="status">{notice}<button className="icon-button" aria-label="关闭提示" onClick={() => setNotice('')}><X size={16}/></button></div>}{running(version) && <div className="notice updating" role="status"><RefreshCw size={17} className="spinning"/>{phases[version!.job!.phase]}</div>}
    {page==='overview' && <><ServerResourcesPanel onUnauthorized={() => setLoggedIn(false)}/><div className="stats-grid">{[
      {label:'控制端账号',value:stats?.users,detail:`${stats?.enabledUsers ?? '—'} 个启用`,icon:Users,color:'blue'},
      {label:'后台管理员',value:stats?.admins,detail:`${stats?.enabledAdmins ?? '—'} 个启用`,icon:ShieldCheck,color:'purple'},
      {label:'在线 PC',value:stats?.onlineDevices,detail:'当前连接的 PC Agent',icon:Monitor,color:'green'},
      {label:'在线控制连接',value:stats?.onlineClients,detail:'当前 WebSocket 连接',icon:Activity,color:'amber'},
    ].map(item => <article className="stat-card" key={item.label}><span className={'stat-icon '+item.color}><item.icon size={24}/></span><div><span className="muted">{item.label}</span><strong>{item.value ?? '—'}</strong><small>{item.detail}</small></div></article>)}</div><section className="card"><h2>快捷操作</h2><div className="quick-grid">{[
      {page:'users' as const,title:'控制端账号管理',text:'创建账号，连接自己的设备',icon:UserRoundPlus,color:'blue'},
      {page:'admins' as const,title:'后台访问权限',text:'管理员与控制端独立登录',icon:ShieldCheck,color:'purple'},
      {page:'settings' as const,title:'检查服务器更新',text:'选择 Release 包或 Git tag 更新统一服务',icon:Download,color:'green'},
    ].map(item => <button key={item.page} onClick={() => {navigate(item.page);if(item.page==='settings') setVersionOpen(true);}}><span className={'stat-icon '+item.color}><item.icon size={22}/></span><div><strong>{item.title}</strong><span className="muted">{item.text}</span></div><ArrowRight size={18}/></button>)}</div></section><div className="details-grid"><section className="card"><h2>服务状态</h2><dl><div><dt>Relay 服务</dt><dd className="positive"><span className="tiny-dot"/>运行中</dd></div><div><dt>当前版本</dt><dd>v{version?.currentVersion || '…'}</dd></div><div><dt>运行时长</dt><dd>{stats?`${Math.floor(stats.uptime/3600)} 小时 ${Math.floor(stats.uptime/60)%60} 分钟`:'—'}</dd></div><div><dt>服务器更新方式</dt><dd>{version?.supported?version.method==='git'?'Git tag · 服务器构建':'Release 包更新':'外部部署更新'}</dd></div></dl></section><section className="card"><h2>登录与权限</h2><dl><div><dt>离线登录保留时长</dt><dd>{savedMinutes===null?'—':savedMinutes===0?'永不过期':savedMinutes%1440===0?`${savedMinutes/1440} 天`:`${savedMinutes} 分钟`}</dd></div><div><dt>PC Agent 登录有效期</dt><dd>{savedAgentDays===0?'永不过期':`${savedAgentDays} 天`}</dd></div><div><dt>后台管理员</dt><dd>仅管理账号与服务器</dd></div><div><dt>控制端账号</dt><dd>仅访问自己的 PC</dd></div><div><dt>无人值守更新</dt><dd>{version?.autoInstall?'已开启':'已关闭'}</dd></div></dl></section></div></>}
    {(page==='users' || page==='admins') && <><div className="page-head"><div><h2>{page==='admins'?'后台管理员':'控制端账号'}</h2><p className="muted">{page==='admins'?'后台管理员不能登录控制端或 PC Agent。同名控制端账号拥有独立密码。':'这些账号用于 Web、App 和 PC Agent，无法登录管理后台。'}</p></div><div className="actions"><button disabled={busy} onClick={() => void run(refresh)}><RefreshCw size={16}/>刷新</button><button className="primary" onClick={() => openCreate(page==='admins'?'admin':'user')}><UserRoundPlus size={17}/>{page==='admins'?'添加管理员':'创建账号'}</button></div></div><section className="card account-card"><div className="table-toolbar"><span>{page==='admins'?admins.length:accounts.length} 个账号</span><label className="search"><Search size={16}/><input aria-label="搜索账号" placeholder="搜索账号名称" value={search} onChange={e => setSearch(e.target.value)}/></label></div><div className="table-scroll"><table><thead><tr><th>账号名称</th><th>账号类型</th><th>状态</th><th>创建时间</th><th className="align-right">操作</th></tr></thead><tbody>{rows.map(account => <tr key={account.id}><td><strong>{account.name}</strong>{account.id===currentId && <span className="self-label">当前账号</span>}</td><td className="muted">{account.role==='admin'?'后台管理员':'控制端账号'}</td><td><span className={'badge '+(account.revoked_at!=null?'disabled':'')}>{account.revoked_at!=null?'已禁用':account.login_enabled?'启用':'待设置密码'}</span></td><td className="muted">{new Date(Number(account.created_at)).toLocaleDateString('zh-CN')}</td><td><div className="row-actions">
      {account.revoked_at != null
        ? <button className="primary" disabled={busy} onClick={() => openStatusChange(account)}>启用</button>
        : <>
          <button disabled={busy} onClick={() => {setEditing({account,role:account.role});setNewPassword('');setNotice('');}}>重置密码</button>
          <button className="danger" disabled={busy || account.id===currentId || account.role==='admin' && (stats?.enabledAdmins ?? 0)<=1} onClick={() => openStatusChange(account)}>禁用</button>
        </>}
    </div></td></tr>)}</tbody></table>{!rows.length && <p className="empty">{search?'没有匹配的账号':'暂无账号'}</p>}</div></section><p className="footnote"><ShieldCheck size={15}/>{page==='admins'?'不能禁用当前账号或最后一位有效管理员。重置自己的密码后需要重新登录。':'重置密码或禁用账号会立即撤销所有登录，保留设备和会话数据。'}</p>
    </>}
    {page==='publishing' && <PublishingPanel/>}
    {page==='pricing' && <ModelPricingPanel onUnauthorized={() => setLoggedIn(false)}/>}
    {page==='clients' && <ClientUpdates/>}
    {page==='logs' && <ServerLogsPanel onUnauthorized={()=>setLoggedIn(false)}/>}
    {page==='settings' && <><LoginTimeoutSettings minutes={savedMinutes} busy={busy} save={idleTimeoutMinutes => run(async () => {const settings=await api.saveAuthSettings({idleTimeoutMinutes});setSavedMinutes(settings.idleTimeoutMinutes);setNotice('登录超时已保存，对仍有效的登录立即生效。');})}/><AgentSyncSettings/><PreviewSettings/><AgentSessionSettings days={savedMinutes===null?null:savedAgentDays} busy={busy} save={days => run(async () => {const settings=await api.saveAuthSettings({agentSessionDays:days});setSavedAgentDays(settings.agentSessionDays);setNotice("PC Agent 登录有效期已保存，对仍有效的登录立即生效。");})}/><section className="card update-settings"><h2><Download size={20}/>服务器更新</h2><div className="setting-row"><div><strong>更新方式</strong><p className="muted">Release 使用预构建包；Git 拉取指定 tag，在服务器构建后手动重启。</p></div><select aria-label="更新方式" value={version?.method ?? 'release'} disabled={busy || checking || running(version) || !version?.supported} onChange={event => {const method=event.target.value as 'release' | 'git';void run(async () => {await api.updateSettings({method});await checkVersion(true);setNotice('更新方式已保存。');});}}><option value="release">Release 包更新</option><option value="git" disabled={!version?.gitSupported}>Git tag · 服务器构建</option></select></div>{version?.method==='git' && <p className="footnote">Git 模式不自动构建或重启。请在版本弹窗依次确认“更新 → 构建 → 立即重启”。</p>}<div className="setting-row"><div><strong>自动准备稳定版本</strong><p className="muted">每 6 小时检查 GitHub Release，发现新版本后自动准备 Relay、Web 和 Admin。不会自动重启，需要管理员确认启用。</p></div><label className="switch-label"><input type="checkbox" role="switch" aria-label="自动准备稳定版本" checked={version?.autoInstall ?? false} disabled={busy || running(version) || !version?.supported || version.method==='git'} onChange={e => {const enabled=e.target.checked;void run(async () => {await api.updateSettings(enabled);await checkVersion();setNotice(enabled?'自动准备已开启；版本准备好后仍需手动重启。':'自动准备已关闭。');});}}/><span className="switch"/></label></div><ServerUpdateUpload version={version} busy={busy || running(version)} setBusy={setBusy} onPrepared={job => {setVersion(v => v ? {...v,job} : v);setVersionOpen(true);setNotice('上传已完成，更新器将校验并准备安装；准备好后请确认重启。');}} onUnauthorized={() => setLoggedIn(false)}/><div className="update-summary"><span className="muted">{version?.supported?'更新失败保留原版本；启动检查失败自动回退。':'此部署未启用更新服务。Linux systemd 安装请重新运行新版安装器；Docker 或源码部署请在外部更新。'}</span><button onClick={() => setVersionOpen(true)}>版本与更新<ChevronRight size={16}/></button></div></section></>}
    </main><footer>Codexer 管理控制台<span>Relay · Web · Admin</span></footer></div>
    {publishCode && <PublishingApproval code={publishCode} close={closePublishing}/>}
    {versionOpen && <VersionPopover version={version} checking={checking} busy={busy} close={() => setVersionOpen(false)} check={() => void checkVersion(true)} tag={updateTag} setTag={setUpdateTag} update={() => {const git=version?.method==='git' && !(version.job?.source==='upload' && nextReleaseAction(version.job)==='restart'),action=git?nextGitAction(version?.job,updateTag):nextReleaseAction(version?.job),tag=git?updateTag:action==='restart'?version?.job?.tag:version?.release?.tag;if(tag) setUpdateConfirm({tag,git,action,jobId:version?.job?.id});}}/>}
    {editing && <Modal title={editing.account?`重置 ${editing.account.name} 的密码`:editing.role==='admin'?'添加后台管理员':'创建控制端账号'} close={() => {if(!busy) setEditing(null);}}><form onSubmit={e => {e.preventDefault();const target=editing,secret=newPassword;setNewPassword('');void run(async () => {if(target.account) await api.resetPassword(target.account.id,secret,target.role);else await api.createAccount(newName.trim(),secret,target.role);setEditing(null);if(target.account?.id===currentId){api.clearSession();setLoggedIn(false);return;}await refresh();setNotice(target.account?'密码已重置，旧登录已失效。':'账号已创建。');});}}>{!editing.account && <label>账号名称<input value={newName} onChange={e => setNewName(e.target.value)} required maxLength={100}/></label>}<label>新密码<input type="password" value={newPassword} onChange={e => setNewPassword(e.target.value)} required minLength={12} maxLength={128} autoComplete="new-password"/></label><p className="muted">密码为 12 至 128 个字符。{editing.role==='admin'?'该账号仅能登录管理后台。':'该账号用于控制端和 PC Agent。'}</p>{notice && <p className="error" role="alert">{notice}</p>}<div className="actions"><button type="button" disabled={busy} onClick={() => setEditing(null)}>取消</button><button className="primary" disabled={busy || newPassword.length<12 || !editing.account && !newName.trim()}>保存</button></div></form></Modal>}
    {statusTarget && <Modal title={`${enabling?'启用':'禁用'} ${statusTarget.name}？`} close={() => {if(!busy) setStatusTarget(null);}}>
      <p>{!enabling ? '立即撤销该账号的所有登录，现有数据保留。' : statusTarget.login_enabled
        ? '该账号可以使用原密码重新登录。之前的登录和授权仍然失效。'
        : '启用后还需为该账号设置密码，才能登录。'}</p>
      {notice && <p role="alert" className="error">{notice}</p>}
      <div className="actions">
        <button disabled={busy} onClick={() => setStatusTarget(null)}>取消</button>
        <button className={enabling?'primary':'danger'} disabled={busy} onClick={() => void run(confirmStatusChange)}>{enabling?'确认启用':'确认禁用'}</button>
      </div>
    </Modal>}
    {updateConfirm && <Modal title={updateConfirm.action==='build'?'确认构建？':updateConfirm.action==='restart'?'确认立即重启？':'更新服务器？'} close={() => {if(!busy) setUpdateConfirm(null);}}><p>{updateConfirm.action==='restart'?`立即启用已准备好的 ${updateConfirm.tag} 并重启服务器。连接会短暂中断，客户端随后自动重连。`:updateConfirm.git ? updateConfirm.action==='update'?`拉取 ${updateConfirm.tag} 的源码，完成后等待手动构建。当前服务继续运行。`:updateConfirm.action==='build'?`在服务器构建 ${updateConfirm.tag} 的 Relay、Web 控制端和管理后台。需要访问 npm，并消耗内存和磁盘；构建完成后等待手动重启。`:`立即启用已构建的 ${updateConfirm.tag} 并重启服务器。连接会短暂中断，客户端随后自动重连。`:`先下载并准备 ${updateConfirm.tag}，包括 Relay、Web 控制端和管理后台。当前服务继续运行，准备完成后等待手动重启。`}</p><p className="muted">现有配置和数据保留。启动检查失败会回退程序版本。</p>{notice && <p className="error" role="alert">{notice}</p>}<div className="actions"><button disabled={busy} onClick={() => setUpdateConfirm(null)}>取消</button><button className="primary" disabled={busy || running(version)} onClick={() => {const target=updateConfirm;void run(async () => {const job=await api.updateServer(target.tag,target.action,target.action==='update'?undefined:target.jobId);setVersion(v => v?{...v,job}:v);setUpdateConfirm(null);});}}>{updateConfirm.action==='build'?'确认构建':updateConfirm.action==='restart'?'确认重启':'确认更新'}</button></div></Modal>}
  </div>;
}
createRoot(document.getElementById('root')!).render(<App/>);
