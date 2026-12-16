package main

// Skins for the champion wall and the banner picker: art from League's files, and which ones you own from the client.

import (
	"encoding/json"
	"fmt"
	"log"
	"net/http"
	"sort"
)

type skin struct {
	ID     int    `json:"id"` // champion id * 1000 + skin number
	Name   string `json:"name"`
	Base   bool   `json:"base"`
	Tile   string `json:"tile"`
	Splash string `json:"splash"`
	Rarity string `json:"rarity"`
	Owned  bool   `json:"owned"`
}

// buildSkins slims the game's skin list. owned is the client's own list, or nil while League is closed.
func buildSkins(all, owned json.RawMessage) ([]skin, error) {
	var in map[string]struct {
		ID     int    `json:"id"`
		Name   string `json:"name"`
		Base   bool   `json:"isBase"`
		Tile   string `json:"tilePath"`
		Splash string `json:"uncenteredSplashPath"`
		Rarity string `json:"rarity"`
	}
	if err := json.Unmarshal(all, &in); err != nil {
		return nil, err
	}
	have := map[int]bool{}
	if owned != nil {
		var list []struct {
			ID        int `json:"id"`
			Ownership struct {
				Owned bool `json:"owned"`
			} `json:"ownership"`
		}
		if err := json.Unmarshal(owned, &list); err != nil {
			return nil, err
		}
		for _, s := range list {
			have[s.ID] = s.Ownership.Owned
		}
	}
	out := []skin{}
	for _, s := range in {
		if s.ID < 10_000_000 { // higher ids are copies of champions for special modes
			out = append(out, skin{s.ID, s.Name, s.Base, s.Tile, s.Splash, s.Rarity, have[s.ID]})
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out, nil
}

// handleSkins answers {"live": whether ownership is known, "skins": [...]}.
func handleSkins(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	all, _, err := gameData("/lol-game-data/assets/v1/skins.json")
	if err != nil {
		writeJSONError(w, 503, err.Error())
		return
	}
	var owned json.RawMessage
	if c, err := client(); err == nil {
		var me struct {
			ID int64 `json:"summonerId"`
		}
		raw, err := lcuJSON(c, endpoints["summoner"])
		if err == nil {
			if err = json.Unmarshal(raw, &me); err == nil {
				owned, err = lcuJSON(c, fmt.Sprintf("/lol-champions/v1/inventories/%d/skins-minimal", me.ID))
			}
		}
		if err != nil {
			log.Printf("  (owned skins unavailable: %v)", err)
			owned = nil
		}
	}
	skins, err := buildSkins(all, owned)
	if err != nil {
		writeJSONError(w, 502, err.Error())
		return
	}
	json.NewEncoder(w).Encode(map[string]any{"live": owned != nil, "skins": skins})
}
