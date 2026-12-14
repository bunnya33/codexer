import { useEffect, useRef, useState } from 'react';
import { Animated, Easing, FlatList, Platform, Pressable, Text, TextInput, View } from 'react-native';
import { ArrowLeftRight, FolderClosed, FolderOpen, FolderPlus, MoreHorizontal, RefreshCw, Search, Settings2, X } from 'lucide-react-native';
import { ProjectTransfers } from './project-transfers';
import type { DirectoryProject, DirectoryRow, DirectoryThread } from '../../../packages/client-shared/src/directory';
import type { RelayView } from './relay';
import { directoryThreadHeight, useTheme } from './styles';
import { DevicePicker } from './device-picker';
import { DrawerSwipeBlock } from './drawer-swipe-block';
import { TaskStatusDot } from './task-status-dot';
import { RunningTaskCount } from './running-task-count';
import { appDisplayName } from './branding';
import { DownloadLibraryButton } from './download-library';
import { devicesActivityStatus } from '../../../packages/client-shared/src/device-activity';
import { FrogStatusIcon } from './frog-status-icon';
type Props = { activity?: React.ReactElement; visible?:boolean; updateAvailable?:boolean; view: RelayView; deviceId: string; threadId: string; rows: DirectoryRow[]; search: string; wide: boolean; managing: boolean; paddingTop: number; paddingBottom: number; setSearch: (value: string) => void; selectDevice: (id: string) => void; selectThread: (id: string) => void; toggleProject: (id: string) => void; createProject: () => void; projectActions: (project: { id: string; name: string }) => void; threadActions: (thread: { id: string; title: string }) => void; close: () => void; settings: () => void; refresh: () => void };

function ThreadRow({item, props, showActivity = true}: {item: DirectoryThread; props: Props; showActivity?: boolean}) {
  const { c, s } = useTheme();
  const selected = props.threadId === item.id;
  return <View testID={`directory-thread-${item.id}`} style={[s.threadRow, item.nested && s.threadNested, selected && s.threadRowSelected, item.active && s.threadRowRunning, item.active && selected && s.threadRowRunningSelected]}>
    <Pressable accessibilityRole="button" onPress={() => props.selectThread(item.id)} onLongPress={() => props.threadActions(item)} delayLongPress={450} style={s.threadSelect}>{item.active && showActivity && <TaskStatusDot running label={`正在运行：${item.title}`} />}<Text numberOfLines={1} style={s.threadName}>{item.title}</Text></Pressable>
    {['web', 'windows', 'macos'].includes(Platform.OS) && <Pressable accessibilityRole="button" accessibilityLabel={`管理会话 ${item.title}`} onPress={() => props.threadActions(item)} style={s.projectAction}><MoreHorizontal size={16} color={c.muted} /></Pressable>}
  </View>;
}

function ProjectRow({project, props}: {project: DirectoryProject; props: Props}) {
  const { c, s } = useTheme();
  const bodyHeight = Math.max(1, project.threads.length) * directoryThreadHeight;
  const height = useRef(new Animated.Value(project.expanded ? bodyHeight : 0)).current;
  const [mounted, setMounted] = useState(project.expanded);
  useEffect(() => {
    if (project.expanded) setMounted(true);
    const animation = Animated.timing(height, {toValue: project.expanded ? bodyHeight : 0, duration: 240, easing: Easing.inOut(Easing.cubic), useNativeDriver: false});
    animation.start(({finished}) => { if (finished && !project.expanded) setMounted(false); });
    return () => animation.stop();
  }, [project.expanded, bodyHeight, height]);
  const FolderIcon = project.expanded ? FolderOpen : FolderClosed;
  return <View testID={`directory-project-${project.id}`}>
    <View testID={`directory-project-heading-${project.id}`} style={[s.project, project.active && s.projectRunning]}>
      <Pressable accessibilityRole="button" aria-expanded={project.expanded} accessibilityLabel={`${project.expanded ? '收起' : '展开'}项目 ${project.name}`} onPress={() => props.toggleProject(project.id)} style={({pressed}) => [s.projectToggle, pressed && s.pressed]}>
        <FolderIcon size={16} strokeWidth={1.6} color={c.muted} />{project.active && !project.expanded && <RunningTaskCount count={project.runningCount ?? 1} label={`项目 ${project.name} 有会话正在运行`} />}<Text style={s.projectName} numberOfLines={1}>{project.name}</Text>
      </Pressable>
      {project.id !== 'unassigned' && <Pressable accessibilityRole="button" accessibilityLabel={`管理项目 ${project.name}`} disabled={props.managing} onPress={() => props.projectActions(project)} style={({pressed}) => [s.projectAction, pressed && s.pressed, props.managing && s.disabled]}><MoreHorizontal size={16} strokeWidth={1.6} color={c.muted} /></Pressable>}
    </View>
    {mounted && <Animated.View testID={`directory-threads-${project.id}`} pointerEvents={project.expanded ? 'auto' : 'none'} aria-hidden={!project.expanded} accessibilityElementsHidden={!project.expanded} importantForAccessibility={project.expanded ? 'auto' : 'no-hide-descendants'} style={[s.projectBody, {height}]}>
      {project.threads.length ? <FlatList data={project.threads} keyExtractor={item => item.id} scrollEnabled={false} initialNumToRender={12} windowSize={5} getItemLayout={(_data, index) => ({length: directoryThreadHeight, offset: directoryThreadHeight * index, index})} style={[s.projectThreads, {height: bodyHeight}]} renderItem={({item}) => <ThreadRow item={item} props={props} showActivity={project.expanded} />} /> : <View style={s.projectEmpty}><Text style={s.projectEmptyText}>暂无聊天</Text></View>}
    </Animated.View>}
  </View>;
}

export function Directory(props: Props) {
  const { c, s } = useTheme();
  const [transfersOpen, setTransfersOpen] = useState(false);
  const { view, deviceId, rows, wide } = props;
  return <View style={[s.drawer, wide && s.sidebar, { paddingTop: props.paddingTop, paddingBottom: props.paddingBottom }]}>
    <View style={s.drawerHeader}><View style={s.drawerBrand}>{['ios', 'android'].includes(Platform.OS) && <FrogStatusIcon status={devicesActivityStatus(view.devices, view.snapshots)} />}<Text style={s.brand}>{appDisplayName}</Text></View>{!wide && <Pressable accessibilityRole="button" accessibilityLabel="关闭会话列表" onPress={props.close} style={s.iconButton}><X size={20} color={c.text} /></Pressable>}</View>
    <DrawerSwipeBlock><DevicePicker visible={props.visible ?? true} connected={view.phase === 'connected'} resourceScope={JSON.stringify([view.url, view.userId])} devices={view.devices} snapshots={view.snapshots} deviceId={deviceId} selectDevice={props.selectDevice} /></DrawerSwipeBlock>
    <DrawerSwipeBlock style={s.search}><Search size={17} color={c.muted} /><TextInput accessibilityLabel="搜索会话" style={s.searchInput} value={props.search} onChangeText={props.setSearch} placeholder="搜索会话" placeholderTextColor={c.muted} /></DrawerSwipeBlock>
    <FlatList ListHeaderComponent={props.activity} data={rows} keyExtractor={row => `${row.type}:${row.id}`} style={s.list} contentContainerStyle={s.listContent} renderItem={({item}) => item.type === 'section' ? <View style={s.directorySectionRow}><Text style={s.directorySectionTitle}>{item.title}</Text>{item.id === 'projects' && <Pressable accessibilityRole="button" accessibilityLabel="新建项目" disabled={props.managing || !deviceId} onPress={props.createProject} style={[s.iconButton, (props.managing || !deviceId) && s.disabled]}><FolderPlus size={18} color={c.muted}/></Pressable>}</View> : item.type === 'project' ? <ProjectRow project={item} props={props} /> : <ThreadRow item={item} props={props} />} ListEmptyComponent={<Text style={s.empty}>{view.catalogs[deviceId] ? '没有匹配的会话' : '正在读取项目与会话'}</Text>} />
    <View style={s.drawerFooter}><View testID="directory-footer-actions" style={s.drawerFooterActions}><DownloadLibraryButton compact /><Pressable accessibilityRole="button" accessibilityLabel="刷新设备" onPress={props.refresh} style={s.iconButton}><RefreshCw size={19} color={c.text} /></Pressable><Pressable accessibilityRole="button" accessibilityLabel="项目传输" onPress={() => setTransfersOpen(true)} style={s.iconButton}><ArrowLeftRight size={19} color={c.text}/></Pressable></View><Pressable accessibilityRole="button" accessibilityLabel="连接设置" onPress={props.settings} style={s.iconButton}><Settings2 size={19} color={c.text} />{props.updateAvailable&&<View accessibilityLabel="控制端有新版本" style={{position:'absolute',right:7,top:6,width:8,height:8,borderRadius:4,backgroundColor:'#eb373a'}}/>}</Pressable></View>
    {transfersOpen && <ProjectTransfers key={JSON.stringify([view.url, view.userId])} close={() => setTransfersOpen(false)}/>}
  </View>;
}
