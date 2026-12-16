package main

import (
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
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

func TestMeetingsFrom(t *testing.T) {
	m := metFile{Picks: map[string]metPick{
		"1:me": {M: "KIWI", W: true}, "1:a": {M: "KIWI", W: true}, "1:b": {M: "KIWI", W: false},
		"2:me": {M: "KIWI", W: false}, "2:a": {M: "KIWI", W: true},
		"3:a":  {M: "KIWI", W: true},                                  // a game without you: not counted
		"4:me": {M: "CHERRY", W: true}, "4:a": {M: "CHERRY", W: true}, // Arena: skipped
	}}
	got := meetingsFrom(m, "me")
	if got["a"] != (meeting{With: 1, WithWins: 1, Vs: 1, VsWins: 0}) || got["b"] != (meeting{Vs: 1, VsWins: 1}) {
		t.Fatalf("meetings = %+v", got)
	}
}

func TestRankScore(t *testing.T) {
	if !(rankScore("GOLD", "I", 0) > rankScore("GOLD", "II", 99) && rankScore("PLATINUM", "IV", 0) > rankScore("GOLD", "I", 99) &&
		rankScore("MASTER", "I", 0) > rankScore("DIAMOND", "I", 99) && rankScore("", "", 0) == -1) {
		t.Fatal("rank order wrong")
	}
}

func TestBackupRestore(t *testing.T) {
	t.Setenv("AppData", t.TempDir())
	writeFileAtomic(historyPath("p1"), historyFile{Games: map[string]json.RawMessage{"1": json.RawMessage(`{"gameId":1}`)}, LP: []lpPoint{{T: 5, Queue: "Q"}}})
	writeFileAtomic(metPath("p1"), metFile{Picks: map[string]metPick{"1:a": {C: 3}}, Players: map[string]int64{"a": 9}})
	zipPath, err := writeBackup(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	// later: the saved data moved on (a newer game), then the old backup is restored
	writeFileAtomic(historyPath("p1"), historyFile{Games: map[string]json.RawMessage{"2": json.RawMessage(`{"gameId":2}`)}})
	os.Remove(metPath("p1"))
	n, skipped, err := restoreBackup(zipPath)
	if err != nil || n != 1 || skipped {
		t.Fatalf("restore = %d, %v, %v", n, skipped, err)
	}
	h, m := loadHistory("p1"), loadMet("p1")
	if len(h.Games) != 2 || len(h.LP) != 1 || m.Picks["1:a"].C != 3 || m.Players["a"] != 9 {
		t.Fatalf("after restore: history %+v, met %+v", h, m)
	}
	for _, bad := range []string{"../x.json", "history/../../x.json", "met/a.b.json", "other/x.json", "history/x.txt", `history/..\x.json`} {
		if _, _, ok := backupEntry(bad); ok {
			t.Errorf("entry %q accepted", bad)
		}
	}
}

func TestDiscord(t *testing.T) {
	for u, want := range map[string]bool{
		"https://discord.com/api/webhooks/123/abcDEF_-x": true, "https://discordapp.com/api/webhooks/1/t": true,
		"https://evil.com/api/webhooks/1/t": false, "http://discord.com/api/webhooks/1/t": false, "https://discord.com/api/webhooks/1/": false,
		"https://discord.com/api/webhooks/1/t/../x": false, "https://discord.com.evil.io/api/webhooks/1/t": false, "": false,
	} {
		if validWebhook(u) != want {
			t.Errorf("validWebhook(%q) = %v", u, !want)
		}
	}
	var got map[string]any
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		b, _ := io.ReadAll(r.Body)
		json.Unmarshal(b, &got)
		w.WriteHeader(204)
	}))
	defer srv.Close()
	if err := postDiscord(srv.URL, "hello @everyone", nil); err != nil || got["content"] != "hello @everyone" || got["username"] != "LoL Stats" {
		t.Fatalf("post = %v, body %v", err, got)
	}
	if got["allowed_mentions"] == nil {
		t.Fatal("mentions must be disabled")
	}
	pic := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		f, _, err := r.FormFile("files[0]")
		if err != nil {
			t.Errorf("no picture: %v", err)
			return
		}
		b, _ := io.ReadAll(f)
		if string(b) != "PNG" || !strings.Contains(r.FormValue("payload_json"), `"parse":[]`) {
			t.Errorf("picture %q, message %q", b, r.FormValue("payload_json"))
		}
	}))
	defer pic.Close()
	if err := postDiscord(pic.URL, "my week", []byte("PNG")); err != nil {
		t.Fatal(err)
	}
}

func TestModeAverages(t *testing.T) {
	g := func(mode string, dur, k, d, a, cs, vis int) json.RawMessage {
		return json.RawMessage(fmt.Sprintf(`{"gameMode":%q,"gameDuration":%d,"participants":[{"stats":{"kills":%d,"deaths":%d,"assists":%d,"totalMinionsKilled":%d,"neutralMinionsKilled":0,"visionScore":%d}}]}`, mode, dur, k, d, a, cs, vis))
	}
	h := historyFile{Games: map[string]json.RawMessage{
		"1": g("KIWI", 600, 5, 2, 5, 30, 10), "2": g("KIWI", 1200, 5, 3, 5, 30, 5),
		"3": g("CLASSIC", 1800, 0, 9, 0, 200, 40), "4": g("KIWI", 120, 20, 0, 20, 99, 99), // other mode; remake
	}}
	a := modeAverages(h, "KIWI")
	if a.Games != 2 || a.CSM != 2 || a.KDA != 4 || a.VPM != 0.5 {
		t.Fatalf("averages = %+v", a)
	}
}

func TestAugNameFromIcon(t *testing.T) {
	for in, want := range map[string]string{
		"/lol-game-data/assets/ASSETS/UX/Kiwi/Augments/Icons/Pentakill_small.png": "Pentakill",
		"/x/Back_To_Basics_small.png": "Back To Basics",
		"Plain.png":                   "Plain",
		"":                            "",
	} {
		if got := augNameFromIcon(in); got != want {
			t.Errorf("augNameFromIcon(%q) = %q, want %q", in, got, want)
		}
	}
}
