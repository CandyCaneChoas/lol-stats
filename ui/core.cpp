#include "core.h"

#include <windows.h>
#include <winhttp.h>
#include <d3d11.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"

int g_port = 0;

// ---------- HTTP to the engine ----------

static std::wstring widen(const std::string& s) {
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}

json Resp::data() const { return js.is_null() ? json::parse(body, nullptr, false) : js; } // discarded value (not an exception) on bad JSON

Resp http(const char* method, const std::string& path, const std::string& body) {
    static HINTERNET session = WinHttpOpen(L"LoLStats-UI", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
    Resp out;
    if (!session || !g_port) return out;
    HINTERNET con = WinHttpConnect(session, L"127.0.0.1", (INTERNET_PORT)g_port, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, widen(method).c_str(), widen(path).c_str(), nullptr, nullptr, nullptr, 0) : nullptr;
    if (req) {
        WinHttpSetTimeouts(req, 5000, 5000, 20000, 60000); // /api/data can take a while on a slow client
        // The engine only accepts changes (POST) from its own origin.
        std::wstring hdr = L"Origin: http://127.0.0.1:" + std::to_wstring(g_port) + L"\r\nContent-Type: application/json";
        if (WinHttpSendRequest(req, hdr.c_str(), (DWORD)-1, (void*)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) &&
            WinHttpReceiveResponse(req, nullptr)) {
            DWORD code = 0, len = sizeof code;
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &len, nullptr);
            char buf[16384];
            DWORD got = 0;
            while (WinHttpReadData(req, buf, sizeof buf, &got) && got) out.body.append(buf, got);
            out.status = (int)code;
        }
        WinHttpCloseHandle(req);
    }
    if (con) WinHttpCloseHandle(con);
    return out;
}

// ---------- thread pool ----------

static std::mutex poolMu;
static std::condition_variable poolCv;
static std::deque<std::function<void()>> poolJobs;

void runInBackground(std::function<void()> job) {
    static bool started = [] {
        for (int i = 0; i < 6; i++)
            std::thread([] {
                for (;;) {
                    std::function<void()> j;
                    {
                        std::unique_lock<std::mutex> l(poolMu);
                        poolCv.wait(l, [] { return !poolJobs.empty(); });
                        j = std::move(poolJobs.front());
                        poolJobs.pop_front();
                    }
                    j();
                }
            }).detach();
        return true;
    }();
    (void)started;
    {
        std::lock_guard<std::mutex> l(poolMu);
        poolJobs.push_back(std::move(job));
    }
    poolCv.notify_one();
}

std::shared_ptr<Pending> fetch(const std::string& path, const char* method) {
    auto p = std::make_shared<Pending>();
    runInBackground([p, path, method] {
        p->resp = http(method, path);
        p->resp.js = json::parse(p->resp.body, nullptr, false); // here, not on the UI thread: /api/data is over a megabyte
        p->done.store(true, std::memory_order_release);
    });
    return p;
}

// ---------- images ----------

struct Tex {
    enum { Loading, Decoded, Ready, Failed } state = Loading;
    std::vector<unsigned char> rgba;
    int w = 0, h = 0;
    ID3D11ShaderResourceView* srv = nullptr;
    std::chrono::steady_clock::time_point failedAt;
    int tries = 0; // failed downloads so far, for the back-off
};
static ID3D11Device* device;
static std::mutex texMu;
static std::unordered_map<std::string, std::shared_ptr<Tex>> textures;

void imagesInit(ID3D11Device* dev) { device = dev; }

ImTextureID image(const std::string& path) {
    if (path.empty()) return 0;
    std::shared_ptr<Tex> t;
    {
        std::lock_guard<std::mutex> l(texMu);
        auto& slot = textures[path];
        // a failed download (League client not up yet, or restarting) is tried again after 10 s, 20 s, 40 s ... up to
        // 5 min, instead of staying broken until LoL Stats restarts
        int wait = slot ? std::min(300, 10 << std::min(slot->tries, 5)) : 0;
        bool retry = slot && slot->state == Tex::Failed && std::chrono::steady_clock::now() - slot->failedAt > std::chrono::seconds(wait);
        if (!slot || retry) {
            int tries = slot ? slot->tries + 1 : 0;
            slot = std::make_shared<Tex>();
            slot->tries = tries;
            t = slot;
        } else {
            return slot->state == Tex::Ready ? (ImTextureID)slot->srv : 0;
        }
    }
    runInBackground([t, path] { // download + decode off the UI thread
        Resp r = http("GET", "/asset" + path);
        int w, h, n;
        unsigned char* px = r.status == 200 ? stbi_load_from_memory((const unsigned char*)r.body.data(), (int)r.body.size(), &w, &h, &n, 4) : nullptr;
        std::lock_guard<std::mutex> l(texMu);
        if (px) {
            t->rgba.assign(px, px + (size_t)w * h * 4);
            t->w = w, t->h = h, t->state = Tex::Decoded;
            stbi_image_free(px);
        } else {
            t->state = Tex::Failed, t->failedAt = std::chrono::steady_clock::now();
        }
    });
    return 0;
}

ImTextureID imageMade(const std::string& key, std::function<bool(std::vector<unsigned char>&, int&, int&)> make) {
    std::shared_ptr<Tex> t;
    {
        std::lock_guard<std::mutex> l(texMu);
        auto& slot = textures["made:" + key];
        if (slot) return slot->state == Tex::Ready ? (ImTextureID)slot->srv : 0;
        t = slot = std::make_shared<Tex>();
    }
    runInBackground([t, make] {
        std::vector<unsigned char> px;
        int w = 0, h = 0;
        bool ok = make(px, w, h);
        std::lock_guard<std::mutex> l(texMu);
        if (ok) t->rgba = std::move(px), t->w = w, t->h = h, t->state = Tex::Decoded;
        else t->state = Tex::Failed;
    });
    return 0;
}

void imagesUpload() {
    std::lock_guard<std::mutex> l(texMu);
    int budget = 8; // spread big batches (first load) over a few frames
    for (auto& [path, t] : textures) {
        if (t->state != Tex::Decoded || !budget--) continue;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = t->w, d.Height = t->h, d.MipLevels = 1, d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_IMMUTABLE, d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA s{t->rgba.data(), (UINT)t->w * 4, 0};
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(device->CreateTexture2D(&d, &s, &tex))) {
            device->CreateShaderResourceView(tex, nullptr, &t->srv);
            tex->Release();
        }
        t->state = t->srv ? Tex::Ready : Tex::Failed;
        t->failedAt = std::chrono::steady_clock::now();
        t->rgba.clear();
        t->rgba.shrink_to_fit();
    }
}

void imageBox(const std::string& path, float size, float rounding, ImU32 tint) {
    ImVec2 p = ImGui::GetCursorScreenPos(), q(p.x + size, p.y + size);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (ImTextureID id = image(path))
        dl->AddImageRounded(id, p, q, ImVec2(0, 0), ImVec2(1, 1), tint, rounding);
    else
        dl->AddRectFilled(p, q, IM_COL32(255, 255, 255, 18), rounding);
    ImGui::Dummy(ImVec2(size, size));
}

// ---------- JSON helpers ----------

static const json& child(const json& j, const char* key) {
    static const json none;
    if (!j.is_object()) return none;
    auto it = j.find(key);
    return it == j.end() ? none : *it;
}
double num(const json& j, const char* key, double def) {
    const json& v = child(j, key);
    if (v.is_number()) return v.get<double>();
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    if (v.is_string()) { // the client sends some numbers as strings
        char* end;
        double d = strtod(v.get_ref<const std::string&>().c_str(), &end);
        return *end ? def : d;
    }
    return def;
}
std::string str(const json& j, const char* key, const std::string& def) {
    const json& v = child(j, key);
    return v.is_string() ? v.get<std::string>() : def;
}
const json& obj(const json& j, const char* key) {
    static const json empty = json::object();
    const json& v = child(j, key);
    return v.is_object() ? v : empty;
}
const json& arr(const json& j, const char* key) {
    static const json empty = json::array();
    const json& v = child(j, key);
    return v.is_array() ? v : empty;
}
bool truthy(const json& j, const char* key) {
    const json& v = child(j, key);
    return v.is_boolean() ? v.get<bool>() : v.is_number() ? v.get<double>() != 0 : v.is_string() ? v.get<std::string>() == "Win" : false;
}

// ---------- text ----------

std::string fmtInt(double v) {
    long long n = llround(v);
    std::string s = std::to_string(n < 0 ? -n : n), out;
    for (size_t i = 0; i < s.size(); i++) {
        if (i && (s.size() - i) % 3 == 0) out += ',';
        out += s[i];
    }
    return n < 0 ? "-" + out : out;
}
std::string compact(double v) {
    char b[32];
    if (v >= 1e6) snprintf(b, sizeof b, "%.1fM", v / 1e6);
    else if (v >= 1e5) snprintf(b, sizeof b, "%.0fK", v / 1e3);
    else if (v >= 1e4) snprintf(b, sizeof b, "%.1fK", v / 1e3);
    else return fmtInt(v);
    return b;
}
std::string timeAgo(double ms) {
    using namespace std::chrono;
    double now = (double)duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    double s = (now - ms) / 1000;
    if (s < 3600) return std::to_string(std::max(1, (int)std::lround(s / 60))) + "m ago";
    if (s < 86400) return std::to_string((int)std::lround(s / 3600)) + "h ago";
    return std::to_string((int)std::lround(s / 86400)) + "d ago";
}
std::string capWord(const std::string& s) {
    std::string o = s;
    for (size_t i = 0; i < o.size(); i++) o[i] = i ? (char)tolower((unsigned char)o[i]) : (char)toupper((unsigned char)o[i]);
    return o;
}
int pct(double a, double b) { return b ? (int)std::lround(a / b * 100) : 0; }
