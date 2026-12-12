package main

import (
	"bytes"
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestXXH64(t *testing.T) { // published XXH64 test values, covering the short and the 32+ byte path
	for s, want := range map[string]uint64{
		"": 0xEF46DB3751D8E999, "a": 0xD24EC4F1A98C6E5B, "abc": 0x44BC2CF5AD770999,
		"Nobody inspects the spammish repetition": 0xFBCEA83C8A378BF1,
	} {
		if got := xxh64([]byte(s)); got != want {
			t.Errorf("xxh64(%q) = %x, want %x", s, got, want)
		}
	}
}

func TestInstalledAsset(t *testing.T) {
	dir := t.TempDir()
	t.Setenv("LOL_DIR", dir)
	// a zstd frame holding "hello" as one raw block
	packed := []byte{0x28, 0xB5, 0x2F, 0xFD, 0x20, 5, 5<<3 | 1, 0, 0, 'h', 'e', 'l', 'l', 'o'}
	files := []struct {
		name string
		data []byte
		kind byte
		raw  uint32
	}{{"v1/champion-icons/1.png", []byte("\x89PNG..."), 0, 7}, {"v1/items.json", packed, 3, 5}}
	head := make([]byte, 272)
	copy(head, "RW\x03\x04")
	binary.LittleEndian.PutUint32(head[268:], uint32(len(files)))
	var table, body bytes.Buffer
	for _, f := range files {
		row := make([]byte, 32)
		binary.LittleEndian.PutUint64(row, xxh64([]byte("plugins/rcp-be-lol-game-data/global/default/"+f.name)))
		binary.LittleEndian.PutUint32(row[8:], uint32(272+32*len(files)+body.Len()))
		binary.LittleEndian.PutUint32(row[12:], uint32(len(f.data)))
		binary.LittleEndian.PutUint32(row[16:], f.raw)
		row[20] = f.kind
		table.Write(row)
		body.Write(f.data)
	}
	p := filepath.Join(dir, "Plugins", "rcp-be-lol-game-data")
	os.MkdirAll(p, 0o755)
	os.WriteFile(filepath.Join(p, "default-assets.wad"), append(append(head, table.Bytes()...), body.Bytes()...), 0o644)
	reset := func() { wadMu.Lock(); wadChecked, wadStamp, wadIndex = time.Time{}, "", nil; wadMu.Unlock() }
	reset()
	defer reset()
	for path, want := range map[string]string{"/lol-game-data/assets/v1/Champion-Icons/1.png": "\x89PNG...", "/lol-game-data/assets/v1/items.json": "hello"} {
		if b, err := installedAsset(path); err != nil || string(b) != want {
			t.Errorf("%s = %q, %v", path, b, err)
		}
	}
	for _, path := range []string{"/lol-game-data/assets/v1/nope.png", "/somewhere/else.png"} {
		if _, err := installedAsset(path); err == nil {
			t.Errorf("%s: want an error", path)
		}
	}
}

// While League is closed, requests must share one slow lookup instead of queueing up one each.
func TestClientMissIsShared(t *testing.T) {
	credsMu.Lock()
	oldVal, oldAt, oldErr := credsVal, missedAt, missedErr
	credsVal, missedAt, missedErr = nil, time.Now(), errNotInFiles
	credsMu.Unlock()
	defer func() { credsMu.Lock(); credsVal, missedAt, missedErr = oldVal, oldAt, oldErr; credsMu.Unlock() }()
	if _, err := client(); err != errNotInFiles {
		t.Errorf("a fresh miss should be reused, got %v", err)
	}
}
