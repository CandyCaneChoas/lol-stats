package main

// Season history: the client only lists your last ~20 games, so every game the engine sees is saved to
// %APPDATA%\LoLStats\history\<puuid>.json together with ranked LP snapshots. Over time that builds a
// full-season record (champion stats, LP graph, months) that the client itself can't show.

import (
	"encoding/json"
	"log"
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
	out, _ := json.Marshal(map[string]any{"games": games, "lp": h.LP})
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
