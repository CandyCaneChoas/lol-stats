package main

// Version and update check against the GitHub Releases page in updateRepo.

import (
	"encoding/json"
	"io"
	"net/http"
	"os/exec"
	"strconv"
	"strings"
	"sync"
	"time"
)

const appVersion = "1.9.2"

// updateRepo is the GitHub "owner/name" whose Releases page publishes new versions (tags like v1.2.0).
// Empty = no update check: LoL Stats then never contacts the internet.
const updateRepo = "CandyCaneChoas/lol-stats"

var (
	updMu             sync.Mutex
	updLatest, updURL string
	updAt             time.Time
)

// handleUpdate answers {"version", and "latest"+"url" when a newer release exists}.
// POST (from our own page) also opens that release page in the default browser.
func handleUpdate(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	out := map[string]any{"version": appVersion}
	if updateRepo != "" {
		updMu.Lock()
		if time.Since(updAt) > 6*time.Hour { // GitHub allows 60 unauthenticated checks an hour; once per 6 h is plenty
			updAt = time.Now()
			req, _ := http.NewRequest("GET", "https://api.github.com/repos/"+updateRepo+"/releases/latest", nil)
			req.Header.Set("Accept", "application/vnd.github+json")
			req.Header.Set("User-Agent", "LoLStats-update-check")
			if resp, err := (&http.Client{Timeout: 8 * time.Second}).Do(req); err == nil {
				var rel struct {
					Tag string `json:"tag_name"`
					URL string `json:"html_url"`
				}
				if resp.StatusCode == 200 && json.NewDecoder(io.LimitReader(resp.Body, 1<<20)).Decode(&rel) == nil &&
					strings.HasPrefix(rel.URL, "https://github.com/") { // only ever open a GitHub page
					updLatest, updURL = strings.TrimPrefix(rel.Tag, "v"), rel.URL
				}
				resp.Body.Close()
			}
		}
		latest, url := updLatest, updURL
		updMu.Unlock()
		if newerVersion(latest, appVersion) {
			out["latest"], out["url"] = latest, url
			if r.Method == http.MethodPost && sameOrigin(r) {
				exec.Command("rundll32", "url.dll,FileProtocolHandler", url).Start()
			}
		}
	}
	json.NewEncoder(w).Encode(out)
}

// newerVersion reports whether version a ("1.2.0") is newer than b. Anything unparsable is not newer.
func newerVersion(a, b string) bool {
	pa, pb := strings.Split(a, "."), strings.Split(b, ".")
	if len(pa) != 3 || len(pb) != 3 {
		return false
	}
	for i := range 3 {
		x, err1 := strconv.Atoi(pa[i])
		y, err2 := strconv.Atoi(pb[i])
		if err1 != nil || err2 != nil {
			return false
		}
		if x != y {
			return x > y
		}
	}
	return false
}
