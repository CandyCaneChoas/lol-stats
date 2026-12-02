package main

// Scout: during champ select (your team) and the loading screen / game (both teams), each player's
// rank and recent form, read from the League client the same way its own profile page does.

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/url"
	"strings"
	"sync"
	"time"
)

type scoutPlayer struct {
	Name      string  `json:"name"` // "Name#TAG"; empty when hidden (ranked champ select) or a bot
	Champion  int     `json:"champion"`
	Me        bool    `json:"me"`
	Rank      string  `json:"rank"` // e.g. "Gold II · 45 LP", "Unranked"
	Tier      string  `json:"tier"`
	Wins      int     `json:"wins"` // ranked solo/duo this season
	Losses    int     `json:"losses"`
	Recent    []bool  `json:"recent"`  // last games, newest first: true = win
	KDA       string  `json:"kda"`     // over Recent
	OnChamp   int     `json:"onChamp"` // of their last 20 games, how many on this champion
	NoHistory bool    `json:"noHistory"`
	Met       meeting `json:"met"` // your earlier games with this player (from the players-you've-met scan)
}

// playerForm is the per-player part that doesn't depend on the champion; cached for 10 minutes.
type playerForm struct {
	name, rank, tier string
	wins, losses     int
	recent           []bool
	kda              string
	champs           []int // champion of each of the last 20 games
	noHistory        bool
	at               time.Time
	ttl              time.Duration
}

var (
	formMu    sync.Mutex
	formCache = map[string]*playerForm{}
	// The client fetches other players' history from Riot's servers and drops requests when 10 arrive at
	// once (tested: 5 of 10 failed). Three at a time all succeed.
	formSlots = make(chan struct{}, 3)
)

// lcuJSONRetry retries once after a short pause; the client sometimes fails a first fetch of another player.
func lcuJSONRetry(c *lcuCreds, path string) (json.RawMessage, error) {
	raw, err := lcuJSON(c, path)
	if err != nil {
		time.Sleep(700 * time.Millisecond)
		raw, err = lcuJSON(c, path)
	}
	return raw, err
}

func loadForm(c *lcuCreds, puuid string) *playerForm {
	formMu.Lock()
	if f := formCache[puuid]; f != nil && time.Since(f.at) < f.ttl {
		formMu.Unlock()
		return f
	}
	formMu.Unlock()
	formSlots <- struct{}{}
	defer func() { <-formSlots }()
	pu := url.PathEscape(puuid)
	f := &playerForm{rank: "Unranked", at: time.Now(), ttl: 10 * time.Minute}

	var sum struct{ GameName, TagLine string }
	if raw, err := lcuJSON(c, "/lol-summoner/v2/summoners/puuid/"+pu); err == nil && json.Unmarshal(raw, &sum) == nil && sum.GameName != "" {
		f.name = sum.GameName + "#" + sum.TagLine
	}
	var ranked struct {
		QueueMap map[string]struct {
			Tier, Division string
			LeaguePoints   int
			Wins, Losses   int
		} `json:"queueMap"`
	}
	if raw, err := lcuJSON(c, "/lol-ranked/v1/ranked-stats/"+pu); err == nil && json.Unmarshal(raw, &ranked) == nil {
		if q, ok := ranked.QueueMap["RANKED_SOLO_5x5"]; ok && q.Tier != "" && q.Tier != "NONE" {
			f.tier = q.Tier
			f.rank = strings.Title(strings.ToLower(q.Tier))
			if q.Division != "" && q.Division != "NA" && !strings.Contains("MASTER GRANDMASTER CHALLENGER", q.Tier) {
				f.rank += " " + q.Division
			}
			f.rank += fmt.Sprintf(" · %d LP", q.LeaguePoints)
			f.wins, f.losses = q.Wins, q.Losses
		}
	}
	var hist struct {
		Games struct {
			Games []struct {
				Participants []struct {
					ChampionID int `json:"championId"`
					Stats      struct {
						Win                    bool
						Kills, Deaths, Assists int
					} `json:"stats"`
				} `json:"participants"`
			} `json:"games"`
		} `json:"games"`
	}
	raw, err := lcuJSONRetry(c, "/lol-match-history/v1/products/lol/"+pu+"/matches?begIndex=0&endIndex=19")
	if err != nil {
		f.noHistory, f.ttl = true, time.Minute // a failed fetch: try again soon instead of hiding them for 10 minutes
	} else if json.Unmarshal(raw, &hist) != nil || len(hist.Games.Games) == 0 {
		f.noHistory = true // private profile, or no games
	} else {
		k, d, a := 0, 0, 0
		for i, g := range hist.Games.Games { // newest first
			if len(g.Participants) == 0 {
				continue
			}
			p := g.Participants[0]
			f.champs = append(f.champs, p.ChampionID)
			if i < 10 {
				f.recent = append(f.recent, p.Stats.Win)
				k, d, a = k+p.Stats.Kills, d+p.Stats.Deaths, a+p.Stats.Assists
			}
		}
		f.kda = fmt.Sprintf("%.2f", float64(k+a)/float64(max(d, 1)))
	}
	formMu.Lock()
	formCache[puuid] = f
	formMu.Unlock()
	return f
}

// handleScout answers {"phase": "...", "teams": [[players...], [players...]]}; your team first.
func handleScout(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	c, err := client()
	if err != nil {
		writeJSONError(w, 503, err.Error())
		return
	}
	var phase string
	if raw, err := lcuJSON(c, endpoints["gameflow"]); err == nil {
		json.Unmarshal(raw, &phase)
	}
	var me struct {
		Puuid string `json:"puuid"`
	}
	if raw, err := lcuJSON(c, endpoints["summoner"]); err == nil {
		json.Unmarshal(raw, &me)
	}
	type seat struct {
		Puuid      string `json:"puuid"`
		ChampionID int    `json:"championId"`
		Intent     int    `json:"championPickIntent"` // champ select: the champion being hovered, before it's locked in
	}
	var teams [][]seat
	switch phase {
	case "ChampSelect":
		var s struct {
			MyTeam []seat `json:"myTeam"`
		} // the enemy team is hidden until the game loads
		if raw, err := lcuJSON(c, "/lol-champ-select/v1/session"); err == nil && json.Unmarshal(raw, &s) == nil {
			teams = [][]seat{s.MyTeam}
		}
	case "GameStart", "InProgress", "Reconnect":
		var s struct {
			GameData struct{ TeamOne, TeamTwo []seat } `json:"gameData"`
		}
		if raw, err := lcuJSON(c, "/lol-gameflow/v1/session"); err == nil && json.Unmarshal(raw, &s) == nil {
			teams = [][]seat{s.GameData.TeamOne, s.GameData.TeamTwo}
			for _, p := range s.GameData.TeamTwo {
				if p.Puuid == me.Puuid && me.Puuid != "" { // your team first
					teams[0], teams[1] = teams[1], teams[0]
				}
			}
		}
	}
	out := make([][]scoutPlayer, len(teams))
	var wg sync.WaitGroup
	for t, team := range teams {
		out[t] = make([]scoutPlayer, len(team))
		for i, s := range team {
			champ := s.ChampionID
			if champ == 0 {
				champ = s.Intent
			}
			out[t][i] = scoutPlayer{Champion: champ, Me: s.Puuid != "" && s.Puuid == me.Puuid, Rank: "Hidden", NoHistory: true}
			if s.Puuid == "" { // hidden in ranked champ select, or a bot
				continue
			}
			wg.Add(1)
			go func(p *scoutPlayer, puuid string) {
				defer wg.Done()
				f := loadForm(c, puuid)
				p.Name, p.Rank, p.Tier, p.Wins, p.Losses = f.name, f.rank, f.tier, f.wins, f.losses
				p.Recent, p.KDA, p.NoHistory = f.recent, f.kda, f.noHistory
				for _, ch := range f.champs {
					if ch == p.Champion && ch != 0 {
						p.OnChamp++
					}
				}
			}(&out[t][i], s.Puuid)
		}
	}
	wg.Wait()
	meets := metMeetings(me.Puuid)
	for t, team := range teams {
		for i, s := range team {
			if !out[t][i].Me {
				out[t][i].Met = meets[s.Puuid]
			}
		}
	}
	json.NewEncoder(w).Encode(map[string]any{"phase": phase, "teams": out})
}
