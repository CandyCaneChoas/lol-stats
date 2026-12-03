package main

// "Players you've met" augment stats. Your own augment games only number a few dozen, so the engine
// widens the sample in the background: it reads the full record of each of your augment games (all
// players in it), then the recent games of every player it found there. Each player's picks are saved to
// %APPDATA%\LoLStats\met\<your puuid>.json, so the scan only ever fetches what it hasn't seen.
// Everything comes from the League client's own match history; nothing is read from other websites.

import (
	"encoding/json"
	"io"
	"log"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	metMaxAge   = 60 * 24 * time.Hour // picks older than this are dropped (patches change augments)
	metRescan   = 7 * 24 * time.Hour  // a player's recent games are checked again after a week
	metMaxPicks = 30000
)

type metPick struct {
	T int64  `json:"t"` // game start, unix ms
	M string `json:"m"` // game mode (KIWI = ARAM: Mayhem, CHERRY = Arena)
	C int    `json:"c"` // champion id
	A []int  `json:"a"` // augment ids
	W bool   `json:"w"`
}

type metFile struct {
	Picks   map[string]metPick `json:"picks"`   // "gameId:puuid" -> that player's picks in that game
	Players map[string]int64   `json:"players"` // puuid -> when their games were last read (0 = not yet)
	Games   map[string]bool    `json:"games"`   // your games whose full record has been read
}

var (
	metMu    sync.Mutex // guards the file
	metScan  sync.Mutex // one scan at a time
	metPuuid string     // the signed-in account, set by the dashboard's refresh
	// why the scan isn't reading right now, shown next to its progress ("" while it reads or when done)
	metWhyMu sync.Mutex
	metWhy   string
)

func setMetWhy(s string) { metWhyMu.Lock(); metWhy = s; metWhyMu.Unlock() }

func metPath(puuid string) string {
	dir, err := os.UserConfigDir()
	if err != nil {
		dir = "."
	}
	return filepath.Join(dir, "LoLStats", "met", puuid+".json")
}

func loadMet(puuid string) metFile {
	m := metFile{}
	if b, err := os.ReadFile(metPath(puuid)); err == nil {
		json.Unmarshal(b, &m)
	}
	if m.Picks == nil {
		m.Picks = map[string]metPick{}
	}
	if m.Players == nil {
		m.Players = map[string]int64{}
	}
	if m.Games == nil {
		m.Games = map[string]bool{}
	}
	return m
}

// gameRecord is the part of a match-history game the scan needs. The full record (/games/{id}) has every
// player; a player's match list has the same shape with only that player in it.
type gameRecord struct {
	GameID       int64  `json:"gameId"`
	GameCreation int64  `json:"gameCreation"`
	GameMode     string `json:"gameMode"`
	Ids          []struct {
		ID     int `json:"participantId"`
		Player struct {
			Puuid string `json:"puuid"`
		} `json:"player"`
	} `json:"participantIdentities"`
	Ps []struct {
		ID    int `json:"participantId"`
		Champ int `json:"championId"`
		Stats struct {
			Win   bool `json:"win"`
			Place int  `json:"subteamPlacement"` // Arena only: 1-8
			A1    int  `json:"playerAugment1"`
			A2    int  `json:"playerAugment2"`
			A3    int  `json:"playerAugment3"`
			A4    int  `json:"playerAugment4"`
			A5    int  `json:"playerAugment5"`
			A6    int  `json:"playerAugment6"`
		} `json:"stats"`
	} `json:"participants"`
}

// picks returns each player's augments in the game (players without augments are skipped).
// fallback is used as the puuid when the record doesn't name the player (a match list's own entries).
func (g gameRecord) picks(fallback string) map[string]metPick {
	who := map[int]string{}
	for _, p := range g.Ids {
		who[p.ID] = p.Player.Puuid
	}
	out := map[string]metPick{}
	for _, p := range g.Ps {
		s := p.Stats
		var augs []int
		for _, a := range []int{s.A1, s.A2, s.A3, s.A4, s.A5, s.A6} {
			if a != 0 {
				augs = append(augs, a)
			}
		}
		pu := who[p.ID]
		if pu == "" {
			pu = fallback
		}
		if len(augs) == 0 || pu == "" {
			continue
		}
		win := s.Win
		if s.Place > 0 { // Arena: top 4 of 8 counts as a win, matching the dashboard
			win = s.Place <= 4
		}
		out[pu] = metPick{g.GameCreation, g.GameMode, p.Champ, augs, win}
	}
	return out
}

// scanMet runs one background pass: new augment games of yours first, then every player not read in the
// last week. Progress is saved every 10 players, so quitting loses little.
func scanMet(puuid string) {
	if !metScan.TryLock() {
		return
	}
	defer metScan.Unlock()
	c, err := client()
	if err != nil {
		setMetWhy("waiting for the League client")
		return
	}
	setMetWhy("")
	historyMu.Lock()
	h := loadHistory(puuid)
	historyMu.Unlock()
	metMu.Lock()
	m := loadMet(puuid)
	metMu.Unlock()

	// One request at a time: the client fetches other players' games from Riot one by one (3-8 s each),
	// so parallel requests only queue up inside it and would slow the dashboard's own requests.
	var mu sync.Mutex
	gone, fails := false, 0 // the client went away (3 failures in a row): stop and try again on a later refresh
	run := func(jobs []string, do func(string)) {
		for _, j := range jobs {
			if !gone && busyPlaying(c) {
				gone = true // stop; the next refresh after the game starts a new pass
				setMetWhy("paused while you're in champ select or a game")
			}
			if gone {
				return
			}
			do(j)
		}
	}
	fetch := func(path string) (json.RawMessage, bool) {
		raw, err := metGet(c, path)
		if err != nil {
			if fails++; fails >= 3 {
				gone = true
				setMetWhy("the League client stopped answering; it tries again in a minute")
			}
			return nil, false
		}
		fails = 0
		return raw, true
	}
	cutoff := time.Now().Add(-metMaxAge).UnixMilli()
	add := func(gameID int64, picks map[string]metPick) { // caller holds mu
		for pu, p := range picks {
			if p.T < cutoff {
				continue
			}
			m.Picks[strconv.FormatInt(gameID, 10)+":"+pu] = p
			if _, ok := m.Players[pu]; !ok && pu != puuid {
				m.Players[pu] = 0
			}
		}
	}

	// 1. your augment games: read the full record to meet everyone in them
	var mine []string
	for k, raw := range h.Games {
		var g gameRecord
		if m.Games[k] || json.Unmarshal(raw, &g) != nil || g.GameCreation < cutoff || len(g.picks(puuid)) == 0 {
			continue
		}
		mine = append(mine, k)
	}
	run(mine, func(k string) {
		raw, ok := fetch("/lol-match-history/v1/games/" + k)
		if !ok {
			return
		}
		var g gameRecord
		mu.Lock()
		defer mu.Unlock()
		if raw != nil && json.Unmarshal(raw, &g) == nil {
			add(g.GameID, g.picks(""))
		}
		m.Games[k] = true // also when the client no longer has it, so it isn't asked for again
	})
	saveMet(puuid, &m, &mu)

	// 2. everyone you've met: their recent games
	var todo []string
	stale := time.Now().Add(-metRescan).UnixMilli()
	for pu, at := range m.Players {
		if at < stale {
			todo = append(todo, pu)
		}
	}
	for len(todo) > 0 && !gone {
		n := min(3, len(todo)) // save often: closing the app mid-batch loses the batch
		run(todo[:n], func(pu string) {
			raw, ok := fetch("/lol-match-history/v1/products/lol/" + url.PathEscape(pu) + "/matches?begIndex=0&endIndex=49")
			if !ok {
				return
			}
			var list struct {
				Games struct {
					Games []gameRecord `json:"games"`
				} `json:"games"`
			}
			mu.Lock()
			defer mu.Unlock()
			if raw != nil && json.Unmarshal(raw, &list) == nil {
				for _, g := range list.Games.Games {
					p := g.picks(pu)
					if mine, ok := p[pu]; ok { // only this player: the list may name others too
						add(g.GameID, map[string]metPick{pu: mine})
					}
				}
			}
			m.Players[pu] = time.Now().UnixMilli()
		})
		todo = todo[n:]
		saveMet(puuid, &m, &mu)
	}
}

// busyPlaying reports champ select or a game in progress: the scan waits so it never slows the client then.
func busyPlaying(c *lcuCreds) bool {
	raw, _ := metGet(c, "/lol-gameflow/v1/gameflow-phase")
	var ph string
	json.Unmarshal(raw, &ph)
	switch ph {
	case "ChampSelect", "GameStart", "InProgress", "Reconnect":
		return true
	}
	return false
}

// metHTTP is the dashboard's client connection with a longer timeout, for the slow match lists.
var metHTTP = &http.Client{Timeout: 45 * time.Second, Transport: lcuHTTP.Transport}

// metGet is lcuJSON without forgetting the client on a timeout: a slow answer here says nothing about
// the client being gone. A status error returns (nil, nil): that player is skipped, not retried.
func metGet(c *lcuCreds, path string) (json.RawMessage, error) {
	req, err := http.NewRequest("GET", "https://127.0.0.1:"+c.Port+path, nil)
	if err != nil {
		return nil, err
	}
	req.SetBasicAuth("riot", c.Token)
	req.Header.Set("Accept", "application/json")
	resp, err := metHTTP.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	body, err := io.ReadAll(io.LimitReader(resp.Body, 8<<20))
	if err != nil {
		return nil, err
	}
	if resp.StatusCode != 200 || !json.Valid(body) {
		return nil, nil
	}
	return body, nil
}

// saveMet drops picks past the age limit (and the oldest past the size cap) and writes the file.
func saveMet(puuid string, m *metFile, mu *sync.Mutex) {
	mu.Lock()
	defer mu.Unlock()
	cutoff := time.Now().Add(-metMaxAge).UnixMilli()
	for k, p := range m.Picks {
		if p.T < cutoff {
			delete(m.Picks, k)
		}
	}
	for len(m.Picks) > metMaxPicks { // rare: drop the oldest tenth
		var oldest int64 = 1 << 62
		for _, p := range m.Picks {
			oldest = min(oldest, p.T)
		}
		limit := oldest + (time.Now().UnixMilli()-oldest)/10
		for k, p := range m.Picks {
			if p.T <= limit {
				delete(m.Picks, k)
			}
		}
	}
	metMu.Lock()
	defer metMu.Unlock()
	if err := writeFileAtomic(metPath(puuid), m); err != nil {
		log.Printf("  (couldn't save met players: %v)", err)
	}
}

type metAug struct {
	N int `json:"n"` // players who took it
	W int `json:"w"` // ...and won
}

type metMode struct {
	Players int                          `json:"players"` // player-games counted in this mode
	Augs    map[string]metAug            `json:"augs"`    // augment id -> picks
	Champs  map[string]int               `json:"champs"`  // champion id -> player-games
	ByChamp map[string]map[string]metAug `json:"byChamp"` // champion id -> augment id -> picks
}

// metSummary totals the saved picks per game mode.
func metSummary(m metFile) map[string]*metMode {
	out := map[string]*metMode{}
	for _, p := range m.Picks {
		mm := out[p.M]
		if mm == nil {
			mm = &metMode{Augs: map[string]metAug{}, Champs: map[string]int{}, ByChamp: map[string]map[string]metAug{}}
			out[p.M] = mm
		}
		mm.Players++
		c := strconv.Itoa(p.C)
		mm.Champs[c]++
		if mm.ByChamp[c] == nil {
			mm.ByChamp[c] = map[string]metAug{}
		}
		seen := map[int]bool{}
		for _, a := range p.A {
			if seen[a] {
				continue
			}
			seen[a] = true
			k := strconv.Itoa(a)
			x := mm.Augs[k]
			y := mm.ByChamp[c][k]
			x.N, y.N = x.N+1, y.N+1
			if p.W {
				x.W, y.W = x.W+1, y.W+1
			}
			mm.Augs[k], mm.ByChamp[c][k] = x, y
		}
	}
	return out
}

// handleMet serves the totals for the dashboard: {"players": met, "read": scanned, "modes": {...}}.
func handleMet(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	if metPuuid == "" {
		writeJSONError(w, 503, "Waiting for your account")
		return
	}
	metMu.Lock()
	m := loadMet(metPuuid)
	metMu.Unlock()
	read := 0
	for _, at := range m.Players {
		if at > 0 {
			read++
		}
	}
	metWhyMu.Lock()
	why := metWhy
	metWhyMu.Unlock()
	json.NewEncoder(w).Encode(map[string]any{"players": len(m.Players), "read": read, "scanning": !metScanIdle(), "why": why, "modes": metSummary(m)})
}

func metScanIdle() bool {
	if metScan.TryLock() {
		metScan.Unlock()
		return true
	}
	return false
}

// metGames turns the saved picks of one mode into games of gamePicks, for the overlay's augment plate.
func metGames(mode string) [][]gamePick {
	if metPuuid == "" {
		return nil
	}
	metMu.Lock()
	m := loadMet(metPuuid)
	metMu.Unlock()
	byGame := map[string][]gamePick{}
	for k, p := range m.Picks {
		if p.M == mode {
			g := k[:strings.IndexByte(k, ':')]
			byGame[g] = append(byGame[g], gamePick{p.C, p.A, p.W})
		}
	}
	out := make([][]gamePick, 0, len(byGame))
	for _, g := range byGame {
		out = append(out, g)
	}
	return out
}

// handleMetAug serves one augment in detail, for the dashboard's augment page: which champions win with
// it and which augments it pairs best with, among the players you've met. ?id=<augment id>
func handleMetAug(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	id, err := strconv.Atoi(r.URL.Query().Get("id"))
	if err != nil || metPuuid == "" {
		writeJSONError(w, 400, "Pick an augment")
		return
	}
	metMu.Lock()
	m := loadMet(metPuuid)
	metMu.Unlock()
	json.NewEncoder(w).Encode(metAugDetail(m, id))
}

// metAugDetail counts, over every saved pick that includes augment id: picks and wins per champion and
// per other augment taken in the same game.
func metAugDetail(m metFile, id int) map[string]any {
	total, champs, pairs := metAug{}, map[string]metAug{}, map[string]metAug{}
	for _, p := range m.Picks {
		has := false
		for _, a := range p.A {
			has = has || a == id
		}
		if !has {
			continue
		}
		bump := func(x metAug) metAug {
			x.N++
			if p.W {
				x.W++
			}
			return x
		}
		total = bump(total)
		c := strconv.Itoa(p.C)
		champs[c] = bump(champs[c])
		seen := map[int]bool{id: true}
		for _, a := range p.A {
			if !seen[a] {
				seen[a] = true
				k := strconv.Itoa(a)
				pairs[k] = bump(pairs[k])
			}
		}
	}
	return map[string]any{"id": id, "n": total.N, "w": total.W, "champs": champs, "pairs": pairs}
}

// meeting is your history with one player, from games of yours the scan has read in full.
type meeting struct {
	With     int `json:"with"`     // games on your team
	WithWins int `json:"withWins"` // ...that you won
	Vs       int `json:"vs"`       // games against you
	VsWins   int `json:"vsWins"`   // ...that you won
}

var (
	meetMu    sync.Mutex
	meetFor   string
	meetAt    time.Time
	meetCache map[string]meeting
)

// metMeetings returns, for every player you've shared a game with, how those games went. Same team is
// read from the result (same win/loss), so Arena games, where 4 of 8 teams can "win", are left out.
// Cached for a minute: the scout asks every few seconds.
func metMeetings(me string) map[string]meeting {
	meetMu.Lock()
	defer meetMu.Unlock()
	if me == "" {
		return nil
	}
	if meetFor == me && time.Since(meetAt) < time.Minute {
		return meetCache
	}
	metMu.Lock()
	m := loadMet(me)
	metMu.Unlock()
	meetFor, meetAt, meetCache = me, time.Now(), meetingsFrom(m, me)
	return meetCache
}

func meetingsFrom(m metFile, me string) map[string]meeting {
	type seat struct {
		pu  string
		win bool
	}
	games := map[string][]seat{}
	mine := map[string]bool{} // gameId -> did you win
	for k, p := range m.Picks {
		if p.M == "CHERRY" {
			continue
		}
		i := strings.IndexByte(k, ':')
		g, pu := k[:i], k[i+1:]
		if pu == me {
			mine[g] = p.W
		} else {
			games[g] = append(games[g], seat{pu, p.W})
		}
	}
	out := map[string]meeting{}
	for g, won := range mine {
		for _, s := range games[g] {
			x := out[s.pu]
			if s.win == won {
				x.With++
				if won {
					x.WithWins++
				}
			} else {
				x.Vs++
				if won {
					x.VsWins++
				}
			}
			out[s.pu] = x
		}
	}
	return out
}
