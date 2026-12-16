// LoL Stats - the desktop window (C++ / Dear ImGui / Direct3D 11).
// Data comes from lolstats-engine.exe (Go), which talks to the League client; this file starts it,
// owns the window, the tray icon and the render loop. dashboard.cpp draws what you see.
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <d3d11.h>
#include <algorithm>
#include <string>
#include <vector>
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "core.h"
#include "dashboard.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
int runOverlay(HINSTANCE inst, int port); // overlay.cpp

static ID3D11Device* dev;
static ID3D11DeviceContext* ctx;
static IDXGISwapChain* swap;
static ID3D11RenderTargetView* rtv;
static HWND hwnd;
static NOTIFYICONDATAW tray{};
static bool quitting = false;
static HANDLE engineStdin; // closing it tells the engine to exit

static const UINT WM_TRAY = WM_APP + 1, WM_SHOWME = WM_APP + 2;
enum { MENU_SHOW = 1, MENU_OVERLAY, MENU_QUIT };

// ---------- the Go engine ----------

static bool startEngine() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir = dir.substr(0, dir.find_last_of(L'\\') + 1);
    std::wstring cmd = L"\"" + dir + L"lolstats-engine.exe\" --engine";

    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE outR, outW, inR, inW;
    if (!CreatePipe(&outR, &outW, &sa, 0) || !CreatePipe(&inR, &inW, &sa, 0)) return false;
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0); // our ends stay ours
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inR, si.hStdOutput = outW, si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi);
    CloseHandle(outW), CloseHandle(inR);
    if (!ok) return false;
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    engineStdin = inW;

    // Its first output line is the port it listens on.
    std::string line;
    char c;
    DWORD n;
    while (line.size() < 16 && ReadFile(outR, &c, 1, &n, nullptr) && n && c != '\n') line += c;
    CloseHandle(outR);
    g_port = atoi(line.c_str());
    return g_port > 0;
}

// ---------- Direct3D ----------

static void makeTarget() {
    ID3D11Texture2D* back = nullptr;
    swap->GetBuffer(0, IID_PPV_ARGS(&back));
    dev->CreateRenderTargetView(back, nullptr, &rtv);
    back->Release();
}
static bool initD3D() {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL fl;
    const D3D_FEATURE_LEVEL want[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, want, 2, D3D11_SDK_VERSION, &sd, &swap, &dev, &fl, &ctx);
    if (hr == DXGI_ERROR_UNSUPPORTED) // no usable GPU (remote desktop, old drivers): software rendering
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, want, 2, D3D11_SDK_VERSION, &sd, &swap, &dev, &fl, &ctx);
    if (FAILED(hr)) return false;
    makeTarget();
    return true;
}

// ---------- test screenshots (LOLSTATS_SHOT=file.bmp): render hidden, save the frame, quit ----------

static void saveShot(const char* file) {
    ID3D11Texture2D* back = nullptr;
    swap->GetBuffer(0, IID_PPV_ARGS(&back));
    D3D11_TEXTURE2D_DESC d;
    back->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0;
    ID3D11Texture2D* cpu = nullptr;
    dev->CreateTexture2D(&d, nullptr, &cpu);
    ctx->CopyResource(cpu, back);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(cpu, 0, D3D11_MAP_READ, 0, &m))) {
        BITMAPFILEHEADER fh{0x4D42, (DWORD)(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + d.Width * d.Height * 4), 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
        BITMAPINFOHEADER ih{sizeof ih, (LONG)d.Width, -(LONG)d.Height, 1, 32, BI_RGB};
        FILE* f = fopen(file, "wb");
        fwrite(&fh, sizeof fh, 1, f), fwrite(&ih, sizeof ih, 1, f);
        std::string row(d.Width * 4, 0);
        for (UINT y = 0; y < d.Height; y++) {
            const unsigned char* src = (const unsigned char*)m.pData + y * m.RowPitch;
            for (UINT x = 0; x < d.Width; x++) row[x * 4] = src[x * 4 + 2], row[x * 4 + 1] = src[x * 4 + 1], row[x * 4 + 2] = src[x * 4], row[x * 4 + 3] = (char)255;
            fwrite(row.data(), 1, row.size(), f);
        }
        fclose(f);
        ctx->Unmap(cpu, 0);
    }
    cpu->Release(), back->Release();
}

// ---------- services for the dashboard (core.h) ----------

Capture g_capture;
CardJob g_card;
static bool showRequested = false;

static std::wstring wide(const std::string& s) {
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}
static std::string narrow(const std::wstring& w) {
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), (int)s.size(), nullptr, nullptr);
    return s;
}

void trayNotify(const std::string& title, const std::string& text) {
    NOTIFYICONDATAW n = tray;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;
    n.hBalloonIcon = tray.hIcon;
    wcsncpy_s(n.szInfoTitle, wide(title).c_str(), _TRUNCATE);
    wcsncpy_s(n.szInfo, wide(text).c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

bool leagueInFront() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t path[MAX_PATH];
    DWORD n = MAX_PATH;
    bool league = false;
    if (QueryFullProcessImageNameW(p, 0, path, &n)) {
        std::wstring exe(path);
        exe = exe.substr(exe.find_last_of(L'\\') + 1);
        league = _wcsicmp(exe.c_str(), L"LeagueClientUx.exe") == 0 || _wcsicmp(exe.c_str(), L"League of Legends.exe") == 0;
    }
    CloseHandle(p);
    return league;
}

void requestShowWindow() { showRequested = true; }

// Reads a rectangle of a texture back from the graphics card.
static bool readPixels(ID3D11Texture2D* tex, int x0, int y0, int w, int h, std::vector<unsigned char>& rgba) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0;
    ID3D11Texture2D* cpu = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &cpu))) return false;
    ctx->CopyResource(cpu, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = SUCCEEDED(ctx->Map(cpu, 0, D3D11_MAP_READ, 0, &m));
    if (ok) {
        rgba.resize((size_t)w * h * 4);
        for (int y = 0; y < h; y++) {
            memcpy(&rgba[(size_t)y * w * 4], (const unsigned char*)m.pData + (size_t)(y0 + y) * m.RowPitch + x0 * 4, (size_t)w * 4);
            for (int x = 0; x < w; x++) rgba[((size_t)y * w + x) * 4 + 3] = 255;
        }
        ctx->Unmap(cpu, 0);
    }
    cpu->Release();
    return ok;
}

// One ImGui frame of g_card into a texture of its own; the visible window isn't touched.
static bool cardFrame(std::vector<unsigned char>& rgba) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = g_card.w, d.Height = g_card.h, d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM, d.SampleDesc.Count = 1, d.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* tex = nullptr;
    ID3D11RenderTargetView* view = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &tex))) return false;
    bool ok = SUCCEEDED(dev->CreateRenderTargetView(tex, nullptr, &view));
    if (ok) {
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::GetIO().DisplaySize = ImVec2((float)g_card.w, (float)g_card.h);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2((float)g_card.w, (float)g_card.h));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::Begin("card", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PopStyleVar();
        g_card.draw(ImVec2(0, 0));
        ImGui::End();
        ImGui::Render();
        const float clear[4] = {0.008f, 0.024f, 0.051f, 1};
        ctx->OMSetRenderTargets(1, &view, nullptr);
        ctx->ClearRenderTargetView(view, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        ID3D11RenderTargetView* none = nullptr;
        ctx->OMSetRenderTargets(1, &none, nullptr);
        ok = readPixels(tex, 0, 0, g_card.w, g_card.h, rgba);
        view->Release();
    }
    tex->Release();
    return ok;
}

// Runs g_card: one frame to make the art load, and 4 seconds later the real one.
static void cardTick() {
    static ULONGLONG at = 0;
    if (!g_card.draw) return;
    std::vector<unsigned char> rgba;
    if (!at) { cardFrame(rgba), at = GetTickCount64() + 4000; return; }
    if (GetTickCount64() < at) { imagesUpload(); return; }
    std::string png;
    if (cardFrame(rgba))
        stbi_write_png_to_func([](void* out, void* data, int size) { ((std::string*)out)->append((const char*)data, size); }, &png, g_card.w, g_card.h, 4, rgba.data(), g_card.w * 4);
    auto done = std::move(g_card.done);
    g_card = {}, at = 0;
    done(png);
}

// Copies g_capture's rectangle out of the frame just drawn: PNG in Pictures\LoL Stats + the clipboard.
static void doCapture() {
    g_capture.pending = false, g_capture.done = true, g_capture.ok = false;
    ID3D11Texture2D* back = nullptr;
    swap->GetBuffer(0, IID_PPV_ARGS(&back));
    D3D11_TEXTURE2D_DESC d;
    back->GetDesc(&d);
    int x0 = std::max(0, (int)g_capture.x0), y0 = std::max(0, (int)g_capture.y0);
    int x1 = std::min((int)d.Width, (int)g_capture.x1), y1 = std::min((int)d.Height, (int)g_capture.y1), w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0) { back->Release(); g_capture.result = "Nothing to save"; return; }
    std::vector<unsigned char> rgba;
    bool read = readPixels(back, x0, y0, w, h, rgba);
    back->Release();
    if (!read) { g_capture.result = "Couldn't read the image"; return; }

    // PNG file
    wchar_t* pics = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pics))) dir = std::wstring(pics) + L"\\LoL Stats";
    CoTaskMemFree(pics);
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring file = dir + L"\\" + wide(g_capture.name) + L".png";
    if (FILE* f = _wfopen(file.c_str(), L"wb")) {
        stbi_write_png_to_func([](void* ctx, void* data, int size) { fwrite(data, 1, size, (FILE*)ctx); }, f, w, h, 4, rgba.data(), w * 4);
        fclose(f);
        g_capture.ok = true, g_capture.result = narrow(file);
    } else {
        g_capture.result = "Couldn't save to " + narrow(dir);
    }

    // clipboard (a bottom-up 32-bit DIB, which every app can paste)
    size_t bytes = sizeof(BITMAPINFOHEADER) + (size_t)w * h * 4;
    if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        auto* bi = (BITMAPINFOHEADER*)GlobalLock(g);
        *bi = BITMAPINFOHEADER{sizeof(BITMAPINFOHEADER), w, h, 1, 32, BI_RGB};
        auto* px = (unsigned char*)(bi + 1);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const unsigned char* s = &rgba[((size_t)(h - 1 - y) * w + x) * 4];
                unsigned char* t = &px[((size_t)y * w + x) * 4];
                t[0] = s[2], t[1] = s[1], t[2] = s[0], t[3] = 255;
            }
        GlobalUnlock(g);
        if (OpenClipboard(hwnd)) {
            EmptyClipboard();
            if (!SetClipboardData(CF_DIB, g)) GlobalFree(g);
            CloseClipboard();
        } else {
            GlobalFree(g);
        }
    }
}

// ---------- window position (%APPDATA%\LoLStats\window.txt: "x y w h") ----------

static std::wstring windowFile() {
    wchar_t* p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) out = std::wstring(p) + L"\\LoLStats\\window.txt";
    CoTaskMemFree(p);
    return out;
}
static void saveWindowRect() {
    WINDOWPLACEMENT wp{sizeof wp};
    if (!GetWindowPlacement(hwnd, &wp)) return;
    RECT r = wp.rcNormalPosition; // the restored size, even while minimized or maximized
    if (FILE* f = _wfopen(windowFile().c_str(), L"w")) {
        fprintf(f, "%ld %ld %ld %ld", r.left, r.top, r.right - r.left, r.bottom - r.top);
        fclose(f);
    }
}
static void restoreWindowRect() { // unless that spot is no longer on any monitor
    long x, y, w, h;
    FILE* f = _wfopen(windowFile().c_str(), L"r");
    if (!f) return;
    int n = fscanf(f, "%ld %ld %ld %ld", &x, &y, &w, &h);
    fclose(f);
    RECT r{x, y, x + w, y + h};
    if (n == 4 && w >= 760 && h >= 520 && MonitorFromRect(&r, MONITOR_DEFAULTTONULL))
        SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

// ---------- window + tray ----------

static void showWindow() {
    ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hwnd);
}

static void trayMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, MENU_SHOW, L"Open LoL Stats");
    AppendMenuW(m, MF_STRING | (dashboardOverlayOn() ? MF_CHECKED : 0), MENU_OVERLAY, L"In-game overlay");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, MENU_QUIT, L"Quit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd); // so the menu closes when you click elsewhere
    int pick = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    if (pick == MENU_SHOW) showWindow();
    if (pick == MENU_OVERLAY) dashboardToggleOverlay();
    if (pick == MENU_QUIT) {
        if (IsWindowVisible(hwnd)) saveWindowRect();
        quitting = true, PostQuitMessage(0);
    }
}

static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui_ImplWin32_WndProcHandler(h, msg, wp, lp)) return 1;
    switch (msg) {
    case WM_SIZE:
        if (dev && wp != SIZE_MINIMIZED) {
            if (rtv) rtv->Release(), rtv = nullptr;
            swap->ResizeBuffers(0, LOWORD(lp), HIWORD(lp), DXGI_FORMAT_UNKNOWN, 0);
            makeTarget();
        }
        return 0;
    case WM_GETMINMAXINFO:
        ((MINMAXINFO*)lp)->ptMinTrackSize = {760, 520};
        return 0;
    case WM_CLOSE:
        if (IsWindowVisible(h)) saveWindowRect();
        if (dashboardCloseToTray() && !quitting) {
            ShowWindow(h, SW_HIDE);
            return 0;
        }
        quitting = true;
        PostQuitMessage(0);
        return 0;
    case WM_ENDSESSION: // Windows is shutting down / the installer is updating us
        if (wp) {
            if (IsWindowVisible(h)) saveWindowRect();
            quitting = true, PostQuitMessage(0);
        }
        return 0;
    case WM_SHOWME: // a second copy was started
        showWindow();
        return 0;
    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP) showWindow();
        if (LOWORD(lp) == WM_RBUTTONUP) trayMenu();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR args, int) {
    if (const wchar_t* o = wcsstr(args, L"--overlay")) return runOverlay(inst, _wtoi(o + 9)); // the in-game HUD (started by the engine)
    // One copy at a time: a second launch just brings the first window forward. A test copy (LOLSTATS_SHOT)
    // runs beside the real app and must never poke it: that would pop the real window up, maybe mid-game.
    bool testCopy = getenv("LOLSTATS_SHOT") != nullptr;
    CreateMutexW(nullptr, FALSE, testCopy ? L"Local\\LoLStatsTestWindow" : L"Local\\LoLStatsWindow");
    if (GetLastError() == ERROR_ALREADY_EXISTS && !testCopy) {
        if (HWND other = FindWindowW(L"LoLStatsWnd", nullptr)) PostMessageW(other, WM_SHOWME, 0, 0);
        return 0;
    }
    bool startHidden = wcsstr(args, L"--tray") != nullptr; // started with Windows: wait in the tray
    const char* shot = getenv("LOLSTATS_SHOT");             // testing only

    ImGui_ImplWin32_EnableDpiAwareness();
    HICON icon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    WNDCLASSEXW wc{sizeof wc, CS_CLASSDC, wndProc, 0, 0, inst, icon, LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"LoLStatsWnd", icon};
    RegisterClassExW(&wc);
    float scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY));
    int w = (int)(1360 * scale), h = (int)(900 * scale);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    w = std::min<int>(w, wa.right - wa.left), h = std::min<int>(h, wa.bottom - wa.top);
    hwnd = CreateWindowExW(0, wc.lpszClassName, L"LoL Stats", WS_OVERLAPPEDWINDOW, wa.left + (wa.right - wa.left - w) / 2,
                           wa.top + (wa.bottom - wa.top - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    BOOL dark = TRUE; // dark title bar to match
    using DwmSet = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    if (auto f = (DwmSet)GetProcAddress(LoadLibraryW(L"dwmapi.dll"), "DwmSetWindowAttribute")) f(hwnd, 20, &dark, sizeof dark);
    if (!shot) restoreWindowRect();
    if (shot) SetWindowPos(hwnd, nullptr, 0, 0, atoi(getenv("LOLSTATS_SHOT_W")), atoi(getenv("LOLSTATS_SHOT_H")), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    if (!initD3D()) {
        MessageBoxW(nullptr, L"LoL Stats couldn't start Direct3D 11 on this PC.", L"LoL Stats", MB_ICONERROR);
        return 1;
    }
    if (!startEngine()) {
        MessageBoxW(nullptr, L"LoL Stats couldn't start lolstats-engine.exe.\n\nReinstall LoL Stats, or keep lolstats-engine.exe next to LoLStats.exe.",
                    L"LoL Stats", MB_ICONERROR);
        return 1;
    }

    tray.cbSize = sizeof tray;
    tray.hWnd = hwnd;
    tray.uID = 1;
    tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    tray.uCallbackMessage = WM_TRAY;
    tray.hIcon = icon;
    wcscpy_s(tray.szTip, L"LoL Stats");
    if (!shot) Shell_NotifyIconW(NIM_ADD, &tray);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr; // nothing of ImGui's own to remember
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(dev, ctx);
    imagesInit(dev);
    dashboardInit();

    ShowWindow(hwnd, startHidden || shot ? SW_HIDE : SW_SHOWDEFAULT);
    ULONGLONG shotAt = shot ? GetTickCount64() + 1000 * atoi(getenv("LOLSTATS_SHOT_SECONDS")) : 0;
    UpdateWindow(hwnd);

    MSG m;
    try {
    while (!quitting) {
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
            if (m.message == WM_QUIT) quitting = true;
        }
        if (quitting) break;
        dashboardTick(); // timers and alerts run even while the window is hidden in the tray
        if (showRequested) {
            showRequested = false;
            if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOWNOACTIVATE);
        }
        cardTick();
        if (!shot && (!IsWindowVisible(hwnd) || IsIconic(hwnd))) { // hidden in the tray: barely wake up
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 250, QS_ALLINPUT);
            continue;
        }
        imagesUpload();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        dashboardFrame();
        ImGui::Render();
        const float clear[4] = {0, 0, 0, 1};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (g_capture.pending) doCapture();
        if (shot && GetTickCount64() >= shotAt) {
            saveShot(shot);
            break;
        }
        if (shot) Sleep(16);
        else swap->Present(1, 0); // vsync
    }
    } catch (const std::exception& e) { // never vanish silently: say what happened and keep a note of it
        std::wstring wf = windowFile();
        if (FILE* f = _wfopen((wf.substr(0, wf.find_last_of(L'\\') + 1) + L"error.log").c_str(), L"a")) {
            fprintf(f, "%s\n", e.what());
            fclose(f);
        }
        MessageBoxW(hwnd, (L"LoL Stats ran into a problem and has to close:\n\n" + wide(e.what()) + L"\n\nIt's saved in %APPDATA%\\LoLStats\\error.log.").c_str(),
                    L"LoL Stats", MB_ICONERROR);
    }

    Shell_NotifyIconW(NIM_DELETE, &tray);
    CloseHandle(engineStdin); // the engine sees its stdin close and exits (closing the overlay too)
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    return 0;
}
