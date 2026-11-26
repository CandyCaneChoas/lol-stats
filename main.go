// LoL Stats - a small desktop tool that connects to the locally running
// League of Legends client (the "LCU" API) and shows your account statistics
// in a dashboard in its own window.
//
// Build for Windows:  GOOS=windows GOARCH=amd64 go build -ldflags="-s -w -H windowsgui" -o LoLStats.exe .
package main

import (
	"crypto/tls"
	"embed"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"fyne.io/systray"
	webview2 "github.com/jchv/go-webview2"
)

//go:embed web
var webFS embed.FS

// ---------- Finding the League client ----------

type lcuCreds struct {
	Port  string
	Token string
}

var (
	portRe  = regexp.MustCompile(`--app-port=["]?(\d+)`)
	tokenRe = regexp.MustCompile(`--remoting-auth-token=["]?([\w-]+)`)
)

// findClient locates the running League client and returns its port + auth token.
func findClient() (*lcuCreds, error) {
	// Manual override (handy for testing / unusual setups).
	if p, t := os.Getenv("LCU_PORT"), os.Getenv("LCU_TOKEN"); p != "" && t != "" {
		return &lcuCreds{p, t}, nil
	}

	// 1) Ask Windows for the command line of the running client process.
	if runtime.GOOS == "windows" {
		cmd := exec.Command("powershell", "-NoProfile", "-NonInteractive", "-Command",
			`Get-CimInstance Win32_Process -Filter "name='LeagueClientUx.exe'" | Select-Object -ExpandProperty CommandLine`)
		// The app has no console, so without this every lookup would pop up a PowerShell window.
		cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: 0x08000000} // CREATE_NO_WINDOW
		out, err := cmd.Output()
		if err == nil {
			s := string(out)
			pm, tm := portRe.FindStringSubmatch(s), tokenRe.FindStringSubmatch(s)
			if pm != nil && tm != nil {
				return &lcuCreds{pm[1], tm[1]}, nil
			}
		}
	} else if runtime.GOOS == "darwin" {
		out, err := exec.Command("sh", "-c", "ps -A -o args | grep LeagueClientUx").Output()
		if err == nil {
			s := string(out)
			pm, tm := portRe.FindStringSubmatch(s), tokenRe.FindStringSubmatch(s)
			if pm != nil && tm != nil {
				return &lcuCreds{pm[1], tm[1]}, nil
			}
		}
	}

	// 2) Fall back to the lockfile in the install folder.
	candidates := []string{}
	if dir := os.Getenv("LOL_DIR"); dir != "" {
		candidates = append(candidates, filepath.Join(dir, "lockfile"))
	}
	if exe, err := os.Executable(); err == nil {
		candidates = append(candidates, filepath.Join(filepath.Dir(exe), "lockfile"))
	}
	for _, drive := range []string{"C", "D", "E", "F"} {
		candidates = append(candidates,
			drive+`:\Riot Games\League of Legends\lockfile`,
			drive+`:\Program Files\Riot Games\League of Legends\lockfile`,
			drive+`:\Games\Riot Games\League of Legends\lockfile`,
		)
	}
	candidates = append(candidates, "/Applications/League of Legends.app/Contents/LoL/lockfile")

	for _, path := range candidates {
		data, err := os.ReadFile(path)
		if err != nil {
			continue
		}
		// Format: name:pid:port:password:protocol
		parts := strings.Split(strings.TrimSpace(string(data)), ":")
		if len(parts) >= 5 {
			return &lcuCreds{parts[2], parts[3]}, nil
		}
	}
	return nil, errors.New("League of Legends client not found - open the client and log in")
}

// ---------- Talking to the client ----------

// The client uses a self-signed certificate on 127.0.0.1, so we skip
// verification for this local-only connection.
var lcuHTTP = &http.Client{
	Timeout: 15 * time.Second,
	Transport: &http.Transport{
		TLSClientConfig:     &tls.Config{InsecureSkipVerify: true},
		MaxIdleConns:        64,
		MaxIdleConnsPerHost: 64, // the page requests dozens of icons at once; reuse connections instead of re-handshaking
		IdleConnTimeout:     90 * time.Second,
	},
}

// client returns cached connection details, discovering them only when needed. Discovery is
// expensive (it spawns PowerShell on Windows), so it must never run once per request.
var (
	credsMu  sync.Mutex
	credsVal *lcuCreds
	credsAt  time.Time
)

func client() (*lcuCreds, error) {
	credsMu.Lock()
	defer credsMu.Unlock()
	if credsVal != nil && time.Since(credsAt) < 10*time.Minute {
		return credsVal, nil
	}
	c, err := findClient()
	if err != nil {
		return nil, err
	}
	credsVal, credsAt = c, time.Now()
	log.Printf("found the League client on port %s", c.Port)
	return c, nil
}

// forgetClient drops the cached details after a connection failure (client closed or restarted).
func forgetClient() {
	credsMu.Lock()
	credsVal = nil
	credsMu.Unlock()
}

func lcuGet(c *lcuCreds, path string) (*http.Response, error) {
	req, err := http.NewRequest("GET", "https://127.0.0.1:"+c.Port+path, nil)
	if err != nil {
		return nil, err
	}
	auth := base64.StdEncoding.EncodeToString([]byte("riot:" + c.Token))
	req.Header.Set("Authorization", "Basic "+auth)
	req.Header.Set("Accept", "application/json")
	return lcuHTTP.Do(req)
}

// transportErr marks a failure to reach the client at all (connection refused,
// reset, TLS error), as opposed to an endpoint that answered with an error status.
type transportErr struct{ err error }

func (t transportErr) Error() string { return t.err.Error() }

func lcuJSON(c *lcuCreds, path string) (json.RawMessage, error) {
	resp, err := lcuGet(c, path)
	if err != nil {
		forgetClient()
		return nil, transportErr{err}
	}
	defer resp.Body.Close()
	body, err := io.ReadAll(resp.Body)
	if err != nil {
		forgetClient()
		return nil, transportErr{err}
	}
	if resp.StatusCode != 200 {
		return nil, fmt.Errorf("%s returned %d", path, resp.StatusCode)
	}
	if !json.Valid(body) {
		return nil, fmt.Errorf("%s returned invalid JSON", path)
	}
	return body, nil
}

// Endpoints gathered for the dashboard. Missing/failed ones are simply left out.
var endpoints = map[string]string{
	"summoner":  "/lol-summoner/v1/current-summoner",
	"ranked":    "/lol-ranked/v1/current-ranked-stats",
	"mastery":   "/lol-champion-mastery/v1/local-player/champion-mastery",
	"matches":   "/lol-match-history/v1/products/lol/current-summoner/matches?begIndex=0&endIndex=49",
	"champions": "/lol-game-data/assets/v1/champion-summary.json",
	"queues":    "/lol-game-queues/v1/queues",
	"honor":     "/lol-honor-v2/v1/profile",
	"wallet":    "/lol-inventory/v1/wallet?currencyTypes=%5B%22RP%22,%22lol_blue_essence%22%5D",
	"owned":     "/lol-champions/v1/owned-champions-minimal",
	"chat":      "/lol-chat/v1/me",
	"gameflow":  "/lol-gameflow/v1/gameflow-phase",
}

func handleData(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	c, err := client()
	if err != nil {
		w.WriteHeader(503)
		json.NewEncoder(w).Encode(map[string]string{"error": err.Error()})
		return
	}

	result := map[string]json.RawMessage{}
	eps := endpoints
	if player := strings.TrimSpace(r.URL.Query().Get("player")); player != "" {
		// Another player: the client's own profile lookup, so only what the in-client profile shows.
		if len(player) > 40 || !strings.Contains(player, "#") {
			writeJSONError(w, 400, "Type a Riot ID like Name#TAG")
			return
		}
		raw, err := lcuJSON(c, "/lol-summoner/v1/summoners?name="+url.QueryEscape(player))
		var s struct {
			Puuid string `json:"puuid"`
		}
		if err == nil {
			json.Unmarshal(raw, &s)
		}
		if s.Puuid == "" {
			log.Printf("  (lookup %q failed: %v)", player, err)
			writeJSONError(w, 404, "No player found with the Riot ID "+player)
			return
		}
		pu := url.PathEscape(s.Puuid)
		result["summoner"] = raw
		eps = map[string]string{
			"ranked":    "/lol-ranked/v1/ranked-stats/" + pu,
			"matches":   "/lol-match-history/v1/products/lol/" + pu + "/matches?begIndex=0&endIndex=49",
			"champions": endpoints["champions"],
			"queues":    endpoints["queues"],
			"gameflow":  endpoints["gameflow"],
		}
	}
	lost := false // set if any request failed to reach the client at all
	var mu sync.Mutex
	var wg sync.WaitGroup
	for key, path := range eps {
		wg.Add(1)
		go func(key, path string) {
			defer wg.Done()
			data, err := lcuJSON(c, path)
			mu.Lock()
			defer mu.Unlock()
			if err != nil {
				log.Printf("  (skipped %s: %v)", key, err)
				var te transportErr
				if errors.As(err, &te) {
					lost = true
				}
				return
			}
			result[key] = data
		}(key, path)
	}
	wg.Wait()

	// A partial answer (client disappeared mid-refresh) must not replace a good
	// dashboard with empty sections, so treat it like no answer at all.
	if lost || result["summoner"] == nil {
		msg := "Found the League client, but couldn't read your account. Make sure you're fully logged in."
		if lost {
			msg = "Lost the connection to the League client. Is it still running?"
		}
		w.WriteHeader(503)
		json.NewEncoder(w).Encode(map[string]string{"error": msg})
		return
	}
	json.NewEncoder(w).Encode(result)
}

// ---------- static game data (cached) and on-demand details ----------

type slimAsset struct {
	ID       int    `json:"id"`
	Name     string `json:"name"`
	IconPath string `json:"iconPath"`
}

var (
	staticMu   sync.Mutex
	staticData []byte
	staticAt   time.Time
	champMu    sync.Mutex
	champCache = map[int64][]byte{}
)

func writeJSONError(w http.ResponseWriter, code int, msg string) {
	w.WriteHeader(code)
	json.NewEncoder(w).Encode(map[string]string{"error": msg})
}

// slim fetches one of the client's big asset lists and keeps only id, name and icon.
func slim(c *lcuCreds, path string) ([]slimAsset, error) {
	raw, err := lcuJSON(c, path)
	if err != nil {
		return nil, err
	}
	var out []slimAsset
	if err := json.Unmarshal(raw, &out); err != nil {
		return nil, fmt.Errorf("%s: %v", path, err)
	}
	return out, nil
}

type augAsset struct {
	ID     int    `json:"id"`
	Name   string `json:"nameTRA"`
	Icon   string `json:"augmentSmallIconPath"`
	Rarity string `json:"rarity"`
}

// loadAugments reads the client's augment list (ARAM: Mayhem and Arena). It is optional:
// on failure it logs and returns nil so callers still work without names/icons.
func loadAugments(c *lcuCreds) []augAsset {
	var out []augAsset
	if raw, err := lcuJSON(c, "/lol-game-data/assets/v1/cherry-augments.json"); err != nil {
		log.Printf("  (augment list unavailable: %v)", err)
	} else if err := json.Unmarshal(raw, &out); err != nil {
		log.Printf("  (augment list unreadable: %v)", err)
	}
	return out
}

// handleStatic serves item, summoner-spell and rune names/icons, fetched from the client
// once and cached (they only change with a patch).
func handleStatic(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	staticMu.Lock()
	defer staticMu.Unlock()
	if staticData == nil || time.Since(staticAt) > 6*time.Hour {
		c, err := client()
		if err != nil {
			writeJSONError(w, 503, err.Error())
			return
		}
		items, err1 := slim(c, "/lol-game-data/assets/v1/items.json")
		spells, err2 := slim(c, "/lol-game-data/assets/v1/summoner-spells.json")
		perks, err3 := slim(c, "/lol-game-data/assets/v1/perks.json")
		if err := errors.Join(err1, err2, err3); err != nil {
			log.Printf("  (static game data unavailable: %v)", err)
			writeJSONError(w, 503, "static game data unavailable")
			return
		}
		staticData, _ = json.Marshal(map[string]any{"items": items, "spells": spells, "perks": perks, "augments": loadAugments(c)})
		staticAt = time.Now()
	}
	w.Header().Set("Cache-Control", "max-age=3600")
	w.Write(staticData)
}

// idSuffix reads a positive numeric id from the end of the request path.
func idSuffix(r *http.Request, prefix string) (int64, bool) {
	id, err := strconv.ParseInt(strings.TrimPrefix(r.URL.Path, prefix), 10, 64)
	return id, err == nil && id > 0
}

// handleChampion proxies the client's detailed champion data (title, roles, abilities, splash).
func handleChampion(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	id, ok := idSuffix(r, "/api/champion/")
	if !ok {
		writeJSONError(w, 400, "bad champion id")
		return
	}
	champMu.Lock()
	data, hit := champCache[id]
	champMu.Unlock()
	if !hit {
		c, err := client()
		if err != nil {
			writeJSONError(w, 503, err.Error())
			return
		}
		data, err = lcuJSON(c, fmt.Sprintf("/lol-game-data/assets/v1/champions/%d.json", id))
		if err != nil {
			writeJSONError(w, 502, err.Error())
			return
		}
		champMu.Lock()
		champCache[id] = data
		champMu.Unlock()
	}
	w.Header().Set("Cache-Control", "max-age=3600")
	w.Write(data)
}

// handleGame proxies the full record of one game (all ten players) for the scoreboard.
func handleGame(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	id, ok := idSuffix(r, "/api/game/")
	if !ok {
		writeJSONError(w, 400, "bad game id")
		return
	}
	c, err := client()
	if err != nil {
		writeJSONError(w, 503, err.Error())
		return
	}
	data, err := lcuJSON(c, fmt.Sprintf("/lol-match-history/v1/games/%d", id))
	if err != nil {
		writeJSONError(w, 502, err.Error())
		return
	}
	w.Header().Set("Cache-Control", "max-age=86400")
	w.Write(data)
}

// handleMaker serves the "Made by" credit icon: a path in MAKER_ICON, then a maker.png /
// maker.jpg placed next to the executable (swappable without rebuilding), then one embedded
// at build time. 404 lets the page fall back to the account's profile icon.
func handleMaker(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Cache-Control", "no-cache")
	var candidates []string
	if p := os.Getenv("MAKER_ICON"); p != "" {
		candidates = append(candidates, p)
	}
	if exe, err := os.Executable(); err == nil {
		for _, n := range []string{"maker.png", "maker.jpg", "maker.jpeg", "maker.webp", "maker.gif"} {
			candidates = append(candidates, filepath.Join(filepath.Dir(exe), n))
		}
	}
	for _, p := range candidates {
		if st, err := os.Stat(p); err == nil && !st.IsDir() {
			http.ServeFile(w, r, p)
			return
		}
	}
	if data, err := webFS.ReadFile("web/maker.png"); err == nil {
		w.Header().Set("Content-Type", "image/png")
		w.Write(data)
		return
	}
	http.NotFound(w, r)
}

type cachedAsset struct {
	ctype string
	body  []byte
}

var (
	assetMu    sync.Mutex
	assetCache = map[string]cachedAsset{}
	assetSize  int
)

// handleAsset proxies icons and splash art from the client, caching them in memory (they never
// change within a session) so the page doesn't wait on the client for each one.
func handleAsset(w http.ResponseWriter, r *http.Request) {
	path := strings.TrimPrefix(r.URL.Path, "/asset")
	if !strings.HasPrefix(path, "/lol-game-data/assets/") || strings.Contains(path, "..") {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Cache-Control", "public, max-age=86400, immutable")
	assetMu.Lock()
	hit, ok := assetCache[path]
	assetMu.Unlock()
	if ok {
		w.Header().Set("Content-Type", hit.ctype)
		w.Header().Set("X-Cache", "HIT")
		w.Write(hit.body)
		return
	}
	c, err := client()
	if err != nil {
		http.Error(w, err.Error(), 503)
		return
	}
	resp, err := lcuGet(c, path)
	if err != nil {
		forgetClient()
		http.Error(w, err.Error(), 502)
		return
	}
	defer resp.Body.Close()
	body, err := io.ReadAll(io.LimitReader(resp.Body, 8<<20))
	if err != nil {
		http.Error(w, err.Error(), 502)
		return
	}
	ctype := resp.Header.Get("Content-Type")
	if resp.StatusCode == 200 {
		assetMu.Lock()
		if assetSize+len(body) > 96<<20 { // shortcut: whole-cache reset instead of LRU, upgrade if memory ever matters
			assetCache, assetSize = map[string]cachedAsset{}, 0
		}
		assetCache[path] = cachedAsset{ctype, body}
		assetSize += len(body)
		assetMu.Unlock()
	}
	w.Header().Set("Content-Type", ctype)
	w.Header().Set("X-Cache", "MISS")
	w.WriteHeader(resp.StatusCode)
	w.Write(body)
}

// ---------- in-game overlay ----------

// Riot's official Live Client Data API: read-only, served by the game itself on this PC, only while a game runs.
// LIVE_URL overrides it for testing with a fake game.
var liveHTTP = &http.Client{Timeout: 3 * time.Second, Transport: lcuHTTP.Transport}

func handleLive(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	u := "https://127.0.0.1:2999/liveclientdata/allgamedata"
	if v := os.Getenv("LIVE_URL"); v != "" {
		u = v
	}
	resp, err := liveHTTP.Get(u)
	if err != nil {
		writeJSONError(w, 503, "Waiting for a game to start")
		return
	}
	defer resp.Body.Close()
	body, err := io.ReadAll(io.LimitReader(resp.Body, 4<<20))
	if err != nil || resp.StatusCode != 200 || !json.Valid(body) {
		writeJSONError(w, 503, "Game is loading")
		return
	}
	w.Write(body)
}

// ---------- augment pick rates for the overlay (ARAM: Mayhem) ----------

// gamePick is one player in one finished game: their champion and the augments they took.
type gamePick struct {
	ChampionID int
	Augments   []int
}

type augCount struct {
	ID     int    `json:"id"`
	Name   string `json:"name"`
	Icon   string `json:"icon"`
	Rarity string `json:"rarity"`
	N      int    `json:"n"`   // players who took it
	Pct    int    `json:"pct"` // of all players counted (or of this champion's players)
}

type champAugs struct {
	Players int        `json:"players"`
	Top     []augCount `json:"top"`
}

type augStats struct {
	Games   int                  `json:"games"`
	Players int                  `json:"players"`
	Overall []augCount           `json:"overall"`
	Champs  map[string]champAugs `json:"champs"` // keyed by champion name, as the live game reports it
}

// topAugments ranks augments by how many of `of` players took them (ties: lower id first, for stable output).
func topAugments(counts map[int]int, of, n int, meta map[int]augAsset) []augCount {
	ids := make([]int, 0, len(counts))
	for id := range counts {
		ids = append(ids, id)
	}
	sort.Slice(ids, func(i, j int) bool {
		if counts[ids[i]] != counts[ids[j]] {
			return counts[ids[i]] > counts[ids[j]]
		}
		return ids[i] < ids[j]
	})
	if len(ids) > n {
		ids = ids[:n]
	}
	out := make([]augCount, 0, len(ids))
	for _, id := range ids {
		a := meta[id]
		out = append(out, augCount{id, a.Name, a.Icon, a.Rarity, counts[id], 100 * counts[id] / max(of, 1)})
	}
	return out
}

// buildAugStats counts augment picks across all players of the given games, overall and per champion.
// Players with no augments (other modes, remakes) are skipped; an augment counts once per player.
func buildAugStats(games [][]gamePick, names map[int]string, meta map[int]augAsset) augStats {
	overall, byChamp, champPlayers, players := map[int]int{}, map[int]map[int]int{}, map[int]int{}, 0
	for _, g := range games {
		for _, p := range g {
			seen := map[int]bool{}
			for _, a := range p.Augments {
				if a == 0 || seen[a] {
					continue
				}
				if len(seen) == 0 {
					players++
					champPlayers[p.ChampionID]++
					if byChamp[p.ChampionID] == nil {
						byChamp[p.ChampionID] = map[int]int{}
					}
				}
				seen[a] = true
				overall[a]++
				byChamp[p.ChampionID][a]++
			}
		}
	}
	s := augStats{Games: len(games), Players: players, Overall: topAugments(overall, players, 6, meta), Champs: map[string]champAugs{}}
	for id, counts := range byChamp {
		if name := names[id]; name != "" {
			s.Champs[name] = champAugs{champPlayers[id], topAugments(counts, champPlayers[id], 4, meta)}
		}
	}
	return s
}

var (
	augStatsMu   sync.Mutex
	augStatsJSON []byte
	augStatsAt   time.Time
	gamePicks    = map[int64][]gamePick{} // finished games never change, so each is fetched once
)

// handleAugStats serves augment pick rates from your recent ARAM: Mayhem games (all 10 players per game).
func handleAugStats(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	augStatsMu.Lock()
	defer augStatsMu.Unlock()
	if augStatsJSON != nil && time.Since(augStatsAt) < 5*time.Minute {
		w.Write(augStatsJSON)
		return
	}
	c, err := client()
	if err != nil {
		writeJSONError(w, 503, err.Error())
		return
	}
	raw, err := lcuJSON(c, endpoints["matches"])
	if err != nil {
		writeJSONError(w, 502, err.Error())
		return
	}
	var list struct {
		Games struct {
			Games []struct {
				GameID   int64  `json:"gameId"`
				GameMode string `json:"gameMode"`
			} `json:"games"`
		} `json:"games"`
	}
	if err := json.Unmarshal(raw, &list); err != nil {
		writeJSONError(w, 502, "match history unreadable")
		return
	}
	var games [][]gamePick
	for _, g := range list.Games.Games {
		if g.GameMode != "KIWI" || len(games) == 30 { // KIWI = ARAM: Mayhem
			continue
		}
		picks, ok := gamePicks[g.GameID]
		if !ok {
			graw, err := lcuJSON(c, fmt.Sprintf("/lol-match-history/v1/games/%d", g.GameID))
			if err != nil {
				log.Printf("  (skipped game %d: %v)", g.GameID, err)
				continue
			}
			var rec struct {
				Participants []struct {
					ChampionID int `json:"championId"`
					Stats      struct {
						A1 int `json:"playerAugment1"`
						A2 int `json:"playerAugment2"`
						A3 int `json:"playerAugment3"`
						A4 int `json:"playerAugment4"`
						A5 int `json:"playerAugment5"`
						A6 int `json:"playerAugment6"`
					} `json:"stats"`
				} `json:"participants"`
			}
			if err := json.Unmarshal(graw, &rec); err != nil {
				continue
			}
			for _, p := range rec.Participants {
				s := p.Stats
				picks = append(picks, gamePick{p.ChampionID, []int{s.A1, s.A2, s.A3, s.A4, s.A5, s.A6}})
			}
			gamePicks[g.GameID] = picks
		}
		games = append(games, picks)
	}
	names := map[int]string{}
	var summary []struct {
		ID   int    `json:"id"`
		Name string `json:"name"`
	}
	if sraw, err := lcuJSON(c, endpoints["champions"]); err == nil && json.Unmarshal(sraw, &summary) == nil {
		for _, ch := range summary {
			names[ch.ID] = ch.Name
		}
	}
	meta := map[int]augAsset{}
	for _, a := range loadAugments(c) {
		meta[a.ID] = a
	}
	augStatsJSON, _ = json.Marshal(buildAugStats(games, names, meta))
	augStatsAt = time.Now()
	w.Write(augStatsJSON)
}

// Overlay HUD strip size and the page color that is keyed out (see-through). The key is near-black so
// anti-aliased edges against the dark strip blend invisibly instead of leaving a colored fringe.
const hudW, hudH, hudKey = 380, 128, 0x030201 // strip + augment plate; COLORREF 0x00BBGGRR = rgb(1,2,3)

// hudStyle turns the overlay window into an in-game HUD element: no frame, see-through outside the
// plates, click-through, not in the taskbar, placed where the settings say (default: under League's
// top-right score panel) at the chosen size.
// Don't add WS_EX_NOACTIVATE: together with LAYERED + TRANSPARENT, Windows Defender's ML scan flags
// the exe as Trojan:Win32/Bearfoos.B!ml (false positive, tested). Click-through already keeps focus on the game.
func hudStyle(hwnd unsafe.Pointer, s Settings) {
	h := uintptr(hwnd)
	pSetWindowLongPtr.Call(h, ^uintptr(15), 0x80000000|0x10000000)         // GWL_STYLE = WS_POPUP | WS_VISIBLE
	pSetWindowLongPtr.Call(h, ^uintptr(19), 0x80000|0x20|0x8|0x80)         // GWL_EXSTYLE = LAYERED | TRANSPARENT | TOPMOST | TOOLWINDOW
	user32.NewProc("SetLayeredWindowAttributes").Call(h, hudKey, 235, 1|2) // LWA_COLORKEY | LWA_ALPHA
	sw, _, _ := user32.NewProc("GetSystemMetrics").Call(0)                 // SM_CXSCREEN
	sh, _, _ := user32.NewProc("GetSystemMetrics").Call(1)                 // SM_CYSCREEN
	width, height := hudW*s.OverlayScale/100, hudH*s.OverlayScale/100
	x, y := int(sw)-width-12, 38
	switch s.OverlayPosition {
	case "top-left":
		x = 12
	case "middle-right":
		y = (int(sh) - height) / 2
	case "middle-left":
		x, y = 12, (int(sh)-height)/2
	}
	pSetWindowPos.Call(h, ^uintptr(0), uintptr(x), uintptr(y), uintptr(width), uintptr(height),
		0x0010|0x0020|0x0040) // HWND_TOPMOST; SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW
}

func main() {
	overlay := len(os.Args) > 1 && os.Args[1] == "--overlay"
	startHidden := len(os.Args) > 1 && os.Args[1] == "--tray" // started with Windows: wait in the tray
	headless := os.Getenv("NO_BROWSER") != ""                 // for testing
	if !overlay && !headless && !firstInstance() {
		return
	}

	mux := http.NewServeMux()
	mux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/" {
			http.NotFound(w, r)
			return
		}
		page, _ := webFS.ReadFile("web/index.html")
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Write(page)
	})
	mux.HandleFunc("/api/data", handleData)
	mux.HandleFunc("/api/static", handleStatic)
	mux.HandleFunc("/api/champion/", handleChampion)
	mux.HandleFunc("/api/game/", handleGame)
	mux.HandleFunc("/asset/", handleAsset)
	mux.HandleFunc("/maker.png", handleMaker)
	mux.HandleFunc("/api/live", handleLive)
	mux.HandleFunc("/api/augstats", handleAugStats)
	mux.HandleFunc("/api/overlay", handleOverlay)
	mux.HandleFunc("/api/settings", handleSettings)
	mux.HandleFunc("/api/scout", handleScout)
	mux.HandleFunc("/api/update", handleUpdate)
	mux.HandleFunc("/overlay", func(w http.ResponseWriter, r *http.Request) {
		page, _ := webFS.ReadFile("web/overlay.html")
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		w.Write(page)
	})

	// Listen only on this computer, on a free port.
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		log.Fatal(err)
	}
	url := fmt.Sprintf("http://%s/", ln.Addr().String())
	log.Printf("LoL Stats dashboard: %s", url)

	if headless {
		log.Fatal(http.Serve(ln, mux))
	}
	go func() { log.Fatal(http.Serve(ln, mux)) }()

	// The dashboard runs in its own window (WebView2, built into Windows).
	set := loadSettings()
	opts := webview2.WindowOptions{Title: "LoL Stats", Width: 1360, Height: 900, Center: true, IconId: 1} // icon group 1 in rsrc_windows_amd64.syso
	if overlay {
		opts = webview2.WindowOptions{Title: "LoL Stats Live", Width: hudW, Height: hudH, IconId: 1}
		url += fmt.Sprintf("overlay?scale=%d&augs=%t", set.OverlayScale, set.OverlayAugments)
	}
	w := webview2.NewWithOptions(webview2.WebViewOptions{AutoFocus: !overlay, WindowOptions: opts})
	if w == nil {
		messageBox("LoL Stats needs the Microsoft Edge WebView2 Runtime.\n\nInstall it from https://go.microsoft.com/fwlink/p/?LinkId=2124703 and start LoL Stats again.")
		os.Exit(1)
	}
	defer w.Destroy()
	if overlay {
		hudStyle(w.Window(), set)
	} else {
		h := uintptr(w.Window())
		restoreWindowRect(h)
		hookClose(h)
		if startHidden {
			pShowWindow.Call(h, 0) // SW_HIDE
		}
		runTray(func() { showWindow(h) }, func() { saveWindowRect(h); w.Dispatch(w.Terminate) })
		go watchGames()
	}
	w.Navigate(url)
	w.Run()
	if !overlay {
		// The HUD is click-through, so it can't be closed directly: it closes with the dashboard.
		stopOverlay()
		systray.Quit()
	}
}

// messageBox shows an error dialog; the app has no console to print to.
func messageBox(msg string) {
	t, _ := syscall.UTF16PtrFromString("LoL Stats")
	m, _ := syscall.UTF16PtrFromString(msg)
	syscall.NewLazyDLL("user32.dll").NewProc("MessageBoxW").Call(0, uintptr(unsafe.Pointer(m)), uintptr(unsafe.Pointer(t)), 0x10)
}
