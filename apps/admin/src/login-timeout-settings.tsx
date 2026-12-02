import { useEffect, useState } from 'react';
import { Clock3 } from 'lucide-react';
import { DEFAULT_IDLE_TIMEOUT_MINUTES, MAX_IDLE_TIMEOUT_MINUTES } from '../../../packages/shared/src/session-policy';

const minutesPerDay = 24 * 60;
const maxDays = MAX_IDLE_TIMEOUT_MINUTES / minutesPerDay;

export function LoginTimeoutSettings({ minutes, busy, save }: {
  minutes: number | null;
  busy: boolean;
  save: (minutes: number) => Promise<void>;
}) {
  const [duration, setDuration] = useState(String(DEFAULT_IDLE_TIMEOUT_MINUTES / minutesPerDay));
  const [unit, setUnit] = useState(minutesPerDay);
  const [never, setNever] = useState(false);
  const [error, setError] = useState('');
  const disabled = minutes === null || busy;

  useEffect(() => {
    if (minutes === null) return;
    setNever(minutes === 0);
    setError('');
    if (minutes > 0) {
      const savedUnit = minutes % minutesPerDay === 0 ? minutesPerDay : minutes % 60 === 0 ? 60 : 1;
      setUnit(savedUnit);
      setDuration(String(minutes / savedUnit));
    }
  }, [minutes]);

  return <form className="card login-settings" aria-label="登录超时设置" onSubmit={event => {
    event.preventDefault();
    if (disabled) return;
    const value = never ? 0 : Number(duration) * unit;
    if (!never && (!Number.isInteger(Number(duration)) || value < 1 || value > MAX_IDLE_TIMEOUT_MINUTES)) {
      setError(`登录超时须为 1 分钟至 ${maxDays} 天，或选择永不过期。`);
      return;
    }
    setError('');
    void save(value);
  }}>
    <h2><Clock3 size={20}/>登录超时</h2>
    <p className="muted">适用于控制端和管理后台。按时长过期时，从最后一次前台续期开始计算。</p>
    <div className="timeout-fields">
      <label>到期方式<select aria-label="登录到期方式" value={never ? 'never' : 'duration'} disabled={disabled} onChange={event => {
        setNever(event.target.value === 'never');
        setError('');
      }}>
        <option value="duration">按时长过期</option>
        <option value="never">永不过期</option>
      </select></label>
      {!never && <>
        <label>超时时长<input type="number" min={1} max={MAX_IDLE_TIMEOUT_MINUTES / unit} step={1} value={duration} disabled={disabled} required onChange={event => setDuration(event.target.value)}/></label>
        <label>单位<select value={unit} disabled={disabled} onChange={event => setUnit(Number(event.target.value))}>
          <option value={1}>分钟</option><option value={60}>小时</option><option value={minutesPerDay}>天</option>
        </select></label>
      </>}
      <button className="primary" disabled={disabled}>保存设置</button>
    </div>
    {error && <p className="error" role="alert">{error}</p>}
    <p className="footnote">默认 7 天，可设置 1 分钟至 {maxDays} 天或永不过期。保存后调整仍有效的登录。退出登录、重置密码或禁用账号仍会使登录失效。</p>
  </form>;
}
