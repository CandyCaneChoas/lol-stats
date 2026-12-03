package main

// Desktop integration: the settings file, starting/stopping the overlay process, and turning the
// overlay on when a game starts. The window, tray icon and single-instance check live in the C++ app (ui/).

import (
	"encoding/json"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"sync"
	"time"
)

// ---------- settings (%APPDATA%\LoLStats\settings.json) ----------

type Settings struct {
	AutoOverlay     bool   `json:"autoOverlay"`     // turn the overlay on when a game starts
	CloseToTray     bool   `json:"closeToTray"`     // closing the window keeps LoL Stats running in the tray
	OverlayPosition string `json:"overlayPosition"` // see overlayPositions
	OverlayScale    int    `json:"overlayScale"`    // percent: 100, 125 or 150; 0 = auto (by screen height)
	OverlayAugments bool   `json:"overlayAugments"` // show the Mayhem augment plate
	QueueAlert      bool   `json:"queueAlert"`      // sound + notification when a match is found
	ReportCard      bool   `json:"reportCard"`      // show the report card after each game
	DiscordRecap    bool   `json:"discordRecap"`    // post the weekly recap to DiscordWebhook (off unless you turn it on)
	DiscordWebhook  string `json:"discordWebhook"`  // a webhook URL you made in your own Discord server
}

var overlayPositions = map[string]bool{"top-right": true, "top-left": true, "middle-right": true, "middle-left": true}

// fix replaces out-of-range values (hand-edited or older files) with defaults.
func (s *Settings) fix() {
	if !overlayPositions[s.OverlayPosition] {
		s.OverlayPosition = "top-right"
	}
	if s.OverlayScale != 0 && s.OverlayScale != 125 && s.OverlayScale != 150 { // 0 = auto: follow the screen size
		s.OverlayScale = 100
	}
}

func settingsPath() string {
	dir, err := os.UserConfigDir()
	if err != nil {
		dir = "."
	}
	return filepath.Join(dir, "LoLStats", "settings.json")
}

var settingsMu sync.Mutex

// loadSettings reads the file over the defaults; a missing or broken file just gives defaults.
func loadSettings() Settings {
	s := Settings{AutoOverlay: true, CloseToTray: true, OverlayPosition: "top-right", OverlayScale: 100, OverlayAugments: true, QueueAlert: true, ReportCard: true}
	if b, err := os.ReadFile(settingsPath()); err == nil {
		json.Unmarshal(b, &s)
	}
	s.fix()
	return s
}

// updateSettings applies f to the stored settings and writes them back atomically
// (temp file + rename), so a crash can never leave a half-written file.
func updateSettings(f func(*Settings)) (Settings, error) {
	settingsMu.Lock()
	defer settingsMu.Unlock()
	s := loadSettings()
	f(&s)
	s.fix()
	p := settingsPath()
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return s, err
	}
	b, _ := json.MarshalIndent(s, "", "  ")
	if err := os.WriteFile(p+".tmp", b, 0o644); err != nil {
		return s, err
	}
	return s, os.Rename(p+".tmp", p)
}

// sameOrigin: POSTs must come from our own page, so no other website can change settings or start programs.
func sameOrigin(r *http.Request) bool { return r.Header.Get("Origin") == "http://"+r.Host }

// handleSettings: GET returns the settings; POST replaces them.
func handleSettings(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	if r.Method != http.MethodPost {
		settingsMu.Lock()
		s := loadSettings()
		settingsMu.Unlock()
		json.NewEncoder(w).Encode(s)
		return
	}
	if !sameOrigin(r) {
		http.Error(w, "forbidden", 403)
		return
	}
	var in Settings
	if err := json.NewDecoder(io.LimitReader(r.Body, 4096)).Decode(&in); err != nil {
		writeJSONError(w, 400, "bad settings")
		return
	}
	s, err := updateSettings(func(s *Settings) { *s = in })
	if err != nil {
		writeJSONError(w, 500, "couldn't save settings: "+err.Error())
		return
	}
	if overlayOpen() { // reopen so a new position/size/augment choice applies right away
		stopOverlay()
		startOverlay()
	}
	json.NewEncoder(w).Encode(s)
}

// ---------- the overlay process (`LoLStats.exe --overlay`) ----------

var enginePort int // our 127.0.0.1 port, passed to the overlay

var (
	overlayMu   sync.Mutex
	overlayProc *os.Process
)

func overlayOpen() bool {
	overlayMu.Lock()
	defer overlayMu.Unlock()
	return overlayProc != nil
}

func startOverlay() error {
	overlayMu.Lock()
	defer overlayMu.Unlock()
	if overlayProc != nil {
		return nil
	}
	exe, err := os.Executable()
	if err != nil {
		return err
	}
	// The overlay is drawn by the C++ window's exe; it reads the live stats from this engine.
	cmd := exec.Command(filepath.Join(filepath.Dir(exe), "LoLStats.exe"), "--overlay", strconv.Itoa(enginePort))
	if err := cmd.Start(); err != nil {
		return err
	}
	overlayProc = cmd.Process
	go func(p *os.Process) {
		cmd.Wait()
		overlayMu.Lock()
		if overlayProc == p { // don't clear a newer overlay started after this one was closed
			overlayProc = nil
		}
		overlayMu.Unlock()
	}(cmd.Process)
	return nil
}

func stopOverlay() {
	overlayMu.Lock()
	defer overlayMu.Unlock()
	if overlayProc != nil {
		overlayProc.Kill()
		overlayProc = nil
	}
}

// handleOverlay: GET answers {"open": bool}; POST toggles the overlay.
func handleOverlay(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	if r.Method == http.MethodPost {
		if !sameOrigin(r) {
			http.Error(w, "forbidden", 403)
			return
		}
		if overlayOpen() {
			stopOverlay()
		} else if err := startOverlay(); err != nil {
			writeJSONError(w, 500, err.Error())
			return
		}
	}
	json.NewEncoder(w).Encode(map[string]bool{"open": overlayOpen()})
}

// gameRunning reports whether a match is live (Riot's in-game API answers only during one).
func gameRunning() bool {
	u := "https://127.0.0.1:2999/liveclientdata/gamestats"
	if v := os.Getenv("LIVE_URL"); v != "" {
		u = v
	}
	resp, err := liveHTTP.Get(u)
	if err != nil {
		return false
	}
	resp.Body.Close()
	return resp.StatusCode == 200
}

// watchGames turns the overlay on when a game starts and off when it ends (setting "autoOverlay").
// It only acts when a game starts or ends, so turning the overlay off mid-game keeps it off.
func watchGames() {
	inGame, autoStarted := false, false
	for range time.Tick(5 * time.Second) {
		now := gameRunning()
		switch {
		case now && !inGame:
			inGame = true
			if loadSettings().AutoOverlay && !overlayOpen() {
				autoStarted = startOverlay() == nil
			}
		case !now && inGame:
			inGame = false
			if autoStarted {
				stopOverlay()
			}
			autoStarted = false
		}
	}
}
