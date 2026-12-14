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

func focusedFixture(t *testing.T, device string, count int) M {
	t.Helper()
	snapshot := state(t, device)
	template := obj(obj(snapshot["threads"])["thread-test"])
	threads := M{}
	for i := 0; i < count; i++ {
		id := fmt.Sprintf("thread-%02d", i)
		thread := clone(template)
		thread["id"], thread["updatedAt"] = id, i
		thread["requests"] = []any{M{"id": "prompt", "kind": "userInput", "turnId": "turn-A",
			"details": M{"message": "private-request-" + id}, "detailsTruncated": false, "respondable": true}}
		thread["tokenUsage"] = M{"model": "private-model-" + id}
		turn := obj(list(thread["turns"])[0])
		items := []any{}
		for j := 0; j < 10; j++ {
			items = append(items, M{"id": fmt.Sprintf("item-%d", j), "type": "commandExecution", "truncated": false,
				"output": "private-body-" + id + strings.Repeat("x", 8000)})
		}
		turn["items"] = items
		threads[id] = thread
	}
	snapshot["threads"] = threads
	return snapshot
}

func checkFocus(t *testing.T, got, original M, focus string) {
	t.Helper()
	if len(got) != len(original) {
		t.Fatalf("lost threads: got %d want %d", len(got), len(original))
	}
	for id, value := range original {
		thread := obj(got[id])
		if id == focus {
			if js(thread) != js(value) {
				t.Fatalf("missing full content for %s", id)
			}
			continue
		}
		if len(thread) != 16 || thread["summaryOnly"] != true || num(thread["pendingRequestCount"]) != 1 ||
			js(thread["lastTurn"]) != js(M{"id": "turn-A", "status": "inProgress"}) ||
			js(thread["turns"]) != "[]" || js(thread["requests"]) != "[]" || thread["tokenUsage"] != nil ||
			strings.Contains(js(thread), "private-") {
			t.Fatalf("invalid summary for %s", id)
		}
		for _, key := range []string{"id", "title", "cwd", "status", "activeFlags", "ownerAvailable", "truncated", "revision", "activeTurnId", "updatedAt"} {
			if js(thread[key]) != js(obj(value)[key]) {
				t.Fatalf("lost %s on %s", key, id)
			}
		}
	}
}

func TestFocusedSyncLastTurn(t *testing.T) {
	if _, ok := threadSummary(M{"turns": []any{}})["lastTurn"]; ok {
		t.Fatal("empty thread should have no last turn")
	}
	last := M{"id": "turn-B", "status": "completed", "items": []any{"private-body"}, "diff": "private-diff"}
	thread := M{"turns": []any{M{"id": "turn-A", "status": "inProgress"}, last}}
	want := M{"id": "turn-B", "status": "completed"}
	for _, value := range []any{nil, "123", false, M{}} {
		last["completedAtMs"] = value
		if got := threadSummary(thread)["lastTurn"]; js(got) != js(want) {
			t.Fatalf("invalid timestamp %v included or extra turn fields: %v", value, got)
		}
	}
	for _, value := range []any{0, int64(1791646923822), float64(1791646923822), json.Number("1791646923822")} {
		last["completedAtMs"], want["completedAtMs"] = value, value
		if got := threadSummary(thread)["lastTurn"]; js(got) != js(want) {
			t.Fatalf("wrong last turn: %v", got)
		}
	}
}

func TestFocusedSyncHTTP(t *testing.T) {
	store, s, p, device := fixture(t)
	snapshot := focusedFixture(t, device, 30)
	s.Validate("device", M{"type": "device.snapshot", "snapshot": snapshot})
	store.SaveSnapshot(snapshot)
	token := str(store.CreateSession(p.ID, "")["session"])
	get := func(query, session string, status int) M {
		t.Helper()
		r := httptest.NewRequest(http.MethodGet, "/v1/devices/"+device+"/snapshot?"+query, nil)
		r.Header.Set("Authorization", "Bearer "+session)
		w := httptest.NewRecorder()
		s.Handler().ServeHTTP(w, r)
		var body M
		if w.Code != status || json.Unmarshal(w.Body.Bytes(), &body) != nil {
			t.Fatalf("status %d, want %d", w.Code, status)
		}
		return obj(body["snapshot"])
	}
	full := get("syncThreads=30", token, 200)
	directory := get("summaryOnly=1", token, 200)
	selected := get("summaryOnly=1&focusThreadId=thread-02", token, 200)
	checkFocus(t, obj(directory["threads"]), obj(snapshot["threads"]), "")
	checkFocus(t, obj(selected["threads"]), obj(snapshot["threads"]), "thread-02")
	if js(full) != js(snapshot) || len(js(directory))*100 >= len(js(full)) || len(js(selected))*20 >= len(js(full)) {
		t.Fatal("unexpected focused snapshot size or original state changed")
	}
	t.Logf("30 previews: full %d B, summaries %d B, one focused %d B", len(js(full)), len(js(directory)), len(js(selected)))
	get("summaryOnly=1&focusThreadId="+strings.Repeat("a", 161), token, 400)
	other := store.CreateUser("other-owner", "test-password-12345", "user")
	get("summaryOnly=1&focusThreadId=thread-02", str(store.CreateSession(str(other["id"]), "")["session"]), 404)
}

func TestFocusedSyncSubscribeSwitchBroadcastAndReplay(t *testing.T) {
	store, s, p, device := fixture(t)
	snapshot := focusedFixture(t, device, 3)
	threads := obj(snapshot["threads"])
	store.SaveSnapshot(snapshot)
	read := func(ws *websocket.Conn, kind string) M {
		t.Helper()
		m := readMessage(t, ws)
		if m["type"] != kind {
			t.Fatalf("got %v, want %s", m["type"], kind)
		}
		return m
	}
	checkSync := func(ws *websocket.Conn, kind string, want any) M {
		t.Helper()
		m := read(ws, kind)
		if got, exists := m["focusThreadId"]; !exists || got != want {
			t.Fatalf("incorrect focus on %s: %v", kind, got)
		}
		return m
	}
	subscribe := func(ws *websocket.Conn, focus any, cursor, replay bool) {
		t.Helper()
		request := M{"type": "client.subscribe", "deviceId": device, "focusThreadId": focus}
		if cursor {
			request["epoch"], request["lastSeq"] = snapshot["epoch"], 0
		}
		if err := ws.WriteJSON(request); err != nil {
			t.Fatal(err)
		}
		begin := checkSync(ws, "sync.begin", focus)
		if replay {
			if begin["mode"] != "replay" {
				t.Fatalf("expected replay, got %v", begin["mode"])
			}
			return
		}
		if begin["mode"] != "snapshot" {
			t.Fatalf("expected fresh snapshot, got %v", begin["mode"])
		}
		checkFocus(t, obj(obj(read(ws, "device.snapshot")["snapshot"])["threads"]), threads, str(focus))
		checkSync(ws, "sync.ready", focus)
		read(ws, "device.presence")
	}
	first, second, legacy := connectClient(t, s, store, p), connectClient(t, s, store, p), connectClient(t, s, store, p)
	subscribe(first, nil, false, false)
	subscribe(first, "thread-00", true, false)
	subscribe(second, "thread-01", false, false)
	if err := legacy.WriteJSON(M{"type": "client.subscribe", "deviceId": device}); err != nil {
		t.Fatal(err)
	}
	if _, exists := read(legacy, "sync.begin")["focusThreadId"]; exists {
		t.Fatal("unexpected focus in legacy response")
	}
	if js(read(legacy, "device.snapshot")["snapshot"]) != js(snapshot) {
		t.Fatal("legacy subscription missing body")
	}
	read(legacy, "sync.ready")
	read(legacy, "device.presence")
	s.Broadcast(device, M{"type": "device.snapshot", "snapshot": snapshot})
	checkFocus(t, obj(obj(read(first, "device.snapshot")["snapshot"])["threads"]), threads, "thread-00")
	checkFocus(t, obj(obj(read(second, "device.snapshot")["snapshot"])["threads"]), threads, "thread-01")
	if js(read(legacy, "device.snapshot")["snapshot"]) != js(snapshot) {
		t.Fatal("legacy broadcast missing body")
	}
	checkEvent := func(ws *websocket.Conn, seq int, id, focus string) {
		t.Helper()
		event := obj(read(ws, "device.event")["event"])
		if num(event["seq"]) != int64(seq) || event["epoch"] != snapshot["epoch"] {
			t.Fatal("event cursor changed")
		}
		checkFocus(t, M{id: obj(event["change"])["thread"]}, M{id: threads[id]}, focus)
	}
	for i, id := range []string{"thread-00", "thread-01"} {
		event := M{"protocolVersion": 1, "deviceId": device, "epoch": snapshot["epoch"], "seq": i + 1,
			"timestamp": now(), "change": M{"type": "thread.updated", "thread": threads[id]}}
		store.SaveEvent(event)
		s.Broadcast(device, M{"type": "device.event", "event": event})
		checkEvent(first, i+1, id, "thread-00")
		checkEvent(second, i+1, id, "thread-01")
		checkEvent(legacy, i+1, id, id)
	}
	subscribe(first, "thread-01", true, false)
	subscribe(first, nil, true, false)
	reconnected := connectClient(t, s, store, p)
	subscribe(reconnected, "thread-01", true, true)
	checkEvent(reconnected, 1, "thread-00", "thread-01")
	checkEvent(reconnected, 2, "thread-01", "thread-01")
	if num(checkSync(reconnected, "sync.ready", "thread-01")["lastSeq"]) != 2 {
		t.Fatal("replay did not advance to stored head")
	}
}
