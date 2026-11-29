package main

// Friends list and the client's current phase, for the window's Friends panel and match-found alert.

import (
	"encoding/json"
	"net/http"
	"sort"
	"strings"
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
