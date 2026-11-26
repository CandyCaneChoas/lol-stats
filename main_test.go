package main

import "testing"

func TestNewerVersion(t *testing.T) {
	for _, c := range []struct {
		a, b string
		want bool
	}{
		{"1.2.0", "1.1.0", true}, {"1.10.0", "1.9.9", true}, {"2.0.0", "1.99.99", true},
		{"1.1.0", "1.1.0", false}, {"1.0.9", "1.1.0", false}, {"", "1.1.0", false}, {"1.2", "1.1.0", false}, {"1.x.0", "1.1.0", false},
	} {
		if got := newerVersion(c.a, c.b); got != c.want {
			t.Errorf("newerVersion(%q, %q) = %v, want %v", c.a, c.b, got, c.want)
		}
	}
}

func TestBuildAugStats(t *testing.T) {
	names := map[int]string{235: "Senna", 86: "Garen"}
	meta := map[int]augAsset{1: {ID: 1, Name: "Deft"}, 2: {ID: 2, Name: "Sonata"}}
	games := [][]gamePick{
		{{235, []int{1, 2, 0, 0, 0, 0}}, {86, []int{1, 0, 0, 0, 0, 0}}, {86, []int{0, 0, 0, 0, 0, 0}}}, // last player: no augments, skipped
		{{235, []int{1, 1, 3, 0, 0, 0}}}, // duplicate 1 counts once
	}
	s := buildAugStats(games, names, meta)
	if s.Games != 2 || s.Players != 3 {
		t.Fatalf("games/players = %d/%d, want 2/3", s.Games, s.Players)
	}
	if got := s.Overall[0]; got.ID != 1 || got.N != 3 || got.Pct != 100 || got.Name != "Deft" {
		t.Fatalf("top overall = %+v, want Deft picked by 3/3", got)
	}
	senna := s.Champs["Senna"]
	if senna.Players != 2 || senna.Top[0].ID != 1 || senna.Top[0].Pct != 100 || senna.Top[1].Pct != 50 {
		t.Fatalf("Senna = %+v", senna)
	}
	if _, ok := s.Champs[""]; ok {
		t.Fatal("unknown champion names must be dropped")
	}
}
