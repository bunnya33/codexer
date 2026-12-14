package relay

import (
	"bytes"
	"encoding/json"
	"github.com/gorilla/websocket"
	"maps"
	"net/http"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const messageLimit = 8 * 1024 * 1024
const snapshotChunkThreshold = 128 * 1024

// A bounded writer prevents a slow consumer from retaining an unbounded event history.
type Peer struct {
	s                                        *Server
	ws                                       *websocket.Conn
	mu                                       sync.Mutex
	principal                                *Principal
	devices                                  map[string]bool
	files, previews, projectFiles, resources bool
	previewAssets                            bool
	extendedThreads                          bool
	snapshotChunks                           bool
	projectedDevices                         map[string]bool
	focusByDevice                            map[string]string // guarded by s.mu; absent = full, "" = summaries only
	lastPong                                 atomic.Int64
	queue                                    chan []byte
	done                                     chan struct{}
	once                                     sync.Once
	buffered                                 atomic.Int64
	inbound                                  atomic.Int64
	connectionID                             string
	connectedAt                              int64
	source                                   string
	diagnosticMu                             sync.Mutex
	lastMessage                              logContext
}

func (p *Peer) Principal() *Principal { p.mu.Lock(); defer p.mu.Unlock(); return p.principal }
func (p *Peer) Close(code int, reason string) {
	p.close(code, reason, "server")
}
func (p *Peer) close(code int, reason, initiator string) {
	p.once.Do(func() {
		p.diagnosticMu.Lock()
		entry := serverLogEntry{Level: "info", Category: "connection", Code: closeReason(reason), Source: p.source, CloseCode: code, logContext: p.lastMessage}
		p.diagnosticMu.Unlock()
		entry.Initiator = initiator
		if p.connectedAt > 0 {
			entry.DurationMS = now() - p.connectedAt
		}
		entry.ConnectionID = p.connectionID
		if principal := p.Principal(); principal != nil {
			entry.DeviceID = principal.Device
		}
		if code != 1000 && code != 1001 || reason == "heartbeat-timeout" {
			entry.Level = "warn"
		}
		if code == 1011 {
			entry.Level = "error"
		}
		p.s.logs.add(entry)
		close(p.done)
		if p.ws != nil {
			// Reserved codes describe local observations and must never go on the wire.
			if code != 1005 && code != 1006 && code != 1015 {
				_ = p.ws.WriteControl(websocket.CloseMessage, websocket.FormatCloseMessage(code, reason), time.Now().Add(time.Second))
			}
			_ = p.ws.Close()
		}
	})
}

func (p *Peer) readClosed(e error) {
	code, reason, initiator := 1006, "transport-error", "transport"
	if e == websocket.ErrReadLimit {
		code, reason, initiator = 1009, "payload-too-large", "server"
	} else if closed, ok := e.(*websocket.CloseError); ok && closed.Code != 1006 {
		code, reason, initiator = closed.Code, closeReason(closed.Text), "peer"
		if code == 1000 && reason == "peer-closed" {
			reason = "client-closed"
		}
	}
	p.close(code, reason, initiator)
}

// Prepare once per broadcast variant. A large snapshot is encoded as a batch
// only if at least one subscriber advertised chunk support.
type outboundMessage struct {
	data     []byte
	snapshot M
	batch    []byte
}

func prepareMessage(v any) outboundMessage {
	m := outboundMessage{data: []byte(js(v))}
	if msg, ok := v.(M); ok && len(m.data) > snapshotChunkThreshold && msg["type"] == "device.snapshot" {
		m.snapshot = obj(msg["snapshot"])
	}
	return m
}

// Internal NDJSON keeps all parts in one queue slot. The single writer emits
// each line as a separate WebSocket message, without interleaving later events.
func encodeSnapshotBatch(snapshot M, size int) []byte {
	var buf bytes.Buffer
	threads := obj(snapshot["threads"])
	buf.Grow(size + (len(threads)+2)*256)
	encoder := json.NewEncoder(&buf)
	encoder.SetEscapeHTML(false)
	write := func(kind string, message M) {
		message["type"] = kind
		for _, key := range []string{"deviceId", "epoch", "lastSeq"} {
			message[key] = snapshot[key]
		}
		if err := encoder.Encode(message); err != nil {
			panic(err)
		}
	}
	head := maps.Clone(snapshot)
	head["threads"] = M{}
	write("sync.snapshot.begin", M{"snapshot": head, "threadCount": len(threads)})
	for id, thread := range threads {
		write("sync.snapshot.part", M{"threads": M{id: thread}})
	}
	write("sync.snapshot.end", M{})
	return buf.Bytes()
}

func (p *Peer) Send(v any) bool {
	m := prepareMessage(v)
	return p.sendMessage(&m)
}
func (p *Peer) sendMessage(m *outboundMessage) bool {
	if len(m.data) > messageLimit {
		p.s.metrics.Inc("oversized", 1)
		p.Close(1009, "payload-too-large")
		return false
	}
	select {
	case <-p.done:
		return false
	default:
	}
	b := m.data
	frames, separators := 1, 0
	if p.snapshotChunks && m.snapshot != nil {
		if m.batch == nil {
			m.batch = encodeSnapshotBatch(m.snapshot, len(m.data))
		}
		b = m.batch
		frames = len(obj(m.snapshot["threads"])) + 2
		separators = frames
	}
	if p.buffered.Add(int64(len(b))) > 16*1024*1024 {
		p.buffered.Add(-int64(len(b)))
		p.s.metrics.Inc("backpressure", 1)
		p.Close(1013, "backpressure")
		return false
	}
	select {
	case p.queue <- b:
		p.s.metrics.Inc("sentMessages", int64(frames))
		p.s.metrics.Inc("sentBytes", int64(len(b)-separators))
		return true
	default:
		p.buffered.Add(-int64(len(b)))
		p.s.metrics.Inc("backpressure", 1)
		p.Close(1013, "backpressure")
		return false
	}
}

func (p *Peer) writeQueued(b []byte) error {
	write := func(frame []byte) error {
		_ = p.ws.SetWriteDeadline(time.Now().Add(15 * time.Second))
		return p.ws.WriteMessage(websocket.TextMessage, frame)
	}
	if !p.snapshotChunks || len(b) == 0 || b[len(b)-1] != '\n' {
		return write(b)
	}
	for line := range bytes.Lines(b) {
		if err := write(line[:len(line)-1]); err != nil {
			return err
		}
	}
	return nil
}

func (s *Server) peer(w http.ResponseWriter, r *http.Request, p *Principal) *Peer {
	up := websocket.Upgrader{CheckOrigin: s.originAllowed, ReadBufferSize: 4096, WriteBufferSize: 4096, EnableCompression: false}
	ws, e := up.Upgrade(w, r, nil)
	if e != nil {
		return nil
	}
	source := "client"
	if r.URL.Path == "/v1/ws/device" {
		source = "device"
	}
	peer := &Peer{s: s, ws: ws, principal: p, devices: map[string]bool{}, queue: make(chan []byte, 128), done: make(chan struct{}), connectionID: uuid(), connectedAt: now(), source: source}
	peer.extendedThreads = r.URL.Query().Get("syncThreads") == "30"
	peer.snapshotChunks = source == "client" && r.URL.Query().Get("syncChunks") == "1"
	peer.projectedDevices = map[string]bool{}
	peer.lastPong.Store(now())
	ws.SetReadLimit(messageLimit)
	ws.SetPongHandler(func(string) error { peer.lastPong.Store(now()); return nil })
	if !s.beginJob() {
		peer.Close(1001, "relay-closing")
		return nil
	}
	go func() {
		defer s.wg.Done()
		defer peer.Close(1001, "connection-closed")
		for {
			select {
			case <-s.ctx.Done():
				return
			case <-peer.done:
				return
			case b := <-peer.queue:
				e := peer.writeQueued(b)
				peer.buffered.Add(-int64(len(b)))
				if e != nil {
					peer.close(1006, "write-error", "transport")
					return
				}
			}
		}
	}()
	return peer
}
func (s *Server) Broadcast(device string, m any) {
	start := time.Now()
	defer s.metrics.Observe("broadcast", start, false)
	s.mu.Lock()
	targets := []*Peer{}
	message, _ := m.(M)
	isSnapshot, isEvent := message["type"] == "device.snapshot", message["type"] == "device.event"
	var focused map[string][]*Peer
	var changed string
	if isEvent {
		changed = str(obj(obj(obj(message["event"])["change"])["thread"])["id"])
	}
	for p := range s.clients {
		if !p.devices[device] {
			continue
		}
		if focus, ok := p.focusByDevice[device]; ok && (isSnapshot || isEvent) {
			// Only the client viewing this thread needs its full update.
			// All other clients can share a single encoded summary event.
			if isEvent && focus != changed {
				focus = ""
			}
			if focused == nil {
				focused = make(map[string][]*Peer)
			}
			focused[focus] = append(focused[focus], p)
			continue
		}
		targets = append(targets, p)
	}
	s.mu.Unlock()
	for focus, peers := range focused {
		var out outboundMessage
		if isSnapshot {
			out = prepareMessage(M{"type": "device.snapshot", "snapshot": focusedSnapshot(obj(message["snapshot"]), focus)})
		} else {
			out = prepareMessage(M{"type": "device.event", "event": focusedEvent(obj(message["event"]), focus)})
		}
		for _, p := range peers {
			if p.sendMessage(&out) {
				s.metrics.Inc("recipients", 1)
			}
		}
	}
	if len(targets) == 0 {
		return
	}
	encoded := prepareMessage(m)
	var legacy outboundMessage
	projecting := false
	if message, ok := m.(M); ok {
		hasLegacy := false
		wasProjected := false
		s.mu.Lock()
		for _, p := range targets {
			hasLegacy = hasLegacy || !p.extendedThreads
			wasProjected = wasProjected || p.projectedDevices[device]
		}
		s.mu.Unlock()
		var snapshot M
		preferred := ""
		if hasLegacy && message["type"] == "device.snapshot" {
			snapshot = obj(message["snapshot"])
		} else if hasLegacy && message["type"] == "device.event" {
			count := num(s.Store.One("SELECT COUNT(*) AS total FROM snapshot_threads WHERE device_id=$1", device)["total"])
			if count > defaultSyncThreads || wasProjected {
				snapshot = s.Store.Snapshot(device)
				preferred = changed
			}
		}
		if snapshot != nil && (len(obj(snapshot["threads"])) > defaultSyncThreads || wasProjected) {
			projecting = len(obj(snapshot["threads"])) > defaultSyncThreads
			legacy = prepareMessage(M{"type": "device.snapshot", "snapshot": legacySnapshot(snapshot, preferred)})
		}
	}
	for _, p := range targets {
		out := &encoded
		if legacy.data != nil && !p.extendedThreads {
			out = &legacy
			s.mu.Lock()
			if p.projectedDevices == nil {
				p.projectedDevices = map[string]bool{}
			}
			p.projectedDevices[device] = projecting
			s.mu.Unlock()
		}
		if p.sendMessage(out) {
			s.metrics.Inc("recipients", 1)
		}
	}
}
func (s *Server) BroadcastAccount(id string, m any) {
	s.mu.Lock()
	targets := []*Peer{}
	for p := range s.clients {
		if q := p.Principal(); q != nil && q.ID == id {
			targets = append(targets, p)
		}
	}
	s.mu.Unlock()
	for _, p := range targets {
		p.Send(m)
	}
}
func (s *Server) CloseSessions(matches func(*Principal) bool, reason string) {
	s.mu.Lock()
	targets := []*Peer{}
	ids := []string{}
	for p := range s.clients {
		if q := p.Principal(); q != nil && matches(q) {
			delete(s.clients, p)
			targets = append(targets, p)
		}
	}
	for id, p := range s.agents {
		if q := p.Principal(); q != nil && matches(q) {
			delete(s.agents, id)
			targets = append(targets, p)
			ids = append(ids, id)
		}
	}
	pending := []*Pending{}
	for token, v := range s.audio {
		if matches(v.Principal) {
			v.cancel()
			delete(s.audio, token)
		}
	}
	for id, v := range s.pending {
		if v.Principal != nil && matches(v.Principal) {
			delete(s.pending, id)
			pending = append(pending, v)
		}
	}
	s.mu.Unlock()
	for _, v := range pending {
		v.Reject(Fault{401, reason})
	}
	for _, p := range targets {
		p.Close(4003, reason)
	}
	for _, id := range ids {
		s.FailPending(id, reason)
		s.Broadcast(id, M{"type": "device.presence", "deviceId": id, "online": false})
	}
}
func (s *Server) heartbeat() {
	s.mu.Lock()
	s.prunePreviewsLocked(now())
	pendingPrincipals := map[string]*Principal{}
	shares := map[string]bool{}
	for _, p := range s.pending {
		if p.Principal != nil {
			if p.Principal.Share != "" {
				shares[p.Principal.Share] = true
			} else {
				pendingPrincipals[p.Principal.Hash] = p.Principal
			}
		}
	}
	s.mu.Unlock()
	for key := range shares {
		if s.Store.PublicPreviewShare(key) == nil {
			s.closePreviewShare(key)
		}
	}
	for h, p := range pendingPrincipals {
		if s.Store.SessionHash(h, p.Device) == nil {
			s.CloseSessions(func(v *Principal) bool { return v.Hash == h }, "session-expired")
		}
	}

	for _, row := range s.Store.Q("SELECT DISTINCT device_id FROM commands WHERE status='pending' AND expires_at<$1", now()-5000) {
		id := str(row["device_id"])
		s.lane(id, func() {
			for _, r := range s.Store.Q("UPDATE commands SET status='unknown',result="+s.Store.jsonObject("'commandId',id,'deviceId',device_id,'status','unknown','code','command-outcome-unconfirmed'")+" WHERE status='pending' AND device_id=$1 AND expires_at<$2 RETURNING result", id, now()-5000) {
				v := obj(r["result"])
				s.Broadcast(id, M{"type": "command.result", "result": v})
				if s.wx != nil {
					s.wx.CommandResult(v)
				}
			}
		})
	}

	s.mu.Lock()
	peers := []*Peer{}
	for _, p := range s.agents {
		peers = append(peers, p)
	}
	for p := range s.clients {
		peers = append(peers, p)
	}
	s.mu.Unlock()
	for _, p := range peers {
		q := p.Principal()
		if q != nil && s.Store.SessionHash(q.Hash, q.Device) == nil {
			s.CloseSessions(func(v *Principal) bool { return v.Hash == q.Hash }, "session-expired")
			continue
		}
		if now()-p.lastPong.Load() > 45000 {
			p.Close(1001, "heartbeat-timeout")
			continue
		}
		_ = p.ws.WriteControl(websocket.PingMessage, nil, time.Now().Add(time.Second))
	}
}
func (s *Server) deviceSocket(w http.ResponseWriter, r *http.Request) {
	if !s.originAllowed(r) {
		fail(403, "origin-denied")
	}
	id := r.Header.Get("X-Device-Id")
	q := s.Store.Session(strings.TrimPrefix(r.Header.Get("Authorization"), "Bearer "), id)
	if q == nil || q.Kind != "user" || id == "" {
		fail(401, "unauthorized")
	}
	p := s.peer(w, r, q)
	if p == nil {
		return
	}
	if !s.beginJob() {
		p.Close(1001, "relay-closing")
		return
	}
	go func() {
		defer s.wg.Done()
		defer p.Close(1001, "connection-closed")
		failureLogged := false
		defer s.safe(func() {
			s.lane(id, func() {
				s.mu.Lock()
				current := s.agents[id] == p
				if current {
					delete(s.agents, id)
				}
				s.mu.Unlock()
				if current {
					s.FailPending(id, "device-offline")
					s.Store.Q("UPDATE devices SET last_seen_at=$2 WHERE id=$1", id, now())
					s.Broadcast(id, M{"type": "device.presence", "deviceId": id, "online": false})
				}
			})
		})
		defer func() {
			if e := recover(); e != nil {
				code := 1011
				reason := "storage-error"
				if f, ok := e.(Fault); ok {
					code = 1008
					reason = f.Code
				}
				if !failureLogged {
					s.deviceFailure(p, nil, 0, e)
				}
				p.Close(code, reason)
			}
		}()
		s.lane(id, func() {
			if s.Store.SessionHash(q.Hash, id) == nil {
				p.Close(4003, "revoked")
				return
			}
			s.mu.Lock()
			old := s.agents[id]
			s.agents[id] = p
			s.mu.Unlock()
			if old != nil {
				s.FailPending(id, "connection-replaced")
				old.Close(4001, "connection-replaced")
			}
			s.Store.Q("UPDATE devices SET last_seen_at=$2 WHERE id=$1", id, now())
			s.Store.Q("DELETE FROM removed_devices WHERE device_id=$1", id)
			p.Send(M{"type": "device.welcome", "deviceId": id, "protocolVersion": 1, "threadLimit": s.Store.AgentSettings()["threadLimit"], "features": []string{"catalog", "history", "images", "files", "previews", "attachments", "project-files", "resources", "preview-assets"}})
			s.Broadcast(id, M{"type": "device.presence", "deviceId": id, "online": true})
		})
		announceSnapshot, announceCatalog := true, true
		s.logs.add(serverLogEntry{Level: "info", Category: "connection", Code: "device-connected", Source: "device", logContext: logContext{ConnectionID: p.connectionID, DeviceID: id}})
		for {
			kind, b, e := p.ws.ReadMessage()
			if e != nil {
				p.readClosed(e)
				return
			}
			if kind != websocket.TextMessage {
				p.Close(1003, "text-required")
				return
			}
			var m M
			if json.Unmarshal(b, &m) != nil {
				s.logs.add(serverLogEntry{Level: "warn", Category: "protocol", Code: "invalid-json", Source: "device", logContext: logContext{ConnectionID: p.connectionID, DeviceID: id, MessageBytes: int64(len(b))}})
				p.Close(1008, "invalid-message")
				return
			}
			sanitize(m)
			context := deviceLogContext(p.connectionID, id, m, len(b))
			p.diagnosticMu.Lock()
			if context.AgentVersion == "" {
				context.AgentVersion = p.lastMessage.AgentVersion
			}
			p.lastMessage = context
			p.diagnosticMu.Unlock()
			func() {
				defer func() {
					if e := recover(); e != nil {
						s.deviceFailure(p, m, len(b), e)
						failureLogged = true
						panic(e)
					}
				}()
				s.Validate("device", m)
			}()
			if m["type"] == "device.preview" {
				if s.agent(id) == p {
					s.acceptPreview(id, m)
				}
				continue
			}
			size := int64(len(b))
			if p.inbound.Add(size) > 16*1024*1024 {
				p.inbound.Add(-size)
				p.Close(1013, "backpressure")
				return
			}
			if !s.enqueueLane(id, func() {
				defer p.inbound.Add(-size)
				defer func() {
					if e := recover(); e != nil {
						code, reason := 1011, "storage-error"
						if f, ok := e.(Fault); ok {
							code, reason = 1008, f.Code
						} else {
							logStorageFailure(e)
						}
						s.deviceFailure(p, m, len(b), e)
						p.Close(code, reason)
					}
				}()
				if s.agent(id) != p {
					return
				}
				if s.Store.SessionHash(q.Hash, id) == nil {
					p.Close(4003, "session-expired")
					return
				}
				switch m["type"] {
				case "device.capabilities":
					p.mu.Lock()
					for _, f := range list(m["features"]) {
						if f == "files" {
							p.files = true
						}
						if f == "previews" {
							p.previews = true
						}
						if f == "preview-assets" {
							p.previewAssets = true
						}
						if f == "project-files" {
							p.projectFiles = true
						}
						if f == "resources" {
							p.resources = true
						}
					}
					p.mu.Unlock()
				case "device.file", "device.history", "device.image", "device.resources":
					s.acceptTransfer(id, m)
				case "device.project":
					s.acceptProjectTransfer(id, m)
				case "device.snapshot":
					v := obj(m["snapshot"])
					if v["deviceId"] != id {
						fail(400, "device-mismatch")
					}
					s.Store.SaveSnapshot(v)
					s.Broadcast(id, m)
					if announceSnapshot {
						announceSnapshot = false
						s.BroadcastAccount(q.ID, M{"type": "devices.changed"})
					}
				case "device.catalog":
					v := obj(m["catalog"])
					if v["deviceId"] != id {
						fail(400, "device-mismatch")
					}
					s.Store.SaveCatalog(v)
					s.Broadcast(id, M{"type": "catalog.updated", "deviceId": id, "generatedAt": v["generatedAt"]})
					if announceCatalog {
						announceCatalog = false
						s.BroadcastAccount(q.ID, M{"type": "devices.changed"})
					}
				case "device.event":
					v := obj(m["event"])
					if v["deviceId"] != id {
						fail(400, "device-mismatch")
					}
					func() {
						defer func() {
							if e := recover(); e != nil {
								if f, ok := e.(Fault); ok && f.Code == "sequence-gap" {
									s.deviceFailure(p, m, len(b), e)
									p.Send(M{"type": "device.resync", "reason": "sequence-gap"})
								} else {
									panic(e)
								}
							}
						}()
						s.Store.SaveEvent(v)
						s.Broadcast(id, m)
					}()
				case "command.result":
					v := obj(m["result"])
					if v["deviceId"] != id {
						fail(400, "device-mismatch")
					}
					if s.Store.Finish(v) {
						s.Broadcast(id, m)
						if s.wx != nil {
							s.wx.CommandResult(v)
						}
					}
				}
			}) {
				p.inbound.Add(-size)
				return
			}
		}
	}()
}
func (s *Server) clientSocket(w http.ResponseWriter, r *http.Request) {
	if !s.originAllowed(r) {
		up := websocket.Upgrader{CheckOrigin: func(*http.Request) bool { return true }}
		ws, e := up.Upgrade(w, r, nil)
		if e == nil {
			ws.WriteControl(websocket.CloseMessage, websocket.FormatCloseMessage(1008, "origin-denied"), time.Now().Add(time.Second))
			ws.Close()
		}
		return
	}
	p := s.peer(w, r, nil)
	if p == nil {
		return
	}
	s.mu.Lock()
	s.clients[p] = true
	s.mu.Unlock()
	timer := time.AfterFunc(5*time.Second, func() { p.Close(1008, "authentication-required") })
	if !s.beginJob() {
		timer.Stop()
		s.mu.Lock()
		delete(s.clients, p)
		s.mu.Unlock()
		p.Close(1001, "relay-closing")
		return
	}
	go func() {
		defer s.wg.Done()
		defer timer.Stop()
		defer p.Close(1001, "connection-closed")
		defer func() { s.mu.Lock(); delete(s.clients, p); s.mu.Unlock() }()
		window := now()
		count := 0
		for {
			kind, b, e := p.ws.ReadMessage()
			if e != nil {
				p.readClosed(e)
				return
			}
			if kind != websocket.TextMessage {
				p.Close(1003, "text-required")
				return
			}
			if now()-window > 60000 {
				window = now()
				count = 0
			}
			count++
			if count > 60 {
				p.Close(1008, "rate-limited")
				return
			}
			func() {
				defer func() {
					if e := recover(); e != nil {
						if f, ok := e.(Fault); ok {
							if f.Code == "invalid-message" {
								p.Close(1008, f.Code)
							} else {
								p.Send(M{"type": "error", "code": f.Code})
							}
						} else {
							s.logs.add(serverLogEntry{Level: "error", Category: "storage", Code: "relay-storage-error", Source: "client", SQLState: str(storageFailureEvent(e)["sqlState"]), logContext: logContext{ConnectionID: p.connectionID}})
							p.Send(M{"type": "error", "code": "server-error"})
						}
					}
				}()
				var m M
				if json.Unmarshal(b, &m) != nil {
					p.Close(1008, "invalid-message")
					return
				}
				s.Validate("client", m)
				if m["type"] == "client.authenticate" {
					if p.Principal() != nil {
						p.Close(1008, "invalid-ticket")
						return
					}
					q := s.Store.ConsumeTicket(str(m["ticket"]))
					if q == nil {
						p.Close(1008, "invalid-ticket")
						return
					}
					p.mu.Lock()
					p.principal = q
					p.mu.Unlock()
					timer.Stop()
					p.Send(M{"type": "client.authenticated", "protocolVersion": 1})
					return
				}
				q := p.Principal()
				if q == nil {
					p.Close(1008, "authentication-required")
					return
				}
				if s.Store.SessionHash(q.Hash, "") == nil {
					p.Close(4003, "session-expired")
					return
				}
				id := str(m["deviceId"])
				if m["type"] == "client.command" {
					id = str(obj(m["command"])["deviceId"])
				}
				s.lane(id, func() {
					if !s.Store.Owns(id, q) {
						fail(404, "device-not-found")
					}
					if m["type"] == "client.command" {
						c := obj(m["command"])
						s.Validate("command", c)
						p.Send(s.Submit(c, b))
						return
					}
					snapshot := s.Store.Snapshot(id)
					if snapshot == nil {
						fail(404, "snapshot-not-found")
					}
					s.mu.Lock()
					if len(p.devices) >= 20 && !p.devices[id] {
						s.mu.Unlock()
						fail(400, "subscription-limit")
					}
					if !s.clients[p] {
						s.mu.Unlock()
						return
					}
					requested, focused := m["focusThreadId"]
					focus, _ := requested.(string)
					previous, wasFocused := p.focusByDevice[id]
					changed := p.devices[id] && (wasFocused != focused || previous != focus)
					p.devices[id] = true
					if focused {
						if p.focusByDevice == nil {
							p.focusByDevice = make(map[string]string)
						}
						p.focusByDevice[id] = focus
						delete(p.projectedDevices, id)
					} else {
						delete(p.focusByDevice, id)
					}
					s.mu.Unlock()
					var events []M
					replay := false
					if !changed && m["epoch"] != nil && m["lastSeq"] != nil {
						events, replay = s.Store.Replay(id, str(m["epoch"]), num(m["lastSeq"]))
					}
					if !focused && !p.extendedThreads {
						replay = replay && legacyReplaySafe(snapshot, events)
						s.mu.Lock()
						replay = replay && !p.projectedDevices[id]
						p.projectedDevices[id] = len(obj(snapshot["threads"])) > defaultSyncThreads
						s.mu.Unlock()
						snapshot = legacySnapshot(snapshot, "")
					}
					// Leave room for sync.begin, sync.ready and presence. A replay
					// is optional; an already busy writer can use one snapshot instead.
					replay = replay && len(events)+3 <= cap(p.queue)-len(p.queue)
					mode := "snapshot"
					if replay {
						mode = "replay"
					}
					begin := M{"type": "sync.begin", "deviceId": id, "epoch": snapshot["epoch"], "lastSeq": snapshot["lastSeq"], "mode": mode}
					ready := M{"type": "sync.ready", "deviceId": id, "epoch": snapshot["epoch"], "lastSeq": snapshot["lastSeq"]}
					if focused {
						begin["focusThreadId"], ready["focusThreadId"] = requested, requested
					}
					if !p.Send(begin) {
						return
					}
					if replay {
						for _, v := range events {
							if focused {
								v = focusedEvent(v, focus)
							}
							if !p.Send(M{"type": "device.event", "event": v}) {
								return
							}
						}
					} else {
						if focused {
							snapshot = focusedSnapshot(snapshot, focus)
						}
						if !p.Send(M{"type": "device.snapshot", "snapshot": snapshot}) {
							return
						}
					}
					if !p.Send(ready) {
						return
					}
					p.Send(M{"type": "device.presence", "deviceId": id, "online": s.agent(id) != nil})
				})
			}()
		}
	}()
}
func (s *Server) Submit(c M, raw ...[]byte) M {
	id, cid := str(c["deviceId"]), str(c["commandId"])
	h := commandHash(c, raw...)
	if old := s.Store.Command(id, cid); old != nil {
		if old["payload_hash"] != h {
			fail(409, "command-id-reused")
		}
		if old["result"] != nil {
			return M{"type": "command.result", "result": old["result"]}
		}
		return M{"type": "command.accepted", "commandId": cid}
	}
	expiry := num(c["expiresAt"])
	if expiry <= now() || expiry > now()+300000 {
		fail(400, "invalid-command-expiry")
	}
	p := s.agent(id)
	if p == nil {
		fail(409, "device-offline")
	}
	head := s.Store.One("SELECT epoch,payload FROM snapshots WHERE device_id=$1", id)
	if head == nil || head["epoch"] != c["expectedEpoch"] {
		fail(409, "stale-device-epoch")
	}
	payload := obj(c["payload"])
	capabilities := obj(obj(obj(head["payload"])["runtime"])["capabilities"])
	if payload["type"] == "runtime.refresh" && capabilities["runtimeRefresh"] != true {
		fail(409, "runtime-refresh-unsupported")
	}
	if payload["type"] == "desktop.restart" && capabilities["desktopRestart"] != true {
		fail(409, "desktop-restart-unsupported")
	}
	thread := str(payload["threadId"])
	for _, image := range list(payload["images"]) {
		if s.Store.Image(id, thread, str(image), true) == nil {
			fail(400, "image-not-in-thread")
		}
		s.Store.Q("UPDATE images SET expires_at=NULL WHERE device_id=$1 AND thread_id=$2 AND id=$3", id, thread, image)
	}
	s.Store.Q("INSERT INTO commands(device_id,id,payload_hash,status,expires_at,created_at) VALUES($1,$2,$3,'pending',$4,$5)", id, cid, h, expiry, now())
	if !p.Send(M{"type": "command", "command": c}) {
		result := M{"deviceId": id, "commandId": cid, "status": "unknown", "code": "dispatch-unconfirmed"}
		s.Store.Finish(result)
		return M{"type": "command.result", "result": result}
	}
	return M{"type": "command.accepted", "commandId": cid}
}
