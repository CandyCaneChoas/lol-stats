package main

// The story of one finished game for the report card: your team's gold lead minute by minute, with kills
// and objectives. Read from the client's match history after the game, never while one is running.

import (
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"sync"
)

type tlPoint struct {
	T    int64 `json:"t"`    // ms into the game
	Lead int   `json:"lead"` // your team's gold minus the enemy's
}

type tlEvent struct {
	T      int64  `json:"t"`
	Kind   string `json:"kind"`             // kill, tower, inhibitor, dragon, baron, herald, grubs
	Ours   bool   `json:"ours"`             // your team got it
	Me     string `json:"me,omitempty"`     // your part in a kill: kill, death or assist
	Killer int    `json:"killer,omitempty"` // champion ids
	Victim int    `json:"victim,omitempty"`
}

type timeline struct {
	Points []tlPoint `json:"points"`
	Events []tlEvent `json:"events"`
}

var monsterKinds = map[string]string{"DRAGON": "dragon", "BARON_NASHOR": "baron", "RIFTHERALD": "herald", "HORDE": "grubs"}

// buildTimeline boils the client's frame-by-frame record down to what the chart draws. It returns an error
// when the record can't give a two-team gold lead (no frames, Arena's many small teams, or you're not in it).
func buildTimeline(game, frames json.RawMessage, puuid string) (timeline, error) {
	out := timeline{Points: []tlPoint{}, Events: []tlEvent{}}
	var g struct {
		Mode string `json:"gameMode"`
		Ids  []struct {
			ID     int `json:"participantId"`
			Player struct {
				Puuid string `json:"puuid"`
			} `json:"player"`
		} `json:"participantIdentities"`
		Ps []struct {
			ID    int `json:"participantId"`
			Team  int `json:"teamId"`
			Champ int `json:"championId"`
		} `json:"participants"`
	}
	var tl struct {
		Frames []struct {
			T  int64 `json:"timestamp"`
			Ps map[string]struct {
				ID   int `json:"participantId"`
				Gold int `json:"totalGold"`
			} `json:"participantFrames"`
			Events []struct {
				Type    string `json:"type"`
				T       int64  `json:"timestamp"`
				Killer  int    `json:"killerId"`
				Victim  int    `json:"victimId"`
				Assists []int  `json:"assistingParticipantIds"`
				Team    int    `json:"teamId"` // buildings: the side that lost it
				Build   string `json:"buildingType"`
				Monster string `json:"monsterType"`
			} `json:"events"`
		} `json:"frames"`
	}
	if err := json.Unmarshal(game, &g); err != nil {
		return out, err
	}
	if err := json.Unmarshal(frames, &tl); err != nil {
		return out, err
	}
	if g.Mode == "CHERRY" {
		return out, fmt.Errorf("Arena has no two-team gold lead")
	}
	team, champ, me := map[int]int{}, map[int]int{}, 0
	for _, p := range g.Ps {
		team[p.ID], champ[p.ID] = p.Team, p.Champ
	}
	for _, p := range g.Ids {
		if p.Player.Puuid == puuid {
			me = p.ID
		}
	}
	mine := team[me]
	if me == 0 || mine == 0 {
		return out, fmt.Errorf("you aren't in this game's record")
	}
	for _, f := range tl.Frames {
		lead := 0
		for _, p := range f.Ps {
			if team[p.ID] == mine {
				lead += p.Gold
			} else {
				lead -= p.Gold
			}
		}
		if len(f.Ps) > 0 {
			out.Points = append(out.Points, tlPoint{f.T, lead})
		}
		for _, e := range f.Events {
			ev := tlEvent{T: e.T}
			switch e.Type {
			case "CHAMPION_KILL":
				if team[e.Victim] == 0 {
					continue
				}
				ev.Kind, ev.Ours, ev.Killer, ev.Victim = "kill", team[e.Victim] != mine, champ[e.Killer], champ[e.Victim] // an execution has no killer
				switch {
				case e.Victim == me:
					ev.Me = "death"
				case e.Killer == me:
					ev.Me = "kill"
				default:
					for _, a := range e.Assists {
						if a == me {
							ev.Me = "assist"
						}
					}
				}
			case "BUILDING_KILL":
				ev.Kind, ev.Ours = "tower", e.Team != mine
				if e.Build == "INHIBITOR_BUILDING" {
					ev.Kind = "inhibitor"
				}
			case "ELITE_MONSTER_KILL":
				if ev.Kind = monsterKinds[e.Monster]; ev.Kind == "" || team[e.Killer] == 0 {
					continue
				}
				ev.Ours = team[e.Killer] == mine
			default:
				continue
			}
			out.Events = append(out.Events, ev)
		}
	}
	if len(out.Points) < 2 {
		return out, fmt.Errorf("this game has no minute-by-minute record")
	}
	return out, nil
}

var (
	timelineMu    sync.Mutex
	timelineCache = map[int64][]byte{} // finished games never change
)

// handleTimeline: GET /api/timeline/<gameId>, one of your own finished games.
func handleTimeline(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	id, ok := idSuffix(r, "/api/timeline/")
	if !ok {
		writeJSONError(w, 400, "bad game id")
		return
	}
	timelineMu.Lock()
	body := timelineCache[id]
	timelineMu.Unlock()
	if body == nil {
		c, err := client()
		if err != nil || metPuuid == "" { // no client, or it hasn't said who you are yet: worth asking again
			writeJSONError(w, 503, "Waiting for the League client")
			return
		}
		game, err := lcuJSON(c, fmt.Sprintf("/lol-match-history/v1/games/%d", id))
		var frames json.RawMessage
		if err == nil {
			frames, err = lcuJSON(c, fmt.Sprintf("/lol-match-history/v1/game-timelines/%d", id))
		}
		if err != nil {
			code := 502 // the client has no record of it
			var te transportErr
			if errors.As(err, &te) {
				code = 503
			}
			writeJSONError(w, code, err.Error())
			return
		}
		tl, err := buildTimeline(game, frames, metPuuid)
		if err != nil {
			writeJSONError(w, 404, err.Error())
			return
		}
		body, _ = json.Marshal(tl)
		timelineMu.Lock()
		timelineCache[id] = body
		timelineMu.Unlock()
	}
	w.Write(body)
}
