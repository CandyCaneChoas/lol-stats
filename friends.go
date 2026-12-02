package main

// Friends list and the client's current phase, for the window's Friends panel and match-found alert.

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/url"
	"sort"
	"strings"
	"sync"
	"time"
)

type friend struct {
	Name     string `json:"name"`     // Riot ID (Name#TAG), what the search box takes
	Status   string `json:"status"`   // online, away, mobile, offline, dnd
	Activity string `json:"activity"` // "In game", "In queue", "In lobby", "Champion select", or ""
	Champion int    `json:"champion,omitempty"`
	Queue    string `json:"queue,omitempty"`
	Icon     int    `json:"icon"`
	Message  string `json:"message,omitempty"`
}

var activities = map[string]string{"inGame": "In game", "inQueue": "In queue", "championSelect": "Champion select", "outOfGame": ""}

func handleFriends(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	c, err := client()
	if err != nil {
		writeJSONError(w, 503, err.Error())
		return
	}
	raw, err := lcuJSON(c, "/lol-chat/v1/friends")
	if err != nil {
		writeJSONError(w, 502, err.Error())
		return
	}
	var in []struct {
		GameName      string `json:"gameName"`
		GameTag       string `json:"gameTag"`
		Name          string `json:"name"`
		Availability  string `json:"availability"`
		Icon          int    `json:"icon"`
		StatusMessage string `json:"statusMessage"`
		Product       string `json:"product"`
		Lol           struct {
			GameStatus    string `json:"gameStatus"`
			ChampionID    string `json:"championId"`
			GameQueueType string `json:"gameQueueType"`
		} `json:"lol"`
	}
	json.Unmarshal(raw, &in)
	out := []friend{}
	for _, f := range in {
		fr := friend{Name: f.Name, Status: f.Availability, Icon: f.Icon, Message: f.StatusMessage}
		if f.GameName != "" {
			fr.Name = f.GameName + "#" + f.GameTag
		}
		if fr.Status == "chat" {
			fr.Status = "online"
		}
		if fr.Status != "offline" && f.Product == "league_of_legends" {
			gs := f.Lol.GameStatus
			if a, ok := activities[gs]; ok {
				fr.Activity = a
			} else if strings.HasPrefix(gs, "hosting_") {
				fr.Activity = "In lobby"
			}
			if fr.Activity == "In game" || fr.Activity == "Champion select" {
				json.Unmarshal([]byte(f.Lol.ChampionID), &fr.Champion)
			}
			fr.Queue = f.Lol.GameQueueType
		}
		out = append(out, fr)
	}
	rank := func(f friend) int { // in game first, then other activity, online, away, mobile, offline
		switch {
		case f.Status == "offline":
			return 5
		case f.Activity == "In game":
			return 0
		case f.Activity != "":
			return 1
		case f.Status == "online":
			return 2
		case f.Status == "mobile":
			return 4
		}
		return 3
	}
	sort.SliceStable(out, func(i, j int) bool {
		if a, b := rank(out[i]), rank(out[j]); a != b {
			return a < b
		}
		return strings.ToLower(out[i].Name) < strings.ToLower(out[j].Name)
	})
	json.NewEncoder(w).Encode(out)
}

// handlePhase answers the client's gameflow phase ("None", "ReadyCheck", "InProgress", ...): cheap enough
// for the window to ask every second, so a found match can be announced right away.
func handlePhase(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	c, err := client()
	if err != nil {
		writeJSONError(w, 503, err.Error())
		return
	}
	raw, err := lcuJSON(c, "/lol-gameflow/v1/gameflow-phase")
	if err != nil {
		writeJSONError(w, 502, err.Error())
		return
	}
	json.NewEncoder(w).Encode(map[string]json.RawMessage{"phase": raw})
}

// ---------- leaderboard: you and your friends by ranked solo/duo ----------

type friendRank struct {
	Name   string  `json:"name"`
	Me     bool    `json:"me,omitempty"`
	Rank   string  `json:"rank"` // "Gold II · 45 LP", "Unranked"
	Tier   string  `json:"tier"`
	Wins   int     `json:"wins"`
	Losses int     `json:"losses"`
	Score  int     `json:"-"`
	Met    meeting `json:"met"`
}

var (
	boardMu sync.Mutex
	boardAt time.Time
	board   []friendRank
)

var tiers = []string{"IRON", "BRONZE", "SILVER", "GOLD", "PLATINUM", "EMERALD", "DIAMOND", "MASTER", "GRANDMASTER", "CHALLENGER"}

// rankScore orders ranks: tier, then division (IV lowest), then LP. Unranked is -1.
func rankScore(tier, div string, lp int) int {
	for i, t := range tiers {
		if t == tier {
			d := map[string]int{"IV": 0, "III": 1, "II": 2, "I": 3}[div]
			return i*400 + d*100 + lp
		}
	}
	return -1
}

// handleFriendRank answers your friends (and you) sorted by solo/duo rank. Each friend costs one ranked
// lookup, so the list is rebuilt at most every 10 minutes.
func handleFriendRank(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	c, err := client()
	if err != nil || metPuuid == "" {
		writeJSONError(w, 503, "Waiting for the client")
		return
	}
	boardMu.Lock()
	defer boardMu.Unlock()
	if board != nil && time.Since(boardAt) < 10*time.Minute {
		json.NewEncoder(w).Encode(board)
		return
	}
	raw, err := lcuJSON(c, "/lol-chat/v1/friends")
	if err != nil {
		writeJSONError(w, 502, err.Error())
		return
	}
	var in []struct{ GameName, GameTag, Puuid string }
	json.Unmarshal(raw, &in)
	type who struct {
		name, puuid string
		me          bool
	}
	people := []who{{"You", metPuuid, true}}
	for _, f := range in {
		if f.Puuid != "" && f.GameName != "" {
			people = append(people, who{f.GameName + "#" + f.GameTag, f.Puuid, false})
		}
	}
	meets := metMeetings(metPuuid)
	out := make([]friendRank, len(people))
	var wg sync.WaitGroup
	slots := make(chan struct{}, 3)
	for i, p := range people {
		wg.Add(1)
		go func() {
			defer wg.Done()
			slots <- struct{}{}
			defer func() { <-slots }()
			fr := friendRank{Name: p.name, Me: p.me, Rank: "Unranked", Score: -1}
			if !p.me {
				fr.Met = meets[p.puuid]
			}
			var ranked struct {
				QueueMap map[string]struct {
					Tier, Division string
					LeaguePoints   int
					Wins, Losses   int
				} `json:"queueMap"`
			}
			if raw, err := lcuJSON(c, "/lol-ranked/v1/ranked-stats/"+url.PathEscape(p.puuid)); err == nil && json.Unmarshal(raw, &ranked) == nil {
				if q, ok := ranked.QueueMap["RANKED_SOLO_5x5"]; ok && q.Tier != "" && q.Tier != "NONE" {
					fr.Tier, fr.Wins, fr.Losses = q.Tier, q.Wins, q.Losses
					fr.Score = rankScore(q.Tier, q.Division, q.LeaguePoints)
					fr.Rank = strings.Title(strings.ToLower(q.Tier))
					if fr.Score < 7*400 { // Master and up have no division
						fr.Rank += " " + q.Division
					}
					fr.Rank += fmt.Sprintf(" · %d LP", q.LeaguePoints)
				}
			}
			out[i] = fr
		}()
	}
	wg.Wait()
	sort.SliceStable(out, func(i, j int) bool { return out[i].Score > out[j].Score })
	board, boardAt = out, time.Now()
	json.NewEncoder(w).Encode(out)
}
