import { useState } from 'react';
import { Pressable, Text, View } from 'react-native';
import { Check, ChevronRight, CircleHelp, ListChecks } from 'lucide-react-native';
import { requestLabel, type SessionActivity } from './session-activity';
import { useTheme } from './styles';
import { TaskStatusDot } from './task-status-dot';

function pendingLabel(row: SessionActivity) {
  return row.pending === 1 && row.requests[0] ? requestLabel(row.requests[0]) : row.pending + ' 项待处理';
}

export function ActivityList({ rows, pending, onSelect }: {
  rows: SessionActivity[]; pending: number; onSelect: (row: SessionActivity) => void;
}) {
  const { c, s } = useTheme();
  const [expanded, setExpanded] = useState(false);
  if (!rows.length) return null;
  return <View testID="device-activity-list">
    <View style={s.directorySectionRow}>
      <Text accessibilityRole="header" style={s.directorySectionTitle}>会话动态</Text>
      {pending > 0 && <Text style={{ color: c.accent, fontSize: 12 }}>{pending} 项待处理</Text>}
    </View>
    {(expanded ? rows : rows.slice(0, 3)).map(row => {
      const waiting = row.state === 'waiting';
      const label = waiting ? pendingLabel(row)
        : row.state === 'running' ? '进行中' : '刚完成';
      return <Pressable key={row.id} accessibilityRole="button" accessibilityLabel={[row.title, row.project, label].join('，')}
        onPress={() => onSelect(row)} style={({ pressed }) => [{ minHeight: 45, paddingHorizontal: 10, flexDirection: 'row', alignItems: 'center', gap: 8 }, pressed && s.pressed]}>
        {waiting ? <CircleHelp size={15} color={c.accent}/> : row.state === 'running'
          ? <TaskStatusDot running label="进行中"/> : <Check size={15} color={c.success}/>}
        <View style={{ flex: 1, minWidth: 0 }}><Text numberOfLines={1} style={s.threadName}>{row.title}</Text>
          <Text numberOfLines={1} style={s.sub}>{row.project}</Text></View>
        <Text style={{ fontSize: 12, color: waiting ? c.accent : c.muted }}>{label}</Text>
      </Pressable>;
    })}
    {rows.length > 3 && <Pressable accessibilityRole="button" onPress={() => setExpanded(!expanded)}
      style={{ minHeight: 32, justifyContent: 'center', paddingHorizontal: 12 }}>
      <Text style={{ color: c.muted, fontSize: 12 }}>{expanded ? '收起会话动态' : '查看全部 ' + rows.length + ' 条'}</Text>
    </Pressable>}
  </View>;
}

export function ActivityBanner({ row, open }: { row: SessionActivity; open: () => void }) {
  const { c, s } = useTheme();
  const message = row.title + ' · ' + pendingLabel(row);
  return <Pressable testID="activity-banner" accessibilityRole="button" accessibilityLabel={message + '，查看'} onPress={open}
    style={({ pressed }) => [{ position: 'absolute', top: 0, left: 0, right: 0, zIndex: 5, flexDirection: 'row', alignItems: 'center', gap: 8, paddingHorizontal: 14, minHeight: 40, backgroundColor: c.soft }, pressed && s.pressed]}>
    <ListChecks size={16} color={c.accent}/><Text numberOfLines={1} accessibilityLiveRegion="polite" style={{ flex: 1, color: c.text }}>{message}</Text>
    <Text style={{ color: c.accent }}>查看</Text><ChevronRight size={14} color={c.muted}/>
  </Pressable>;
}
