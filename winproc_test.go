package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestProcessPath(t *testing.T) {
	exe, _ := os.Executable()
	if got, running := processPath(strings.ToUpper(filepath.Base(exe))); !running || !strings.EqualFold(got, exe) {
		t.Errorf("own process: got %q, want %q", got, exe)
	}
	if got, running := processPath("not-a-real-program.exe"); running || got != "" {
		t.Errorf("missing process: got %q", got)
	}
}

func TestReadLockfile(t *testing.T) {
	dir := t.TempDir()
	if readLockfile(dir) != nil {
		t.Error("no lockfile should give nothing")
	}
	os.WriteFile(filepath.Join(dir, "lockfile"), []byte("LeagueClient:123:54321:secret:https"), 0o644)
	if c := readLockfile(dir); c == nil || c.Port != "54321" || c.Token != "secret" {
		t.Errorf("got %+v", c)
	}
}
