package main

// Faster refreshes: what each /api/data answer re-reads from the client. Names and queues only change
// with a patch, and your match list, rank and mastery only change when you finish a game, so most
// refreshes can reuse the last answer. A slow match list no longer holds the rest back either: the saved
// games stand in ("partial": true) until it arrives.

import (
	"encoding/json"
	"fmt"
	"hash/fnv"
	"sync"
	"time"
)

const (
	patchTTL = 6 * time.Hour   // champion and queue names
	gameTTL  = 5 * time.Minute // changes after a game; the window sends fresh=1 right after one
	slowWait = 2 * time.Second // how long your own dashboard waits for the match list
	recentN  = 20              // saved games standing in for a match list that isn't here yet
)

var reuseFor = map[string]time.Duration{
	"champions": patchTTL, "queues": patchTTL,
	"matches": gameTTL, "ranked": gameTTL, "mastery": gameTTL, "owned": gameTTL, "honor": gameTTL, "wallet": gameTTL,
}

type reading struct {
	done chan struct{} // closed once data/err are set
	data json.RawMessage
	err  error
	at   time.Time
}

type readCache struct {
	mu    sync.Mutex
	owner string // client + account these answers belong to
	m     map[string]*reading
}

var reads = readCache{m: map[string]*reading{}}

// use drops everything remembered when the client or the account changed.
func (rc *readCache) use(owner string) {
	rc.mu.Lock()
	if rc.owner != owner {
		rc.owner, rc.m = owner, map[string]*reading{}
	}
	rc.mu.Unlock()
}

// get returns a finished answer younger than ttl, joins one still on its way, or starts a new one.
func (rc *readCache) get(key string, ttl time.Duration, read func() (json.RawMessage, error)) *reading {
	rc.mu.Lock()
	defer rc.mu.Unlock()
	if e := rc.m[key]; e != nil {
		select {
		case <-e.done:
			if e.err == nil && time.Since(e.at) < ttl {
				return e
			}
		default:
			return e
		}
	}
	e := &reading{done: make(chan struct{})}
	rc.m[key] = e
	go func() {
		e.data, e.err = read()
		e.at = time.Now()
		close(e.done)
	}()
	return e
}

// wait reports whether the answer is here within d (0 = as long as it takes).
func (e *reading) wait(d time.Duration) bool {
	if d == 0 {
		<-e.done
		return true
	}
	t := time.NewTimer(d)
	defer t.Stop()
	select {
	case <-e.done:
		return true
	case <-t.C:
		return false
	}
}

// standIn turns the saved history into a match list, for when the client's own isn't here yet.
func standIn(history json.RawMessage) json.RawMessage {
	var h struct {
		Games []json.RawMessage `json:"games"`
	}
	if json.Unmarshal(history, &h) != nil || len(h.Games) == 0 {
		return nil
	}
	out, _ := json.Marshal(map[string]any{"games": map[string]any{"games": h.Games[:min(recentN, len(h.Games))]}})
	return out
}

// bodyTag names one exact answer, so the window can ask "anything new since this one?".
func bodyTag(b []byte) string {
	h := fnv.New64a()
	h.Write(b)
	return fmt.Sprintf("%016x", h.Sum64())
}
