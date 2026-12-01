package main

import (
	"encoding/json"
	"fmt"
	"strings"
	"testing"
)

func TestNewerVersion(t *testing.T) {
	for _, c := range []struct {
		a, b string
		want bool
	}{
		{"1.2.0", "1.1.0", true}, {"1.10.0", "1.9.9", true}, {"2.0.0", "1.99.99", true},
		{"1.1.0", "1.1.0", false}, {"1.0.9", "1.1.0", false}, {"", "1.1.0", false}, {"1.2", "1.1.0", false}, {"1.x.0", "1.1.0", false},
	} {
		if got := newerVersion(c.a, c.b); got != c.want {
			t.Errorf("newerVersion(%q, %q) = %v, want %v", c.a, c.b, got, c.want)
		}
	}
}

func TestBuildAugStats(t *testing.T) {
	names := map[int]string{235: "Senna", 86: "Garen"}
	meta := map[int]augAsset{1: {ID: 1, Name: "Deft"}, 2: {ID: 2, Name: "Sonata"}}
	games := [][]gamePick{
		{{235, []int{1, 2, 0, 0, 0, 0}, true}, {86, []int{1, 0, 0, 0, 0, 0}, false}, {86, []int{0, 0, 0, 0, 0, 0}, true}}, // last player: no augments, skipped
		{{235, []int{1, 1, 3, 0, 0, 0}, true}}, // duplicate 1 counts once
	}
	s := buildAugStats(games, names, meta)
	if s.Games != 2 || s.Players != 3 {
		t.Fatalf("games/players = %d/%d, want 2/3", s.Games, s.Players)
	}
	if got := s.Overall[0]; got.ID != 1 || got.N != 3 || got.Pct != 100 || got.Win != 66 || got.Name != "Deft" {
		t.Fatalf("top overall = %+v, want Deft picked by 3/3", got)
	}
	senna := s.Champs["Senna"]
	if senna.Players != 2 || senna.Top[0].ID != 1 || senna.Top[0].Pct != 100 || senna.Top[1].Pct != 50 {
		t.Fatalf("Senna = %+v", senna)
	}
	if _, ok := s.Champs[""]; ok {
		t.Fatal("unknown champion names must be dropped")
	}
}

func TestRecordHistory(t *testing.T) {
	t.Setenv("AppData", t.TempDir()) // os.UserConfigDir on Windows
	game := func(id, at int) string { return fmt.Sprintf(`{"gameId":%d,"gameCreation":%d}`, id, at) }
	ranked := func(lp int) json.RawMessage {
		return json.RawMessage(fmt.Sprintf(`{"queues":[{"queueType":"RANKED_SOLO_5x5","tier":"GOLD","division":"II","leaguePoints":%d,"wins":5,"losses":4}]}`, lp))
	}
	list := func(gs ...string) json.RawMessage {
		return json.RawMessage(`{"games":{"games":[` + strings.Join(gs, ",") + `]}}`)
	}
	recordHistory("p1", list(game(1, 100), game(2, 200)), ranked(10))
	out := recordHistory("p1", list(game(2, 200), game(3, 300)), ranked(10)) // overlapping list, same LP
	var h struct {
		Games []struct {
			GameID int64 `json:"gameId"`
		} `json:"games"`
		LP []lpPoint `json:"lp"`
	}
	if err := json.Unmarshal(out, &h); err != nil {
		t.Fatal(err)
	}
	if len(h.Games) != 3 || h.Games[0].GameID != 3 || h.Games[2].GameID != 1 {
		t.Fatalf("games = %+v, want 3,2,1", h.Games)
	}
	if len(h.LP) != 1 {
		t.Fatalf("unchanged LP recorded twice: %+v", h.LP)
	}
	out = recordHistory("p1", list(), ranked(30))
	json.Unmarshal(out, &h)
	if len(h.LP) != 2 || h.LP[1].LP != 30 {
		t.Fatalf("LP change not recorded: %+v", h.LP)
	}
	if recordHistory("../evil", list(), ranked(1)) != nil {
		t.Fatal("path-like puuid accepted")
	}
}

func TestMetPicks(t *testing.T) {
	var g gameRecord
	json.Unmarshal([]byte(`{"gameId":7,"gameCreation":5,"gameMode":"KIWI",
		"participantIdentities":[{"participantId":1,"player":{"puuid":"a"}},{"participantId":2,"player":{"puuid":"b"}}],
		"participants":[{"participantId":1,"championId":10,"stats":{"win":true,"playerAugment1":3,"playerAugment2":3}},
		                {"participantId":2,"championId":20,"stats":{"win":false}}]}`), &g)
	p := g.picks("")
	if len(p) != 1 || p["a"].C != 10 || !p["a"].W || p["a"].M != "KIWI" {
		t.Fatalf("picks = %+v (b has no augments and must be skipped)", p)
	}
	s := metSummary(metFile{Picks: map[string]metPick{"7:a": p["a"], "8:a": {M: "KIWI", C: 10, A: []int{3}}}})
	if k := s["KIWI"]; k.Players != 2 || k.Augs["3"] != (metAug{2, 1}) || k.ByChamp["10"]["3"] != (metAug{2, 1}) {
		t.Fatalf("summary = %+v (a duplicate augment counts once)", k)
	}
}

func TestMetPicksArenaPlacement(t *testing.T) {
	var g gameRecord
	json.Unmarshal([]byte(`{"gameId":9,"gameMode":"CHERRY","participants":[
		{"participantId":1,"championId":1,"stats":{"win":false,"subteamPlacement":3,"playerAugment1":5}},
		{"participantId":2,"championId":2,"stats":{"win":true,"subteamPlacement":6,"playerAugment1":5}}],
		"participantIdentities":[{"participantId":1,"player":{"puuid":"a"}},{"participantId":2,"player":{"puuid":"b"}}]}`), &g)
	p := g.picks("")
	if !p["a"].W || p["b"].W {
		t.Fatalf("Arena: 3rd place must count as a win and 6th as a loss, got %+v", p)
	}
}

func TestMetAugDetail(t *testing.T) {
	m := metFile{Picks: map[string]metPick{
		"1:a": {C: 10, A: []int{5, 6}, W: true},
		"1:b": {C: 20, A: []int{5, 5}},
		"2:a": {C: 10, A: []int{7}, W: true}, // no 5: not counted
	}}
	d := metAugDetail(m, 5)
	champs, pairs := d["champs"].(map[string]metAug), d["pairs"].(map[string]metAug)
	if d["n"] != 2 || d["w"] != 1 || champs["10"] != (metAug{1, 1}) || champs["20"] != (metAug{1, 0}) {
		t.Fatalf("detail = %+v", d)
	}
	if len(pairs) != 1 || pairs["6"] != (metAug{1, 1}) {
		t.Fatalf("pairs = %+v (the augment itself and repeats must not pair)", pairs)
	}
}
