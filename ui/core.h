// Shared plumbing for the C++ window: talking to the Go engine, background jobs, images, JSON helpers.
#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include "imgui.h"
#include "json.hpp"

using json = nlohmann::json;

// ---------- the engine (lolstats-engine.exe --engine, written in Go) ----------
extern int g_port; // the engine's local HTTP port (127.0.0.1 only)

struct Resp {
    int status = 0; // 0 = engine unreachable
    std::string body;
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

// ---------- JSON helpers that never throw on missing or null fields ----------
double num(const json& j, const char* key, double def = 0);
std::string str(const json& j, const char* key, const std::string& def = "");
const json& obj(const json& j, const char* key); // child or an empty object
bool truthy(const json& j, const char* key);

// ---------- small text helpers ----------
std::string fmtInt(double v);  // 12,345
std::string compact(double v); // 12.3K
std::string timeAgo(double ms);
std::string capWord(const std::string& s);
int pct(double a, double b);
