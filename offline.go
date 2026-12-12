package main

// Pictures and names without the League client: they also sit in League's install folder, in two archives
// (WAD v3). Reading them there means icons show while League is closed, and don't wait on the client when
// it's open. Read-only, and the files are only open while something is being read, so a patch isn't held up.

import (
	"bytes"
	"debug/elf"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"math/bits"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"
)

type wadEntry struct {
	file         string
	off          int64
	size, rawLen uint32
	kind         byte // 0 = stored as is, 3 = zstd
}

var (
	wadMu      sync.Mutex
	wadIndex   map[uint64]wadEntry
	wadStamp   string    // which files the index describes: a patch replaces them
	wadChecked time.Time // last look at the files
)

var installRe = regexp.MustCompile(`product_install_full_path:\s*"([^"]+)"`)

// leagueDirs lists where League may be installed: LOL_DIR, where Riot's launcher says it is, the usual places.
func leagueDirs() []string {
	var dirs []string
	if d := os.Getenv("LOL_DIR"); d != "" {
		dirs = append(dirs, d)
	}
	if b, err := os.ReadFile(filepath.Join(os.Getenv("ProgramData"), `Riot Games\Metadata\league_of_legends.live\league_of_legends.live.product_settings.yaml`)); err == nil {
		if m := installRe.FindSubmatch(b); m != nil {
			dirs = append(dirs, filepath.FromSlash(string(m[1])))
		}
	}
	for _, drive := range []string{"C", "D", "E", "F"} {
		for _, d := range []string{`:\Riot Games\`, `:\Program Files\Riot Games\`, `:\Games\Riot Games\`} {
			dirs = append(dirs, drive+d+"League of Legends")
		}
	}
	return dirs
}

// readWadIndex adds one archive's table of contents: 272 bytes of header, then 32 bytes per file.
func readWadIndex(path string, into map[uint64]wadEntry) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	head := make([]byte, 272)
	if _, err := io.ReadFull(f, head); err != nil {
		return err
	}
	if string(head[:2]) != "RW" || head[2] != 3 {
		return fmt.Errorf("%s: not a version 3 archive", filepath.Base(path))
	}
	n := binary.LittleEndian.Uint32(head[268:])
	if n > 1<<20 {
		return fmt.Errorf("%s: unlikely number of files: %d", filepath.Base(path), n)
	}
	table := make([]byte, int(n)*32)
	if _, err := io.ReadFull(f, table); err != nil {
		return err
	}
	for ; len(table) > 0; table = table[32:] {
		u32 := func(at int) uint32 { return binary.LittleEndian.Uint32(table[at:]) }
		into[binary.LittleEndian.Uint64(table)] = wadEntry{path, int64(u32(8)), u32(12), u32(16), table[20] & 15}
	}
	return nil
}

func findWadEntry(key uint64) (wadEntry, bool) {
	wadMu.Lock()
	defer wadMu.Unlock()
	if time.Since(wadChecked) > 30*time.Second {
		wadChecked = time.Now()
		for _, d := range leagueDirs() {
			files, _ := filepath.Glob(filepath.Join(d, "Plugins", "rcp-be-lol-game-data", "default-assets*.wad"))
			if len(files) == 0 {
				continue
			}
			stamp := ""
			for _, p := range files {
				if st, err := os.Stat(p); err == nil {
					stamp += fmt.Sprint(p, st.Size(), st.ModTime())
				}
			}
			if stamp != wadStamp {
				wadStamp, wadIndex = stamp, map[uint64]wadEntry{}
				for _, p := range files {
					if err := readWadIndex(p, wadIndex); err != nil {
						log.Printf("  (League's picture files: %v)", err)
					}
				}
			}
			break
		}
	}
	e, ok := wadIndex[key]
	return e, ok
}

var errNotInFiles = errors.New("not in League's files")

// installedAsset reads what the client would serve at /lol-game-data/assets/... from the install folder.
func installedAsset(path string) ([]byte, error) {
	rest, ok := strings.CutPrefix(path, "/lol-game-data/assets/")
	if !ok {
		return nil, errNotInFiles
	}
	e, ok := findWadEntry(xxh64([]byte("plugins/rcp-be-lol-game-data/global/default/" + strings.ToLower(rest))))
	if !ok || e.size > 32<<20 || e.rawLen > 32<<20 {
		return nil, errNotInFiles
	}
	f, err := os.Open(e.file)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	b := make([]byte, e.size)
	if _, err := f.ReadAt(b, e.off); err != nil {
		return nil, err
	}
	switch e.kind {
	case 0:
		return b, nil
	case 3:
		return unzstd(b, e.rawLen)
	}
	return nil, errNotInFiles
}

// gameData reads a JSON list from the client (in the player's language), or from the install folder when
// the client isn't there. live says which, so the stand-in isn't remembered.
func gameData(path string) (raw json.RawMessage, live bool, err error) {
	c, err := client()
	if err == nil {
		if raw, err = lcuJSON(c, path); err == nil {
			return raw, true, nil
		}
	}
	if b, ferr := installedAsset(path); ferr == nil {
		if b = bytes.TrimPrefix(b, []byte("\xef\xbb\xbf")); json.Valid(b) {
			return b, false, nil
		}
	}
	return nil, false, err
}

// unzstd unpacks one zstd frame. Go has a zstd reader but only uses it inside debug/elf, so the data is
// wrapped in a minimal ELF file with one compressed section: odd, but it saves a dependency.
func unzstd(b []byte, rawLen uint32) ([]byte, error) {
	var buf bytes.Buffer
	const names = "\x00.s\x00.n\x00"
	body := uint64(64)
	packed := uint64(24 + len(b))
	nameAt := body + packed
	binary.Write(&buf, binary.LittleEndian, elf.Header64{
		Ident: [16]byte{0x7f, 'E', 'L', 'F', byte(elf.ELFCLASS64), byte(elf.ELFDATA2LSB), byte(elf.EV_CURRENT)},
		Type:  uint16(elf.ET_REL), Machine: uint16(elf.EM_X86_64), Version: 1, Shoff: nameAt + uint64(len(names)), Ehsize: 64, Shentsize: 64, Shnum: 3, Shstrndx: 2})
	binary.Write(&buf, binary.LittleEndian, elf.Chdr64{Type: uint32(elf.COMPRESS_ZSTD), Size: uint64(rawLen), Addralign: 1})
	buf.Write(b)
	buf.WriteString(names)
	binary.Write(&buf, binary.LittleEndian, []elf.Section64{{},
		{Name: 1, Type: uint32(elf.SHT_PROGBITS), Flags: uint64(elf.SHF_COMPRESSED), Off: body, Size: packed},
		{Name: 4, Type: uint32(elf.SHT_STRTAB), Off: nameAt, Size: uint64(len(names))}})
	f, err := elf.NewFile(bytes.NewReader(buf.Bytes()))
	if err != nil {
		return nil, err
	}
	return f.Sections[1].Data()
}

// xxh64 is the hash the archives use for file names (XXH64, seed 0).
func xxh64(b []byte) uint64 {
	var p1, p2, p3, p4, p5 uint64 = 0x9E3779B185EBCA87, 0xC2B2AE3D27D4EB4F, 0x165667B19E3779F9, 0x85EBCA77C2B2AE63, 0x27D4EB2F165667C5
	round := func(acc, in uint64) uint64 { return bits.RotateLeft64(acc+in*p2, 31) * p1 }
	n, h := uint64(len(b)), p5
	if len(b) >= 32 {
		v := [4]uint64{p1 + p2, p2, 0, -p1}
		for ; len(b) >= 32; b = b[32:] {
			for i := range v {
				v[i] = round(v[i], binary.LittleEndian.Uint64(b[i*8:]))
			}
		}
		h = bits.RotateLeft64(v[0], 1) + bits.RotateLeft64(v[1], 7) + bits.RotateLeft64(v[2], 12) + bits.RotateLeft64(v[3], 18)
		for _, x := range v {
			h = (h^round(0, x))*p1 + p4
		}
	}
	h += n
	for ; len(b) >= 8; b = b[8:] {
		h = bits.RotateLeft64(h^round(0, binary.LittleEndian.Uint64(b)), 27)*p1 + p4
	}
	if len(b) >= 4 {
		h = bits.RotateLeft64(h^uint64(binary.LittleEndian.Uint32(b))*p1, 23)*p2 + p3
		b = b[4:]
	}
	for _, c := range b {
		h = bits.RotateLeft64(h^uint64(c)*p5, 11) * p1
	}
	h = (h ^ h>>33) * p2
	h = (h ^ h>>29) * p3
	return h ^ h>>32
}
