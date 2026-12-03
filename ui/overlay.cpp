// The in-game overlay: `LoLStats.exe --overlay <engine port>`, started by the engine while a game runs.
// A see-through, click-through HUD strip with your live CS/min, kill participation, KDA and vision, plus
// in ARAM: Mayhem a plate with the augments most taken on your champion. It is drawn with Dear ImGui into
// an offscreen Direct3D texture and shown through a per-pixel-alpha layered window, so it is an ordinary
// separate window on top of the game (nothing touches the game itself).
#include <windows.h>
#include <d3d11.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string>
#include <vector>
#include "core.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"

static const int BASE_W = 380, BASE_H = 128; // strip + augment plate, at 100%

struct Live {
    bool ok = false, mayhem = false;
    std::string champ, mode;
    double csm = 0, kda = 0, mins = 1;
    int kp = 0, vision = 0;
};

// Picks your row out of Riot's live game data and works out the numbers shown.
static Live summarize(const json& d) {
    Live s;
    const json& ap = obj(d, "activePlayer");
    std::string id = str(ap, "riotId"), sn = str(ap, "summonerName");
    const json* me = nullptr;
    for (const json& p : arr(d, "allPlayers"))
        if ((!id.empty() && str(p, "riotId") == id) || (!sn.empty() && str(p, "summonerName") == sn)) me = &p;
    if (!me) return s;
    const json& sc = obj(*me, "scores");
    double mins = std::max(num(obj(d, "gameData"), "gameTime") / 60, 1.0 / 60);
    double k = num(sc, "kills"), de = num(sc, "deaths"), a = num(sc, "assists"), team = 0;
    for (const json& p : arr(d, "allPlayers")) if (str(p, "team") == str(*me, "team")) team += num(obj(p, "scores"), "kills");
    s.ok = true;
    s.champ = str(*me, "championName");
    s.mode = str(obj(d, "gameData"), "gameMode");
    s.mayhem = s.mode == "KIWI";
    s.mins = mins;
    s.csm = num(sc, "creepScore") / mins;
    s.kp = team ? (int)std::lround(100 * (k + a) / team) : 0;
    s.kda = (k + a) / std::max(de, 1.0);
    s.vision = (int)std::lround(num(sc, "wardScore"));
    return s;
}

static ImU32 col(unsigned rgb, float a = 1) { return IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, (int)(a * 255)); }

// A League-style plate: gold rim, dark inset, angled ends (cut = size of the corner cut).
static void plate(ImDrawList* dl, ImVec2 a, ImVec2 b, float cut, bool pointed) {
    auto shape = [&](float in, std::vector<ImVec2>& p) {
        ImVec2 x(a.x + in, a.y + in), y(b.x - in, b.y - in);
        float c = cut - in * 0.4f, mid = (x.y + y.y) / 2;
        if (pointed) p = {{x.x + c, x.y}, {y.x - c, x.y}, {y.x, mid}, {y.x - c, y.y}, {x.x + c, y.y}, {x.x, mid}};
        else p = {{x.x + c, x.y}, {y.x - c, x.y}, {y.x, x.y + c}, {y.x, y.y - c}, {y.x - c, y.y}, {x.x + c, y.y}, {x.x, y.y - c}, {x.x, x.y + c}};
    };
    std::vector<ImVec2> outer, inner;
    shape(0, outer);
    shape(1.2f, inner);
    dl->AddConvexPolyFilled(outer.data(), (int)outer.size(), col(0xa8884e));
    dl->AddConvexPolyFilled(inner.data(), (int)inner.size(), col(0x0e141b));
    dl->AddPolyline(outer.data(), (int)outer.size(), col(0xc8aa6e), ImDrawFlags_Closed, 1.2f);
}

int runOverlay(HINSTANCE inst, int port) {
    g_port = port;
    json set = http("GET", "/api/settings").data();
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    // Auto (0): grow with the screen like League's HUD does (1080p = 100%, 1440p = 133%, 4K = 200%)
    int pct = set.is_object() ? (int)num(set, "overlayScale", 100) : 100;
    float sc = pct == 0 ? std::clamp(sh / 1080.f, 1.f, 2.f) : std::clamp((float)pct, 100.f, 150.f) / 100;
    bool showAugs = set.is_object() ? truthy(set, "overlayAugments") : true;
    std::string pos = str(set, "overlayPosition", "top-right");
    int W = (int)(BASE_W * sc), H = (int)(BASE_H * sc) + 8; // +8: room for the slide-in
    int x = sw - W - 12, y = 30; // (38 minus the 8 px slide-in room) just under League's top-right score panel
    if (pos == "top-left") x = 12;
    if (pos == "middle-right") y = (sh - H) / 2;
    if (pos == "middle-left") x = 12, y = (sh - H) / 2;

    // Click-through, always on top, no taskbar button. (No WS_EX_NOACTIVATE: with LAYERED + TRANSPARENT it
    // trips a Windows Defender false positive; click-through already keeps focus on the game.)
    WNDCLASSW wc{0, DefWindowProcW, 0, 0, inst, nullptr, nullptr, nullptr, nullptr, L"LoLStatsOverlay"};
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"LoL Stats Live", WS_POPUP,
                                x, y, W, H, nullptr, nullptr, inst, nullptr);

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
        return 1;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W, td.Height = H, td.MipLevels = 1, td.ArraySize = 1, td.Format = DXGI_FORMAT_B8G8R8A8_UNORM, td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *target = nullptr, *cpu = nullptr;
    dev->CreateTexture2D(&td, nullptr, &target);
    td.BindFlags = 0, td.Usage = D3D11_USAGE_STAGING, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &cpu);
    ID3D11RenderTargetView* rtv = nullptr;
    dev->CreateRenderTargetView(target, nullptr, &rtv);

    // The window shows a 32-bit premultiplied-alpha bitmap; ImGui drawn over transparent black is exactly that.
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB};
    void* bits = nullptr;
    HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
    HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    SelectObject(mem, dib);

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2((float)W, (float)H);
    ImFont* fLabel = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", 10 * sc);
    ImFont* fValue = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 14.5f * sc);
    ImFont* fRow = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", 12 * sc);
    if (!fLabel || !fValue || !fRow) fLabel = fValue = fRow = io.Fonts->AddFontDefault();
    ImGui_ImplDX11_Init(dev, ctx);
    imagesInit(dev);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    Live live;
    json aug, avg; // avg: your usual numbers in this mode, for the "better than usual" glow
    std::shared_ptr<Pending> liveReq, augReq, avgReq;
    ULONGLONG nextLive = 0, nextAug = 0, lastOk = GetTickCount64(), last = GetTickCount64();
    float fade = 0;
    for (;;) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        ULONGLONG now = GetTickCount64();
        if (!liveReq && now >= nextLive) liveReq = fetch("/api/live");
        if (liveReq && liveReq->ready()) {
            live = liveReq->resp.status == 200 ? summarize(liveReq->resp.data()) : Live{};
            if (liveReq->resp.status) lastOk = now;
            liveReq.reset(), nextLive = now + 2000;
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); // stay above the game
        }
        if (now - lastOk > 30000) break; // the engine is gone
        if (showAugs && live.mayhem && !augReq && now >= nextAug) augReq = fetch("/api/augstats"); // first build takes a few seconds
        if (live.ok && avg.is_null() && !avgReq) avgReq = fetch("/api/averages?mode=" + live.mode); // modes are plain letters
        if (avgReq && avgReq->ready()) {
            json a = avgReq->resp.data();
            avg = a.is_object() ? a : json::object();
            avgReq.reset();
        }
        if (augReq && augReq->ready()) {
            json a = augReq->resp.data();
            if (a.is_object()) aug = a;
            augReq.reset(), nextAug = now + 300000;
        }

        float dt = (now - last) / 1000.f;
        last = now;
        fade = std::clamp(fade + (live.ok ? dt : -dt) / 0.4f, 0.f, 1.f);
        io.DeltaTime = std::max(dt, 0.001f);
        imagesUpload();
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        bool glowing = false;
        if (fade > 0) {
            // stats strip; slides down a little as it fades in
            float slide = (1 - fade) * (1 - fade) * 8;
            float sx = 2, sy = 3 * sc + 8 - slide, ex = W - 2.f, ey = sy + 34 * sc;
            plate(dl, ImVec2(sx, sy), ImVec2(ex, ey), 12 * sc, true);
            char v[4][16];
            snprintf(v[0], 16, "%.1f", live.csm), snprintf(v[1], 16, "%d%%", live.kp), snprintf(v[2], 16, "%.2f", live.kda), snprintf(v[3], 16, "%d", live.vision);
            const char* labels[4] = {"CS/MIN", "KP", "KDA", "VISION"};
            // better than your usual in this mode (5+ saved games, 5+ minutes in): the number glows gold
            bool ready = num(avg, "games") >= 5 && live.mins >= 5;
            bool better[4] = {ready && live.csm > num(avg, "csm") * 1.05, false, ready && live.kda > num(avg, "kda") * 1.05, ready && live.vision / live.mins > num(avg, "vpm") * 1.05};
            glowing = better[0] || better[2] || better[3];
            float pulse = 0.75f + 0.25f * sinf(now / 400.f);
            float cell = (ex - sx - 28 * sc) / 4, mid = (sy + ey) / 2;
            for (int i = 0; i < 4; i++) {
                float cx = sx + 14 * sc + cell * i + cell / 2;
                ImVec2 ls = fLabel->CalcTextSizeA(fLabel->LegacySize, FLT_MAX, 0, labels[i]), vs = fValue->CalcTextSizeA(fValue->LegacySize, FLT_MAX, 0, v[i]);
                float start = cx - (ls.x + 6 * sc + vs.x) / 2, vx = start + ls.x + 6 * sc;
                dl->AddText(fLabel, fLabel->LegacySize, ImVec2(start, mid - ls.y / 2 + 1), col(0xa09b8c), labels[i]);
                if (better[i]) {
                    ImVec2 gc(vx + vs.x / 2, mid);
                    for (int g = 3; g >= 1; g--) dl->AddEllipseFilled(gc, ImVec2(vs.x / 2 + g * 4 * sc, vs.y / 2 + g * 2 * sc), col(0xf0c860, 0.07f * pulse * g));
                }
                dl->AddText(fValue, fValue->LegacySize, ImVec2(vx, mid - vs.y / 2), better[i] ? col(0xffd77a) : col(0xf0e6d2), v[i]);
                if (i) dl->AddLine(ImVec2(sx + 14 * sc + cell * i, mid - 8 * sc), ImVec2(sx + 14 * sc + cell * i, mid + 8 * sc), col(0x785a28));
            }
            // augment plate (ARAM: Mayhem): most-taken augments on your champion, else across all players you've met
            const json& mine = obj(obj(aug, "champs"), live.champ.c_str());
            bool useMine = num(mine, "players") >= 3;
            const json& list = useMine ? arr(mine, "top") : arr(aug, "overall");
            if (showAugs && live.mayhem && !list.empty()) {
                float py = ey + 7 * sc, ph = 80 * sc;
                plate(dl, ImVec2(sx, py), ImVec2(ex, py + ph), 12 * sc, false);
                std::string title = useMine ? "TOP AUGMENTS  ·  " + live.champ + "  ·  " + std::to_string((int)num(mine, "players")) + " PLAYERS"
                                            : "TOP AUGMENTS  ·  PLAYERS YOU'VE MET  ·  " + std::to_string((int)num(aug, "players")) + " GAMES";
                ImVec2 ts = fLabel->CalcTextSizeA(fLabel->LegacySize, FLT_MAX, 0, title.c_str());
                dl->AddText(fLabel, fLabel->LegacySize, ImVec2((sx + ex - ts.x) / 2, py + 7 * sc), col(0xc8aa6e), title.c_str());
                for (int i = 0; i < 3 && i < (int)list.size(); i++) {
                    const json& a = list[i];
                    float ry = py + 23 * sc + i * 18 * sc, rx = sx + 22 * sc, r = 8 * sc;
                    std::string rar = str(a, "rarity");
                    unsigned ring = rar.find("Prismatic") != std::string::npos ? 0xc58cff : rar.find("Gold") != std::string::npos ? 0xc8aa6e : 0xa9b4c2;
                    ImVec2 c(rx + r, ry + r);
                    dl->AddCircleFilled(c, r, col(0x0a0d12));
                    if (ImTextureID t = image(str(a, "icon"))) dl->AddImageRounded(t, ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, r);
                    dl->AddCircle(c, r, col(ring), 0, 1.5f);
                    std::string pct = std::to_string((int)num(a, "pct")) + "%"; // pick rate only: win rates in-game would be a decision aid
                    ImVec2 pw = fRow->CalcTextSizeA(fRow->LegacySize, FLT_MAX, 0, pct.c_str());
                    std::string name = str(a, "name");
                    if (name.empty()) name = "Augment " + std::to_string((int)num(a, "id")); // a few have no name in the client's list
                    dl->PushClipRect(ImVec2(rx + 2 * r + 7 * sc, ry), ImVec2(ex - 22 * sc - pw.x - 8 * sc, ry + 18 * sc), true);
                    dl->AddText(fRow, fRow->LegacySize, ImVec2(rx + 2 * r + 7 * sc, ry), col(0xf0e6d2), name.c_str());
                    dl->PopClipRect();
                    dl->AddText(fRow, fRow->LegacySize, ImVec2(ex - 22 * sc - pw.x, ry), col(0xc8aa6e), pct.c_str());
                }
            }
        }
        ImGui::Render();
        const float clear[4] = {0, 0, 0, 0};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        ctx->CopyResource(cpu, target);
        D3D11_MAPPED_SUBRESOURCE mp;
        if (SUCCEEDED(ctx->Map(cpu, 0, D3D11_MAP_READ, 0, &mp))) {
            for (int r = 0; r < H; r++) memcpy((char*)bits + (size_t)r * W * 4, (char*)mp.pData + (size_t)r * mp.RowPitch, (size_t)W * 4);
            ctx->Unmap(cpu, 0);
        }
        POINT src{0, 0}, at{x, y};
        SIZE size{W, H};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, (BYTE)(235 * fade), AC_SRC_ALPHA};
        UpdateLayeredWindow(hwnd, screen, &at, &size, mem, &src, 0, &blend, ULW_ALPHA);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, (fade > 0 && fade < 1) || glowing ? 33 : 250, QS_ALLINPUT);
    }
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    return 0;
}
