// Shared plumbing for the C++ window: talking to the Go engine, background jobs, images, JSON helpers.
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "imgui.h"
#include "json.hpp"

using json = nlohmann::json;

// ---------- the engine (lolstats-engine.exe --engine, written in Go) ----------
extern int g_port; // the engine's local HTTP port (127.0.0.1 only)

struct Resp {
    int status = 0; // 0 = engine unreachable
    std::string body;
    json js;           // the body already parsed, when fetch() did it on its worker thread
    json data() const; // parsed body, or null
};
Resp http(const char* method, const std::string& path, const std::string& body = "");

// A request running on a worker thread; poll ready() each frame.
struct Pending {
    std::atomic<bool> done{false};
    Resp resp;
    bool ready() const { return done.load(std::memory_order_acquire); }
};
std::shared_ptr<Pending> fetch(const std::string& path, const char* method = "GET");

void runInBackground(std::function<void()> job); // small fixed thread pool

// ---------- images from the League client (champion icons, items, splashes) ----------
void imagesInit(struct ID3D11Device* dev);
void imagesUpload();                                    // call once per frame on the UI thread
ImTextureID image(const std::string& lolAssetPath);     // 0 until loaded; path like /lol-game-data/assets/...
void imageBox(const std::string& path, float size, float rounding = 6, ImU32 tint = IM_COL32_WHITE);
// A texture drawn by code: make() runs once in the background and fills RGBA pixels; 0 until it's uploaded.
ImTextureID imageMade(const std::string& key, std::function<bool(std::vector<unsigned char>& rgba, int& w, int& h)> make);

// ---------- JSON helpers that never throw on missing or null fields ----------
double num(const json& j, const char* key, double def = 0);
std::string str(const json& j, const char* key, const std::string& def = "");
const json& obj(const json& j, const char* key); // child or an empty object
const json& arr(const json& j, const char* key); // child or an empty array (the client sends null for empty lists)
bool truthy(const json& j, const char* key);

// ---------- small text helpers ----------
std::string fmtInt(double v);  // 12,345
std::string compact(double v); // 12.3K
std::string timeAgo(double ms);
std::string capWord(const std::string& s);
int pct(double a, double b);

// ---------- provided by main.cpp (the window) ----------
void trayNotify(const std::string& title, const std::string& text); // Windows notification from the tray icon
bool leagueInFront();                                              // is the League client or game the active window?
void requestShowWindow();                                          // bring the window up (e.g. a report card after a game)

// Save part of the next rendered frame as a PNG (Pictures\LoL Stats) and copy it to the clipboard.
struct Capture {
    bool pending = false, done = false;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // pixels in the window
    std::string name;                     // file name without extension
    std::string result;                   // saved path, or an error message
    bool ok = false;
};
extern Capture g_capture;

// Draw a picture without showing it; works while the window is hidden in the tray. draw() is called in an empty window
// of that size, twice (the first time makes its art load). done() gets the PNG, or "" if it didn't work.
struct CardJob {
    int w = 0, h = 0;
    std::function<void(ImVec2 origin)> draw;
    std::function<void(const std::string& png)> done;
};
extern CardJob g_card;
