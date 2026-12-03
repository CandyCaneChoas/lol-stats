package main

// Season history: the client only lists your last ~20 games, so every game the engine sees is saved to
// %APPDATA%\LoLStats\history\<puuid>.json together with ranked LP snapshots. Over time that builds a
// full-season record (champion stats, LP graph, months) that the client itself can't show.

import (
	"encoding/json"
	"errors"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"
)

const historyCap = 3000 // games kept per account (oldest dropped); roughly a season and a half of heavy play

type lpPoint struct {
	T      int64  `json:"t"` // unix ms
	Queue  string `json:"queue"`
	Tier   string `json:"tier"`
	Div    string `json:"div"`
	LP     int    `json:"lp"`
	Wins   int    `json:"wins"`
	Losses int    `json:"losses"`
}

type historyFile struct {
	Games map[string]json.RawMessage `json:"games"` // gameId -> the client's own record of that game (you only)
	LP    []lpPoint                  `json:"lp"`
	Teams map[string][]string        `json:"teams"` // gameId -> your teammates' Riot IDs (filled in the background)
}

var historyMu sync.Mutex

func historyPath(puuid string) string {
	dir, err := os.UserConfigDir()
	if err != nil {
		dir = "."
	}
	return filepath.Join(dir, "LoLStats", "history", puuid+".json")
}

func loadHistory(puuid string) historyFile {
	h := historyFile{Games: map[string]json.RawMessage{}}
	if b, err := os.ReadFile(historyPath(puuid)); err == nil {
		json.Unmarshal(b, &h)
	}
	if h.Games == nil {
		h.Games = map[string]json.RawMessage{}
	}
	if h.Teams == nil {
		h.Teams = map[string][]string{}
	}
	return h
}

// recordHistory merges the latest match list and ranked stats into the saved history and returns
// {"games": [...newest first], "lp": [...]} for the dashboard. Errors only log: history is a bonus.
func recordHistory(puuid string, matches, ranked json.RawMessage) json.RawMessage {
	if puuid == "" || len(puuid) > 80 || filepath.Base(puuid) != puuid {
		return nil
	}
	historyMu.Lock()
	defer historyMu.Unlock()
	h := loadHistory(puuid)
	changed := false

	var m struct {
		Games struct {
			Games []json.RawMessage `json:"games"`
		} `json:"games"`
	}
	if json.Unmarshal(matches, &m) == nil {
		for _, g := range m.Games.Games {
			var id struct {
				GameID int64 `json:"gameId"`
			}
			if json.Unmarshal(g, &id) != nil || id.GameID == 0 {
				continue
			}
			k := jsonInt(id.GameID)
			if _, ok := h.Games[k]; !ok {
				h.Games[k] = g
				changed = true
			}
		}
	}

	var r struct {
		Queues []struct {
			QueueType    string `json:"queueType"`
			Tier         string `json:"tier"`
			Division     string `json:"division"`
			LeaguePoints int    `json:"leaguePoints"`
			Wins         int    `json:"wins"`
			Losses       int    `json:"losses"`
		} `json:"queues"`
	}
	if json.Unmarshal(ranked, &r) == nil {
		for _, q := range r.Queues {
			if (q.QueueType != "RANKED_SOLO_5x5" && q.QueueType != "RANKED_FLEX_SR") || q.Tier == "" || q.Tier == "NONE" {
				continue
			}
			p := lpPoint{time.Now().UnixMilli(), q.QueueType, q.Tier, q.Division, q.LeaguePoints, q.Wins, q.Losses}
			var last *lpPoint
			for i := len(h.LP) - 1; i >= 0; i-- {
				if h.LP[i].Queue == p.Queue {
					last = &h.LP[i]
					break
				}
			}
			if last == nil || last.Tier != p.Tier || last.Div != p.Div || last.LP != p.LP || last.Wins != p.Wins || last.Losses != p.Losses {
				h.LP = append(h.LP, p)
				changed = true
			}
		}
	}

	games := sortedGames(h.Games)
	if len(games) > historyCap { // drop the oldest
		for _, g := range games[historyCap:] {
			delete(h.Games, jsonInt(gameIDOf(g)))
		}
		games = games[:historyCap]
		changed = true
	}
	if changed {
		if err := writeFileAtomic(historyPath(puuid), h); err != nil {
			log.Printf("  (couldn't save history: %v)", err)
		}
	}
	missing := 0
	for k := range h.Games {
		if _, ok := h.Teams[k]; !ok {
			missing++
		}
	}
	if missing > 0 {
		go fillTeams(puuid)
	}
	out, _ := json.Marshal(map[string]any{"games": games, "lp": h.LP, "teams": h.Teams})
	return out
}

var fillingTeams sync.Mutex // one background fill at a time

// fillTeams looks up who was on your team for saved games that don't have it yet (the client's match
// list only includes you), a few games at a time, and saves the result. Games the client can no longer
// find are saved with no teammates so they aren't asked for again.
func fillTeams(puuid string) {
	if !fillingTeams.TryLock() {
		return
	}
	defer fillingTeams.Unlock()
	c, err := client()
	if err != nil {
		return
	}
	historyMu.Lock()
	h := loadHistory(puuid)
	historyMu.Unlock()
	var todo []string
	for k := range h.Games {
		if _, ok := h.Teams[k]; !ok {
			todo = append(todo, k)
		}
	}
	if len(todo) > 40 { // spread a big backlog over several refreshes
		todo = todo[:40]
	}
	found := map[string][]string{}
	var mu sync.Mutex
	var wg sync.WaitGroup
	slots := make(chan struct{}, 3)
	for _, k := range todo {
		wg.Add(1)
		go func(k string) {
			defer wg.Done()
			slots <- struct{}{}
			defer func() { <-slots }()
			raw, err := lcuJSON(c, "/lol-match-history/v1/games/"+k)
			var te transportErr
			if errors.As(err, &te) {
				return // client went away: try again later
			}
			mates := []string{}
			if err == nil {
				mates = teammates(raw, puuid)
			}
			mu.Lock()
			found[k] = mates
			mu.Unlock()
		}(k)
	}
	wg.Wait()
	if len(found) == 0 {
		return
	}
	historyMu.Lock()
	defer historyMu.Unlock()
	h = loadHistory(puuid) // re-read: a refresh may have saved new games meanwhile
	for k, v := range found {
		h.Teams[k] = v
	}
	if err := writeFileAtomic(historyPath(puuid), h); err != nil {
		log.Printf("  (couldn't save teammates: %v)", err)
	}
}

// teammates returns the Riot IDs of the players on your team in one full game record.
func teammates(raw json.RawMessage, puuid string) []string {
	var g struct {
		Ids []struct {
			ID     int `json:"participantId"`
			Player struct {
				Puuid    string `json:"puuid"`
				GameName string `json:"gameName"`
				TagLine  string `json:"tagLine"`
			} `json:"player"`
		} `json:"participantIdentities"`
		Ps []struct {
			ID   int `json:"participantId"`
			Team int `json:"teamId"`
		} `json:"participants"`
	}
	out := []string{}
	if json.Unmarshal(raw, &g) != nil {
		return out
	}
	team := map[int]int{}
	for _, p := range g.Ps {
		team[p.ID] = p.Team
	}
	myTeam := -1
	for _, p := range g.Ids {
		if p.Player.Puuid == puuid {
			myTeam = team[p.ID]
		}
	}
	for _, p := range g.Ids {
		if p.Player.Puuid != puuid && team[p.ID] == myTeam && p.Player.GameName != "" {
			out = append(out, p.Player.GameName+"#"+p.Player.TagLine)
		}
	}
	return out
}

func gameIDOf(g json.RawMessage) int64 {
	var x struct {
		GameID int64 `json:"gameId"`
	}
	json.Unmarshal(g, &x)
	return x.GameID
}

// sortedGames returns the saved games newest first.
func sortedGames(m map[string]json.RawMessage) []json.RawMessage {
	type kv struct {
		at int64
		g  json.RawMessage
	}
	list := make([]kv, 0, len(m))
	for _, g := range m {
		var x struct {
			GameCreation int64 `json:"gameCreation"`
		}
		json.Unmarshal(g, &x)
		list = append(list, kv{x.GameCreation, g})
	}
	sort.Slice(list, func(i, j int) bool { return list[i].at > list[j].at })
	out := make([]json.RawMessage, len(list))
	for i, x := range list {
		out[i] = x.g
	}
	return out
}

func jsonInt(n int64) string { b, _ := json.Marshal(n); return string(b) }

// writeFileAtomic writes v as JSON via a temp file + rename, so a crash never leaves half a file.
func writeFileAtomic(path string, v any) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, b, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

// averages is your usual CS/min, KDA and vision/min in one game mode, from saved games (no remakes).
type averages struct {
	Games int     `json:"games"`
	CSM   float64 `json:"csm"`
	KDA   float64 `json:"kda"`
	VPM   float64 `json:"vpm"`
}

func modeAverages(h historyFile, mode string) averages {
	var a averages
	var k, d, as, cs, vis, mins float64
	for _, raw := range h.Games {
		var g struct {
			GameMode     string  `json:"gameMode"`
			GameDuration float64 `json:"gameDuration"`
			Participants []struct {
				Stats struct {
					Kills, Deaths, Assists                   float64
					TotalMinionsKilled, NeutralMinionsKilled float64
					VisionScore                              float64
				} `json:"stats"`
			} `json:"participants"`
		}
		if json.Unmarshal(raw, &g) != nil || g.GameMode != mode || g.GameDuration < 300 || len(g.Participants) == 0 {
			continue
		}
		s := g.Participants[0].Stats
		a.Games++
		k, d, as = k+s.Kills, d+s.Deaths, as+s.Assists
		cs, vis, mins = cs+s.TotalMinionsKilled+s.NeutralMinionsKilled, vis+s.VisionScore, mins+g.GameDuration/60
	}
	if a.Games > 0 {
		a.CSM, a.KDA, a.VPM = cs/mins, (k+as)/max(d, 1), vis/mins
	}
	return a
}

// handleAverages: GET /api/averages?mode=KIWI, for the overlay's "better than usual" glow.
func handleAverages(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	if metPuuid == "" {
		writeJSONError(w, 503, "Waiting for your account")
		return
	}
	historyMu.Lock()
	h := loadHistory(metPuuid)
	historyMu.Unlock()
	json.NewEncoder(w).Encode(modeAverages(h, r.URL.Query().Get("mode")))
}
