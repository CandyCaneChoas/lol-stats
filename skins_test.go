package main

import (
	"encoding/json"
	"testing"
)

func TestBuildSkins(t *testing.T) {
	all := json.RawMessage(`{"1001":{"id":1001,"name":"Goth Annie","tilePath":"/t1"},"1000":{"id":1000,"name":"Annie","isBase":true},"60001000":{"id":60001000,"name":"Annie","isBase":true}}`)
	s, err := buildSkins(all, json.RawMessage(`[{"id":1001,"ownership":{"owned":true}},{"id":1000,"ownership":{"owned":false}}]`))
	if err != nil || len(s) != 2 || s[0].ID != 1000 || !s[0].Base || s[0].Owned || !s[1].Owned || s[1].Tile != "/t1" {
		t.Fatalf("got %+v, %v", s, err)
	}
	if s, err = buildSkins(all, nil); err != nil || s[1].Owned {
		t.Fatalf("League closed: got %+v, %v", s, err)
	}
}
