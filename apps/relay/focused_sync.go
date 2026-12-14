package relay

import (
	"encoding/json"
	"maps"
)

// Summaries are an allowlist so new body fields cannot leak into the directory.
func threadSummary(thread M) M {
	result := M{
		"summaryOnly": true, "pendingRequestCount": len(list(thread["requests"])),
		"turns": []any{}, "requests": []any{}, "tokenUsage": nil,
	}
	for _, key := range []string{"id", "title", "cwd", "status", "activeFlags", "ownerAvailable", "truncated", "revision", "activeTurnId", "updatedAt"} {
		result[key] = thread[key]
	}
	if turns := list(thread["turns"]); len(turns) > 0 {
		turn := obj(turns[len(turns)-1])
		last := M{"id": turn["id"], "status": turn["status"]}
		switch completed := turn["completedAtMs"].(type) {
		case float64, int64, int, json.Number:
			last["completedAtMs"] = completed
		}
		result["lastTurn"] = last
	}
	return result
}

func focusedSnapshot(snapshot M, focus string) M {
	projected := maps.Clone(snapshot)
	threads := obj(snapshot["threads"])
	out := make(M, len(threads))
	for id, value := range threads {
		if focus != "" && id == focus {
			out[id] = value
		} else {
			out[id] = threadSummary(obj(value))
		}
	}
	projected["threads"] = out
	return projected
}

// Preserve every sequence number, including changes to background threads.
func focusedEvent(event M, focus string) M {
	change := obj(event["change"])
	if change["type"] != "thread.updated" {
		return event
	}
	thread := obj(change["thread"])
	if focus != "" && thread["id"] == focus {
		return event
	}
	projected := maps.Clone(event)
	projected["change"] = M{"type": "thread.updated", "thread": threadSummary(thread)}
	return projected
}
