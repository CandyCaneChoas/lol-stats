package main

// Weekly recap to Discord: the window builds the text and a picture once a week and asks the engine to post it to the
// webhook you set up. Nothing is sent unless you turned it on in Settings and pasted a Discord webhook.

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"mime/multipart"
	"net/http"
	"strings"
	"time"
)

// validWebhook accepts only Discord's own webhook addresses, so the setting can't send your stats anywhere else.
func validWebhook(u string) bool {
	for _, p := range []string{"https://discord.com/api/webhooks/", "https://discordapp.com/api/webhooks/", "https://ptb.discord.com/api/webhooks/", "https://canary.discord.com/api/webhooks/"} {
		if rest, ok := strings.CutPrefix(u, p); ok {
			id, token, ok := strings.Cut(rest, "/")
			return ok && id != "" && token != "" && !strings.ContainsAny(token, "/?#@ ")
		}
	}
	return false
}

// postDiscord posts text, with a PNG under it if there is one.
func postDiscord(webhook, text string, png []byte) error {
	if len(text) > 1900 {
		text = text[:1900]
	}
	b, _ := json.Marshal(map[string]any{"username": "LoL Stats", "content": text, "allowed_mentions": map[string]any{"parse": []string{}}})
	body, ctype := bytes.NewBuffer(b), "application/json"
	if len(png) > 0 {
		body = &bytes.Buffer{}
		form := multipart.NewWriter(body)
		form.WriteField("payload_json", string(b))
		part, _ := form.CreateFormFile("files[0]", "recap.png") // writing to memory can't fail
		part.Write(png)
		form.Close()
		ctype = form.FormDataContentType()
	}
	cl := http.Client{Timeout: 30 * time.Second}
	resp, err := cl.Post(webhook, ctype, body)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode/100 != 2 {
		msg, _ := io.ReadAll(io.LimitReader(resp.Body, 300))
		return fmt.Errorf("Discord answered %d: %s", resp.StatusCode, strings.TrimSpace(string(msg)))
	}
	return nil
}

// handleDiscord: POST {"text": "...", "image": base64 PNG or nothing} posts the recap, only when the setting is on.
func handleDiscord(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	if r.Method != http.MethodPost || !sameOrigin(r) {
		http.Error(w, "forbidden", 403)
		return
	}
	var in struct {
		Text  string
		Image []byte
	}
	if json.NewDecoder(io.LimitReader(r.Body, 12<<20)).Decode(&in) != nil || strings.TrimSpace(in.Text) == "" {
		writeJSONError(w, 400, "nothing to post")
		return
	}
	settingsMu.Lock()
	s := loadSettings()
	settingsMu.Unlock()
	if !s.DiscordRecap || !validWebhook(s.DiscordWebhook) {
		writeJSONError(w, 409, "Discord posting is off, or the webhook address isn't a Discord webhook")
		return
	}
	if err := postDiscord(s.DiscordWebhook, in.Text, in.Image); err != nil {
		writeJSONError(w, 502, err.Error())
		return
	}
	json.NewEncoder(w).Encode(map[string]bool{"posted": true})
}
