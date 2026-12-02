package main

// Backup and restore of the data only this PC has: saved game history and the players-you've-met scan.
// A backup is a zip of %APPDATA%\LoLStats\history and \met. Restoring merges the backup into what's
// there (games, LP points and picks are unioned), so restoring an old backup never loses newer games.

import (
	"archive/zip"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
)

func dataDir() string {
	dir, err := os.UserConfigDir()
	if err != nil {
		dir = "."
	}
	return filepath.Join(dir, "LoLStats")
}

// writeBackup zips history/*.json and met/*.json into dir and returns the zip's path.
func writeBackup(dir string) (string, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return "", err
	}
	path := filepath.Join(dir, "LoLStats-backup-"+time.Now().Format("20060102-1504")+".zip")
	f, err := os.Create(path)
	if err != nil {
		return "", err
	}
	z := zip.NewWriter(f)
	historyMu.Lock()
	metMu.Lock()
	for _, sub := range []string{"history", "met"} {
		files, _ := filepath.Glob(filepath.Join(dataDir(), sub, "*.json"))
		for _, src := range files {
			b, rerr := os.ReadFile(src)
			if rerr != nil {
				continue
			}
			w, werr := z.Create(sub + "/" + filepath.Base(src))
			if werr == nil {
				_, werr = w.Write(b)
			}
			if werr != nil {
				err = werr
				break
			}
		}
	}
	metMu.Unlock()
	historyMu.Unlock()
	if cerr := z.Close(); err == nil {
		err = cerr
	}
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		os.Remove(path)
		return "", err
	}
	return path, nil
}

// backupEntry checks a zip entry name: only history/<puuid>.json and met/<puuid>.json are restored.
func backupEntry(name string) (sub, puuid string, ok bool) {
	sub, file, found := strings.Cut(name, "/")
	puuid = strings.TrimSuffix(file, ".json")
	ok = found && (sub == "history" || sub == "met") && strings.HasSuffix(file, ".json") &&
		puuid != "" && len(puuid) <= 80 && filepath.Base(puuid) == puuid && !strings.ContainsAny(puuid, `/\:.`)
	return
}

// restoreBackup merges a backup zip into the saved data. The met part is skipped while a scan is running
// (the scan would overwrite it on its next save); it says so in skipped.
func restoreBackup(path string) (games int, skipped bool, err error) {
	z, err := zip.OpenReader(path)
	if err != nil {
		return 0, false, fmt.Errorf("couldn't open the backup: %w", err)
	}
	defer z.Close()
	scanFree := metScan.TryLock()
	if scanFree {
		defer metScan.Unlock()
	}
	for _, e := range z.File {
		sub, puuid, ok := backupEntry(e.Name)
		if !ok || e.UncompressedSize64 > 200<<20 {
			continue
		}
		rc, oerr := e.Open()
		if oerr != nil {
			continue
		}
		b, rerr := io.ReadAll(io.LimitReader(rc, 200<<20))
		rc.Close()
		if rerr != nil {
			continue
		}
		switch sub {
		case "history":
			var in historyFile
			if json.Unmarshal(b, &in) != nil {
				continue
			}
			historyMu.Lock()
			h := loadHistory(puuid)
			n := mergeHistory(&h, in)
			if n > 0 || len(in.LP) > 0 {
				err = writeFileAtomic(historyPath(puuid), h)
			}
			historyMu.Unlock()
			games += n
		case "met":
			if !scanFree {
				skipped = true
				continue
			}
			var in metFile
			if json.Unmarshal(b, &in) != nil {
				continue
			}
			metMu.Lock()
			m := loadMet(puuid)
			mergeMet(&m, in)
			err = writeFileAtomic(metPath(puuid), m)
			metMu.Unlock()
		}
		if err != nil {
			return games, skipped, err
		}
	}
	return games, skipped, nil
}

// mergeHistory adds the backup's games, teams and LP points that h lacks; returns how many games were new.
func mergeHistory(h *historyFile, in historyFile) int {
	n := 0
	for k, g := range in.Games {
		if _, ok := h.Games[k]; !ok {
			h.Games[k] = g
			n++
		}
	}
	for k, t := range in.Teams {
		if _, ok := h.Teams[k]; !ok {
			h.Teams[k] = t
		}
	}
	seen := map[string]bool{}
	for _, p := range h.LP {
		seen[fmt.Sprint(p.T, p.Queue)] = true
	}
	for _, p := range in.LP {
		if !seen[fmt.Sprint(p.T, p.Queue)] {
			h.LP = append(h.LP, p)
		}
	}
	sort.SliceStable(h.LP, func(i, j int) bool { return h.LP[i].T < h.LP[j].T })
	return n
}

func mergeMet(m *metFile, in metFile) {
	for k, p := range in.Picks {
		if _, ok := m.Picks[k]; !ok {
			m.Picks[k] = p
		}
	}
	for k, t := range in.Players {
		if t > m.Players[k] {
			m.Players[k] = t
		}
	}
	for k := range in.Games {
		m.Games[k] = true
	}
}

// handleBackup: POST {"dir": "..."} makes a backup there; POST {"restore": "<zip path>"} merges one in.
func handleBackup(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	if r.Method != http.MethodPost || !sameOrigin(r) {
		http.Error(w, "forbidden", 403)
		return
	}
	var in struct{ Dir, Restore string }
	if err := json.NewDecoder(io.LimitReader(r.Body, 4096)).Decode(&in); err != nil {
		writeJSONError(w, 400, "bad request")
		return
	}
	if in.Restore != "" {
		if !strings.EqualFold(filepath.Ext(in.Restore), ".zip") {
			writeJSONError(w, 400, "Pick a LoL Stats backup (.zip)")
			return
		}
		n, skipped, err := restoreBackup(in.Restore)
		if err != nil {
			writeJSONError(w, 500, err.Error())
			return
		}
		json.NewEncoder(w).Encode(map[string]any{"games": n, "metSkipped": skipped})
		return
	}
	if in.Dir == "" {
		writeJSONError(w, 400, "no folder")
		return
	}
	path, err := writeBackup(in.Dir)
	if err != nil {
		writeJSONError(w, 500, "couldn't write the backup: "+err.Error())
		return
	}
	json.NewEncoder(w).Encode(map[string]string{"file": path})
}
