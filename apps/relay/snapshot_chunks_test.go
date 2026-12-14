package relay

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/gorilla/websocket"
)

func TestSnapshotChunksAdvertisedOnlyForDevicesWithSnapshot(t *testing.T) {
	store, server, principal, ready := fixture(t)
	pending := store.Register(principal.ID, uuid(), "New PC", "win32")
	snapshot := state(t, ready)
	snapshot["agentVersion"] = "0.2.53"
	store.SaveSnapshot(snapshot)
	session := str(store.CreateSession(principal.ID, "")["session"])
	for _, path := range []string{"/v1/devices", "/v1/devices?modelPricingRevision="} {
		req := httptest.NewRequest(http.MethodGet, path, nil)
		req.Header.Set("Authorization", "Bearer "+session)
		w := httptest.NewRecorder()
		server.Handler().ServeHTTP(w, req)
		var response struct {
			Devices     []M  `json:"devices"`
			FocusedSync bool `json:"focusedSync"`
		}
		if w.Code != http.StatusOK || json.Unmarshal(w.Body.Bytes(), &response) != nil || len(response.Devices) != 2 || !response.FocusedSync {
			t.Fatalf("%s: invalid device list (status %d)", path, w.Code)
		}
		byID := map[string]M{}
		for _, device := range response.Devices {
			byID[str(device["id"])] = device
		}
		if byID[ready]["snapshotChunks"] != true || byID[ready]["focusedSync"] != true || byID[ready]["agentVersion"] != "0.2.53" || byID[ready]["online"] != false {
			t.Fatalf("%s: an offline device with a stored snapshot must support initial WS sync", path)
		}
		if _, advertised := byID[pending]["snapshotChunks"]; advertised || byID[pending] == nil || byID[pending]["focusedSync"] != nil {
			t.Fatalf("%s: new device without a snapshot must omit snapshotChunks", path)
		}
	}
}

func TestSnapshotChunksNegotiationAndOrdering(t *testing.T) {
	store, server, principal, device := fixture(t)
	httpServer := httptest.NewServer(server.Handler())
	defer httpServer.Close()
	snapshot := state(t, device)
	template := obj(obj(snapshot["threads"])["thread-test"])
	threads := M{}
	for i := 0; i < 21; i++ {
		id := fmt.Sprintf("thread-%02d", i)
		thread := clone(template)
		thread["id"], thread["updatedAt"] = id, i
		turn := obj(list(thread["turns"])[0])
		turn["items"] = []any{M{"id": "item-test", "type": "commandExecution", "truncated": false,
			"output": strings.Repeat("a\nb\r<&>\u2028", 900)}}
		threads[id] = thread
	}
	snapshot["threads"] = threads
	large := M{"type": "device.snapshot", "snapshot": snapshot}
	server.Validate("device", large)
	store.SaveSnapshot(snapshot)

	read := func(ws *websocket.Conn, kind string) M {
		t.Helper()
		msg := readMessage(t, ws)
		if msg["type"] != kind {
			t.Fatalf("got %v, want %s", msg["type"], kind)
		}
		return msg
	}
	subscribe := func(query string) *websocket.Conn {
		t.Helper()
		ws, _, err := websocket.DefaultDialer.Dial("ws"+strings.TrimPrefix(httpServer.URL, "http")+"/v1/ws/client?"+query, nil)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { ws.Close() })
		if err := ws.WriteJSON(M{"type": "client.authenticate", "ticket": store.Ticket(principal)["ticket"]}); err != nil {
			t.Fatal(err)
		}
		read(ws, "client.authenticated")
		if err := ws.WriteJSON(M{"type": "client.subscribe", "deviceId": device}); err != nil {
			t.Fatal(err)
		}
		read(ws, "sync.begin")
		return ws
	}
	readBatch := func(ws *websocket.Conn, want M) {
		t.Helper()
		frame := func(kind string) M {
			t.Helper()
			msg := read(ws, "sync.snapshot."+kind)
			if msg["deviceId"] != device || msg["epoch"] != want["epoch"] || num(msg["lastSeq"]) != num(want["lastSeq"]) {
				t.Fatalf("%s has incorrect snapshot identity", kind)
			}
			return msg
		}
		begin := frame("begin")
		got := obj(begin["snapshot"])
		count := len(obj(want["threads"]))
		if len(obj(got["threads"])) != 0 || num(begin["threadCount"]) != int64(count) {
			t.Fatal("incorrect snapshot header")
		}
		reassembled := M{}
		for range count {
			part := obj(frame("part")["threads"])
			if len(part) != 1 {
				t.Fatal("part must carry one full thread")
			}
			for id, thread := range part {
				reassembled[id] = thread
			}
		}
		frame("end")
		got["threads"] = reassembled
		if js(got) != js(want) {
			t.Fatal("snapshot differs after reassembly")
		}
	}
	modern := subscribe("syncThreads=30&syncChunks=1")
	readBatch(modern, snapshot)
	read(modern, "sync.ready")
	read(modern, "device.presence")
	legacy := subscribe("syncChunks=1")
	readBatch(legacy, legacySnapshot(snapshot, ""))
	read(legacy, "sync.ready")
	read(legacy, "device.presence")
	old := subscribe("syncThreads=30")
	if js(read(old, "device.snapshot")) != js(large) {
		t.Fatal("non-negotiating client did not receive the original snapshot")
	}
	read(old, "sync.ready")
	read(old, "device.presence")

	snapshot["lastSeq"] = 7
	server.Broadcast(device, large)
	event := M{"type": "device.event", "event": M{"deviceId": device, "seq": 8}}
	server.Broadcast(device, event)
	readBatch(modern, snapshot)
	if js(read(modern, "device.event")) != js(event) {
		t.Fatal("event lost after snapshot")
	}
	if js(read(old, "device.snapshot")) != js(large) {
		t.Fatal("broadcast changed on legacy wire")
	}
	read(old, "device.event")
	small := M{"type": "device.snapshot", "snapshot": state(t, device)}
	server.Broadcast(device, small)
	if js(read(modern, "device.snapshot")) != js(small) {
		t.Fatal("small snapshot should stay in one message")
	}
}

func TestSnapshotChunksUseOneQueueSlotAndCountEncodedBytes(t *testing.T) {
	_, server, _, device := fixture(t)
	snapshot := state(t, device)
	thread := obj(obj(snapshot["threads"])["thread-test"])
	thread["title"] = strings.Repeat("a", snapshotChunkThreshold)
	msg := prepareMessage(M{"type": "device.snapshot", "snapshot": snapshot})
	peer := &Peer{s: server, snapshotChunks: true, queue: make(chan []byte, 1), done: make(chan struct{})}
	if !peer.sendMessage(&msg) || len(peer.queue) != 1 || len(msg.batch) == 0 || peer.buffered.Load() != int64(len(msg.batch)) {
		t.Fatal("whole batch should reserve one slot and its full size")
	}
	if peer.Send(M{"type": "sync.ready"}) || peer.buffered.Load() != int64(len(msg.batch)) {
		t.Fatal("overflow must close the peer and undo the failed reservation")
	}
	select {
	case <-peer.done:
	default:
		t.Fatal("overflow did not close peer")
	}
}
