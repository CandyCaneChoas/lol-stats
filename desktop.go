package main

// Desktop integration: the settings file, starting/stopping the overlay process, the tray icon,
// close-to-tray, one dashboard at a time, remembering the window size, and turning the overlay
// on when a game starts.

import (
	_ "embed"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sync"
	"syscall"
	"time"
	"unsafe"

	"fyne.io/systray"
)

//go:embed LoLStats.ico
var trayIcon []byte

// ---------- settings (%APPDATA%\LoLStats\settings.json) ----------

type winRect struct{ X, Y, W, H int }

type Settings struct {
	AutoOverlay     bool     `json:"autoOverlay"`     // turn the overlay on when a game starts
	CloseToTray     bool     `json:"closeToTray"`     // closing the window keeps LoL Stats running in the tray
	OverlayPosition string   `json:"overlayPosition"` // see overlayPositions
	OverlayScale    int      `json:"overlayScale"`    // percent: 100, 125 or 150
	OverlayAugments bool     `json:"overlayAugments"` // show the Mayhem augment plate
	Window          *winRect `json:"window,omitempty"`
}

var overlayPositions = map[string]bool{"top-right": true, "top-left": true, "middle-right": true, "middle-left": true}

// fix replaces out-of-range values (hand-edited or older files) with defaults.
func (s *Settings) fix() {
	if !overlayPositions[s.OverlayPosition] {
		s.OverlayPosition = "top-right"
	}
	if s.OverlayScale != 125 && s.OverlayScale != 150 {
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
	s := Settings{AutoOverlay: true, CloseToTray: true, OverlayPosition: "top-right", OverlayScale: 100, OverlayAugments: true}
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

// handleSettings: GET returns the settings; POST replaces them (the saved window size is kept).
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
	s, err := updateSettings(func(s *Settings) { win := s.Window; *s = in; s.Window = win })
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
	cmd := exec.Command(exe, "--overlay")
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

// ---------- window helpers (Win32) ----------

var (
	user32            = syscall.NewLazyDLL("user32.dll")
	pShowWindow       = user32.NewProc("ShowWindow")
	pSetForeground    = user32.NewProc("SetForegroundWindow")
	pGetWindowRect    = user32.NewProc("GetWindowRect")
	pSetWindowPos     = user32.NewProc("SetWindowPos")
	pSetWindowLongPtr = user32.NewProc("SetWindowLongPtrW")
	pCallWindowProc   = user32.NewProc("CallWindowProcW")
	pFindWindow       = user32.NewProc("FindWindowW")
	pIsIconic         = user32.NewProc("IsIconic")
	pIsVisible        = user32.NewProc("IsWindowVisible")
	pMonitorFromRect  = user32.NewProc("MonitorFromRect")
	pCreateMutex      = syscall.NewLazyDLL("kernel32.dll").NewProc("CreateMutexW")
)

func showWindow(h uintptr) {
	pShowWindow.Call(h, 5) // SW_SHOW
	if r, _, _ := pIsIconic.Call(h); r != 0 {
		pShowWindow.Call(h, 9) // SW_RESTORE
	}
	pSetForeground.Call(h)
}

func saveWindowRect(h uintptr) {
	if v, _, _ := pIsVisible.Call(h); v == 0 {
		return
	}
	if r, _, _ := pIsIconic.Call(h); r != 0 {
		return // minimized: its rect is meaningless
	}
	var r [4]int32
	pGetWindowRect.Call(h, uintptr(unsafe.Pointer(&r)))
	updateSettings(func(s *Settings) {
		s.Window = &winRect{int(r[0]), int(r[1]), int(r[2] - r[0]), int(r[3] - r[1])}
	})
}

// restoreWindowRect puts the window back where it was, unless that spot is no longer on any monitor.
func restoreWindowRect(h uintptr) {
	wr := loadSettings().Window
	if wr == nil || wr.W < 480 || wr.H < 360 {
		return
	}
	r := [4]int32{int32(wr.X), int32(wr.Y), int32(wr.X + wr.W), int32(wr.Y + wr.H)}
	if m, _, _ := pMonitorFromRect.Call(uintptr(unsafe.Pointer(&r)), 0); m == 0 { // MONITOR_DEFAULTTONULL
		return
	}
	x, y := wr.X, wr.Y
	pSetWindowPos.Call(h, 0, uintptr(x), uintptr(y), uintptr(wr.W), uintptr(wr.H), 0x0004|0x0010) // SWP_NOZORDER | SWP_NOACTIVATE
}

// hookClose makes the window's close button hide it to the tray (setting "closeToTray") and
// saves its size. On Windows shutdown/logoff or an installer update it quits for real.
var (
	origWndProc uintptr
	trayReady   bool
	closeHook   = syscall.NewCallback(func(h, msg, wp, lp uintptr) uintptr {
		switch msg {
		case 0x0010: // WM_CLOSE
			saveWindowRect(h)
			if trayReady && loadSettings().CloseToTray {
				pShowWindow.Call(h, 0) // SW_HIDE
				return 0
			}
		case 0x0016: // WM_ENDSESSION
			if wp != 0 {
				saveWindowRect(h)
				stopOverlay()
				os.Exit(0)
			}
		}
		r, _, _ := pCallWindowProc.Call(origWndProc, h, msg, wp, lp)
		return r
	})
)

func hookClose(h uintptr) {
	origWndProc, _, _ = pSetWindowLongPtr.Call(h, ^uintptr(3), closeHook) // GWLP_WNDPROC = -4
}

// firstInstance reports whether this is the only dashboard; if another is running it brings that
// one forward instead (e.g. double-clicking the shortcut while LoL Stats sits in the tray).
func firstInstance() bool {
	name, _ := syscall.UTF16PtrFromString(`Local\LoLStatsDashboard`)
	h, _, err := pCreateMutex.Call(0, 0, uintptr(unsafe.Pointer(name))) // held for the life of the process
	if h != 0 && err == syscall.Errno(183) {                            // ERROR_ALREADY_EXISTS
		title, _ := syscall.UTF16PtrFromString("LoL Stats")
		if w, _, _ := pFindWindow.Call(0, uintptr(unsafe.Pointer(title))); w != 0 {
			showWindow(w)
		}
		return false
	}
	return true
}

// runTray shows the tray icon: left-click opens the dashboard; right-click has Open / overlay / Quit.
// It runs its own message loop on its own thread, apart from the dashboard window's.
func runTray(show, quit func()) {
	go func() {
		runtime.LockOSThread()
		systray.Run(func() {
			systray.SetIcon(trayIcon)
			systray.SetTooltip("LoL Stats")
			systray.SetOnTapped(show)
			mOpen := systray.AddMenuItem("Open LoL Stats", "")
			mOverlay := systray.AddMenuItemCheckbox("In-game overlay", "", overlayOpen())
			systray.AddSeparator()
			mQuit := systray.AddMenuItem("Quit", "")
			trayReady = true
			go func() {
				tick := time.NewTicker(time.Second) // keep the checkmark in sync: the dashboard or a game can change it
				for {
					select {
					case <-mOpen.ClickedCh:
						show()
					case <-mOverlay.ClickedCh:
						if overlayOpen() {
							stopOverlay()
						} else {
							startOverlay()
						}
					case <-mQuit.ClickedCh:
						quit()
						return
					case <-tick.C:
						if overlayOpen() {
							mOverlay.Check()
						} else {
							mOverlay.Uncheck()
						}
					}
				}
			}()
		}, nil)
	}()
}
