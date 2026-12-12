package main

import (
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func TestReadCache(t *testing.T) {
	rc := readCache{m: map[string]*reading{}}
	var n atomic.Int32
	read := func() (json.RawMessage, error) { n.Add(1); return json.RawMessage("1"), nil }
	rc.get("a", time.Hour, read).wait(0)
	rc.get("a", time.Hour, read).wait(0)
	if n.Load() != 1 {
		t.Fatalf("read %d times, want 1", n.Load())
	}
	rc.get("a", 0, read).wait(0) // fresh
	rc.use("someone else")
	rc.get("a", time.Hour, read).wait(0)
	if n.Load() != 3 {
		t.Fatalf("read %d times, want 3 (fresh + new account)", n.Load())
	}
	bad := func() (json.RawMessage, error) { n.Add(1); return nil, errors.New("no") }
	rc.get("b", time.Hour, bad).wait(0)
	rc.get("b", time.Hour, bad).wait(0)
	if n.Load() != 5 {
		t.Fatal("a failed read must not be remembered")
	}
}

// The whole /api/data path against a fake client: reuse, "same", the stand-in for a slow match list, fresh.
func TestDataRefresh(t *testing.T) {
	t.Setenv("AppData", t.TempDir())
	t.Setenv("LOLSTATS_SHOT", "1") // no background scan
	var mu sync.Mutex
	hits := map[string]int{}
	list := `{"games":{"games":[{"gameId":1,"gameCreation":100}]}}`
	hold := make(chan struct{})
	close(hold)
	srv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		hits[r.URL.Path]++
		h, l := hold, list
		mu.Unlock()
		switch {
		case strings.HasSuffix(r.URL.Path, "/current-summoner"):
			w.Write([]byte(`{"puuid":"p-refresh"}`))
		case strings.HasSuffix(r.URL.Path, "/matches"):
			<-h
			w.Write([]byte(l))
		default:
			w.Write([]byte(`{}`))
		}
	}))
	defer srv.Close()
	u, _ := url.Parse(srv.URL)
	credsMu.Lock()
	credsVal, credsAt = &lcuCreds{u.Port(), "t"}, time.Now()
	credsMu.Unlock()
	defer forgetClient()

	ask := func(q string) map[string]json.RawMessage {
		t.Helper()
		rec := httptest.NewRecorder()
		handleData(rec, httptest.NewRequest("GET", "/api/data?"+q, nil))
		var m map[string]json.RawMessage
		if rec.Code != 200 || json.Unmarshal(rec.Body.Bytes(), &m) != nil {
			t.Fatalf("%s: %d %s", q, rec.Code, rec.Body)
		}
		return m
	}
	count := func(suffix string) (n int) {
		mu.Lock()
		defer mu.Unlock()
		for p, c := range hits {
			if strings.HasSuffix(p, suffix) {
				n += c
			}
		}
		return
	}
	first := ask("")
	var tag string
	json.Unmarshal(first["tag"], &tag)
	if tag == "" || first["partial"] != nil {
		t.Fatalf("first answer: tag %q partial %s", tag, first["partial"])
	}
	if again := ask("have=" + tag); string(again["same"]) != "true" || len(again) != 1 {
		t.Fatalf("an unchanged answer must be just {same}: %v", again)
	}
	if count("/matches") != 1 || count("/queues") != 1 || count("/gameflow-phase") != 2 {
		t.Fatalf("wrong reuse: %v", hits)
	}

	// a slow match list: answer anyway with the saved games, then pick the new game up when it lands
	gate := make(chan struct{})
	mu.Lock()
	hold, list = gate, `{"games":{"games":[{"gameId":2,"gameCreation":200},{"gameId":1,"gameCreation":100}]}}`
	mu.Unlock()
	slow := ask("fresh=1&have=" + tag)
	if string(slow["partial"]) != "true" || !strings.Contains(string(slow["matches"]), `"gameId":1`) {
		t.Fatalf("slow list: partial %s matches %s", slow["partial"], slow["matches"])
	}
	close(gate)
	done := ask("")
	if done["partial"] != nil || !strings.Contains(string(done["matches"]), `"gameId":2`) || count("/matches") != 2 {
		t.Fatalf("the slow read must be joined, not repeated: %v %v", hits, done["partial"])
	}
}

func TestBuildTimeline(t *testing.T) {
	game := json.RawMessage(`{"gameMode":"KIWI",
	 "participantIdentities":[{"participantId":1,"player":{"puuid":"me"}},{"participantId":2,"player":{"puuid":"x"}},{"participantId":3,"player":{"puuid":"y"}}],
	 "participants":[{"participantId":1,"teamId":200,"championId":10},{"participantId":2,"teamId":200,"championId":20},{"participantId":3,"teamId":100,"championId":30}]}`)
	frames := json.RawMessage(`{"frames":[
	 {"timestamp":0,"participantFrames":{"1":{"participantId":1,"totalGold":500},"2":{"participantId":2,"totalGold":500},"3":{"participantId":3,"totalGold":500}},"events":[]},
	 {"timestamp":60000,"participantFrames":{"1":{"participantId":1,"totalGold":700},"2":{"participantId":2,"totalGold":600},"3":{"participantId":3,"totalGold":1500}},"events":[
	  {"type":"CHAMPION_KILL","timestamp":1,"killerId":3,"victimId":1},
	  {"type":"CHAMPION_KILL","timestamp":2,"killerId":2,"victimId":3,"assistingParticipantIds":[1]},
	  {"type":"CHAMPION_KILL","timestamp":3,"killerId":0,"victimId":2},
	  {"type":"BUILDING_KILL","timestamp":4,"killerId":0,"teamId":100,"buildingType":"TOWER_BUILDING"},
	  {"type":"ELITE_MONSTER_KILL","timestamp":5,"killerId":3,"monsterType":"DRAGON"},
	  {"type":"ITEM_PURCHASED","timestamp":6}]}]}`)
	tl, err := buildTimeline(game, frames, "me")
	if err != nil {
		t.Fatal(err)
	}
	if len(tl.Points) != 2 || tl.Points[0].Lead != 500 || tl.Points[1].Lead != -200 {
		t.Fatalf("points %+v", tl.Points)
	}
	want := []tlEvent{{1, "kill", false, "death", 30, 10}, {2, "kill", true, "assist", 20, 30}, {3, "kill", false, "", 0, 20}, {4, "tower", true, "", 0, 0}, {5, "dragon", false, "", 0, 0}}
	if len(tl.Events) != len(want) {
		t.Fatalf("events %+v", tl.Events)
	}
	for i := range want {
		if tl.Events[i] != want[i] {
			t.Errorf("event %d = %+v, want %+v", i, tl.Events[i], want[i])
		}
	}
	for name, c := range map[string][2]string{
		"stranger": {string(game), "nobody"}, "arena": {strings.Replace(string(game), "KIWI", "CHERRY", 1), "me"},
	} {
		if _, err := buildTimeline(json.RawMessage(c[0]), frames, c[1]); err == nil {
			t.Errorf("%s: want an error", name)
		}
	}
	if _, err := buildTimeline(game, json.RawMessage(`{"frames":[]}`), "me"); err == nil {
		t.Error("empty timeline: want an error")
	}
}
