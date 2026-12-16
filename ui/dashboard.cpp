// The dashboard, drawn in code with Dear ImGui: header, live scout, profile, ranked, recent form,
// match history (click a game for details + scoreboard), most played, roles, queues, highlights,
// champion mastery (click a champion for its page) and settings. Everything is redrawn every frame
// from the engine's JSON, so "animation" is just values that depend on time.
#include "dashboard.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cstring>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <thread>
#include "stb_image.h"
#include "stb_image_write.h"
#include <fstream>
#include <ctime>
#include <deque>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>
#include "core.h"
#include "imgui.h"
#include "imgui_internal.h" // ShadeVerts...: smooth gradients on the trophy medals
#include "imgui_impl_win32.h"

// ---------- look ----------

struct Theme {
    const char* name;
    ImVec4 top, bottom, accent, glow;
};
static ImVec4 rgb(unsigned v, float a = 1) { return ImVec4(((v >> 16) & 255) / 255.f, ((v >> 8) & 255) / 255.f, (v & 255) / 255.f, a); }
// One look: a deep galaxy with gold trim on the panels.
static const Theme LOOK = {"Deep galaxy", rgb(0x0b1a2e), rgb(0x02060d), rgb(0xc8aa6e), rgb(0x7fb4ff)};
static const Theme& T() { return LOOK; }

static const ImVec4 WIN = rgb(0x3e9cff), LOSS = rgb(0xe8505b), REMAKE = rgb(0x7f8893);
static ImVec4 TEXT = rgb(0xf0e6d2), MUTED = rgb(0xa09b8c), PANEL = rgb(0x0a0f1a); // follow the theme (applyLook)
static ImVec4 P(float a) { return ImVec4(PANEL.x, PANEL.y, PANEL.z, a); }          // panel color at some opacity
static ImU32 U(ImVec4 c, float a = -1) { if (a >= 0) c.w = a; return ImGui::ColorConvertFloat4ToU32(c); }

static ImFont *fBody, *fBold, *fH2, *fBig, *fHuge;

static const std::map<std::string, unsigned> TIER = {{"IRON", 0x7b6b63}, {"BRONZE", 0xa5714f}, {"SILVER", 0x9fb0bb}, {"GOLD", 0xd8aa4f},
    {"PLATINUM", 0x3fb3a4}, {"EMERALD", 0x2fbf6a}, {"DIAMOND", 0x6f8cf0}, {"MASTER", 0xb05ee0}, {"GRANDMASTER", 0xe0525c}, {"CHALLENGER", 0xf2d27a}};
static ImVec4 tierColor(const std::string& t) { auto it = TIER.find(t); return rgb(it == TIER.end() ? 0x7f8893 : it->second); }
static const std::map<std::string, std::string> QUEUE_NAMES = {{"RANKED_SOLO_5x5", "Ranked Solo/Duo"}, {"RANKED_FLEX_SR", "Ranked Flex"}, {"CHERRY", "Arena"}};
static const std::map<std::string, std::pair<const char*, int>> PHASES = { // label, 0 = idle, 1 = busy, 2 = live
    {"None", {"Online", 0}}, {"Lobby", {"In lobby", 1}}, {"Matchmaking", {"In queue", 1}}, {"ReadyCheck", {"Match found", 1}},
    {"ChampSelect", {"Champion select", 1}}, {"GameStart", {"Loading into game", 2}}, {"InProgress", {"In game", 2}},
    {"Reconnect", {"Reconnecting", 1}}, {"WaitingForStats", {"Post-game", 1}}, {"PreEndOfGame", {"Post-game", 1}}, {"EndOfGame", {"Post-game", 1}}};
static const std::map<int, const char*> STYLE_NAMES = {{8000, "Precision"}, {8100, "Domination"}, {8200, "Sorcery"}, {8300, "Inspiration"}, {8400, "Resolve"}};

static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// ---------- saved look settings (%APPDATA%\LoLStats\ui.json) ----------

static std::wstring prefsPath() {
    wchar_t* p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) out = std::wstring(p) + L"\\LoLStats";
    CoTaskMemFree(p);
    CreateDirectoryW(out.c_str(), nullptr);
    return out + L"\\ui.json";
}
static json prefs = json::object(); // goals, tiltNudge
static void loadPrefs() {
    std::ifstream f{std::filesystem::path(prefsPath())};
    json j = json::parse(f, nullptr, false);
    if (j.is_object()) prefs = j;
}
static const bool testCopy = getenv("LOLSTATS_SHOT") != nullptr; // a test copy never touches your saved settings or data
static void savePrefs() {
    if (testCopy) return;
    prefs.erase("theme"), prefs.erase("motion"); // from before there was one look
    std::ofstream(std::filesystem::path(prefsPath())) << prefs.dump();
}

static bool g_reduce = false; // Windows "Animation effects" off; read once per frame
static bool reduceMotion() { return g_reduce; }
static void readReduceMotion() {
    BOOL on = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0);
    g_reduce = !on;
}

// ---------- data ----------

struct Asset {
    std::string name, icon, rarity, big; // big = the large picture, augments only
};
static std::unordered_map<int, Asset> items, spells, perks, augs;
static bool staticLoaded = false, staticLive = false; // live = from the League client, not the stand-in from its install folder

struct Row {
    json g, p, st;
    long long gameId = 0;
    int champ = 0, k = 0, de = 0, a = 0, cs = 0, vision = 0, wards = 0, ctrl = 0, spree = 0, multi = 0;
    bool win = false, remake = false;
    double mins = 0, dmg = 0, gold = 0, created = 0;
    std::string role, when, queue;
    double kda() const { return (k + a) / (double)std::max(de, 1); }
};

static json D;                                   // the last good /api/data answer
static std::string lastTag;                      // which exact answer D is, so the engine can say "same" instead of sending it again
static std::vector<Row> rows, real;              // newest first; real = without remakes
static std::unordered_map<int, json> champs;     // champion summary by id
static std::unordered_map<int, json> queues;
static double renderAt = 0;                      // when the first data arrived (for the entrance animation)

static std::string player, shown;                // Riot ID being looked up / currently shown ("" = you)
static char searchBuf[64] = "";
static std::shared_ptr<Pending> dataReq, staticReq, scoutReq, overlayReq, updateReq, settingsReq;
static double nextLoad = 0, nextScout = 0, nextOverlay = 0, updatedAt = 0;
static std::string errorMsg;                     // banner text
static json scoutData, settings;
static json myD;               // your own last data, kept while you look at someone else (compare)
struct Row;
static std::vector<Row> myReal;
static bool overlayOn = false;
static std::string updLatest, version;

static std::unordered_map<long long, std::shared_ptr<Pending>> gameReq;
static std::unordered_map<long long, json> gameData;
static std::unordered_map<long long, bool> openGames;
static json openMastery; // the champion page being shown (a mastery entry), or null
static std::unordered_map<int, std::shared_ptr<Pending>> champReq;
static std::unordered_map<int, json> champData;  // full champion details (bio, abilities, skins)

static json friendsData;                         // /api/friends
static json boardData;                           // /api/friendrank: you and your friends by solo/duo rank
static json metData;                             // /api/met: augment picks of the players you've met
static std::string phase;                        // the client's gameflow phase, polled every second
static bool reportPending = false;               // a game just ended: show its report card once it's in the history
static double reportUntil = 0;
static std::set<long long> knownGames;           // your games already seen, to spot the new one
static bool knownInit = false;
static long long reportGame = 0;                 // game shown in the report card (0 = closed)
static bool shareOpen = false;
static bool settingOn(const char* key) { return settings.is_object() ? truthy(settings, key) : true; }

static std::string champName(int id) {
    auto it = champs.find(id);
    return it == champs.end() ? "Champion " + std::to_string(id) : str(it->second, "name", "Champion " + std::to_string(id));
}
static std::string champIcon(int id) {
    auto it = champs.find(id);
    std::string p = it == champs.end() ? "" : str(it->second, "squarePortraitPath");
    return p.empty() ? "/lol-game-data/assets/v1/champion-icons/" + std::to_string(id) + ".png" : p;
}
// Full details, fetched once per champion (title, bio, abilities, splash art).
static const json* champDetails(int id) {
    if (!id) return nullptr;
    if (auto it = champData.find(id); it != champData.end()) return &it->second;
    static std::unordered_map<int, double> retryAt; // a failed read is tried again after 10 s, not remembered as "nothing"
    auto& r = champReq[id];
    if (!r && now() >= retryAt[id]) r = fetch("/api/champion/" + std::to_string(id));
    if (r && r->ready()) {
        if (r->resp.status == 200 && r->resp.data().is_object()) return &(champData[id] = r->resp.data());
        r.reset(), retryAt[id] = now() + 10;
    }
    return nullptr;
}
static std::string champArt(int id, const char* kind) { // "tilePath" or "uncenteredSplashPath"
    const json* c = champDetails(id);
    if (!c) return "";
    for (const json& s : arr(*c, "skins"))
        if (truthy(s, "isBase")) {
            std::string p = str(s, kind);
            return p.empty() && std::string(kind) != "tilePath" ? str(s, "splashPath") : p;
        }
    return "";
}

static std::string roleOf(const json& p) {
    const json& t = obj(p, "timeline");
    std::string lane = str(t, "lane"), role = str(t, "role");
    if (lane == "TOP") return "Top";
    if (lane == "JUNGLE") return "Jungle";
    if (lane == "MIDDLE" || lane == "MID") return "Mid";
    if (lane == "BOTTOM" || lane == "BOT") return role == "DUO_SUPPORT" ? "Support" : "Bot";
    return "";
}
static std::string queueName(int id, const std::string& mode) {
    if (auto it = queues.find(id); it != queues.end()) {
        std::string d = str(it->second, "description");
        if (d.empty()) d = str(it->second, "shortName");
        if (!d.empty()) return d;
    }
    return mode.empty() ? "Custom" : capWord(mode);
}

static Row makeRow(const json& g) {
        Row r;
        r.g = g;
        r.p = arr(g, "participants").empty() ? json::object() : arr(g, "participants")[0];
        r.st = obj(r.p, "stats");
        r.gameId = (long long)num(g, "gameId");
        r.champ = (int)num(r.p, "championId");
        r.win = truthy(r.st, "win");
        if (int place = (int)num(r.st, "subteamPlacement")) r.win = place <= 4; // Arena: top 4 of 8 counts as a win
        double dur = num(g, "gameDuration");
        r.remake = dur < 300;
        r.k = (int)num(r.st, "kills"), r.de = (int)num(r.st, "deaths"), r.a = (int)num(r.st, "assists");
        r.cs = (int)(num(r.st, "totalMinionsKilled") + num(r.st, "neutralMinionsKilled"));
        r.mins = dur / 60, r.dmg = num(r.st, "totalDamageDealtToChampions"), r.gold = num(r.st, "goldEarned");
        r.vision = (int)num(r.st, "visionScore"), r.wards = (int)num(r.st, "wardsPlaced"), r.ctrl = (int)num(r.st, "visionWardsBoughtInGame");
        r.spree = (int)num(r.st, "largestKillingSpree"), r.multi = (int)num(r.st, "largestMultiKill");
        r.created = num(g, "gameCreation");
        r.role = roleOf(r.p), r.when = timeAgo(r.created), r.queue = queueName((int)num(g, "queueId"), str(g, "gameMode"));
        return r;
}

static std::vector<Row> season; // every game LoL Stats has saved for your account (no remakes), newest first
static json lpHistory;          // ranked snapshots: {t, queue, tier, div, lp, wins, losses}

static void buildTrophies();
static void checkTrophies();
static void buildChallenges();
static void checkChallenges();
static std::string dateText(double ms, const char* fmt);
static void buildRows() {
    champs.clear(), queues.clear(), rows.clear(), real.clear(), season.clear();
    for (const json& c : arr(D, "champions")) champs[(int)num(c, "id")] = c;
    for (const json& q : arr(D, "queues")) queues[(int)num(q, "id")] = q;
    for (const json& g : arr(obj(obj(D, "matches"), "games"), "games")) rows.push_back(makeRow(g));
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.created > b.created; });
    for (const Row& r : rows) if (!r.remake) real.push_back(r);
    const json& h = obj(D, "history");
    for (const json& g : arr(h, "games")) {
        Row r = makeRow(g);
        if (!r.remake) season.push_back(std::move(r));
    }
    lpHistory = arr(h, "lp");
    buildTrophies();
    buildChallenges();
}

static void loadStatic(const json& d) {
    auto idx = [](const json& arr, std::unordered_map<int, Asset>& m, const char* nameK, const char* iconK) {
        for (const json& x : arr) m[(int)num(x, "id")] = {str(x, nameK), str(x, iconK), str(x, "rarity"), str(x, "augmentLargeIconPath")};
    };
    idx(arr(d, "items"), items, "name", "iconPath");
    idx(arr(d, "spells"), spells, "name", "iconPath");
    idx(arr(d, "perks"), perks, "name", "iconPath");
    if (d.contains("augments") && d["augments"].is_array()) idx(d["augments"], augs, "nameTRA", "augmentSmallIconPath");
    staticLoaded = true, staticLive = truthy(d, "live");
}

static bool wantFresh = false; // re-read matches and rank now: Refresh was pressed or a game just ended
static std::string dataPath() {
    std::string p = "/api/data?have=" + (player == shown ? lastTag : "");
    if (wantFresh) p += "&fresh=1", wantFresh = false;
    if (!player.empty()) {
        p += "&player=";
        for (unsigned char c : player) { // percent-encode the Riot ID
            if (isalnum(c) || c == '-' || c == '_' || c == '.') p += (char)c;
            else { char b[4]; snprintf(b, sizeof b, "%%%02X", c); p += b; }
        }
    }
    return p;
}
static std::string dataFor; // whose data the request in flight asks for, so a late answer is never shown under someone else's name
static void loadData() { dataFor = player, dataReq = fetch(dataPath()); }

// Instant start: the last good /api/data answer for your own account is kept in lastdata.json, so the
// window opens on it right away and swaps in fresh data as soon as the client answers.
static bool fromCache = false;

// Celebrations: confetti for a rank-up or a new personal best, a gold flash for a pentakill.
static double celebrateAt = -100;
static std::string celebrateText;
static bool celebrateGold = false;
static std::deque<std::pair<std::string, bool>> celebrateNext; // they play one after another
static void celebrate(std::string text, bool gold) { celebrateNext.push_back({std::move(text), gold}); }
static int rankValue(const json& p);
static int soloRank(const json& d) { // -1 = unranked; division steps only (LP left out so LP gains don't celebrate)
    for (const json& q : arr(obj(d, "ranked"), "queues"))
        if (str(q, "queueType") == "RANKED_SOLO_5x5" && !str(q, "tier").empty() && str(q, "tier") != "NONE")
            return rankValue(json{{"tier", str(q, "tier")}, {"div", str(q, "division")}, {"lp", 0}}) / 100;
    return -1;
}
static std::filesystem::path cachePath() { return std::filesystem::path(prefsPath()).replace_filename(L"lastdata.json"); }

// Polls the engine on timers; results land in the globals above.
static void poll() {
    double t = now();
    static bool triedCache = false;
    if (!triedCache && D.is_null()) {
        triedCache = true;
        std::ifstream f{cachePath()};
        json j = json::parse(f, nullptr, false);
        if (j.is_object() && j.contains("summoner")) D = myD = j, buildRows(), myReal = real, renderAt = t, fromCache = true;
    }
    if (!dataReq && t >= nextLoad) loadData();
    if (dataReq && dataReq->ready()) {
        const Resp& r = dataReq->resp;
        json j = std::move(dataReq->resp.js);
        if (dataFor != player) { // you looked someone else up while this was loading: drop it and ask for them
            dataReq.reset();
            loadData();
            return;
        }
        if (r.status == 200 && j.is_object()) {
            if (truthy(j, "same")) { // nothing new: only the "5m ago" texts move on
                for (auto* list : {&rows, &real, &season, &myReal}) for (Row& x : *list) x.when = timeAgo(x.created);
            } else {
                if (player.empty() && shown.empty() && !D.is_null()) { // same account as before: did the rank go up?
                    int was = soloRank(D), is = soloRank(j);
                    if (is > was && was >= 0) for (const json& q : arr(obj(j, "ranked"), "queues"))
                        if (str(q, "queueType") == "RANKED_SOLO_5x5") celebrate("Rank up!  " + capWord(str(q, "tier")) + " " + str(q, "division"), false);
                }
                D = std::move(j), lastTag = str(D, "tag"), fromCache = false;
                buildRows();
                if (player.empty() && !testCopy) runInBackground([body = r.body] { // write to a temp file, then swap, so a crash never leaves half a file
                    std::filesystem::path p = cachePath(), tmp = p;
                    tmp += L".tmp";
                    { std::ofstream f(tmp, std::ios::binary); f << body; if (!f) return; }
                    std::error_code ec;
                    std::filesystem::rename(tmp, p, ec);
                });
                if (renderAt == 0) renderAt = t;
                if (player.empty()) { // your own games: spot the one that just finished
                    myD = D, myReal = real;
                    if (const char* v = getenv("LOLSTATS_SHOT_VIEW"); v && !strcmp(v, "postgame") && !knownInit && !rows.empty()) {
                        for (size_t i = 1; i < rows.size(); i++) knownGames.insert(rows[i].gameId); // testing: act as if the newest game just ended
                        knownInit = reportPending = true, reportUntil = t + 600;
                    }
                    for (const Row& x : rows) {
                        if (knownInit && !knownGames.count(x.gameId) && reportPending && !x.remake) {
                            reportPending = false;
                            int best = 0;
                            for (const Row& o : rows) if (o.gameId != x.gameId) best = std::max(best, o.k);
                            if ((int)num(x.st, "pentaKills") > 0) celebrate("PENTAKILL", true);
                            else if (rows.size() >= 10 && x.k > best) celebrate("New personal best: " + std::to_string(x.k) + " kills", false);
                            if (settingOn("reportCard")) {
                                reportGame = x.gameId;
                                requestShowWindow();
                                trayNotify("Your report card is ready", champName(x.champ) + "  " + std::to_string(x.k) + "/" + std::to_string(x.de) + "/" + std::to_string(x.a) + (x.win ? "  Victory" : "  Defeat"));
                            }
                        }
                        knownGames.insert(x.gameId);
                    }
                    knownInit = true;
                    checkTrophies(); // after a pentakill or record, so they celebrate in that order
                    checkChallenges();
                }
            }
            shown = player, errorMsg.clear(), updatedAt = t;
            nextLoad = t + (truthy(D, "partial") ? 2 : 60); // the match list is still on its way: collect it in a moment
        } else if (r.status == 400 || r.status == 404) { // bad Riot ID: say so, keep showing the last player
            errorMsg = str(j, "error", "No player found"), player = shown, nextLoad = t + 60;
        } else {
            errorMsg = r.status == 0 ? "The LoL Stats engine stopped. Restart LoL Stats." : str(j, "error", "Could not reach the League client");
            nextLoad = t + 5;
        }
        dataReq.reset();
    }
    if (reportPending) { // after a game: check every 15 s until it shows up in the match history (up to 10 min)
        if (t > reportUntil) reportPending = false;
        else if (!dataReq && updatedAt + 15 < nextLoad) nextLoad = std::max(t, updatedAt + 15), wantFresh = true;
    }
    static std::shared_ptr<Pending> phaseReq, friendsReq, metReq, boardReq;
    static double nextPhase = 0, nextFriends = 0, nextMet = 0, nextBoard = 0;
    if (!metReq && t >= nextMet && !D.is_null()) metReq = fetch("/api/met");
    if (metReq && metReq->ready()) {
        json m = metReq->resp.data();
        if (m.is_object() && m.contains("modes")) {
            // the players-you've-met scan just caught up: say so once
            if (truthy(metData, "scanning") && !truthy(m, "scanning") && num(m, "read") >= num(m, "players") && num(m, "players") > 0)
                trayNotify("Players you've met: scan finished", "Read " + std::to_string((int)num(m, "players")) + " players. Augment rates are up to date.");
            metData = m;
        }
        metReq.reset(), nextMet = t + (m.contains("modes") ? 60 : 5); // not ready yet (the window may be showing saved data): ask again soon
    }
    if (!boardReq && t >= nextBoard && !D.is_null()) boardReq = fetch("/api/friendrank");
    if (boardReq && boardReq->ready()) {
        json b = boardReq->resp.data();
        if (b.is_array()) boardData = b;
        boardReq.reset(), nextBoard = t + (b.is_array() ? 600 : 30);
    }
    if (!phaseReq && t >= nextPhase) phaseReq = fetch("/api/phase");
    if (phaseReq && phaseReq->ready()) {
        std::string ph = str(phaseReq->resp.data(), "phase");
        if (!ph.empty() && ph != phase) {
            auto inGame = [](const std::string& x) { return x == "GameStart" || x == "InProgress" || x == "Reconnect"; };
            if (ph == "ReadyCheck" && settingOn("queueAlert") && !leagueInFront())
                trayNotify("Match found!", "Your League match is ready. Accept it in the client.");
            if (inGame(phase) && !inGame(ph)) reportPending = wantFresh = true, reportUntil = t + 600, nextLoad = std::min(nextLoad, t + 5);
            phase = ph;
        }
        phaseReq.reset(), nextPhase = t + 1;
    }
    if (!friendsReq && t >= nextFriends && !D.is_null()) friendsReq = fetch("/api/friends");
    if (friendsReq && friendsReq->ready()) {
        json f = friendsReq->resp.data();
        if (f.is_array()) friendsData = f;
        friendsReq.reset(), nextFriends = t + 15;
    }
    static double nextStatic = 0; // item, spell, rune and augment names/icons; retried every 10 s until it works, and every minute while League is closed
    if (!staticLive && !staticReq && !D.is_null() && t >= nextStatic) staticReq = fetch("/api/static");
    if (staticReq && staticReq->ready()) {
        if (staticReq->resp.status == 200) loadStatic(staticReq->resp.data());
        staticReq.reset(), nextStatic = t + (staticLoaded ? 60 : 10);
    }
    if (!scoutReq && t >= nextScout) scoutReq = fetch("/api/scout");
    if (scoutReq && scoutReq->ready()) {
        scoutData = scoutReq->resp.status == 200 ? scoutReq->resp.data() : json();
        scoutReq.reset(), nextScout = t + 6;
    }
    if (!overlayReq && t >= nextOverlay) overlayReq = fetch("/api/overlay");
    if (overlayReq && overlayReq->ready()) {
        overlayOn = truthy(overlayReq->resp.data(), "open");
        overlayReq.reset(), nextOverlay = t + 5;
    }
    if (!updateReq && version.empty()) updateReq = fetch("/api/update");
    if (updateReq && updateReq->ready()) {
        json u = updateReq->resp.data();
        version = str(u, "version", "?"), updLatest = str(u, "latest");
    }
    if (!settingsReq && settings.is_null()) settingsReq = fetch("/api/settings");
    if (settingsReq && settingsReq->ready()) {
        json s = settingsReq->resp.data();
        if (s.is_object()) settings = s;
        settingsReq.reset();
    }
}

// ---------- drawing helpers ----------

// 0 -> 1 over `dur` seconds after the first data arrived, eased; 1 when animations are off.
static float intro(float delay = 0, float dur = 1.1f) {
    if (reduceMotion() || renderAt == 0) return 1;
    float p = std::clamp((float)((now() - renderAt - delay) / dur), 0.f, 1.f);
    return 1 - powf(1 - p, 3);
}
static void muted(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    ImGui::PushStyleColor(ImGuiCol_Text, MUTED);
    ImGui::TextV(fmt, ap);
    ImGui::PopStyleColor();
    va_end(ap);
}
static void shadowText(ImFont* f, ImVec4 col, const char* text) { // a soft dark halo, so text stays readable over the bright galaxy
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (ImVec2 d : {ImVec2(1, 1), ImVec2(-1, 1), ImVec2(1, -1), ImVec2(-1, -1), ImVec2(0, 2)})
        dl->AddText(f, f->LegacySize, ImVec2(p.x + d.x, p.y + d.y), IM_COL32(0, 0, 0, 150), text);
    dl->AddText(f, f->LegacySize, p, U(col), text);
    ImGui::Dummy(f->CalcTextSizeA(f->LegacySize, FLT_MAX, 0, text));
}
static void heading(const char* text, const std::string& small = "") {
    shadowText(fH2, TEXT, text);
    if (!small.empty()) {
        ImGui::SameLine();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
        shadowText(fBody, MUTED, small.c_str());
    }
}
static void textCol(ImVec4 c, const std::string& s) {
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::TextUnformatted(s.c_str());
    ImGui::PopStyleColor();
}
static void tip(const std::string& title, const std::string& body = "") {
    if (!ImGui::IsItemHovered()) return;
    ImGui::BeginTooltip();
    ImGui::PushFont(fBold);
    ImGui::TextUnformatted(title.c_str());
    ImGui::PopFont();
    if (!body.empty()) muted("%s", body.c_str());
    ImGui::EndTooltip();
}

static int panelCount = 0; // per frame, so the light sweep is staggered across panels
static bool beginPanel(const char* id, float w, float h = 0, ImVec4 tint = ImVec4(0, 0, 0, 0)) {
    panelCount++;
    ImVec4 bg = ImVec4(PANEL.x + tint.x * 0.12f, PANEL.y + tint.y * 0.12f, PANEL.z + tint.z * 0.12f, 0.74f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
    ImGui::PushStyleColor(ImGuiCol_Border, U(T().accent, 0.26f));
    bool open = ImGui::BeginChild(id, ImVec2(w, h), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | (h == 0 ? ImGuiChildFlags_AutoResizeY : 0),
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    return open;
}
static void endPanel() {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 a = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
    // gold top edge, brightest in the middle, like light catching the trim
    ImU32 g0 = U(T().accent, 0), g1 = U(T().accent, 0.75f);
    dl->AddRectFilledMultiColor(ImVec2(a.x + 8, a.y), ImVec2(a.x + sz.x / 2, a.y + 1.5f), g0, g1, g1, g0);
    dl->AddRectFilledMultiColor(ImVec2(a.x + sz.x / 2, a.y), ImVec2(a.x + sz.x - 8, a.y + 1.5f), g1, g0, g0, g1);
    if (!reduceMotion()) { // a soft band of teal light drifting across every ~15 s (slow, never flashing)
        float t = (float)now(), i = (float)panelCount;
        float x = a.x + (fmodf(t * 0.11f + i * 0.17f, 1.8f) - 0.4f) * sz.x, w = std::max(60.f, sz.x * 0.12f);
        ImU32 c0 = U(T().glow, 0), c1 = U(T().glow, 0.045f);
        dl->AddRectFilledMultiColor(ImVec2(x - w, a.y), ImVec2(x, a.y + sz.y), c0, c1, c1, c0);
        dl->AddRectFilledMultiColor(ImVec2(x, a.y), ImVec2(x + w, a.y + sz.y), c1, c0, c0, c1);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
}

static void bar(float frac, float w, float h, ImVec4 c) {
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(255, 255, 255, 22), h / 2);
    frac = std::clamp(frac, 0.f, 1.f);
    if (frac > 0) dl->AddRectFilled(p, ImVec2(p.x + std::max(h, w * frac), p.y + h), U(c), h / 2);
    ImGui::Dummy(ImVec2(w, h));
}

// Image filling a rect (cropped to its aspect), faded by `alpha`: background art for panels and rows.
static void artFill(ImDrawList* dl, const std::string& path, ImVec2 a, ImVec2 b, float alpha, float rounding = 0, float srcAspect = 1.7f, float top = 0.6f) {
    ImTextureID id = image(path);
    if (!id) return;
    float w = b.x - a.x, h = b.y - a.y, want = w / h;
    ImVec2 uv0(0, 0), uv1(1, 1);
    if (want > srcAspect) { float cut = (1 - srcAspect / want) / 2; uv0.y = cut * top, uv1.y = 1 - cut * (2 - top); } // keep faces (top-weighted)
    else { float cut = (1 - want / srcAspect) / 2; uv0.x = cut, uv1.x = 1 - cut; }
    dl->AddImageRounded(id, a, b, uv0, uv1, U(ImVec4(1, 1, 1, alpha)), rounding);
}

static void sparkline(const std::vector<float>& v, const std::vector<std::string>& labels, float w, float h) {
    ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("spark", ImVec2(w, h));
    if (v.size() < 2) return;
    float mn = *std::min_element(v.begin(), v.end()), mx = *std::max_element(v.begin(), v.end()), pad = 4;
    float reveal = intro(0.4f, 1.3f);
    size_t n = v.size();
    std::vector<ImVec2> pts;
    for (size_t i = 0; i < n; i++)
        pts.emplace_back(o.x + pad + i / float(n - 1) * (w - 2 * pad), o.y + h - pad - (v[i] - mn) / ((mx - mn) ? (mx - mn) : 1) * (h - 2 * pad));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(o, ImVec2(o.x + w * reveal, o.y + h), true); // draws in from the left
    for (size_t i = 0; i + 1 < n; i++) // soft area under the line
        dl->AddQuadFilled(pts[i], pts[i + 1], ImVec2(pts[i + 1].x, o.y + h), ImVec2(pts[i].x, o.y + h), U(T().accent, 0.10f));
    dl->AddPolyline(pts.data(), (int)n, U(T().accent), 0, 2.f);
    dl->PopClipRect();
    if (reveal >= 1) dl->AddCircleFilled(pts.back(), 3.5f, U(T().accent));
    if (ImGui::IsItemHovered()) {
        float mx2 = ImGui::GetIO().MousePos.x;
        size_t b = 0;
        for (size_t i = 1; i < n; i++) if (fabsf(pts[i].x - mx2) < fabsf(pts[b].x - mx2)) b = i;
        dl->AddLine(ImVec2(pts[b].x, o.y), ImVec2(pts[b].x, o.y + h), U(TEXT, 0.25f));
        dl->AddCircleFilled(pts[b], 4.5f, U(TEXT));
        ImGui::SetTooltip("%s", labels[b].c_str());
    }
}

// Glyph-free spinner: a rotating arc.
static void itemIcon(int id, float size, const char* fallback = "Empty") {
    auto it = items.find(id);
    if (id && it != items.end()) {
        imageBox(it->second.icon, size, 4);
        tip(it->second.name);
    } else {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRect(p, ImVec2(p.x + size, p.y + size), IM_COL32(255, 255, 255, 30), 4);
        ImGui::Dummy(ImVec2(size, size));
        (void)fallback;
    }
}
static void assetIcon(std::unordered_map<int, Asset>& m, int id, float size) {
    auto it = m.find(id);
    if (it == m.end()) { ImGui::Dummy(ImVec2(size, size)); return; }
    imageBox(it->second.icon, size, 4);
    tip(it->second.name);
}
static std::vector<int> augIds(const json& st) {
    std::vector<int> out;
    for (int i = 1; i <= 6; i++) if (int v = (int)num(st, ("playerAugment" + std::to_string(i)).c_str())) out.push_back(v);
    return out;
}
static ImVec4 rarityColor(const std::string& r) {
    if (r.find("Prismatic") != std::string::npos) return rgb(0xd49cff);
    if (r.find("Gold") != std::string::npos) return rgb(0xf0c75e);
    return rgb(0xc0c8d0);
}
static void augIcon(int id, float size) {
    auto it = augs.find(id);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImVec4 ring = it == augs.end() ? MUTED : rarityColor(it->second.rarity);
    if (it != augs.end()) imageBox(it->second.icon, size, size / 2);
    else ImGui::Dummy(ImVec2(size, size));
    ImGui::GetWindowDrawList()->AddCircle(ImVec2(p.x + size / 2, p.y + size / 2), size / 2, U(ring), 0, 1.5f);
    tip(it == augs.end() || it->second.name.empty() ? "Augment " + std::to_string(id) : it->second.name);
}
static std::string augName(int id) { auto it = augs.find(id); return it == augs.end() || it->second.name.empty() ? "Augment " + std::to_string(id) : it->second.name; }
static ImVec4 augCol(int id) { auto it = augs.find(id); return it == augs.end() ? TEXT : rarityColor(it->second.rarity); }
static int openAug = 0; // the augment page being shown, or 0
static bool bookOpen = false, wallOpen = false, bannerOpen = false; // the augment book, champion wall and banner picker
static const json& myBanner();
static void augLink(int id) { // an augment's name that opens its page
    textCol(augCol(id), augName(id));
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (ImGui::IsItemClicked()) openAug = id, openMastery = json(), reportGame = 0; // one page at a time
}

// ---------- background ----------

static float hash(int i, int salt) { unsigned x = i * 374761393u + salt * 668265263u; x = (x ^ (x >> 13)) * 1274126177u; return (x & 0xffff) / 65535.f; }

// ---------- the background: a deep-space galaxy ----------
// Rendered once, pixel by pixel, at the screen's full resolution (so a 4K screen gets 4K detail), on background
// threads, and cached as a PNG in %APPDATA%\LoLStats so later starts are instant. Layers: faint deep-space nebula
// with dark dust, a large tilted spiral galaxy (glowing core, two arms broken into clumps, dark dust lanes, pink
// star-forming knots and blue young clusters, thousands of resolved stars), a few far-off galaxies, and a field of
// stars with real colours, soft glows and diffraction spikes on the bright ones. Each frame only pans the picture
// very slowly, twinkles the brightest stars and sends the odd shooting star; all of that stops when Windows
// animations are off.
namespace gx {
constexpr int VERSION = 2; // bump when the picture changes so old caches are ignored
static inline uint32_t h2(int x, int y, uint32_t s) {
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + s * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}
static inline float rnd(int x, int y, uint32_t s) { return (h2(x, y, s) & 0xffffff) / 16777215.f; }
static float vnoise(float x, float y, uint32_t s) {
    float fx0 = floorf(x), fy0 = floorf(y);
    int xi = (int)fx0, yi = (int)fy0;
    float fx = x - fx0, fy = y - fy0, u = fx * fx * (3 - 2 * fx), v = fy * fy * (3 - 2 * fy);
    float a = rnd(xi, yi, s), b = rnd(xi + 1, yi, s), c = rnd(xi, yi + 1, s), d = rnd(xi + 1, yi + 1, s);
    return a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v;
}
static float fbm(float x, float y, uint32_t s, int oct = 6) { // 0..~1; each octave rotated so no grid shows
    float sum = 0, amp = 0.5f;
    for (int i = 0; i < oct; i++) {
        sum += amp * vnoise(x, y, s + i * 101);
        float nx = 1.6f * x - 1.2f * y + 5.2f, ny = 1.2f * x + 1.6f * y - 1.3f;
        x = nx, y = ny, amp *= 0.5f;
    }
    return sum / (1 - powf(0.5f, (float)oct));
}
static inline float smooth(float a, float b, float x) { float t = std::clamp((x - a) / (b - a), 0.f, 1.f); return t * t * (3 - 2 * t); }
struct V3 { float r, g, b; };
static inline V3 mix(V3 a, V3 b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
struct Star { float x, y, b; V3 c; };
static V3 starColor(float t) { // blue-white -> white -> yellow -> orange, weighted toward white like a real sky
    if (t < 0.25f) return mix({0.62f, 0.74f, 1.0f}, {0.9f, 0.94f, 1.0f}, t / 0.25f);
    if (t < 0.7f) return mix({0.9f, 0.94f, 1.0f}, {1.0f, 0.95f, 0.85f}, (t - 0.25f) / 0.45f);
    return mix({1.0f, 0.95f, 0.85f}, {1.0f, 0.72f, 0.48f}, (t - 0.7f) / 0.3f);
}
static std::vector<Star> stars(int W, int H) { // the star field, the same every time for a given size
    std::vector<Star> v;
    int n = W * H / 330;
    v.reserve(n);
    for (int i = 0; i < n; i++) {
        float u = rnd(i, 1, 7), b = std::min(6.f, 0.045f * powf(1 / (u + 0.0015f), 0.72f));
        v.push_back({rnd(i, 2, 7) * W, rnd(i, 3, 7) * H, b, starColor(rnd(i, 4, 7))});
    }
    return v;
}
// Where the galaxy sits, in units of the picture's height.
struct Geo { float cx, cy, S, ca, sa, incl; };
static Geo geo(int W, int H) { float a = -0.42f; return {W * 0.62f, H * 0.44f, H * 0.70f, cosf(a), sinf(a), 0.46f}; }

static bool render(std::vector<unsigned char>& out, int W, int H) {
    std::vector<float> acc((size_t)W * H * 3, 0.f);
    Geo g = geo(W, H);
    const V3 armBlue{0.58f, 0.70f, 1.0f}, coreGold{1.0f, 0.80f, 0.52f}, pink{1.0f, 0.32f, 0.62f}, young{0.50f, 0.68f, 1.0f};
    const V3 nebA{0.30f, 0.10f, 0.55f}, nebB{0.04f, 0.30f, 0.46f}, nebC{0.55f, 0.08f, 0.30f};
    auto rows = [&](int y0, int y1) {
        for (int y = y0; y < y1; y++)
            for (int x = 0; x < W; x++) {
                float u = x / (float)H, v = y / (float)H;
                // deep space: a dark blue-violet floor, slightly lighter toward the galaxy
                V3 c{0.004f, 0.006f, 0.018f};
                // faint nebula: domain-warped clouds in violet / teal / rose, eaten into by dark dust
                float wx = fbm(u * 1.3f, v * 1.3f, 11, 4), wy = fbm(u * 1.3f + 7.1f, v * 1.3f - 2.4f, 12, 4);
                float n1 = fbm(u * 1.8f + 2.2f * wx, v * 1.8f + 2.2f * wy, 13);
                float neb = powf(smooth(0.30f, 0.85f, n1), 2.2f);
                float hue = fbm(u * 0.9f + 3.0f, v * 0.9f, 14, 3);
                V3 nc = hue < 0.5f ? mix(nebA, nebB, smooth(0.3f, 0.5f, hue)) : mix(nebB, nebC, smooth(0.5f, 0.72f, hue));
                float fil = fbm(u * 7 + wx * 3, v * 7 + wy * 3, 15, 5); // fine filaments inside the clouds
                neb *= 0.55f + 0.9f * fil;
                float dark = smooth(0.40f, 0.85f, fbm(u * 2.4f - 4, v * 2.4f + 1, 16, 4));
                neb *= 1 - 0.85f * dark;
                c.r += nc.r * neb * 0.9f, c.g += nc.g * neb * 0.9f, c.b += nc.b * neb * 0.9f;

                // the spiral galaxy, tilted and seen at an angle
                float px = (x - g.cx) / g.S, py = (y - g.cy) / g.S;
                float gx_ = px * g.ca + py * g.sa, gy_ = (-px * g.sa + py * g.ca) / g.incl;
                float r = sqrtf(gx_ * gx_ + gy_ * gy_) + 1e-5f;
                if (r < 2.6f) {
                    // "swirled" coordinates: rotating each point by ln(r)/k turns the spiral arms into straight rays,
                    // so noise sampled there stretches along the arms like real star clouds and dust
                    const float k = 0.42f;
                    float sw = -logf(r + 0.02f) / k, cs = cosf(sw), sn = sinf(sw);
                    float qx = gx_ * cs - gy_ * sn, qy = gx_ * sn + gy_ * cs;
                    float psi = atan2f(qy, qx); // the same all along one arm
                    float wob = 0.55f * (fbm(qx * 2.2f, qy * 2.2f, 21, 4) - 0.5f);
                    float a1 = powf(0.5f + 0.5f * cosf(2 * (psi + wob)), 4.5f);                 // two main arms
                    float a2 = powf(0.5f + 0.5f * cosf(5 * (psi + wob * 1.6f) + 1.3f), 4.0f);  // spurs and feathers
                    float arm = a1 + 0.35f * a2 * smooth(0.15f, 0.5f, r);
                    float clouds = 0.6f * fbm(qx * 9, qy * 9, 22, 6) + 0.4f * fbm(gx_ * 12, gy_ * 12, 30, 5); // star clouds: some along the arms, some round
                    float grain = fbm(gx_ * 45, gy_ * 45, 29, 4);  // fine mottling
                    float disk = expf(-r / 0.30f) * smooth(1.9f, 0.7f, r);
                    float light = disk * (0.07f + 2.6f * arm * (0.25f + clouds * 1.1f) * (0.6f + 0.8f * grain)) * smooth(0.0f, 0.08f, r);
                    float rb = sqrtf(gx_ * gx_ + gy_ * gy_ * 0.30f);
                    float core = expf(-powf(rb / 0.022f, 0.8f)) * 2.6f, bulge = expf(-powf(rb / 0.09f, 0.9f)) * 0.9f, halo = expf(-r / 0.9f) * 0.05f;
                    V3 gc = mix(coreGold, armBlue, smooth(0.06f, 0.55f, r));
                    // dust lanes: dark, reddish-brown filaments hugging the inner edge of the arms
                    float lane = powf(0.5f + 0.5f * cosf(2 * (psi + wob) - 0.85f), 4.0f);
                    float dfil = fbm(qx * 14, qy * 14, 23, 6);
                    float dust = (lane * 1.6f + 0.5f) * smooth(0.45f, 0.75f, dfil) * smooth(0.02f, 0.10f, r) * expf(-r / 0.8f) * 2.6f;
                    float lr = light + bulge * 0.7f + halo;
                    c.r += gc.r * lr * expf(-dust * 0.7f) + core * 1.0f;
                    c.g += gc.g * lr * expf(-dust * 0.9f) + core * 0.93f;
                    c.b += gc.b * lr * expf(-dust * 1.2f) + core * 0.82f;
                    // star-forming knots (pink) and young clusters (blue), only out on the arms
                    float on = a1 * disk * smooth(0.10f, 0.25f, r);
                    float k1 = std::max(0.f, fbm(gx_ * 60, gy_ * 60 * 0.6f, 24, 4) - 0.63f) * 7.0f; // round knots, not streaks
                    float k2 = std::max(0.f, fbm(gx_ * 85, gy_ * 85 * 0.6f, 25, 3) - 0.64f) * 6.5f;
                    c.r += (pink.r * k1 * k1 + young.r * k2 * k2) * on * 2.6f;
                    c.g += (pink.g * k1 * k1 + young.g * k2 * k2) * on * 2.6f;
                    c.b += (pink.b * k1 * k1 + young.b * k2 * k2) * on * 2.6f;
                    // resolved stars: single bright pixels that follow the galaxy's light
                    float dens = std::min(1.f, light * 0.6f + bulge * 0.15f);
                    if (rnd(x, y, 26) < dens * 0.07f) {
                        V3 sc = starColor(rnd(x, y, 27) * (r < 0.15f ? 1.0f : 0.55f));
                        float sb = 0.2f + 0.7f * rnd(x, y, 28);
                        c.r += sc.r * sb, c.g += sc.g * sb, c.b += sc.b * sb;
                    }
                }
                // a dense field of faint, unresolved background stars
                if (rnd(x, y, 35) < 0.02f) {
                    V3 sc = starColor(rnd(x, y, 36));
                    float sb = 0.03f + 0.10f * rnd(x, y, 37);
                    c.r += sc.r * sb, c.g += sc.g * sb, c.b += sc.b * sb;
                }
                // a few small, far-off galaxies
                for (int k = 0; k < 9; k++) {
                    float fx = rnd(k, 1, 31) * W, fy = rnd(k, 2, 31) * H, fs = (2.5f + 6 * rnd(k, 3, 31)) * H / 1440.f, fa = rnd(k, 4, 31) * 3.14f;
                    float dx = x - fx, dy = y - fy, ax = (dx * cosf(fa) + dy * sinf(fa)) / fs, ay = (-dx * sinf(fa) + dy * cosf(fa)) / (fs * (0.3f + 0.5f * rnd(k, 5, 31)));
                    float d2 = ax * ax + ay * ay;
                    if (d2 < 30) { float f = expf(-d2) * 0.35f; c.r += f, c.g += f * 0.88f, c.b += f * 0.75f; }
                }
                float* o = &acc[((size_t)y * W + x) * 3];
                o[0] = c.r, o[1] = c.g, o[2] = c.b;
            }
    };
    int nt = std::max(2u, std::thread::hardware_concurrency() / 2), step = (H + nt - 1) / nt;
    std::vector<std::thread> th;
    for (int i = 0; i < nt; i++) th.emplace_back(rows, i * step, std::min(H, (i + 1) * step));
    for (auto& t : th) t.join();

    // the star field: soft round stars, a faint halo on brighter ones, diffraction spikes on the brightest
    auto add = [&](int x, int y, V3 c, float a) {
        if (x < 0 || y < 0 || x >= W || y >= H || a <= 0) return;
        float* o = &acc[((size_t)y * W + x) * 3];
        o[0] += c.r * a, o[1] += c.g * a, o[2] += c.b * a;
    };
    float px = H / 1440.f; // star sizes grow with the picture, so 4K isn't just smaller dots
    for (const Star& s : stars(W, H)) {
        float sig = (0.5f + 0.45f * logf(1 + s.b * 3)) * px, R = sig * 3.2f + 1;
        for (int y = (int)(s.y - R); y <= (int)(s.y + R); y++)
            for (int x = (int)(s.x - R); x <= (int)(s.x + R); x++) {
                float d2 = ((x + 0.5f - s.x) * (x + 0.5f - s.x) + (y + 0.5f - s.y) * (y + 0.5f - s.y));
                add(x, y, s.c, s.b * expf(-d2 / (2 * sig * sig)) * 0.9f);
            }
        if (s.b > 0.6f) { // halo
            float hs = sig * 5, HR = hs * 2.5f;
            for (int y = (int)(s.y - HR); y <= (int)(s.y + HR); y++)
                for (int x = (int)(s.x - HR); x <= (int)(s.x + HR); x++) {
                    float d2 = (x - s.x) * (x - s.x) + (y - s.y) * (y - s.y);
                    add(x, y, s.c, s.b * 0.035f * expf(-d2 / (2 * hs * hs)));
                }
        }
        if (s.b > 3.4f) { // four-point spikes, only on the very brightest
            int L = (int)(s.b * 11 * px);
            for (int k = 1; k <= L; k++) {
                float a = s.b * 0.22f * powf(1 - k / (float)L, 2.2f);
                add((int)s.x + k, (int)s.y, s.c, a), add((int)s.x - k, (int)s.y, s.c, a);
                add((int)s.x, (int)s.y + k, s.c, a), add((int)s.x, (int)s.y - k, s.c, a);
            }
        }
    }
    // tone map (soft highlights, no clipping), a touch of contrast, then dither so the dark gradients never band
    out.resize((size_t)W * H * 4);
    for (size_t i = 0, n = (size_t)W * H; i < n; i++) {
        for (int k = 0; k < 3; k++) {
            float v = 1 - expf(-acc[i * 3 + k] * 1.35f);
            v = powf(v, 0.92f) * 255 + rnd((int)(i % W), (int)(i / W), 40 + k) - 0.5f;
            out[i * 4 + k] = (unsigned char)std::clamp(v, 0.f, 255.f);
        }
        out[i * 4 + 3] = 255;
    }
    return true;
}
} // namespace gx

static void drawBackground(ImDrawList* dl) {
    ImVec2 sz = ImGui::GetIO().DisplaySize;
    bool calm = reduceMotion();
    float t = calm ? 0 : (float)now();
    dl->AddRectFilled(ImVec2(0, 0), sz, IM_COL32(2, 3, 9, 255)); // until the galaxy is ready (first start only)

    // the picture covers the whole screen plus a small margin, so it can drift without showing an edge
    static int W = 0, H = 0;
    if (!W) {
        int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
        W = std::max(sw, (int)sz.x) * 106 / 100, H = std::max(sh, (int)sz.y) * 106 / 100;
    }
    std::string key = "galaxy-v" + std::to_string(gx::VERSION) + "-" + std::to_string(W) + "x" + std::to_string(H);
    ImTextureID tex = imageMade(key, [key, w = W, h = H](std::vector<unsigned char>& px, int& ow, int& oh) {
        std::filesystem::path cache = std::filesystem::path(prefsPath()).replace_filename(std::wstring(key.begin(), key.end()) + L".png");
        int cw, ch, n;
        if (FILE* f = _wfopen(cache.c_str(), L"rb")) {
            unsigned char* d = stbi_load_from_file(f, &cw, &ch, &n, 4);
            fclose(f);
            if (d && cw == w && ch == h) { px.assign(d, d + (size_t)w * h * 4), ow = w, oh = h; stbi_image_free(d); return true; }
            if (d) stbi_image_free(d);
        }
        if (!gx::render(px, w, h)) return false;
        ow = w, oh = h;
        if (FILE* f = _wfopen((cache.wstring() + L".tmp").c_str(), L"wb")) { // write, then swap in, so a crash never leaves half a file
            stbi_write_png_to_func([](void* ctx, void* data, int size) { fwrite(data, 1, size, (FILE*)ctx); }, f, w, h, 4, px.data(), w * 4);
            fclose(f);
            std::error_code ec;
            std::filesystem::rename(cache.wstring() + L".tmp", cache, ec);
            for (const auto& e : std::filesystem::directory_iterator(cache.parent_path(), ec)) // older versions or other screen sizes
                if (e.path().filename().wstring().rfind(L"galaxy-", 0) == 0 && e.path() != cache) std::filesystem::remove(e.path(), ec);
        }
        return true;
    });
    if (!tex) return;
    static double readyAt = now();
    float fade = std::min(1.f, (float)(now() - readyAt) / 1.5f);
    // cover the window at 1:1 pixels (crisp), scaled up only if the window is bigger than the screen
    float s = std::max({1.f, sz.x / (W * 0.94f), sz.y / (H * 0.94f)});
    float vw = sz.x / s, vh = sz.y / s, mx = (W - vw) / 2, my = (H - vh) / 2;
    float ox = mx + mx * 0.8f * sinf(t * 0.011f), oy = my + my * 0.8f * cosf(t * 0.008f); // a very slow drift
    dl->AddImage(tex, ImVec2(0, 0), sz, ImVec2(ox / W, oy / H), ImVec2((ox + vw) / W, (oy + vh) / H), U(ImVec4(1, 1, 1, fade)));
    if (calm) return;

    // twinkle: the brighter stars brighten and dim a little, each on its own slow rhythm
    static std::vector<gx::Star> bright;
    if (bright.empty()) {
        for (const gx::Star& st : gx::stars(W, H)) if (st.b > 0.9f) bright.push_back(st);
    }
    for (size_t i = 0; i < bright.size(); i++) {
        const gx::Star& st = bright[i];
        ImVec2 p((st.x - ox) * s, (st.y - oy) * s);
        if (p.x < -10 || p.y < -10 || p.x > sz.x + 10 || p.y > sz.y + 10) continue;
        float tw = powf(0.5f + 0.5f * sinf(t * (0.5f + gx::rnd((int)i, 9, 3) * 1.8f) + i * 2.1f), 3);
        float a = tw * std::min(1.f, st.b * 0.25f) * 0.55f * fade;
        if (a < 0.02f) continue;
        ImU32 c = U(ImVec4(st.c.r, st.c.g, st.c.b, 1), a);
        float r = 1.2f + st.b * 0.6f;
        dl->AddCircleFilled(p, r * 0.6f, c, 10);
        dl->AddLine(ImVec2(p.x - r * 3, p.y), ImVec2(p.x + r * 3, p.y), U(ImVec4(st.c.r, st.c.g, st.c.b, 1), a * 0.5f));
        dl->AddLine(ImVec2(p.x, p.y - r * 3), ImVec2(p.x, p.y + r * 3), U(ImVec4(st.c.r, st.c.g, st.c.b, 1), a * 0.5f));
    }
    // a shooting star every 13 s, each from a different spot
    float ph = fmodf(t, 13.f);
    if (ph < 0.9f) {
        int k = (int)(t / 13);
        float f = ph / 0.9f, a = sinf(f * 3.14159f);
        ImVec2 s0(sz.x * (0.25f + 0.6f * hash(k, 71)), sz.y * 0.05f + sz.y * 0.25f * hash(k, 72));
        ImVec2 d(-sz.x * 0.25f, sz.y * 0.12f), h(s0.x + d.x * f, s0.y + d.y * f);
        for (int i = 0; i < 20; i++) {
            float b = i / 20.f;
            dl->AddLine(ImVec2(h.x - d.x * 0.12f * b, h.y - d.y * 0.12f * b), ImVec2(h.x - d.x * 0.12f * (b + 0.05f), h.y - d.y * 0.12f * (b + 0.05f)), U(ImVec4(1, 1, 1, 1), a * (1 - b) * 0.8f), 2.f * (1 - b) + 0.5f);
        }
        dl->AddCircleFilled(h, 2.2f, U(ImVec4(1, 1, 1, 1), a));
    }
}

// ---------- header ----------

static void toggleOverlay() {
    overlayReq = fetch("/api/overlay", "POST"); // answers with the new state
}
static void saveSettings() {
    std::string body = settings.dump();
    runInBackground([body] { http("POST", "/api/settings", body); });
}
static bool settingsOpen = false;

static bool button(const char* label, bool primary = false) {
    if (primary) {
        ImGui::PushStyleColor(ImGuiCol_Button, U(T().accent, 0.9f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, U(T().accent, 1));
        ImGui::PushStyleColor(ImGuiCol_Text, rgb(0x10141c));
    }
    bool hit = ImGui::Button(label);
    if (primary) ImGui::PopStyleColor(3);
    return hit;
}

static void lookup(std::string s) { // "" = back to yourself
    s.erase(0, s.find_first_not_of(' '));
    s.erase(s.find_last_not_of(' ') + 1);
    snprintf(searchBuf, sizeof searchBuf, "%s", s.c_str());
    player = s, lastTag.clear(), openGames.clear(), nextLoad = 0, renderAt = 0;
    if (!dataReq) loadData(); // if one is in flight, poll() sees it was for someone else and asks again
}

static void header() {
    ImGuiStyle& st = ImGui::GetStyle();
    ImGui::PushFont(fH2);
    textCol(T().accent, "LoL Stats");
    ImGui::PopFont();
    ImGui::SameLine(0, 8);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
    muted("by");
    ImGui::SameLine(0, 4);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
    ImGui::PushFont(fBold);
    ImGui::TextUnformatted("CandyCaneChaos");
    ImGui::PopFont();
    ImGui::SameLine(0, 18);

    // status: dot + phase
    std::string phase = str(D, "gameflow");
    auto ph = PHASES.find(phase);
    const char* label = ph == PHASES.end() ? "Online" : ph->second.first;
    int kind = ph == PHASES.end() ? 0 : ph->second.second;
    if (!errorMsg.empty()) label = "Disconnected", kind = 0;
    if (D.is_null()) label = "Connecting", kind = 1;
    else if (fromCache) label = "Saved data  ·  connecting", kind = 1;
    ImVec4 dot = kind == 2 ? rgb(0x3ddc84) : kind == 1 ? T().accent : MUTED;
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float pulse = kind == 2 && !reduceMotion() ? 0.5f + 0.5f * sinf((float)now() * 4) : 0;
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 6, p.y + 9), 5 + pulse * 3, U(dot, 0.25f));
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 6, p.y + 9), 5, U(dot));
    ImGui::Dummy(ImVec2(14, 18));
    ImGui::SameLine();
    ImGui::TextUnformatted(label);

    // right side: search, refresh, overlay, update, settings
    float searchW = 230, right = ImGui::GetWindowWidth() - st.WindowPadding.x;
    float btnW = ImGui::CalcTextSize("Refresh").x + ImGui::CalcTextSize("Overlay: Off").x + ImGui::CalcTextSize("Share").x + ImGui::CalcTextSize("Settings").x + st.FramePadding.x * 8 + st.ItemSpacing.x * 5;
    if (!updLatest.empty()) btnW += ImGui::CalcTextSize(("Update to " + updLatest).c_str()).x + st.FramePadding.x * 2 + st.ItemSpacing.x;
    ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 20, right - searchW - btnW));
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 6);
    ImGui::SetNextItemWidth(searchW);
    if (ImGui::InputTextWithHint("##find", "Find a player: Name#TAG", searchBuf, sizeof searchBuf, ImGuiInputTextFlags_EnterReturnsTrue)) lookup(searchBuf);
    tip("Look up another player", "Type their Riot ID and press Enter. Clear the box and press Enter to go back to yourself.");
    ImGui::SameLine();
    if (ImGui::Button(dataReq ? "Loading" : "Refresh") && !dataReq) wantFresh = true, loadData();
    ImGui::SameLine();
    if (button(overlayOn ? "Overlay: On" : "Overlay: Off", overlayOn)) toggleOverlay();
    tip("In-game overlay", "Shows CS/min, kill participation, KDA and vision on top of the game.");
    if (!updLatest.empty()) {
        ImGui::SameLine();
        if (button(("Update to " + updLatest).c_str(), true)) runInBackground([] { http("POST", "/api/update"); });
    }
    ImGui::SameLine();
    if (ImGui::Button("Share") && !D.is_null()) shareOpen = true, g_capture.done = false;
    tip("Share and export", "Pictures of your season or your week to paste into Discord, and a spreadsheet of every saved game.");
    ImGui::SameLine();
    if (ImGui::Button("Settings")) settingsOpen = true;
}

// ---------- sections ----------

static float pageW; // content width this frame

static void profileSection() {
    std::string banner = shown.empty() ? str(myBanner(), "splash") : ""; // the skin you picked, if any
    const json& s = obj(D, "summoner");
    std::string name = str(s, "gameName", str(s, "displayName", "Summoner")), tag = str(s, "tagLine");
    int level = (int)num(s, "summonerLevel");
    double xpSince = num(s, "xpSinceLastLevel"), xpTotal = xpSince + num(s, "xpUntilNextLevel");

    // banner art: most played recent champion, else top mastery
    int artChamp = 0;
    {
        std::map<int, int> cnt;
        for (const Row& r : real) cnt[r.champ]++;
        int best = 0;
        for (auto& [c, n] : cnt) if (n > best) best = n, artChamp = c;
        if (!artChamp && D.contains("mastery") && D["mastery"].is_array() && !D["mastery"].empty()) {
            double bp = -1;
            for (const json& m : D["mastery"]) if (num(m, "championPoints") > bp) bp = num(m, "championPoints"), artChamp = (int)num(m, "championId");
        }
    }

    if (beginPanel("profile", pageW, 150)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 a = ImGui::GetWindowPos(), b(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
        float w = ImGui::GetWindowWidth();
        int v0 = dl->VtxBuffer.Size;
        artFill(dl, banner.empty() ? champArt(artChamp, "uncenteredSplashPath") : banner, ImVec2(a.x + w * 0.45f, a.y), b, (banner.empty() ? 0.55f : 0.9f) * intro(0.2f), 10, 1.7f, 0.4f);
        for (int i = v0; i < dl->VtxBuffer.Size; i++) { // the art fades in from the left
            ImDrawVert& v = dl->VtxBuffer[i];
            ImU32 alpha = (ImU32)((v.col >> IM_COL32_A_SHIFT) * std::clamp((v.pos.x - a.x - w * 0.45f) / (w * 0.55f), 0.f, 1.f));
            v.col = (v.col & ~IM_COL32_A_MASK) | alpha << IM_COL32_A_SHIFT;
        }

        // avatar with an XP ring
        ImVec2 c = ImGui::GetCursorScreenPos();
        float R = 56;
        ImVec2 mid(c.x + R, c.y + R + 4);
        std::string icon = "/lol-game-data/assets/v1/profile-icons/" + std::to_string((int)num(s, "profileIconId")) + ".jpg";
        if (ImTextureID id = image(icon)) dl->AddImageRounded(id, ImVec2(mid.x - R + 10, mid.y - R + 10), ImVec2(mid.x + R - 10, mid.y + R - 10), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, R);
        dl->AddCircle(mid, R - 4, IM_COL32(255, 255, 255, 30), 64, 5);
        float frac = xpTotal ? (float)(xpSince / xpTotal) * intro(0.3f, 1.4f) : 0;
        if (frac > 0) {
            dl->PathArcTo(mid, R - 4, -3.14159265f / 2, -3.14159265f / 2 + frac * 2 * 3.14159265f, 64);
            dl->PathStroke(U(T().accent), 0, 5.f);
        }
        std::string lv = std::to_string(level);
        ImVec2 ts = ImGui::CalcTextSize(lv.c_str());
        dl->AddRectFilled(ImVec2(mid.x - ts.x / 2 - 8, mid.y + R - 14), ImVec2(mid.x + ts.x / 2 + 8, mid.y + R + 6), U(T().bottom), 10);
        dl->AddRect(ImVec2(mid.x - ts.x / 2 - 8, mid.y + R - 14), ImVec2(mid.x + ts.x / 2 + 8, mid.y + R + 6), U(T().accent), 10);
        dl->AddText(ImVec2(mid.x - ts.x / 2, mid.y + R - 13), U(TEXT), lv.c_str());
        ImGui::Dummy(ImVec2(R * 2 + 16, R * 2));
        ImGui::SameLine();

        ImGui::BeginGroup();
        ImGui::Dummy(ImVec2(0, 8));
        ImGui::PushFont(fBig);
        ImGui::TextUnformatted(name.c_str());
        ImGui::PopFont();
        if (!tag.empty()) {
            ImGui::SameLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 12);
            muted("#%s", tag.c_str());
        }
        std::string sub = "Level " + std::to_string(level);
        std::string status = str(obj(D, "chat"), "statusMessage");
        if (!status.empty()) sub += "  ·  \"" + status + "\"";
        muted("%s", sub.c_str());
        if (xpTotal) muted("%s / %s XP  ·  %d%% of the way to level %d", fmtInt(xpSince).c_str(), fmtInt(xpTotal).c_str(), pct(xpSince, xpTotal), level + 1);
        ImGui::EndGroup();
        float textRight = ImGui::GetItemRectMax().x; // the chips must stay right of the name and XP lines

        // chips on the right
        std::vector<std::pair<std::string, std::string>> chips;
        float e = intro(0.2f);
        if (D.contains("honor")) chips.push_back({"Honor level", std::to_string((int)num(obj(D, "honor"), "honorLevel"))});
        if (D.contains("owned") && D["owned"].is_array()) {
            int n = 0;
            for (const json& c2 : D["owned"]) if (num(c2, "id") < 10000 && (!obj(c2, "ownership").contains("owned") || truthy(obj(c2, "ownership"), "owned"))) n++;
            chips.push_back({"Champions owned", std::to_string((int)std::lround(n * e))});
        }
        const json& wal = obj(D, "wallet");
        if (wal.contains("lol_blue_essence")) chips.push_back({"Blue Essence", fmtInt(num(wal, "lol_blue_essence") * e)});
        if (wal.contains("RP")) chips.push_back({"Riot Points", fmtInt(num(wal, "RP") * e)});
        if (D.contains("mastery") && D["mastery"].is_array()) {
            double tot = 0;
            for (const json& m : D["mastery"]) tot += num(m, "championPoints");
            chips.push_back({"Total mastery", compact(tot * e)});
        }
        float cw = 128, right = a.x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
        size_t fit = (size_t)std::max(0.f, (right - textRight - 16) / (cw + 8)); // narrow window: show only the chips that fit
        if (chips.size() > fit) chips.resize(fit);
        float x = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - chips.size() * (cw + 8);
        float y = ImGui::GetWindowHeight() - 66;
        for (size_t i = 0; i < chips.size(); i++) {
            ImVec2 q(a.x + x + i * (cw + 8), a.y + y);
            dl->AddRectFilled(q, ImVec2(q.x + cw, q.y + 52), U(P(0.55f)), 8);
            dl->AddRect(q, ImVec2(q.x + cw, q.y + 52), U(T().accent, 0.35f), 8);
            dl->AddText(fBold, fBold->LegacySize * 1.15f, ImVec2(q.x + 10, q.y + 6), U(TEXT), chips[i].second.c_str());
            dl->AddText(ImVec2(q.x + 10, q.y + 30), U(MUTED), chips[i].first.c_str());
        }
        if (shown.empty()) {
            ImGui::SetCursorPos(ImVec2(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize("Change banner").x - ImGui::GetStyle().FramePadding.x * 2, 10));
            if (ImGui::SmallButton("Change banner")) bannerOpen = true;
        }
    }
    endPanel();
}

// Ranked emblems: the crest images the League client ships (280x320 layers: the emblem, plus a crown that
// shows the division). Emerald isn't among them, so it (and unranked) falls back to a drawn diamond.
static std::string crestPath(const std::string& tier, const std::string& part) {
    static const std::map<std::string, std::string> DIR = {{"IRON", "01_iron"}, {"BRONZE", "02_bronze"}, {"SILVER", "03_silver"}, {"GOLD", "04_gold"},
        {"PLATINUM", "05_platinum"}, {"DIAMOND", "06_diamond"}, {"MASTER", "07_master"}, {"GRANDMASTER", "08_grandmaster"}, {"CHALLENGER", "09_challenger"}};
    auto it = DIR.find(tier);
    if (it == DIR.end()) return "";
    return "/lol-game-data/assets/content/src/leagueclient/rankedcrests/" + it->second + "/images/" + it->second.substr(3) + "_" + part + ".png";
}
// Draws the emblem centred on m; R is about half its height.
static void rankEmblem(ImDrawList* dl, ImVec2 m, float R, const std::string& tier, const std::string& div, float glow = 1) {
    ImVec4 tc = tierColor(tier);
    bool ranked = !tier.empty() && tier != "NONE";
    if (ranked && glow > 0) // soft glow in the tier colour
        for (int g = 4; g >= 1; g--) dl->AddCircleFilled(m, R * (0.55f + g * 0.13f), U(tc, 0.045f * glow));
    std::string face = crestPath(tier, "baseface_matte");
    if (ImTextureID t = face.empty() ? 0 : image(face)) {
        float h = R * 1.15f, w = h * 0.875f;
        ImVec2 a(m.x - w, m.y - h), b(m.x + w, m.y + h);
        dl->AddImage(t, a, b);
        int d = div == "I" ? 1 : div == "II" ? 2 : div == "III" ? 3 : div == "IV" ? 4 : 0;
        if (d && tier != "MASTER" && tier != "GRANDMASTER" && tier != "CHALLENGER")
            if (ImTextureID c = image(crestPath(tier, "crown_d" + std::to_string(d)))) dl->AddImage(c, ImVec2(a.x, a.y - h * 0.18f), ImVec2(b.x, b.y - h * 0.18f));
        return;
    }
    ImVec2 dia[4] = {{m.x, m.y - R}, {m.x + R, m.y}, {m.x, m.y + R}, {m.x - R, m.y}};
    dl->AddConvexPolyFilled(dia, 4, U(tc, 0.22f));
    dl->AddPolyline(dia, 4, U(tc), ImDrawFlags_Closed, std::max(1.5f, R / 14));
    std::string ini = ranked ? tier.substr(0, 1) : "-";
    float fs = R * 0.9f;
    ImVec2 ts = fBig->CalcTextSizeA(fs, FLT_MAX, 0, ini.c_str());
    dl->AddText(fBig, fs, ImVec2(m.x - ts.x / 2, m.y - ts.y / 2), U(tc), ini.c_str());
}

static void rankedSection() {
    heading("Ranked");
    std::vector<json> qs;
    for (const json& q : arr(obj(D, "ranked"), "queues")) {
        // League's own queues only: the client also lists TFT and other Riot games' ladders (e.g. "JADE_..." with a "Salt" tier)
        if (QUEUE_NAMES.count(str(q, "queueType"))) qs.push_back(q);
    }
    if (qs.empty()) {
        if (beginPanel("noranked", pageW)) muted("No ranked data this season.");
        endPanel();
        return;
    }
    float gap = ImGui::GetStyle().ItemSpacing.x, w = (pageW - gap * (qs.size() - 1)) / qs.size();
    for (size_t i = 0; i < qs.size(); i++) {
        const json& q = qs[i];
        std::string tier = str(q, "tier"), div = str(q, "division"), qt = str(q, "queueType");
        bool ranked = !tier.empty() && tier != "NONE";
        int wins = (int)num(q, "wins"), losses = (int)num(q, "losses"), games = wins + losses;
        ImVec4 tc = tierColor(tier);
        if (i) ImGui::SameLine();
        if (beginPanel(("rank" + std::to_string(i)).c_str(), w, 0, tc)) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 c = ImGui::GetCursorScreenPos();
            float R = 44;
            ImVec2 m(c.x + R, c.y + R + 2);
            rankEmblem(dl, m, R, ranked ? tier : "", div, 0.6f + 0.4f * intro(0.2f));
            ImGui::Dummy(ImVec2(R * 2 + 14, R * 2 + 4));
            ImGui::SameLine();
            ImGui::BeginGroup();
            auto qn = QUEUE_NAMES.find(qt);
            muted("%s", qn == QUEUE_NAMES.end() ? qt.c_str() : qn->second.c_str());
            bool noDiv = tier == "MASTER" || tier == "GRANDMASTER" || tier == "CHALLENGER" || div.empty() || div == "NA";
            ImGui::PushFont(fBig);
            textCol(tc, ranked ? capWord(tier) + (noDiv ? "" : " " + div) : "Unranked");
            ImGui::PopFont();
            if (ranked) ImGui::Text("%d LP", (int)std::lround(num(q, "leaguePoints") * intro(0.3f)));
            ImGui::EndGroup();
            if (games) {
                bar(pct(wins, games) / 100.f * intro(0.4f), ImGui::GetContentRegionAvail().x, 8, tc);
                muted("%dW %dL  ·  %d%% win rate  ·  %d games", wins, losses, pct(wins, games), games);
            }
            std::string hi = str(q, "highestTier"), hd = str(q, "highestDivision");
            if (!hi.empty() && hi != "NONE" && hi != tier) muted("Season peak: %s%s", capWord(hi).c_str(), hd.empty() || hd == "NA" ? "" : (" " + hd).c_str());
        }
        endPanel();
    }
}

static void formSection() {
    if (real.empty()) return;
    int n = (int)real.size(), wins = 0;
    double K = 0, De = 0, A = 0, cs = 0, dmg = 0, gold = 0, vis = 0, wards = 0, ctrl = 0, mins = 0;
    for (const Row& r : real) wins += r.win, K += r.k, De += r.de, A += r.a, cs += r.cs, dmg += r.dmg, gold += r.gold, vis += r.vision, wards += r.wards, ctrl += r.ctrl, mins += r.mins;
    mins = std::max(mins, 1.0);
    int streak = 0;
    bool firstWin = real[0].win;
    for (const Row& r : real) { if (r.win != firstWin) break; streak++; }

    heading("Recent form", "last " + std::to_string(n) + " games");
    float gap = ImGui::GetStyle().ItemSpacing.x, heroW = std::max(300.f, pageW * 0.3f);
    bool good = wins * 2 >= n;
    if (beginPanel("hero", heroW, 0, good ? WIN : LOSS)) {
        muted("Win rate");
        ImGui::PushFont(fHuge);
        textCol(good ? WIN : LOSS, std::to_string((int)std::lround(pct(wins, n) * intro())) + "%");
        ImGui::PopFont();
        ImGui::Text("%dW  ·  %dL", wins, n - wins);
        ImGui::SameLine();
        muted("across the last %d games", n);
        ImGui::Spacing();
        // win/loss strip, oldest -> latest
        int shownN = std::min<int>(24, (int)rows.size());
        float avail = ImGui::GetContentRegionAvail().x, bw = std::min(18.f, (avail - (shownN - 1) * 3) / std::max(shownN, 1));
        for (int i = 0; i < shownN; i++) {
            const Row& r = rows[shownN - 1 - i];
            float pop = intro(0.3f + i * 0.035f, 0.4f);
            if (i) ImGui::SameLine(0, 3);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton(("s" + std::to_string(i)).c_str(), ImVec2(bw, 30));
            float h = 30 * pop;
            ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y + 30 - h), ImVec2(p.x + bw, p.y + 30), U(r.remake ? REMAKE : r.win ? WIN : LOSS), 3);
            tip(std::string(r.remake ? "Remake" : r.win ? "Victory" : "Defeat") + "  ·  " + champName(r.champ),
                std::to_string(r.k) + "/" + std::to_string(r.de) + "/" + std::to_string(r.a) + "  ·  " + r.queue + "  ·  " + r.when);
        }
        muted("oldest  ->  latest");
    }
    endPanel();
    ImGui::SameLine();

    // stat tiles, 4 per row
    std::vector<Row> seq(real.begin(), real.begin() + std::min(12, n));
    std::reverse(seq.begin(), seq.end());
    auto series = [&](auto f, auto lbl) {
        std::pair<std::vector<float>, std::vector<std::string>> s;
        for (const Row& r : seq) s.first.push_back((float)f(r)), s.second.push_back(lbl(r) + "  ·  " + champName(r.champ) + "  ·  " + r.when);
        return s;
    };
    char b[64];
    auto f1 = [&](double v) { snprintf(b, sizeof b, "%.1f", v); return std::string(b); };
    auto f2 = [&](double v) { snprintf(b, sizeof b, "%.2f", v); return std::string(b); };
    int multi3 = 0, multi4 = 0, multi5 = 0;
    const Row* best = &real[0];
    for (const Row& r : real) { multi3 += r.multi == 3; multi4 += r.multi == 4; multi5 += r.multi >= 5; if (r.spree > best->spree) best = &r; }
    float e = intro(0.2f);
    struct Tile { std::string label, value, sub; std::pair<std::vector<float>, std::vector<std::string>> spark; ImVec4 color; };
    std::vector<Tile> tiles = {
        {"KDA", f2((K + A) / std::max(De, 1.0) * e), f1(K / n) + " / " + f1(De / n) + " / " + f1(A / n) + " per game",
         series([](const Row& r) { return r.kda(); }, [&](const Row& r) { return f2(r.kda()) + " KDA"; }), TEXT},
        {"CS per minute", f1(cs / mins * e), fmtInt(cs / n) + " CS per game",
         series([](const Row& r) { return r.cs / std::max(r.mins, 1.0); }, [&](const Row& r) { return f1(r.cs / std::max(r.mins, 1.0)) + " CS/min"; }), TEXT},
        {"Damage per minute", fmtInt(dmg / mins * e), compact(dmg / n) + " to champions per game",
         series([](const Row& r) { return r.dmg / std::max(r.mins, 1.0); }, [&](const Row& r) { return fmtInt(r.dmg / std::max(r.mins, 1.0)) + " dmg/min"; }), TEXT},
        {"Gold per minute", fmtInt(gold / mins * e), compact(gold / n) + " gold per game",
         series([](const Row& r) { return r.gold / std::max(r.mins, 1.0); }, [&](const Row& r) { return fmtInt(r.gold / std::max(r.mins, 1.0)) + " gold/min"; }), TEXT},
        {"Vision score", f1(vis / n * e), f1(wards / n) + " wards  ·  " + f1(ctrl / n) + " control wards per game", {}, TEXT},
        {"Current streak", std::to_string(streak) + (firstWin ? "W" : "L"), firstWin ? "wins in a row" : "losses in a row", {}, firstWin ? WIN : LOSS},
        {"Multikill games", std::to_string(multi3 + multi4 + multi5), std::to_string(multi5) + " penta  ·  " + std::to_string(multi4) + " quadra  ·  " + std::to_string(multi3) + " triple", {}, TEXT},
        {"Best killing spree", std::to_string(best->spree), best->spree ? champName(best->champ) + "  ·  " + best->when : "no sprees yet", {}, TEXT},
    };
    ImGui::BeginGroup();
    float tw = (pageW - heroW - gap - gap * 3) / 4;
    for (size_t i = 0; i < tiles.size(); i++) {
        if (i % 4) ImGui::SameLine();
        if (beginPanel(("tile" + std::to_string(i)).c_str(), tw, 118)) {
            muted("%s", tiles[i].label.c_str());
            ImGui::PushFont(fBig);
            textCol(tiles[i].color, tiles[i].value);
            ImGui::PopFont();
            ImGui::PushStyleColor(ImGuiCol_Text, MUTED);
            ImGui::PushTextWrapPos(0);
            ImGui::TextUnformatted(tiles[i].sub.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            if (tiles[i].spark.first.size() > 1) {
                ImGui::SetCursorPos(ImVec2(tw * 0.52f, 38));
                sparkline(tiles[i].spark.first, tiles[i].spark.second, tw * 0.48f - 14, 34);
            }
        }
        endPanel();
    }
    ImGui::EndGroup();
}

static void kv(const char* label, const std::string& value) {
    float w = ImGui::GetContentRegionAvail().x, x0 = ImGui::GetCursorPosX();
    muted("%s", label);
    ImGui::SameLine();
    ImGui::SetCursorPosX(x0 + std::max(w * 0.55f, ImGui::CalcTextSize(label).x + 12));
    ImGui::TextUnformatted(value.c_str());
}

static void scoreboard(const Row& r) {
    long long id = r.gameId;
    if (!gameData.count(id)) {
        auto& q = gameReq[id];
        if (!q) q = fetch("/api/game/" + std::to_string(id));
        if (!q->ready()) { muted("Loading scoreboard..."); return; }
        gameData[id] = q->resp.status == 200 ? q->resp.data() : json::object();
    }
    const json& g = gameData[id];
    std::vector<json> ps = arr(g, "participants").get<std::vector<json>>();
    if (ps.empty()) { muted("Scoreboard unavailable for this game."); return; }
    std::map<int, json> ids;
    for (const json& pi : arr(g, "participantIdentities")) ids[(int)num(pi, "participantId")] = obj(pi, "player");
    std::map<int, double> kills;
    bool hasAugs = false;
    for (const json& p : ps) kills[(int)num(p, "teamId")] += num(obj(p, "stats"), "kills"), hasAugs |= !augIds(obj(p, "stats")).empty();
    int me = -1;
    for (size_t i = 0; i < ps.size(); i++) if ((int)num(ps[i], "championId") == r.champ && num(ps[i], "teamId") == num(r.p, "teamId")) me = (int)i;
    int myTeam = me >= 0 ? (int)num(ps[me], "teamId") : (int)num(r.p, "teamId");
    std::vector<int> teams;
    for (auto& [t, _] : kills) teams.push_back(t);
    std::sort(teams.begin(), teams.end(), [&](int a, int b) { return a == myTeam ? true : b == myTeam ? false : a < b; });

    for (int tid : teams) {
        bool won = false;
        for (const json& t : arr(g, "teams")) if ((int)num(t, "teamId") == tid) won = truthy(t, "win");
        ImGui::PushFont(fBold);
        textCol(won ? WIN : LOSS, std::string(tid == myTeam ? "Your team" : "Enemy team") + "  ·  " + (won ? "Victory" : "Defeat") + "  ·  " + std::to_string((int)kills[tid]) + " kills");
        ImGui::PopFont();
        int cols = hasAugs ? 9 : 8;
        if (ImGui::BeginTable(("sb" + std::to_string(tid)).c_str(), cols, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_PadOuterX)) {
            ImGui::TableSetupColumn("Player", ImGuiTableColumnFlags_WidthStretch);
            for (const char* h : {"KDA", "KP", "CS", "Dmg", "Gold", "Vision"}) ImGui::TableSetupColumn(h);
            if (hasAugs) ImGui::TableSetupColumn("Augments");
            ImGui::TableSetupColumn("Items");
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < ps.size(); i++) {
                const json& p = ps[i];
                if ((int)num(p, "teamId") != tid) continue;
                const json& s = obj(p, "stats");
                const json& pl = ids[(int)num(p, "participantId")];
                std::string nm = str(pl, "gameName").empty() ? str(pl, "summonerName", "Player") : str(pl, "gameName") + "#" + str(pl, "tagLine");
                ImGui::TableNextRow();
                if ((int)i == me) ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, U(T().accent, 0.14f));
                ImGui::TableNextColumn();
                int cid = (int)num(p, "championId");
                imageBox(champIcon(cid), 28, 14);
                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::TextUnformatted(champName(cid).c_str());
                muted("%s", nm.c_str());
                ImGui::EndGroup();
                ImGui::TableNextColumn(); ImGui::Text("%d / %d / %d", (int)num(s, "kills"), (int)num(s, "deaths"), (int)num(s, "assists"));
                ImGui::TableNextColumn(); ImGui::Text("%d%%", pct(num(s, "kills") + num(s, "assists"), kills[tid]));
                ImGui::TableNextColumn(); ImGui::Text("%d", (int)(num(s, "totalMinionsKilled") + num(s, "neutralMinionsKilled")));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(compact(num(s, "totalDamageDealtToChampions")).c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(compact(num(s, "goldEarned")).c_str());
                ImGui::TableNextColumn(); ImGui::Text("%d", (int)num(s, "visionScore"));
                if (hasAugs) {
                    ImGui::TableNextColumn();
                    auto a = augIds(s);
                    for (size_t k = 0; k < a.size(); k++) { if (k) ImGui::SameLine(0, 2); ImGui::PushID((int)k); augIcon(a[k], 22); ImGui::PopID(); }
                }
                ImGui::TableNextColumn();
                for (int k = 0; k <= 6; k++) { if (k) ImGui::SameLine(0, 2); ImGui::PushID(k); itemIcon((int)num(s, ("item" + std::to_string(k)).c_str()), 22); ImGui::PopID(); }
            }
            ImGui::EndTable();
        }
        ImGui::Spacing();
    }
    // fill in kill participation / damage share for the detail columns
    if (me >= 0) {
        const json& s = obj(ps[me], "stats");
        double teamDmg = 0;
        for (const json& p : ps) if ((int)num(p, "teamId") == myTeam) teamDmg += num(obj(p, "stats"), "totalDamageDealtToChampions");
        gameData[id]["_kp"] = pct(num(s, "kills") + num(s, "assists"), kills[myTeam]);
        gameData[id]["_share"] = pct(num(s, "totalDamageDealtToChampions"), teamDmg);
    }
}

static void matchDetail(const Row& r) {
    const json &st = r.st, &p = r.p;
    double mins = std::max(r.mins, 1.0);
    char b[128];
    ImGui::Indent(10);
    ImGui::Spacing();
    assetIcon(spells, (int)num(p, "spell1Id"), 26); ImGui::SameLine(0, 3);
    assetIcon(spells, (int)num(p, "spell2Id"), 26); ImGui::SameLine(0, 3);
    assetIcon(perks, (int)num(st, "perk0"), 26); ImGui::SameLine();
    auto s1 = STYLE_NAMES.find((int)num(st, "perkPrimaryStyle")), s2 = STYLE_NAMES.find((int)num(st, "perkSubStyle"));
    if (s1 != STYLE_NAMES.end()) { ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4); muted("%s%s%s", s1->second, s2 != STYLE_NAMES.end() ? " / " : "", s2 != STYLE_NAMES.end() ? s2->second : ""); ImGui::SameLine(); }
    ImGui::Dummy(ImVec2(16, 0)); ImGui::SameLine();
    for (int k = 0; k <= 6; k++) { if (k) ImGui::SameLine(0, 3); ImGui::PushID(k); itemIcon((int)num(st, ("item" + std::to_string(k)).c_str()), 30); ImGui::PopID(); }

    auto a = augIds(st);
    if (!a.empty()) {
        ImGui::Spacing();
        ImGui::PushFont(fBold); ImGui::TextUnformatted("Augments"); ImGui::PopFont();
        for (size_t k = 0; k < a.size(); k++) {
            if (k) ImGui::SameLine(0, 14);
            ImGui::PushID(100 + (int)k);
            augIcon(a[k], 30);
            ImGui::PopID();
            ImGui::SameLine();
            auto it = augs.find(a[k]);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
            textCol(it == augs.end() ? TEXT : rarityColor(it->second.rarity), it == augs.end() || it->second.name.empty() ? "Augment " + std::to_string(a[k]) : it->second.name);
        }
    }
    ImGui::Spacing();
    const json& extra = gameData.count(r.gameId) ? gameData[r.gameId] : json::object();
    if (ImGui::BeginTable("det", 3, ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextColumn();
        ImGui::PushFont(fBold); ImGui::TextUnformatted("Combat"); ImGui::PopFont();
        snprintf(b, sizeof b, "%d / %d / %d  (%.2f)", r.k, r.de, r.a, r.kda()); kv("KDA", b);
        kv("Kill participation", extra.contains("_kp") ? std::to_string((int)num(extra, "_kp")) + "%" : "...");
        kv("Damage to champions", fmtInt(r.dmg) + "  ·  " + fmtInt(r.dmg / mins) + "/min");
        kv("Share of team damage", extra.contains("_share") ? std::to_string((int)num(extra, "_share")) + "%" : "...");
        double ph = num(st, "physicalDamageDealtToChampions"), mg = num(st, "magicDamageDealtToChampions"), tr = num(st, "trueDamageDealtToChampions"), tot = ph + mg + tr;
        if (tot > 0) { // physical / magic / true split
            ImVec2 o = ImGui::GetCursorScreenPos();
            float w = ImGui::GetContentRegionAvail().x - 12, x = o.x;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec4 cols[3] = {rgb(0xe8794a), rgb(0x5aa9ff), rgb(0xf0f0f0)};
            double parts[3] = {ph, mg, tr};
            for (int k = 0; k < 3; k++) { float pw = (float)(parts[k] / tot) * w; dl->AddRectFilled(ImVec2(x, o.y + 2), ImVec2(x + pw, o.y + 10), U(cols[k])); x += pw; }
            ImGui::Dummy(ImVec2(w, 12));
            muted("Physical %d%%  ·  Magic %d%%  ·  True %d%%", pct(ph, tot), pct(mg, tot), pct(tr, tot));
        }
        kv("Damage taken", fmtInt(num(st, "totalDamageTaken")));
        kv("Healing", fmtInt(num(st, "totalHeal")));
        kv("Crowd control dealt", std::to_string((int)num(st, "timeCCingOthers")) + "s");
        kv("Largest killing spree", std::to_string(r.spree));
        std::string multis;
        for (auto [k, l] : std::initializer_list<std::pair<const char*, const char*>>{{"pentaKills", "penta"}, {"quadraKills", "quadra"}, {"tripleKills", "triple"}, {"doubleKills", "double"}})
            if (int v = (int)num(st, k)) multis += (multis.empty() ? "" : ", ") + std::to_string(v) + " " + l;
        kv("Multikills", multis.empty() ? "-" : multis);

        ImGui::TableNextColumn();
        ImGui::PushFont(fBold); ImGui::TextUnformatted("Economy"); ImGui::PopFont();
        kv("Gold earned", fmtInt(r.gold) + "  ·  " + fmtInt(r.gold / mins) + "/min");
        kv("Gold spent", fmtInt(num(st, "goldSpent")));
        snprintf(b, sizeof b, "%d  ·  %.1f/min", r.cs, r.cs / mins); kv("CS", b);
        const json& cs10 = obj(obj(p, "timeline"), "creepsPerMinDeltas");
        if (cs10.contains("0-10")) kv("CS at 10 minutes", std::to_string((int)std::lround(num(cs10, "0-10") * 10)));
        kv("Jungle monsters", std::to_string((int)num(st, "neutralMinionsKilled")));
        double alive = num(st, "longestTimeSpentLiving");
        snprintf(b, sizeof b, "%dm %ds", (int)alive / 60, (int)alive % 60); kv("Longest time alive", alive ? b : "-");

        ImGui::TableNextColumn();
        ImGui::PushFont(fBold); ImGui::TextUnformatted("Vision & objectives"); ImGui::PopFont();
        kv("Vision score", std::to_string(r.vision));
        kv("Wards placed / killed", std::to_string(r.wards) + " / " + std::to_string((int)num(st, "wardsKilled")));
        kv("Control wards bought", std::to_string(r.ctrl));
        kv("Turret kills", std::to_string((int)num(st, "turretKills")));
        kv("Damage to objectives", fmtInt(num(st, "damageDealtToObjectives")));
        kv("Damage to turrets", fmtInt(num(st, "damageDealtToTurrets")));
        for (const json& t : arr(r.g, "teams")) {
            snprintf(b, sizeof b, "%d towers · %d dragons · %d barons · %d heralds", (int)num(t, "towerKills"), (int)num(t, "dragonKills"), (int)num(t, "baronKills"), (int)num(t, "riftHeraldKills"));
            muted("%s", num(t, "teamId") == num(p, "teamId") ? "Your team" : "Enemy team");
            ImGui::TextUnformatted(b);
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    if (shown.empty() && !r.remake && button("Report card", true)) reportGame = r.gameId;
    ImGui::PushFont(fBold); ImGui::TextUnformatted("Scoreboard"); ImGui::PopFont();
    scoreboard(r);
    ImGui::Unindent(10);
    ImGui::Spacing();
}

// Match history filters: mode, result and champion; 20 games at a time with "Show more".
static int mhMode = 0, mhResult = 0, mhChamp = 0, mhLimit = 20;
static int modeOf(const Row& r) { // 1 Mayhem, 2 Arena, 3 Ranked, 4 everything else
    std::string m = str(r.g, "gameMode");
    int q = (int)num(r.g, "queueId");
    return m == "KIWI" ? 1 : m == "CHERRY" ? 2 : (q == 420 || q == 440) ? 3 : 4;
}

static void matchHistory(float w) {
    if (beginPanel("matches", w)) {
        // your own account: every saved game (more than the client's recent list); someone else: their recent games
        const std::vector<Row>& src = player.empty() && !season.empty() ? season : rows;
        std::vector<const Row*> list;
        for (const Row& r : src)
            if ((!mhMode || modeOf(r) == mhMode) && (!mhResult || (mhResult == 1) == r.win) && (!mhChamp || r.champ == mhChamp)) list.push_back(&r);
        heading("Match history", src.empty() ? "" : std::to_string(list.size()) + " of " + std::to_string(src.size()) + " games  ·  click a game for details");
        // filter chips
        auto chip = [](const char* label, bool on) {
            if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2) ImGui::NewLine(); // wrap
            ImGui::PushStyleColor(ImGuiCol_Button, on ? U(T().accent, 0.85f) : U(P(0.6f)));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, U(T().accent, on ? 1.f : 0.35f));
            ImGui::PushStyleColor(ImGuiCol_Text, on ? rgb(0x10141c) : TEXT);
            bool hit = ImGui::SmallButton(label);
            ImGui::PopStyleColor(3);
            ImGui::SameLine();
            return hit;
        };
        static const char* MODES[] = {"All modes", "Mayhem", "Arena", "Ranked", "Other"};
        for (int i = 0; i < 5; i++) if (chip(MODES[i], mhMode == i)) mhMode = i, mhLimit = 20;
        ImGui::TextUnformatted(" ");
        ImGui::SameLine();
        static const char* RES[] = {"Wins and losses", "Wins", "Losses"};
        for (int i = 0; i < 3; i++) if (chip(RES[i], mhResult == i)) mhResult = i, mhLimit = 20;
        std::map<std::string, int> champsSeen;
        for (const Row& r : src) champsSeen[champName(r.champ)] = r.champ;
        if (ImGui::GetContentRegionAvail().x < 150) ImGui::NewLine();
        ImGui::SetNextItemWidth(150);
        if (ImGui::BeginCombo("##mhchamp", mhChamp ? champName(mhChamp).c_str() : "All champions")) {
            if (ImGui::Selectable("All champions", !mhChamp)) mhChamp = 0, mhLimit = 20;
            for (auto& [nm, id] : champsSeen) if (ImGui::Selectable(nm.c_str(), id == mhChamp)) mhChamp = id, mhLimit = 20;
            ImGui::EndCombo();
        }
        if (mhMode || mhResult || mhChamp) {
            int wins = 0;
            for (auto* r : list) wins += r->win;
            ImGui::SameLine();
            muted("%d%% win rate", pct(wins, (double)list.size()));
        }
        ImGui::Spacing();
        if (src.empty()) muted("No recent matches found.");
        else if (list.empty()) muted("No games match these filters.");
        for (size_t i = 0; i < list.size() && (int)i < mhLimit; i++) {
            const Row& r = *list[i];
            ImGui::PushID((int)i);
            float slide = intro(0.2f + std::min<size_t>(i, 20) * 0.03f, 0.5f), rw = ImGui::GetContentRegionAvail().x, rh = 58;
            ImVec2 o = ImGui::GetCursorScreenPos();
            o.x += (1 - slide) * 40;
            bool click = ImGui::InvisibleButton("row", ImVec2(rw, rh));
            bool hov = ImGui::IsItemHovered();
            bool& open = openGames[r.gameId];
            if (click) open = !open;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec4 rc = r.remake ? REMAKE : r.win ? WIN : LOSS;
            ImVec2 b(o.x + rw, o.y + rh);
            dl->AddRectFilled(o, b, U(rc, (hov ? 0.20f : 0.11f) * slide), 8);
            artFill(dl, champArt(r.champ, "tilePath"), ImVec2(o.x + rw * 0.55f, o.y), b, 0.22f * slide, 8, 1);
            dl->AddRectFilledMultiColor(ImVec2(o.x + rw * 0.55f, o.y), b, U(P(0.9f)), U(P(0)), U(P(0)), U(P(0.9f)));
            dl->AddRectFilled(o, ImVec2(o.x + 4, b.y), U(rc, slide), 8, ImDrawFlags_RoundCornersLeft);
            float x = o.x + 14, cy = o.y + rh / 2;
            if (ImTextureID id = image(champIcon(r.champ))) dl->AddImageRounded(id, ImVec2(x, cy - 21), ImVec2(x + 42, cy + 21), ImVec2(0, 0), ImVec2(1, 1), U(ImVec4(1, 1, 1, slide)), 8);
            int lvl = (int)num(r.st, "champLevel");
            if (lvl) {
                std::string l = std::to_string(lvl);
                dl->AddRectFilled(ImVec2(x + 26, cy + 8), ImVec2(x + 46, cy + 24), U(T().bottom), 4);
                dl->AddText(ImVec2(x + 36 - ImGui::CalcTextSize(l.c_str()).x / 2, cy + 7), U(TEXT), l.c_str());
            }
            x += 52;
            auto smallIcon = [&](std::unordered_map<int, Asset>& m, int id, ImVec2 at) {
                auto it = m.find(id);
                if (it != m.end()) if (ImTextureID t = image(it->second.icon)) dl->AddImageRounded(t, at, ImVec2(at.x + 19, at.y + 19), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 4);
            };
            smallIcon(spells, (int)num(r.p, "spell1Id"), ImVec2(x, cy - 20));
            smallIcon(spells, (int)num(r.p, "spell2Id"), ImVec2(x, cy + 1));
            smallIcon(perks, (int)num(r.st, "perk0"), ImVec2(x + 22, cy - 10));
            x += 54;
            // wide rows also show items and augments, so the name and KDA move left to make room
            bool gear = rw >= 840; // narrower rows would overlap the KDA block
            float kx = o.x + rw * (gear ? 0.40f : 0.56f);
            dl->PushClipRect(ImVec2(x, o.y), ImVec2(kx - 10, b.y), true);
            dl->AddText(fBold, fBold->LegacySize, ImVec2(x, cy - 20), U(TEXT), champName(r.champ).c_str());
            std::string sub = r.queue + "  ·  " + std::to_string((int)r.mins) + "m  ·  " + r.when + (r.role.empty() ? "" : "  ·  " + r.role);
            for (size_t cut; ImGui::CalcTextSize(sub.c_str()).x > kx - 10 - x && (cut = sub.rfind("  ·  ")) != std::string::npos;) sub.resize(cut); // drop whole parts, never half a word
            dl->AddText(ImVec2(x, cy + 2), U(MUTED), sub.c_str());
            dl->PopClipRect();
            char kda[48];
            snprintf(kda, sizeof kda, "%d / %d / %d", r.k, r.de, r.a);
            dl->AddText(fBold, fBold->LegacySize * 1.1f, ImVec2(kx, cy - 21), U(TEXT), kda);
            std::string kd2 = std::to_string(r.cs) + " CS  ·  " + compact(r.dmg) + " dmg  ·  " + compact(r.gold) + " gold";
            dl->AddText(ImVec2(kx, cy + 2), U(MUTED), kd2.c_str());
            const char* res = r.remake ? "Remake" : r.win ? "Win" : "Loss";
            float resW = fBold->CalcTextSizeA(fBold->LegacySize, FLT_MAX, 0, res).x;
            if (gear) { // items (6 + trinket) on top, augments under them
                float is = 21, step = 23, ix = b.x - resW - 50 - step * 7;
                std::vector<int> ag = augIds(r.st);
                float iy = ag.empty() ? cy - is / 2 : cy - is - 1; // centred when there are no augments
                for (int k = 0; k <= 6; k++) {
                    ImVec2 p(ix + k * step + (k == 6 ? 4 : 0), iy);
                    dl->AddRectFilled(p, ImVec2(p.x + is, p.y + is), U(T().bottom, 0.7f * slide), 4);
                    auto it = items.find((int)num(r.st, ("item" + std::to_string(k)).c_str()));
                    if (it != items.end()) if (ImTextureID t = image(it->second.icon)) dl->AddImageRounded(t, p, ImVec2(p.x + is, p.y + is), ImVec2(0, 0), ImVec2(1, 1), U(ImVec4(1, 1, 1, slide)), 4);
                }
                for (size_t k = 0; k < ag.size() && k < 6; k++) {
                    auto it = augs.find(ag[k]);
                    if (it == augs.end()) continue;
                    ImVec2 c(ix + 10 + k * step, cy + 12);
                    dl->AddCircleFilled(c, 10, U(T().bottom, 0.8f * slide));
                    if (ImTextureID t = image(it->second.icon)) dl->AddImageRounded(t, ImVec2(c.x - 9, c.y - 9), ImVec2(c.x + 9, c.y + 9), ImVec2(0, 0), ImVec2(1, 1), U(ImVec4(1, 1, 1, slide)), 9);
                    dl->AddCircle(c, 10, U(rarityColor(it->second.rarity), 0.9f * slide), 0, 1.2f);
                }
            }
            dl->AddText(fBold, fBold->LegacySize, ImVec2(b.x - resW - 36, cy - 9), U(rc), res);
            // chevron
            float chx = b.x - 18, s = 5;
            if (open) dl->AddTriangleFilled(ImVec2(chx - s, cy + s / 2), ImVec2(chx + s, cy + s / 2), ImVec2(chx, cy - s / 2 - 1), U(MUTED));
            else dl->AddTriangleFilled(ImVec2(chx - s, cy - s / 2), ImVec2(chx + s, cy - s / 2), ImVec2(chx, cy + s / 2 + 1), U(MUTED));
            if (open) matchDetail(r);
            ImGui::PopID();
            ImGui::Dummy(ImVec2(0, 2));
        }
        if ((int)list.size() > mhLimit) {
            ImGui::Spacing();
            if (button(("Show more  (" + std::to_string(list.size() - mhLimit) + " left)").c_str())) mhLimit += 20;
        }
    }
    endPanel();
}

static void friendsPanel(float w);
static void leaderboardPanel(float w);
static void duoPanel(float w);
static void poolPanel(float w);
static void sideColumn(float w) {
    ImGui::BeginGroup();
    friendsPanel(w);
    leaderboardPanel(w);
    duoPanel(w);
    poolPanel(w);
    struct C { int id = 0, n = 0, w = 0; double k = 0, d = 0, a = 0; };
    std::map<int, C> by;
    for (const Row& r : real) { C& c = by[r.champ]; c.id = r.champ, c.n++, c.w += r.win, c.k += r.k, c.d += r.de, c.a += r.a; }
    std::vector<C> top;
    for (auto& [_, c] : by) top.push_back(c);
    std::sort(top.begin(), top.end(), [](const C& a, const C& b) { return a.n != b.n ? a.n > b.n : a.w > b.w; });
    if (top.size() > 8) top.resize(8);

    if (beginPanel("mostplayed", w)) {
        heading("Most played", "recent games");
        if (top.empty()) muted("Play some games to see champion stats.");
        else if (ImGui::BeginTable("mp", 4, ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("Champion", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Games");
            ImGui::TableSetupColumn("Win rate");
            ImGui::TableSetupColumn("KDA");
            ImGui::TableHeadersRow();
            for (const C& c : top) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                imageBox(champIcon(c.id), 26, 13);
                ImGui::SameLine();
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 3);
                ImGui::TextUnformatted(champName(c.id).c_str());
                ImGui::TableNextColumn(); ImGui::Text("%d", c.n);
                ImGui::TableNextColumn(); ImGui::Text("%d%%", pct(c.w, c.n)); bar(c.w / (float)c.n * intro(0.4f), 54, 4, T().accent);
                ImGui::TableNextColumn(); ImGui::Text("%.2f", (c.k + c.a) / std::max(c.d, 1.0));
            }
            ImGui::EndTable();
        }
    }
    endPanel();

    auto bars = [&](const char* title, std::map<std::string, int> counts) {
        if (counts.empty()) return;
        std::vector<std::pair<std::string, int>> list(counts.begin(), counts.end());
        std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.second > b.second; });
        if (list.size() > 6) list.resize(6);
        if (beginPanel(title, w)) {
            heading(title, std::to_string(real.size()) + " games");
            float nameW = w * 0.42f;
            for (auto& [nm, cnt] : list) {
                ImGui::TextUnformatted(nm.c_str());
                ImGui::SameLine(nameW);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
                bar(cnt / (float)list[0].second * intro(0.4f), w - nameW - 110, 8, T().accent);
                ImGui::SameLine();
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 6);
                muted("%d  ·  %d%%", cnt, pct(cnt, (double)real.size()));
            }
        }
        endPanel();
    };
    std::map<std::string, int> roles, qs;
    for (const Row& r : real) { if (!r.role.empty()) roles[r.role]++; qs[r.queue]++; }
    bars("Roles", roles);
    bars("Queues", qs);

    if (!real.empty() && beginPanel("highlights", w)) {
        heading("Highlights", "recent games");
        auto best = [&](auto f) { const Row* b = &real[0]; for (const Row& r : real) if (f(r) > f(*b)) b = &r; return b; };
        char b[64];
        struct H { const char* label; const Row* r; std::string v; };
        const Row *k = best([](const Row& r) { return r.kda(); }), *ki = best([](const Row& r) { return (double)r.k; }), *dm = best([](const Row& r) { return r.dmg; }),
                  *vi = best([](const Row& r) { return (double)r.vision; }), *lo = best([](const Row& r) { return r.mins; });
        snprintf(b, sizeof b, "%d / %d / %d", k->k, k->de, k->a);
        std::vector<H> hs = {{"Best KDA", k, b}, {"Most kills", ki, std::to_string(ki->k) + " kills"}, {"Most damage", dm, compact(dm->dmg) + " dmg"},
                             {"Highest vision score", vi, std::to_string(vi->vision) + " vision"}, {"Longest game", lo, std::to_string((int)lo->mins) + " min"}};
        for (const H& h : hs) {
            imageBox(champIcon(h.r->champ), 34, 8);
            ImGui::SameLine();
            ImGui::BeginGroup();
            ImGui::TextUnformatted(h.label);
            muted("%s  ·  %s", champName(h.r->champ).c_str(), h.r->when.c_str());
            ImGui::EndGroup();
            ImGui::SameLine(w - ImGui::CalcTextSize(h.v.c_str()).x - 30);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 8);
            textCol(T().accent, h.v);
        }
    }
    if (!real.empty()) endPanel();
    ImGui::EndGroup();
}


static void masterySection() {
    if (!D.contains("mastery") || !D["mastery"].is_array() || D["mastery"].empty()) return;
    std::vector<json> ms = D["mastery"].get<std::vector<json>>();
    std::sort(ms.begin(), ms.end(), [](const json& a, const json& b) { return num(a, "championPoints") > num(b, "championPoints"); });
    heading("Champion mastery", std::to_string(ms.size()) + " champions played  ·  click a champion for details");
    if (shown.empty() && button("Open the champion wall", true)) wallOpen = true;
    float gap = ImGui::GetStyle().ItemSpacing.x;
    int cols = std::max(3, (int)(pageW / 190));
    float cw = (pageW - gap * (cols - 1)) / cols, max = (float)std::max(1.0, num(ms[0], "championPoints"));
    for (size_t i = 0; i < ms.size() && i < 18; i++) {
        const json& m = ms[i];
        int id = (int)num(m, "championId");
        if (i % cols) ImGui::SameLine();
        ImGui::PushID((int)i);
        ImVec2 o = ImGui::GetCursorScreenPos();
        float h = 176, pop = intro(0.3f + i * 0.03f, 0.5f);
        if (ImGui::InvisibleButton("m", ImVec2(cw, h))) openMastery = m;
        bool hov = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 b(o.x + cw, o.y + h);
        dl->AddRectFilled(o, b, U(P(0.8f)), 10);
        artFill(dl, champArt(id, "tilePath"), o, b, (hov ? 0.5f : 0.28f) * pop, 10, 1);
        dl->AddRectFilledMultiColor(ImVec2(o.x, o.y + h * 0.35f), b, U(P(0)), U(P(0)), U(P(0.95f)), U(P(0.95f)));
        dl->AddRect(o, b, U(T().accent, hov ? 0.9f : 0.25f), 10, 0, hov ? 2.f : 1.f);
        if (ImTextureID t = image(champIcon(id))) dl->AddImageRounded(t, ImVec2(o.x + cw / 2 - 30, o.y + 18), ImVec2(o.x + cw / 2 + 30, o.y + 78), ImVec2(0, 0), ImVec2(1, 1), U(ImVec4(1, 1, 1, pop)), 30);
        dl->AddCircle(ImVec2(o.x + cw / 2, o.y + 48), 31, U(T().accent, 0.8f), 48, 2);
        std::string lv = "M" + std::to_string((int)num(m, "championLevel"));
        dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 10, o.y + 8), U(T().accent), lv.c_str());
        std::string gr = str(m, "highestGrade");
        if (!gr.empty()) dl->AddText(ImVec2(b.x - ImGui::CalcTextSize(gr.c_str()).x - 10, o.y + 8), U(TEXT), gr.c_str());
        std::string nm = champName(id);
        dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + (cw - fBold->CalcTextSizeA(fBold->LegacySize, FLT_MAX, 0, nm.c_str()).x) / 2, o.y + 88), U(TEXT), nm.c_str());
        std::string pts = compact(num(m, "championPoints") * pop) + " pts";
        dl->AddText(ImVec2(o.x + (cw - ImGui::CalcTextSize(pts.c_str()).x) / 2, o.y + 112), U(MUTED), pts.c_str());
        if (double lp = num(m, "lastPlayTime")) {
            std::string l = "played " + timeAgo(lp);
            dl->AddText(ImVec2(o.x + (cw - ImGui::CalcTextSize(l.c_str()).x) / 2, o.y + 132), U(MUTED, 0.7f), l.c_str());
        }
        float f = (float)num(m, "championPoints") / max * pop;
        dl->AddRectFilled(ImVec2(o.x + 12, b.y - 14), ImVec2(b.x - 12, b.y - 9), IM_COL32(255, 255, 255, 25), 3);
        dl->AddRectFilled(ImVec2(o.x + 12, b.y - 14), ImVec2(o.x + 12 + (cw - 24) * f, b.y - 9), U(T().accent), 3);
        ImGui::PopID();
    }
}

static std::string plainText(std::string s) { // champion bios and abilities come with HTML-ish tags
    std::string o;
    bool tag = false;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '<') { tag = true; if (s.compare(i, 3, "<br") == 0) o += ' '; continue; }
        if (s[i] == '>') { tag = false; continue; }
        if (!tag) o += s[i];
    }
    std::string out;
    for (char c : o) if (!(c == ' ' && !out.empty() && out.back() == ' ')) out += c;
    return out;
}

static void championPage() {
    if (openMastery.is_null()) return;
    ImGui::OpenPopup("champ");
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::min(700.f, ds.x - 60), ds.y - 80), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(ds.x / 2, ds.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    bool keep = true;
    ImGui::PushStyleColor(ImGuiCol_PopupBg, U(T().bottom, 0.98f));
    if (ImGui::BeginPopupModal("champ", &keep, ImGuiWindowFlags_NoTitleBar)) {
        const json& m = openMastery;
        int id = (int)num(m, "championId");
        const json* c = champDetails(id);
        std::string name = champName(id);
        // hero: full splash art, the name large over it, and mastery as a ring
        float w = ImGui::GetContentRegionAvail().x, hh = 330;
        ImVec2 o = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float in = intro(0, 0.9f);
        dl->AddRectFilled(o, ImVec2(o.x + w, o.y + hh), U(P(0.55f)), 12);
        artFill(dl, champArt(id, "uncenteredSplashPath"), o, ImVec2(o.x + w, o.y + hh), 0.95f * in, 12);
        dl->AddRectFilledMultiColor(ImVec2(o.x, o.y + hh * 0.35f), ImVec2(o.x + w, o.y + hh), 0, 0, U(T().bottom), U(T().bottom));
        dl->AddRectFilledMultiColor(o, ImVec2(o.x + w * 0.5f, o.y + hh), U(T().bottom, 0.55f), 0, 0, U(T().bottom, 0.55f));
        dl->AddRect(o, ImVec2(o.x + w, o.y + hh), U(T().accent, 0.55f), 12, 0, 1.5f);
        dl->AddLine(ImVec2(o.x + 24, o.y + hh - 2), ImVec2(o.x + 24 + (w - 48) * in, o.y + hh - 2), U(T().accent), 3); // accent sweep
        if (ImTextureID t = image(champIcon(id))) dl->AddImageRounded(t, ImVec2(o.x + 24, o.y + hh - 112), ImVec2(o.x + 88, o.y + hh - 48), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 32);
        dl->AddCircle(ImVec2(o.x + 56, o.y + hh - 80), 33, U(T().accent), 0, 2);
        dl->AddText(fHuge, 50, ImVec2(o.x + 104 + (1 - in) * 30, o.y + hh - 122), U(TEXT, in), name.c_str());
        if (c) {
            std::string title = str(*c, "title");
            if (!title.empty()) title[0] = (char)toupper((unsigned char)title[0]);
            dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 106, o.y + hh - 62), U(T().accent, in), title.c_str());
        }
        { // mastery ring
            double since = num(m, "championPointsSinceLastLevel"), until = num(m, "championPointsUntilNextLevel");
            float frac = (since + until ? (float)(since / (since + until)) : 1.f) * in, R = 46;
            ImVec2 cc(o.x + w - 80, o.y + hh - 86);
            dl->AddCircleFilled(cc, R + 8, U(T().bottom, 0.75f));
            dl->PathArcTo(cc, R, 0, 6.2832f, 64);
            dl->PathStroke(U(TEXT, 0.15f), ImDrawFlags_None, 7.f);
            dl->PathArcTo(cc, R, -1.5708f, -1.5708f + 6.2832f * frac, 64);
            dl->PathStroke(U(T().accent), ImDrawFlags_None, 7.f);
            std::string lv = "M" + std::to_string((int)num(m, "championLevel"));
            ImVec2 ls = fBig->CalcTextSizeA(30, FLT_MAX, 0, lv.c_str());
            dl->AddText(fBig, 30, ImVec2(cc.x - ls.x / 2, cc.y - ls.y / 2 - 6), U(TEXT), lv.c_str());
            std::string pts = compact(num(m, "championPoints")) + " pts";
            ImVec2 ps = ImGui::CalcTextSize(pts.c_str());
            dl->AddText(ImVec2(cc.x - ps.x / 2, cc.y + 12), U(MUTED), pts.c_str());
        }
        ImGui::Dummy(ImVec2(w, hh));
        ImGui::SetCursorScreenPos(ImVec2(o.x + w - 34, o.y + 8));
        if (ImGui::Button(" X ")) keep = false;
        ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + hh + 8));

        if (c) { // tags
            std::vector<std::string> tags;
            for (const json& r : arr(*c, "roles")) if (r.is_string()) tags.push_back(capWord(r.get<std::string>()));
            const json& ti = obj(*c, "tacticalInfo");
            std::string dt = str(ti, "damageType");
            if (dt == "kMagic") tags.push_back("Magic damage"); else if (dt == "kPhysical") tags.push_back("Physical damage"); else if (dt == "kMixed") tags.push_back("Mixed damage");
            int diff = (int)num(ti, "difficulty");
            if (diff >= 1 && diff <= 3) tags.push_back(diff == 1 ? "Low difficulty" : diff == 2 ? "Moderate difficulty" : "High difficulty");
            for (size_t i = 0; i < tags.size(); i++) {
                if (i) ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, U(T().accent, 0.15f));
                ImGui::SmallButton(tags[i].c_str());
                ImGui::PopStyleColor();
            }
        }
        { // your record on this champion as big number tiles (every saved game for you)
            const std::vector<Row>& pool = player.empty() && !season.empty() ? season : real;
            int n = 0, wn = 0; double K = 0, De = 0, A = 0, cs = 0, mins = 0, dmg = 0;
            for (const Row& r : pool) if (r.champ == id) n++, wn += r.win, K += r.k, De += r.de, A += r.a, cs += r.cs, mins += r.mins, dmg += r.dmg;
            ImGui::Spacing();
            if (n) {
                char kda[16], cpm[16], dpm[16];
                snprintf(kda, sizeof kda, "%.2f", (K + A) / std::max(De, 1.0));
                snprintf(cpm, sizeof cpm, "%.1f", cs / std::max(mins, 1.0));
                snprintf(dpm, sizeof dpm, "%s", fmtInt(dmg / std::max(mins, 1.0)).c_str());
                std::pair<std::string, const char*> tiles[] = {{std::to_string(n), "games"}, {std::to_string(pct(wn, n)) + "%", "win rate"}, {kda, "KDA"}, {cpm, "CS per minute"}, {dpm, "damage per minute"}};
                float gap = 8, tw = (ImGui::GetContentRegionAvail().x - gap * 4) / 5;
                ImVec2 t0 = ImGui::GetCursorScreenPos();
                for (int i = 0; i < 5; i++) {
                    ImVec2 p(t0.x + i * (tw + gap), t0.y);
                    dl->AddRectFilled(p, ImVec2(p.x + tw, p.y + 70), U(P(0.6f)), 10);
                    dl->AddRect(p, ImVec2(p.x + tw, p.y + 70), U(T().accent, 0.35f), 10);
                    ImVec4 col = i == 1 ? (wn * 2 >= n ? WIN : LOSS) : TEXT;
                    dl->AddText(fBig, 26, ImVec2(p.x + 12, p.y + 8), U(col), tiles[i].first.c_str());
                    dl->AddText(ImVec2(p.x + 12, p.y + 44), U(MUTED), tiles[i].second);
                }
                ImGui::Dummy(ImVec2(0, 74));
            } else muted("You have no saved games on %s yet.", name.c_str());
        }
        ImGui::Spacing();
        heading("Mastery");
        double until = num(m, "championPointsUntilNextLevel");
        kv("Points", fmtInt(num(m, "championPoints")) + (until ? "  ·  " + fmtInt(until) + " to level " + std::to_string((int)num(m, "championLevel") + 1) : ""));
        kv("Highest grade", str(m, "highestGrade", "-"));
        kv("Last played", num(m, "lastPlayTime") ? timeAgo(num(m, "lastPlayTime")) : "-");
        if (m.contains("championSeasonMilestone")) kv("Season milestone", std::to_string((int)num(m, "championSeasonMilestone")));
        const json& next = obj(m, "nextSeasonMilestone");
        std::string req;
        for (auto& [g, n] : obj(next, "requireGradeCounts").items()) req += (req.empty() ? "" : ", ") + std::to_string(n.is_number() ? n.get<int>() : 0) + "x " + g;
        if (!req.empty()) kv("Next milestone needs", req + (num(next, "totalGamesRequires") ? " in " + std::to_string((int)num(next, "totalGamesRequires")) + " games" : ""));

        ImGui::Spacing();
        heading(("Your games on " + name).c_str());
        std::vector<const Row*> mine; // the same games as the tiles above
        for (const Row& r : player.empty() && !season.empty() ? season : real) if (r.champ == id) mine.push_back(&r);
        if (mine.empty()) muted("No games on this champion yet.");
        else {
            int wins = 0; double K = 0, De = 0, A = 0, cs = 0, mins = 0;
            for (auto* r : mine) wins += r->win, K += r->k, De += r->de, A += r->a, cs += r->cs, mins += r->mins;
            char b[64];
            snprintf(b, sizeof b, "%zu games  ·  %d%% win rate  ·  %.2f KDA  ·  %.1f CS/min", mine.size(), pct(wins, (double)mine.size()), (K + A) / std::max(De, 1.0), cs / std::max(mins, 1.0));
            ImGui::TextUnformatted(b);
            for (size_t i = 0; i < mine.size() && i < 6; i++) {
                const Row* r = mine[i];
                textCol(r->win ? WIN : LOSS, r->win ? "Win " : "Loss");
                ImGui::SameLine();
                ImGui::Text("%d / %d / %d", r->k, r->de, r->a);
                ImGui::SameLine();
                muted("%s  ·  %s%s", r->queue.c_str(), r->when.c_str(), r->role.empty() ? "" : ("  ·  " + r->role).c_str());
            }
        }

        { // best augments on this champion among the players you've met (the mode it's played most in)
            const json* best = nullptr;
            int games = 0;
            std::string cid = std::to_string(id);
            for (auto& [mode, mm] : obj(metData, "modes").items())
                if (int n = (int)num(obj(mm, "champs"), cid.c_str()); n > games) games = n, best = &mm;
            if (best && games >= 5) {
                std::vector<std::tuple<double, int, int, int>> list; // win rate, id, picks, wins
                for (auto& [k, a] : obj(obj(*best, "byChamp"), cid.c_str()).items())
                    if (num(a, "n") >= 3) list.push_back({num(a, "w") / num(a, "n"), std::atoi(k.c_str()), (int)num(a, "n"), (int)num(a, "w")});
                std::sort(list.rbegin(), list.rend());
                ImGui::Spacing();
                heading(("Best augments on " + name).c_str(), fmtInt(games) + " games by players you've met  ·  taken 3+ times  ·  click one for details");
                for (size_t i = 0; i < list.size() && i < 6; i++) {
                    auto [rate, aid, n, wn] = list[i];
                    ImGui::PushID(aid);
                    augIcon(aid, 22);
                    ImGui::SameLine();
                    augLink(aid);
                    ImGui::SameLine();
                    muted("%d games  ·  picked by %d%%  ·", n, pct(n, games));
                    ImGui::SameLine();
                    textCol(wn * 2 >= n ? WIN : LOSS, std::to_string(pct(wn, n)) + "% win");
                    ImGui::PopID();
                }
                if (list.empty()) muted("Not enough games yet: augments show up once taken 3 times on this champion.");
            }
        }

        ImGui::Spacing();
        heading("About");
        if (!c) muted("Loading champion details...");
        else {
            const json& ps = obj(*c, "playstyleInfo");
            for (auto [k, l] : std::initializer_list<std::pair<const char*, const char*>>{{"damage", "Damage"}, {"durability", "Durability"}, {"crowdControl", "Crowd control"}, {"mobility", "Mobility"}, {"utility", "Utility"}}) {
                if (!ps.contains(k)) continue;
                ImGui::TextUnformatted(l);
                ImGui::SameLine(140);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
                bar((float)std::min(3.0, num(ps, k)) / 3, 220, 8, T().accent);
                ImGui::SameLine();
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 6);
                muted("%d/3", (int)num(ps, k));
            }
            std::string bio = plainText(str(*c, "shortBio"));
            if (!bio.empty()) { ImGui::PushTextWrapPos(0); muted("%s", bio.c_str()); ImGui::PopTextWrapPos(); }

            ImGui::Spacing();
            heading("Abilities");
            auto ability = [&](const json& a, const std::string& key) {
                imageBox(str(a, "abilityIconPath"), 44, 8);
                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::PushFont(fBold);
                textCol(T().accent, key);
                ImGui::SameLine();
                ImGui::TextUnformatted(str(a, "name").c_str());
                ImGui::PopFont();
                std::string d = plainText(str(a, "description", str(a, "dynamicDescription")));
                if (d.size() > 260) d = d.substr(0, d.rfind(' ', 257)) + "...";
                ImGui::PushTextWrapPos(0);
                muted("%s", d.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndGroup();
                ImGui::Spacing();
            };
            if (c->contains("passive")) ability((*c)["passive"], "P");
            for (const json& s : arr(*c, "spells")) { std::string k = str(s, "spellKey"); for (auto& ch : k) ch = (char)toupper((unsigned char)ch); ability(s, k); }
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) keep = false;
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    if (!keep) { openMastery = json(); ImGui::CloseCurrentPopup(); }
}

// ---------- live scout (champ select and in game) ----------

static void scoutSection() {
    static const std::map<std::string, const char*> LIVE = {{"ChampSelect", "Champ select"}, {"GameStart", "Loading screen"}, {"InProgress", "Live game"}, {"Reconnect", "Live game"}};
    std::string phase = str(scoutData, "phase");
    auto lp = LIVE.find(phase);
    if (lp == LIVE.end() || !scoutData.contains("teams") || !scoutData["teams"].is_array()) return;
    std::vector<json> teams;
    for (const json& t : scoutData["teams"]) if (t.is_array() && !t.empty()) teams.push_back(t);
    if (teams.empty()) return;
    if (beginPanel("scout", pageW, 0, rgb(0x3ddc84))) {
        heading(lp->second, phase == "ChampSelect" ? "your team  ·  the enemy team shows when the game loads" : "rank and last 10 games");
        float gap = ImGui::GetStyle().ItemSpacing.x, tw = (ImGui::GetContentRegionAvail().x - gap * (teams.size() - 1)) / teams.size();
        for (size_t ti = 0; ti < teams.size(); ti++) {
            if (ti) ImGui::SameLine();
            ImGui::BeginChild(("team" + std::to_string(ti)).c_str(), ImVec2(tw, 0), ImGuiChildFlags_AutoResizeY);
            textCol(ti ? LOSS : WIN, ti ? "Enemy team" : "Your team");
            for (const json& p : teams[ti]) {
                ImGui::PushID(&p);
                int champ = (int)num(p, "champion"), wins = (int)num(p, "wins"), losses = (int)num(p, "losses");
                std::string nm = str(p, "name"), rank = str(p, "rank");
                std::string who = nm.empty() ? (rank == "Hidden" ? "Hidden player" : "Player") : nm.substr(0, nm.find('#'));
                ImVec2 o = ImGui::GetCursorScreenPos();
                float w = ImGui::GetContentRegionAvail().x;
                if (truthy(p, "me")) ImGui::GetWindowDrawList()->AddRectFilled(o, ImVec2(o.x + w, o.y + 46), U(T().accent, 0.12f), 6);
                ImGui::GetWindowDrawList()->AddRectFilled(o, ImVec2(o.x + 3, o.y + 46), U(tierColor(str(p, "tier"))), 2);
                ImGui::SetCursorScreenPos(ImVec2(o.x + 8, o.y + 4));
                if (champ) imageBox(champIcon(champ), 38, 8); else ImGui::Dummy(ImVec2(38, 38));
                ImGui::SameLine();
                ImGui::BeginGroup();
                ImGui::PushFont(fBold); ImGui::TextUnformatted(who.c_str()); ImGui::PopFont();
                // played with before: from the games of yours the met scan has read
                if (const json* m = p.contains("met") && p["met"].is_object() ? &p["met"] : nullptr) {
                    int wi = (int)num(*m, "with"), ww = (int)num(*m, "withWins"), vs = (int)num(*m, "vs"), vw = (int)num(*m, "vsWins");
                    std::string tag;
                    if (wi) tag = "with you " + std::to_string(wi) + "x, won " + std::to_string(ww);
                    if (vs) tag += (tag.empty() ? "" : "  ·  ") + std::string("vs you ") + std::to_string(vs) + "x, you won " + std::to_string(vw);
                    if (!tag.empty()) {
                        ImGui::SameLine();
                        textCol(T().accent, tag);
                        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Games you've shared, from the ones the players-you've-met scan has read");
                    }
                }
                int on = (int)num(p, "onChamp");
                muted("%s", champ ? (champName(champ) + (on ? "  ·  " + std::to_string(on) + " of last 20 on it" : "")).c_str() : "Picking...");
                ImGui::EndGroup();
                ImGui::SameLine(w * 0.52f);
                if (!str(p, "tier").empty()) { // small emblem left of the rank
                    ImVec2 q = ImGui::GetCursorScreenPos();
                    rankEmblem(ImGui::GetWindowDrawList(), ImVec2(q.x + 12, q.y + 19), 15, str(p, "tier"), "", 0);
                    ImGui::Dummy(ImVec2(28, 0));
                    ImGui::SameLine();
                }
                ImGui::BeginGroup();
                textCol(tierColor(str(p, "tier")), rank);
                // The client reports 0 losses for everyone but you, so only your win rate can be shown.
                if (losses) muted("%d%% of %d ranked", pct(wins, wins + losses), wins + losses);
                else if (wins) muted("%d ranked wins", wins);
                ImGui::EndGroup();
                ImGui::SameLine(w * 0.78f);
                ImGui::BeginGroup();
                if (truthy(p, "noHistory")) muted("No recent games");
                else {
                    std::vector<bool> rec;
                    for (const json& x : arr(p, "recent")) rec.push_back(x.is_boolean() && x.get<bool>());
                    ImVec2 d = ImGui::GetCursorScreenPos();
                    for (size_t k = 0; k < rec.size(); k++) // oldest -> newest
                        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(d.x + 5 + k * 10, d.y + 8), 3.5f, U(rec[rec.size() - 1 - k] ? WIN : LOSS));
                    ImGui::Dummy(ImVec2(rec.size() * 10.f, 16));
                    muted("KDA %s", str(p, "kda").c_str());
                }
                ImGui::EndGroup();
                ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + 50));
                ImGui::Dummy(ImVec2(0, 0)); // the row ends here (ImGui needs an item to grow the panel)
                ImGui::PopID();
            }
            ImGui::EndChild();
        }
        // champ select helper: your record on the champion you're hovering or locked, and its best augments
        int mine = 0;
        for (const json& p : teams[0]) if (truthy(p, "me")) mine = (int)num(p, "champion");
        if (phase == "ChampSelect" && mine) {
            ImGui::Spacing();
            ImGui::Separator();
            imageBox(champIcon(mine), 30, 6);
            ImGui::SameLine();
            ImGui::BeginGroup();
            ImGui::PushFont(fBold); ImGui::TextUnformatted(("You on " + champName(mine)).c_str()); ImGui::PopFont();
            int n = 0, w = 0; double K = 0, De = 0, A = 0;
            for (const Row& r : season.empty() ? real : season) if (r.champ == mine) n++, w += r.win, K += r.k, De += r.de, A += r.a;
            if (!n) muted("No saved games on this champion yet.");
            else {
                ImGui::Text("%d games  ·", n);
                ImGui::SameLine();
                textCol(w * 2 >= n ? WIN : LOSS, std::to_string(pct(w, n)) + "% win");
                ImGui::SameLine();
                muted("·  %.2f KDA", (K + A) / std::max(De, 1.0));
            }
            ImGui::EndGroup();
            // best augments on it among the players you've met, in the mode it's played most
            const json* best = nullptr;
            int games = 0;
            std::string cid = std::to_string(mine);
            for (auto& [mode, mm] : obj(metData, "modes").items())
                if (int g = (int)num(obj(mm, "champs"), cid.c_str()); g > games) games = g, best = &mm;
            std::vector<std::tuple<double, int, int>> list;
            if (best) for (auto& [k, a] : obj(obj(*best, "byChamp"), cid.c_str()).items())
                if (num(a, "n") >= 3) list.push_back({num(a, "w") / num(a, "n"), std::atoi(k.c_str()), (int)num(a, "n")});
            std::sort(list.rbegin(), list.rend());
            if (!list.empty()) {
                ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
                ImGui::BeginGroup();
                muted("Best augments for players you've met (%d games)", games);
                for (size_t i = 0; i < list.size() && i < 3; i++) {
                    auto [rate, aid, cn] = list[i];
                    if (i) ImGui::SameLine(0, 14);
                    ImGui::PushID(aid);
                    augIcon(aid, 20);
                    ImGui::SameLine(0, 4);
                    augLink(aid);
                    ImGui::SameLine(0, 4);
                    textCol(rate >= 0.5 ? WIN : LOSS, std::to_string((int)std::lround(rate * 100)) + "%");
                    ImGui::PopID();
                }
                ImGui::EndGroup();
            }
        }
    }
    endPanel();
}

// ---------- season (from the history LoL Stats saves) ----------

static std::string dateText(double ms, const char* fmt) {
    time_t t = (time_t)(ms / 1000);
    tm lt{};
    localtime_s(&lt, &t);
    char b[32];
    strftime(b, sizeof b, fmt, &lt);
    return b;
}

// Rank as one number so LP can be graphed across divisions: 100 per division, apex tiers continue from Master.
static const char* TIERS[] = {"IRON", "BRONZE", "SILVER", "GOLD", "PLATINUM", "EMERALD", "DIAMOND", "MASTER", "GRANDMASTER", "CHALLENGER"};
static int rankValue(const json& p) {
    std::string tier = str(p, "tier"), div = str(p, "div");
    int ti = 0;
    for (int i = 0; i < 10; i++) if (tier == TIERS[i]) ti = i;
    int lp = (int)num(p, "lp");
    if (ti >= 7) return 7 * 400 + lp;
    int di = div == "I" ? 3 : div == "II" ? 2 : div == "III" ? 1 : 0;
    return ti * 400 + di * 100 + lp;
}
static std::string rankName(int v) {
    if (v >= 2800) return "Master+";
    static const char* DIVS[] = {"IV", "III", "II", "I"};
    int ti = std::clamp(v / 400, 0, 6), di = std::clamp((v % 400) / 100, 0, 3);
    return capWord(TIERS[ti]) + " " + DIVS[di];
}

static void lpChart(float w, float h) {
    std::vector<const json*> pts;
    for (const json& p : lpHistory) if (str(p, "queue") == "RANKED_SOLO_5x5") pts.push_back(&p);
    if (pts.size() < 2) { // no graph yet: show where you stand instead of an empty box
        const json* q = nullptr;
        for (const json& x : arr(obj(D, "ranked"), "queues")) if (str(x, "queueType") == "RANKED_SOLO_5x5") q = &x;
        std::string tier = q ? str(*q, "tier") : "", div = q ? str(*q, "division") : "";
        bool ranked = !tier.empty() && tier != "NONE";
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 o = ImGui::GetCursorScreenPos();
        rankEmblem(dl, ImVec2(o.x + 46, o.y + 50), 42, ranked ? tier : "", div, intro(0.3f));
        ImGui::SetCursorScreenPos(ImVec2(o.x + 108, o.y + 6));
        ImGui::BeginGroup();
        if (!ranked) {
            ImGui::PushFont(fBig); textCol(MUTED, "Unranked"); ImGui::PopFont();
            muted("Play Solo/Duo to get a rank; the graph starts with your first one.");
        } else {
            int lp = (int)num(*q, "leaguePoints"), wins = (int)num(*q, "wins"), losses = (int)num(*q, "losses");
            bool apex = tier == "MASTER" || tier == "GRANDMASTER" || tier == "CHALLENGER";
            ImGui::PushFont(fBig);
            textCol(tierColor(tier), capWord(tier) + (apex ? "" : " " + div) + "  ·  " + std::to_string(lp) + " LP");
            ImGui::PopFont();
            if (!apex) {
                static const char* TIERS[] = {"IRON", "BRONZE", "SILVER", "GOLD", "PLATINUM", "EMERALD", "DIAMOND", "MASTER"};
                std::string next = div == "I" ? "" : div == "II" ? "I" : div == "III" ? "II" : "III";
                std::string nextName = capWord(tier) + " " + next;
                if (next.empty()) for (int i = 0; i < 7; i++) if (tier == TIERS[i]) nextName = capWord(TIERS[i + 1]) + (i + 1 < 7 ? " IV" : "");
                bar(std::min(lp, 100) / 100.f * intro(0.4f), std::min(ImGui::GetContentRegionAvail().x, w - 120), 10, tierColor(tier));
                muted("%d LP to %s", std::max(0, 100 - lp), nextName.c_str());
            }
            muted("%dW %dL  ·  %d%% win rate this season", wins, losses, pct(wins, wins + losses));
        }
        ImGui::EndGroup();
        ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + 108));
        // your last ranked Solo/Duo games as win/loss squares
        std::vector<const Row*> rk;
        for (const Row& r : season.empty() ? real : season) if ((int)num(r.g, "queueId") == 420 && rk.size() < 20) rk.push_back(&r);
        if (!rk.empty()) {
            muted("Last %d Solo/Duo games", (int)rk.size());
            ImVec2 p = ImGui::GetCursorScreenPos();
            for (size_t i = 0; i < rk.size(); i++) { // oldest -> newest
                const Row* r = rk[rk.size() - 1 - i];
                dl->AddRectFilled(ImVec2(p.x + i * 18, p.y), ImVec2(p.x + i * 18 + 14, p.y + 20), U(r->win ? WIN : LOSS, intro(0.4f + i * 0.03f)), 3);
            }
            ImGui::Dummy(ImVec2(rk.size() * 18.f, 22));
        }
        muted("The LP graph appears once your rank has changed while LoL Stats was running.");
        return;
    }
    std::vector<int> v;
    for (auto* p : pts) v.push_back(rankValue(*p));
    int lo = *std::min_element(v.begin(), v.end()), hi = *std::max_element(v.begin(), v.end());
    lo = (lo / 100) * 100, hi = (hi / 100 + 1) * 100; // whole divisions
    ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("lp", ImVec2(w, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float left = 86, pad = 6;
    auto X = [&](size_t i) { return o.x + left + i / float(v.size() - 1) * (w - left - pad); };
    auto Y = [&](int x) { return o.y + h - pad - (x - lo) / float(hi - lo) * (h - 2 * pad); };
    for (int d = lo; d <= hi; d += 100) { // division lines with names
        dl->AddLine(ImVec2(o.x + left, Y(d)), ImVec2(o.x + w, Y(d)), IM_COL32(255, 255, 255, 18));
        if (d < hi) dl->AddText(ImVec2(o.x, Y(d) - 18), U(MUTED), rankName(d).c_str());
    }
    std::vector<ImVec2> line;
    for (size_t i = 0; i < v.size(); i++) line.emplace_back(X(i), Y(v[i]));
    float reveal = intro(0.3f, 1.3f);
    dl->PushClipRect(o, ImVec2(o.x + left + (w - left) * reveal, o.y + h), true);
    for (size_t i = 0; i + 1 < line.size(); i++)
        dl->AddQuadFilled(line[i], line[i + 1], ImVec2(line[i + 1].x, o.y + h - pad), ImVec2(line[i].x, o.y + h - pad), U(T().accent, 0.10f));
    dl->AddPolyline(line.data(), (int)line.size(), U(T().accent), 0, 2.5f);
    dl->PopClipRect();
    if (ImGui::IsItemHovered()) {
        size_t b = 0;
        float mx = ImGui::GetIO().MousePos.x;
        for (size_t i = 1; i < line.size(); i++) if (fabsf(line[i].x - mx) < fabsf(line[b].x - mx)) b = i;
        dl->AddCircleFilled(line[b], 5, U(TEXT));
        const json& p = *pts[b];
        ImGui::SetTooltip("%s %s  %d LP\n%dW %dL  ·  %s", capWord(str(p, "tier")).c_str(), str(p, "div").c_str(), (int)num(p, "lp"), (int)num(p, "wins"),
                          (int)num(p, "losses"), dateText(num(p, "t"), "%b %d, %H:%M").c_str());
    }
}

static void openStory();
static void seasonSection() {
    int n = (int)season.size(), wins = 0;
    for (const Row& r : season) wins += r.win;
    heading("Season", std::to_string(n) + " games saved since " + dateText(season.back().created, "%b %d") + "  ·  " + std::to_string(pct(wins, n)) + "% win rate");
    ImGui::SameLine(0, 18);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 6);
    if (button("Season wrapped", true)) openStory();
    if (n <= (int)rows.size())
        muted("The client only lists your last %d games, so LoL Stats saves every game it sees: this section grows as you play.", (int)rows.size());
    float gap = ImGui::GetStyle().ItemSpacing.x, lw = pageW * 0.42f;

    if (beginPanel("lpgraph", lw, 260)) {
        heading("Solo/Duo LP");
        lpChart(ImGui::GetContentRegionAvail().x, 190);
    }
    endPanel();
    ImGui::SameLine();

    struct C { int id = 0, n = 0, w = 0; double k = 0, d = 0, a = 0, cs = 0, dmg = 0, mins = 0; };
    std::map<int, C> by;
    for (const Row& r : season) { C& c = by[r.champ]; c.id = r.champ, c.n++, c.w += r.win, c.k += r.k, c.d += r.de, c.a += r.a, c.cs += r.cs, c.dmg += r.dmg, c.mins += r.mins; }
    std::vector<C> champsList;
    for (auto& [_, c] : by) champsList.push_back(c);
    std::sort(champsList.begin(), champsList.end(), [](const C& a, const C& b) { return a.n != b.n ? a.n > b.n : a.w > b.w; });
    if (champsList.size() > 6) champsList.resize(6);
    if (beginPanel("seasonchamps", pageW - lw - gap, 260)) {
        heading("Champions this season");
        if (ImGui::BeginTable("sc", 6, ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("Champion", ImGuiTableColumnFlags_WidthStretch);
            for (const char* c : {"Games", "Win rate", "KDA", "CS/min", "Dmg/min"}) ImGui::TableSetupColumn(c);
            ImGui::TableHeadersRow();
            for (const C& c : champsList) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                imageBox(champIcon(c.id), 24, 12);
                ImGui::SameLine();
                ImGui::TextUnformatted(champName(c.id).c_str());
                ImGui::TableNextColumn(); ImGui::Text("%d", c.n);
                ImGui::TableNextColumn(); textCol(c.w * 2 >= c.n ? WIN : LOSS, std::to_string(pct(c.w, c.n)) + "%");
                ImGui::TableNextColumn(); ImGui::Text("%.2f", (c.k + c.a) / std::max(c.d, 1.0));
                ImGui::TableNextColumn(); ImGui::Text("%.1f", c.cs / std::max(c.mins, 1.0));
                ImGui::TableNextColumn(); ImGui::TextUnformatted(fmtInt(c.dmg / std::max(c.mins, 1.0)).c_str());
            }
            ImGui::EndTable();
        }
    }
    endPanel();

    // by month: wins and losses side by side
    std::map<std::string, std::pair<int, int>> months; // "2026-11" -> wins, losses
    for (const Row& r : season) { auto& m = months[dateText(r.created, "%Y-%m")]; (r.win ? m.first : m.second)++; }
    if (beginPanel("months", lw)) {
        heading("By month");
        int shownM = 0, most = 1;
        for (auto& [_, wl] : months) most = std::max(most, wl.first + wl.second);
        for (auto it = months.rbegin(); it != months.rend() && shownM < 6; ++it, ++shownM) {
            auto [w, l] = it->second;
            tm t{};
            t.tm_year = atoi(it->first.substr(0, 4).c_str()) - 1900, t.tm_mon = atoi(it->first.substr(5, 2).c_str()) - 1, t.tm_mday = 1;
            char lbl[16];
            strftime(lbl, sizeof lbl, "%b %Y", &t);
            ImGui::TextUnformatted(lbl);
            ImGui::SameLine(90);
            ImVec2 p = ImGui::GetCursorScreenPos();
            float full = ImGui::GetContentRegionAvail().x - 120, e = intro(0.4f);
            float ww = full * w / most * e, lw2 = full * l / most * e;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(ImVec2(p.x, p.y + 5), ImVec2(p.x + ww, p.y + 15), U(WIN), 3);
            dl->AddRectFilled(ImVec2(p.x + ww + 2, p.y + 5), ImVec2(p.x + ww + 2 + lw2, p.y + 15), U(LOSS), 3);
            ImGui::Dummy(ImVec2(full, 18));
            ImGui::SameLine();
            muted("%dW %dL  %d%%", w, l, pct(w, w + l));
        }
    }
    endPanel();
    ImGui::SameLine();

    std::map<std::string, std::pair<int, int>> roles;
    for (const Row& r : season) if (!r.role.empty()) { auto& x = roles[r.role]; x.first += r.win, x.second++; }
    if (beginPanel("roleswr", pageW - lw - gap)) {
        heading("Win rate by role");
        if (roles.empty()) muted("Roles show for Summoner's Rift games.");
        for (auto& [role, x] : roles) {
            ImGui::TextUnformatted(role.c_str());
            ImGui::SameLine(110);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6);
            bar(x.first / (float)x.second * intro(0.4f), ImGui::GetContentRegionAvail().x - 150, 8, x.first * 2 >= x.second ? WIN : LOSS);
            ImGui::SameLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 6);
            muted("%d%%  ·  %d games", pct(x.first, x.second), x.second);
        }
    }
    endPanel();
}

// ---------- trophies: badges unlocked by your saved games ----------

struct Tally { // running totals while walking your games oldest to newest; every number only ever goes up
    int games = 0, wins = 0, aram = 0, mayhem = 0, streak = 0, bestStreak = 0, losing = 0, bounce = 0, penta = 0, quadra = 0, triple = 0;
    int kills = 0, assists = 0, flawless = 0, arena = 0, night = 0, dayGames = 0, mostInDay = 0, champMost = 0, quick = 0, long_ = 0;
    double kda = 0, dmg = 0, gold = 0, taken = 0, heal = 0, csm = 0, hours = 0;
    std::string day;
    std::map<int, int> champs;
    std::set<std::string> roles;
    void add(const Row& r) {
        games++, wins += r.win, hours += r.mins / 60;
        std::string mode = str(r.g, "gameMode");
        aram += mode == "ARAM" || mode == "KIWI", mayhem += mode == "KIWI";
        if (r.win && losing >= 5) bounce = 1;
        streak = r.win ? streak + 1 : 0, losing = r.win ? 0 : losing + 1, bestStreak = std::max(bestStreak, streak);
        penta += (int)num(r.st, "pentaKills"), quadra += (int)num(r.st, "quadraKills"), triple += (int)num(r.st, "tripleKills");
        kills = std::max(kills, r.k), assists = std::max(assists, r.a);
        if (r.mins >= 10) {
            if (r.win && !r.de) flawless = 1;
            kda = std::max(kda, r.kda()), csm = std::max(csm, r.cs / r.mins);
        }
        if (r.win && r.mins >= 5 && r.mins < 13) quick = 1;
        if (r.mins >= 45) long_ = 1;
        dmg = std::max(dmg, r.dmg), gold = std::max(gold, r.gold), taken = std::max(taken, num(r.st, "totalDamageTaken")), heal = std::max(heal, num(r.st, "totalHeal"));
        arena += num(r.st, "subteamPlacement") == 1;
        int hour = atoi(dateText(r.created, "%H").c_str());
        night += hour >= 2 && hour < 5;
        std::string d = dateText(r.created - 5 * 3600000.0, "%Y-%m-%d"); // a gaming day runs from 5 AM
        dayGames = d == day ? dayGames + 1 : 1, day = d, mostInDay = std::max(mostInDay, dayGames);
        champMost = std::max(champMost, ++champs[r.champ]);
        if (!r.role.empty()) roles.insert(r.role);
    }
};

struct TrophyDef { const char *id, *name, *how, *glyph; int tier; double goal; double (*value)(const Tally&); }; // tier: 0 bronze, 1 silver, 2 gold, 3 prismatic
static const TrophyDef TROPHIES[] = {
    {"penta", "Ace of Aces", "Get a pentakill", "\U0001F451", 3, 1, [](const Tally& t) { return (double)t.penta; }},
    {"streak10", "Unstoppable", "Win 10 games in a row", "\U0001F525", 3, 10, [](const Tally& t) { return (double)t.bestStreak; }},
    {"games1000", "Lifer", "Play 1,000 saved games", "\U0001F30B", 3, 1000, [](const Tally& t) { return (double)t.games; }},
    {"kills40", "Reaper", "40 kills in one game", "\U0001F480", 3, 40, [](const Tally& t) { return (double)t.kills; }},
    {"champs75", "Master of Many", "Play 75 different champions", "\U0001F308", 3, 75, [](const Tally& t) { return (double)t.champs.size(); }},
    {"hours100", "Hundred Hours", "Play for 100 hours", "\u231B", 3, 100, [](const Tally& t) { return t.hours; }},
    {"arena1", "Last Ones Standing", "Finish first in Arena", "\u2694", 2, 1, [](const Tally& t) { return (double)t.arena; }},
    {"flawless", "Untouchable", "Win a 10+ minute game without dying", "\U0001F6E1", 2, 1, [](const Tally& t) { return (double)t.flawless; }},
    {"quadra", "One Short", "Get a quadra kill", "\u26A1", 2, 1, [](const Tally& t) { return (double)t.quadra; }},
    {"kills20", "Carry", "20 kills in one game", "\U0001F3AF", 2, 20, [](const Tally& t) { return (double)t.kills; }},
    {"kda15", "Surgeon", "A 15 KDA in a 10+ minute game", "\U0001F48E", 2, 15, [](const Tally& t) { return t.kda; }},
    {"dmg60", "Wrecking Ball", "60,000 damage to champions in one game", "\U0001F4A5", 2, 60000, [](const Tally& t) { return t.dmg; }},
    {"games500", "Veteran", "Play 500 saved games", "\U0001F3C5", 2, 500, [](const Tally& t) { return (double)t.games; }},
    {"mayhem250", "Mayhem Maniac", "Play 250 ARAM: Mayhem games", "\U0001F3AA", 2, 250, [](const Tally& t) { return (double)t.mayhem; }},
    {"main25", "One Trick", "25 games on one champion", "\U0001F984", 2, 25, [](const Tally& t) { return (double)t.champMost; }},
    {"bounce", "Bounce Back", "Win right after 5 losses in a row", "\U0001F340", 1, 1, [](const Tally& t) { return (double)t.bounce; }},
    {"streak5", "On Fire", "Win 5 games in a row", "\U0001F525", 1, 5, [](const Tally& t) { return (double)t.bestStreak; }},
    {"assist35", "Best Friend", "35 assists in one game", "\u2764", 1, 35, [](const Tally& t) { return (double)t.assists; }},
    {"tank100", "Brick Wall", "Take 100,000 damage in one game", "\U0001F9F1", 1, 100000, [](const Tally& t) { return t.taken; }},
    {"heal30", "Fountain", "Heal 30,000 in one game", "\U0001F4A7", 1, 30000, [](const Tally& t) { return t.heal; }},
    {"gold20", "Big Spender", "Earn 20,000 gold in one game", "\U0001F4B0", 1, 20000, [](const Tally& t) { return t.gold; }},
    {"cs8", "Harvester", "8 CS per minute in a 10+ minute game", "\U0001F33E", 1, 8, [](const Tally& t) { return t.csm; }},
    {"aram100", "Bridge Troll", "Play 100 ARAM or Mayhem games", "\u2744", 1, 100, [](const Tally& t) { return (double)t.aram; }},
    {"roles", "Anywhere, Anytime", "Play every role on Summoner's Rift", "\U0001F9ED", 1, 5, [](const Tally& t) { return (double)t.roles.size(); }},
    {"champs25", "Explorer", "Play 25 different champions", "\U0001F5FA", 1, 25, [](const Tally& t) { return (double)t.champs.size(); }},
    {"day10", "Marathon", "Play 10 games in one day", "\U0001F3C3", 1, 10, [](const Tally& t) { return (double)t.mostInDay; }},
    {"triple", "Hat Trick", "Get a triple kill", "\U0001F3A9", 0, 1, [](const Tally& t) { return (double)t.triple; }},
    {"night", "Night Owl", "Start a game between 2 and 5 AM", "\U0001F319", 0, 1, [](const Tally& t) { return (double)t.night; }},
    {"quick", "Speedrun", "Win in under 13 minutes", "\u23F1", 0, 1, [](const Tally& t) { return (double)t.quick; }},
    {"long", "Never Surrender", "Play a 45 minute game", "\U0001F422", 0, 1, [](const Tally& t) { return (double)t.long_; }},
};
static const int TROPHY_N = IM_ARRAYSIZE(TROPHIES);
struct Trophy { double value = 0, at = 0; bool got() const { return at > 0; } }; // at = when it was unlocked, unix ms
static Trophy trophies[TROPHY_N];
static int trophyCount = 0;

static void buildTrophies() {
    for (Trophy& t : trophies) t = {};
    trophyCount = 0;
    Tally tally;
    for (size_t g = season.size(); g-- > 0;) { // oldest first
        tally.add(season[g]);
        for (int i = 0; i < TROPHY_N; i++) {
            if (trophies[i].got()) continue;
            trophies[i].value = TROPHIES[i].value(tally);
            if (trophies[i].value >= TROPHIES[i].goal) trophies[i].at = season[g].created, trophyCount++;
        }
    }
}

// Celebrates trophies that weren't there last time. The first time, everything you already have is just noted.
static void checkTrophies() {
    std::string me = str(obj(D, "summoner"), "puuid");
    if (me.empty() || season.empty()) return;
    const json& all = obj(prefs, "trophies");
    const json& had = arr(all, me.c_str());
    bool first = !all.contains(me);
    std::vector<int> fresh;
    for (int i = 0; i < TROPHY_N; i++)
        if (trophies[i].got() && std::find(had.begin(), had.end(), json(TROPHIES[i].id)) == had.end()) fresh.push_back(i);
    if (fresh.empty() && !first) return;
    json now = had.is_array() ? had : json::array();
    for (int i : fresh) now.push_back(TROPHIES[i].id);
    if (!prefs["trophies"].is_object()) prefs["trophies"] = json::object();
    prefs["trophies"][me] = now;
    savePrefs();
    if (first) return;
    if (fresh.size() > 3) celebrate(std::to_string(fresh.size()) + " trophies unlocked!", true);
    else for (int i : fresh) celebrate(std::string("Trophy unlocked:  ") + TROPHIES[i].name, true);
}

static const ImVec4 METAL[4][3] = { // light, mid, dark for bronze, silver, gold and prismatic
    {rgb(0xf0b98a), rgb(0xa9683c), rgb(0x4a2815)}, {rgb(0xf4f8fc), rgb(0x9fb0bf), rgb(0x3f4b58)},
    {rgb(0xfff0b8), rgb(0xd9a441), rgb(0x6a4310)}, {rgb(0xf3dcff), rgb(0xb07cff), rgb(0x3c1f7a)}};

static void gradCircle(ImDrawList* dl, ImVec2 c, float r, ImVec4 top, ImVec4 bottom) { // smooth vertical shading
    int v0 = dl->VtxBuffer.Size;
    dl->AddCircleFilled(c, r, IM_COL32_WHITE, 64);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), U(top), U(bottom));
}

static void medal(ImDrawList* dl, ImVec2 c, float R, int tier, const char* glyph, bool got, float frac, float alpha = 1) {
    const ImVec4* m = METAL[tier];
    ImVec4 grey[3] = {rgb(0x4b5563), rgb(0x2b333f), rgb(0x12171f)};
    const ImVec4* k = got ? m : grey;
    auto f = [&](ImVec4 v, float a = 1) { v.w = a * alpha; return v; };
    float t = reduceMotion() ? 0 : (float)now();
    if (got) {
        for (int i = 6; i >= 1; i--) dl->AddCircleFilled(c, R * (1 + i * 0.09f), U(f(m[1], 0.045f)), 48);
        for (int i = 0; i < 12; i++) { // slow rays behind the medal
            float a = i * 0.5236f + t * 0.12f, w = 0.10f, L = R * (i % 2 ? 1.42f : 1.28f);
            dl->AddTriangleFilled(ImVec2(c.x + cosf(a - w) * R * 0.9f, c.y + sinf(a - w) * R * 0.9f), ImVec2(c.x + cosf(a + w) * R * 0.9f, c.y + sinf(a + w) * R * 0.9f),
                                  ImVec2(c.x + cosf(a) * L, c.y + sinf(a) * L), U(f(m[1], 0.20f)));
        }
    }
    dl->AddCircleFilled(ImVec2(c.x, c.y + R * 0.07f), R * 1.02f, U(ImVec4(0, 0, 0, 0.45f * alpha)), 64);
    for (int i = 0; i < 24; i++) { // a notched rim, like a coin's edge
        float a = i * 0.2618f;
        dl->AddCircleFilled(ImVec2(c.x + cosf(a) * R * 0.95f, c.y + sinf(a) * R * 0.95f), R * 0.085f, U(f(sinf(a) < 0 ? k[0] : k[1])), 10);
    }
    gradCircle(dl, c, R * 0.95f, f(k[0]), f(k[2]));
    gradCircle(dl, c, R * 0.86f, f(k[2]), f(k[1]));
    gradCircle(dl, c, R * 0.76f, f(ImVec4(k[2].x * 0.55f, k[2].y * 0.55f, k[2].z * 0.55f, 1)), f(ImVec4(k[2].x * 0.95f, k[2].y * 0.95f, k[2].z * 0.95f, 1)));
    if (got) gradCircle(dl, ImVec2(c.x, c.y + R * 0.16f), R * 0.56f, f(m[1], 0.0f), f(m[1], 0.30f));
    float fs = R * 0.92f;
    ImVec2 ts = fBig->CalcTextSizeA(fs, FLT_MAX, 0, glyph), p(c.x - ts.x / 2, c.y - ts.y / 2);
    dl->AddText(fBig, fs, ImVec2(p.x, p.y + R * 0.05f), U(ImVec4(0, 0, 0, 0.6f * alpha)), glyph);
    int v0 = dl->VtxBuffer.Size;
    dl->AddText(fBig, fs, p, U(f(ImVec4(1, 1, 1, 1), got ? 1 : 0.55f)), glyph);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, ImVec2(p.x, p.y + ts.y * 0.15f), ImVec2(p.x, p.y + ts.y * 0.85f), U(got ? m[0] : grey[0]), U(got ? m[1] : grey[0]));
    dl->PathArcTo(c, R * 0.81f, 3.6f, 5.4f, 32); // light catching the upper left
    dl->PathStroke(U(f(ImVec4(1, 1, 1, 1), got ? 0.55f : 0.12f)), 0, R * 0.035f);
    if (got && !reduceMotion()) { // one small glint wandering around the rim
        float ph = fmodf(t * 0.25f + c.x * 0.013f + c.y * 0.007f, 1.f), a = -2.4f + ph * 1.6f, s = sinf(ph * 3.1416f) * R * 0.26f;
        ImVec2 g(c.x + cosf(a) * R * 0.88f, c.y + sinf(a) * R * 0.88f);
        for (int ax = 0; ax < 2; ax++) {
            ImVec2 d = ax ? ImVec2(0, s) : ImVec2(s, 0), n = ax ? ImVec2(s * 0.12f, 0) : ImVec2(0, s * 0.12f);
            dl->AddQuadFilled(ImVec2(g.x - d.x, g.y - d.y), ImVec2(g.x + n.x, g.y + n.y), ImVec2(g.x + d.x, g.y + d.y), ImVec2(g.x - n.x, g.y - n.y), U(ImVec4(1, 1, 1, 0.9f * alpha)));
        }
    }
    if (!got && frac > 0) { // how far along you are
        dl->PathArcTo(c, R * 1.06f, -1.5708f, -1.5708f + 6.2832f * std::min(frac, 1.f), 48);
        dl->PathStroke(U(f(T().accent, 0.95f)), 0, std::max(2.f, R * 0.07f));
    }
}

static std::string trophyProgress(int i) {
    double v = std::min(trophies[i].value, TROPHIES[i].goal), g = TROPHIES[i].goal;
    if (g == 1) return "Not yet";
    char b[48];
    if (g < 20 && v != std::floor(v)) { snprintf(b, sizeof b, "%.1f / %.0f", v, g); return b; }
    return fmtInt(std::floor(v)) + " / " + fmtInt(g);
}

static void trophySection() {
    std::vector<int> order(TROPHY_N);
    for (int i = 0; i < TROPHY_N; i++) order[i] = i;
    auto frac = [](int i) { return trophies[i].value / TROPHIES[i].goal; };
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { // unlocked first, best metal first; then whatever is closest
        if (trophies[a].got() != trophies[b].got()) return trophies[a].got();
        return trophies[a].got() ? TROPHIES[a].tier > TROPHIES[b].tier : frac(a) > frac(b);
    });
    std::string sub = std::to_string(trophyCount) + " of " + std::to_string(TROPHY_N) + " unlocked";
    if (trophyCount < TROPHY_N && frac(order[trophyCount]) > 0) sub += std::string("  ·  next: ") + TROPHIES[order[trophyCount]].name + ", " + trophyProgress(order[trophyCount]);
    heading("Trophies", sub);
    if (beginPanel("trophies", pageW)) {
        float w = ImGui::GetContentRegionAvail().x, u = ImGui::GetFontSize() / 17.f;
        int cols = std::clamp((int)(w / (132 * u)), 3, 10);
        float cw = w / cols, ch = 142 * u, R = 36 * u;
        ImVec2 o = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        int lines = (TROPHY_N + cols - 1) / cols;
        for (int s = 0; s < lines; s++) { // glass shelves under each row
            float y = o.y + s * ch + 90 * u;
            ImU32 a = U(T().glow, 0.0f), b = U(T().glow, 0.20f), e = U(T().accent, 0), f = U(T().accent, 0.6f);
            dl->AddRectFilledMultiColor(ImVec2(o.x, y), ImVec2(o.x + w / 2, y + 7 * u), a, b, b, a);
            dl->AddRectFilledMultiColor(ImVec2(o.x + w / 2, y), ImVec2(o.x + w, y + 7 * u), b, a, a, b);
            dl->AddRectFilledMultiColor(ImVec2(o.x, y), ImVec2(o.x + w / 2, y + 1.5f), e, f, f, e);
            dl->AddRectFilledMultiColor(ImVec2(o.x + w / 2, y), ImVec2(o.x + w, y + 1.5f), f, e, e, f);
        }
        for (int s = 0; s < TROPHY_N; s++) {
            int i = order[s];
            const TrophyDef& d = TROPHIES[i];
            const Trophy& t = trophies[i];
            ImVec2 p(o.x + (s % cols) * cw, o.y + (s / cols) * ch);
            ImGui::SetCursorScreenPos(p);
            ImGui::PushID(i);
            ImGui::InvisibleButton("t", ImVec2(cw, ch - 4));
            bool hov = ImGui::IsItemHovered();
            medal(dl, ImVec2(p.x + cw / 2, p.y + 46 * u), R * (hov ? 1.08f : 1.f), d.tier, d.glyph, t.got(), (float)frac(i), intro(0.02f * s, 0.6f));
            auto centre = [&](ImFont* f, float y, ImVec4 c, const std::string& x) { // shrinks to fit, so a long name never runs into its neighbour
                float fs = f->LegacySize, tw = f->CalcTextSizeA(fs, FLT_MAX, 0, x.c_str()).x;
                if (tw > cw - 8) fs *= (cw - 8) / tw, tw = cw - 8;
                dl->AddText(f, fs, ImVec2(p.x + (cw - tw) / 2, p.y + y), U(c), x.c_str());
            };
            centre(fBold, 99 * u, t.got() ? TEXT : MUTED, d.name);
            centre(fBody, 118 * u, t.got() ? METAL[d.tier][1] : MUTED, t.got() ? dateText(t.at, "%b %d, %Y") : trophyProgress(i));
            tip(d.name, std::string(d.how) + (t.got() ? "\nUnlocked " + dateText(t.at, "%B %d, %Y") : d.goal > 1 ? "\n" + trophyProgress(i) : ""));
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + lines * ch));
        ImGui::Dummy(ImVec2(w, 0));
    }
    endPanel();
}

// ---------- weekly challenges: three goals a week, set from your own recent games ----------

struct Challenge { std::string id, text; const char* glyph; double value = 0, goal = 1; bool done() const { return value >= goal; } };
static std::vector<Challenge> challenges; // empty until there are enough games to set goals from
static double challengeWeek = 0;          // when their week started, unix ms
struct AugRec { int n = 0, w = 0; double first = 0; };
static std::map<int, AugRec> mayhemAugs;  // every augment you've taken in ARAM: Mayhem

static double weekStartMs() { // Monday 5 AM, like the gaming day
    time_t t = time(nullptr);
    tm lt;
    localtime_s(&lt, &t);
    int back = (lt.tm_wday + 6) % 7;
    if (!back && lt.tm_hour < 5) back = 7;
    lt.tm_mday -= back, lt.tm_hour = 5, lt.tm_min = lt.tm_sec = 0, lt.tm_isdst = -1;
    return mktime(&lt) * 1000.0;
}

static void buildChallenges() {
    challenges.clear(), mayhemAugs.clear();
    double ws = challengeWeek = weekStartMs();
    std::vector<const Row*> base, week; // the 50 games before this week; this week's, newest first
    int recentWins = 0, mayhem = 0, newAugs = 0;
    for (size_t i = season.size(); i-- > 0;) { // oldest first
        const Row& r = season[i];
        if (str(r.g, "gameMode") != "KIWI") continue;
        std::set<int> once;
        for (int id : augIds(r.st)) {
            if (!once.insert(id).second) continue;
            AugRec& a = mayhemAugs[id];
            if (!a.n++) a.first = r.created, newAugs += r.created >= ws;
            a.w += r.win;
        }
    }
    for (const Row& r : season) {
        if (r.created >= ws) { week.push_back(&r); continue; }
        recentWins += r.win && r.created >= ws - 28 * 86400000.0;
        if (base.size() < 50) base.push_back(&r), mayhem += str(r.g, "gameMode") == "KIWI";
    }
    if (base.size() < 5) return;
    auto good = [&](double (*f)(const Row&)) { // what you reach in about one game in five
        std::vector<double> v;
        for (const Row* r : base) v.push_back(f(*r));
        std::sort(v.begin(), v.end());
        return v[v.size() * 4 / 5];
    };
    auto best = [&](double (*f)(const Row&)) {
        double m = 0;
        for (const Row* r : week) m = std::max(m, f(*r));
        return m;
    };
    int wins = 0, run = 0, streak = 0, baseRun = 0, baseStreak = 0;
    std::set<int> winChamps;
    for (size_t i = week.size(); i-- > 0;) {
        run = week[i]->win ? run + 1 : 0, streak = std::max(streak, run);
        if (week[i]->win) wins++, winChamps.insert(week[i]->champ);
    }
    for (const Row* r : base) baseRun = r->win ? baseRun + 1 : 0, baseStreak = std::max(baseStreak, baseRun);
    int winGoal = std::clamp((int)std::lround(recentWins / 4.0), 3, 7), variety = std::clamp(winGoal / 2 + 1, 2, 4), inRow = std::clamp(baseStreak, 2, 3);
    auto n = [](double v) { return fmtInt(v); };

    std::vector<Challenge> volume = {{"wins", "Win " + n(winGoal) + " games", "\U0001F3C6", (double)wins, (double)winGoal},
                                     {"variety", "Win with " + n(variety) + " different champions", "\U0001F308", (double)winChamps.size(), (double)variety},
                                     {"streak", "Win " + n(inRow) + " games in a row", "\U0001F525", (double)streak, (double)inRow}};
    auto dmg = [](const Row& r) { return r.dmg; };
    auto kills = [](const Row& r) { return (double)r.k; };
    auto assists = [](const Row& r) { return (double)r.a; };
    auto kda = [](const Row& r) { return r.mins >= 5 ? r.kda() : 0; };
    double dg = std::max(5000.0, std::round(good(dmg) / 1000) * 1000), kg = std::max(3.0, good(kills)), ag = std::max(3.0, good(assists)), kd = std::max(2.0, std::round(good(kda) * 2) / 2);
    char kt[48];
    snprintf(kt, sizeof kt, "Finish a game with a %.1f KDA", kd);
    std::vector<Challenge> skill = {{"dmg", "Deal " + n(dg) + " damage to champions in one game", "\U0001F4A5", best(dmg), dg},
                                    {"kills", "Get " + n(kg) + " kills in one game", "\U0001F3AF", best(kills), kg},
                                    {"assists", "Get " + n(ag) + " assists in one game", "\u2764", best(assists), ag},
                                    {"kda", kt, "\U0001F48E", best(kda), kd}};
    // the same three all week: the pick depends only on the week's date, the goals only on older games
    int w = (int)(ws / 604800000.0);
    size_t s = gx::h2(w, 2, 77) % skill.size();
    challenges = {volume[gx::h2(w, 1, 77) % volume.size()], skill[s]};
    if (mayhem * 3 >= (int)base.size()) challenges.push_back({"newaugs", "Take 3 augments you've never taken in Mayhem", "\U0001F4D6", (double)newAugs, 3});
    else challenges.push_back(skill[(s + 1) % skill.size()]);
}

// Celebrates a challenge the moment it's done. The first time LoL Stats runs with challenges, done ones are just noted.
static void checkChallenges() {
    std::string me = str(obj(D, "summoner"), "puuid");
    if (me.empty() || challenges.empty()) return;
    const json old = obj(obj(prefs, "challenges"), me.c_str());
    bool first = old.empty(), sameWeek = num(old, "week") == challengeWeek;
    json had = sameWeek ? arr(old, "done") : json::array();
    size_t before = had.size();
    for (const Challenge& c : challenges) {
        if (!c.done() || std::find(had.begin(), had.end(), json(c.id)) != had.end()) continue;
        had.push_back(c.id);
        if (!first) celebrate("Challenge done:  " + c.text, false);
    }
    if (sameWeek && had.size() == before) return;
    if (!first && had.size() > before && had.size() == challenges.size()) celebrate("All 3 weekly challenges done!", true);
    if (!prefs["challenges"].is_object()) prefs["challenges"] = json::object();
    prefs["challenges"][me] = json{{"week", challengeWeek}, {"done", had}};
    savePrefs();
}

static void challengeSection() {
    if (challengeWeek && challengeWeek != weekStartMs()) buildChallenges(); // a new week began while LoL Stats was open
    double left = challengeWeek + 7 * 86400000.0 - (double)time(nullptr) * 1000;
    int days = (int)(left / 86400000.0), hours = (int)(left / 3600000.0), done = 0;
    for (const Challenge& c : challenges) done += c.done();
    std::string until = days >= 1 ? std::to_string(days) + (days == 1 ? " day left" : " days left") : std::to_string(std::max(hours, 0)) + " hours left";
    heading("Weekly challenges", challenges.empty() ? "" : std::to_string(done) + " of 3 done  ·  " + until + "  ·  set from your own recent games");
    float u = ImGui::GetFontSize() / 17.f, gap = ImGui::GetStyle().ItemSpacing.x;
    if (challenges.empty()) {
        if (beginPanel("challenges", pageW)) muted("Play a few more games and your first challenges show up here.");
        endPanel();
        return;
    }
    bool stack = pageW < 900 * u;
    float w = stack ? pageW : std::floor((pageW - gap * 2) / 3), h = 104 * u;
    for (size_t i = 0; i < challenges.size(); i++) {
        const Challenge& c = challenges[i];
        if (i && !stack) ImGui::SameLine();
        if (beginPanel(("challenge" + std::to_string(i)).c_str(), w, h, c.done() ? T().accent : ImVec4(0, 0, 0, 0))) {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 o = ImGui::GetWindowPos();
            float frac = std::clamp((float)(c.value / c.goal), 0.f, 1.f), e = intro(0.15f * i, 0.8f);
            medal(dl, ImVec2(o.x + 52 * u, o.y + h / 2), 30 * u, 2, c.glyph, c.done(), frac * e);
            float x = 106 * u, tw = w - x - 18 * u;
            ImGui::SetCursorPos(ImVec2(x, 16 * u));
            ImGui::PushTextWrapPos(x + tw);
            ImGui::PushFont(fBold);
            ImGui::TextUnformatted(c.text.c_str());
            ImGui::PopFont();
            ImGui::PopTextWrapPos();
            ImGui::SetCursorPos(ImVec2(x, h - 40 * u));
            char p[64];
            if (c.id == "kda") snprintf(p, sizeof p, "%.1f / %.1f", std::floor(c.value * 10) / 10, c.goal);
            else snprintf(p, sizeof p, "%s / %s", fmtInt(std::floor(c.value)).c_str(), fmtInt(c.goal).c_str());
            std::string state = c.done() ? "Done!" : std::string(p) + (c.id == "wins" || c.id == "variety" || c.id == "newaugs" ? "" : "  best this week");
            textCol(c.done() ? T().accent : MUTED, state);
            ImGui::SetCursorPos(ImVec2(x, h - 16 * u));
            bar(frac * e, tw, 5 * u, T().accent);
        }
        endPanel();
    }
}

// ---------- when you win: win rate by time of day, weekday, and place in a session ----------

struct Tilt { const char* label; const char* say; int n = 0, w = 0; };
struct WinTimes { std::vector<Tilt> hours, days, nth, after; int n = 0, w = 0; };
static WinTimes winTimes() {
    WinTimes o;
    o.hours = {{"Morning", "in the morning"}, {"Afternoon", "in the afternoon"}, {"Evening", "in the evening"}, {"Night", "at night"}};
    o.days = {{"Sun", "on Sundays"}, {"Mon", "on Mondays"}, {"Tue", "on Tuesdays"}, {"Wed", "on Wednesdays"}, {"Thu", "on Thursdays"}, {"Fri", "on Fridays"}, {"Sat", "on Saturdays"}};
    o.nth = {{"1st game", "in your first game of a session"}, {"2nd", "in your second game"}, {"3rd", "in your third game"}, {"4th", "in your fourth game"}, {"5th or later", "from your fifth game on"}};
    o.after = {{"After a win", "right after a win"}, {"After a loss", "right after a loss"}, {"After 2+ losses", "after two or more losses in a row"}};
    auto put = [](Tilt& t, bool win) { t.n++, t.w += win; };
    double ended = 0;
    int nth = 0, losses = 0;
    bool lastWin = false;
    for (size_t i = season.size(); i-- > 0;) { // oldest first
        const Row& r = season[i];
        if (r.created - ended > 2 * 3600000.0) nth = 0, losses = 0; // two hours without a game starts a new session
        int h = atoi(dateText(r.created, "%H").c_str());
        put(o.hours[h >= 5 && h < 12 ? 0 : h >= 12 && h < 17 ? 1 : h >= 17 && h < 22 ? 2 : 3], r.win);
        put(o.days[atoi(dateText(r.created - 5 * 3600000.0, "%w").c_str())], r.win); // 1 AM still belongs to the evening before
        put(o.nth[std::min(nth, 4)], r.win);
        if (nth) put(o.after[lastWin ? 0 : losses >= 2 ? 2 : 1], r.win);
        nth++, lastWin = r.win, losses = r.win ? 0 : losses + 1, ended = r.created + r.mins * 60000;
        o.n++, o.w += r.win;
    }
    std::rotate(o.days.begin(), o.days.begin() + 1, o.days.end()); // Monday first
    return o;
}

static void whenYouWin() {
    WinTimes t = winTimes();
    double avg = t.w / (double)t.n;
    if (beginPanel("whenwin", pageW)) {
        heading("When you win", std::to_string(t.n) + " saved games  ·  the line marks your usual " + std::to_string(pct(t.w, t.n)) + "%  ·  faded: under 10 games");
        // Only call something out when luck is an unlikely explanation: with ~20 bars, some always look special.
        const Tilt* best = nullptr;
        double bz = 2.5;
        for (auto* g : {&t.hours, &t.days, &t.nth, &t.after})
            for (const Tilt& x : *g) {
                double z = x.n >= 15 && avg > 0 && avg < 1 ? (x.w / (double)x.n - avg) / std::sqrt(avg * (1 - avg) / x.n) : 0;
                if (fabs(z) > bz) bz = fabs(z), best = &x;
            }
        if (best) {
            int d = pct(best->w, best->n) - pct(t.w, t.n);
            textCol(d > 0 ? WIN : LOSS, "You win " + std::to_string(pct(best->w, best->n)) + "% " + best->say + ", " + std::to_string(abs(d)) + " points " + (d > 0 ? "above" : "below") + " your usual (" + std::to_string(best->n) + " games).");
        } else {
            muted("Nothing stands out yet: these differences are small enough to be luck.");
        }
        ImGui::Spacing();
        auto group = [&](const char* title, const std::vector<Tilt>& g) {
            ImGui::TableNextColumn();
            ImGui::PushFont(fBold); ImGui::TextUnformatted(title); ImGui::PopFont();
            for (const Tilt& x : g) {
                float w = ImGui::GetContentRegionAvail().x, lab = ImGui::CalcTextSize("After 2+ losses").x + 10, val = ImGui::CalcTextSize("100%  000").x + 8;
                ImVec2 p = ImGui::GetCursorScreenPos();
                ImDrawList* dl = ImGui::GetWindowDrawList();
                float H = ImGui::GetTextLineHeight(), a = x.n >= 10 ? 1.f : 0.4f, bx = p.x + lab, bw = std::max(20.f, w - lab - val), y = p.y + H / 2;
                float f = x.n ? x.w / (float)x.n : 0;
                dl->AddText(p, U(TEXT, 0.4f + 0.6f * a), x.label);
                dl->AddRectFilled(ImVec2(bx, y - 4), ImVec2(bx + bw, y + 4), IM_COL32(255, 255, 255, 22), 4);
                if (x.n && f > 0) dl->AddRectFilled(ImVec2(bx, y - 4), ImVec2(bx + std::max(8.f, bw * f * intro(0.3f)), y + 4), U(f >= avg ? WIN : LOSS, a), 4);
                dl->AddLine(ImVec2(bx + bw * (float)avg, y - 8), ImVec2(bx + bw * (float)avg, y + 8), U(T().accent, 0.9f), 1.5f);
                if (x.n) {
                    std::string s = std::to_string(pct(x.w, x.n)) + "%";
                    dl->AddText(ImVec2(bx + bw + 8, p.y), U(TEXT, a), s.c_str());
                    dl->AddText(ImVec2(bx + bw + 8 + ImGui::CalcTextSize("100% ").x, p.y), U(MUTED, a), std::to_string(x.n).c_str());
                } else dl->AddText(ImVec2(bx + bw + 8, p.y), U(MUTED, 0.6f), "-");
                ImGui::Dummy(ImVec2(w, H + 2));
                tip(std::string(x.label) + ": " + std::to_string(x.w) + " wins, " + std::to_string(x.n - x.w) + " losses");
            }
        };
        if (ImGui::BeginTable("ww", pageW > 1000 ? 4 : 2, ImGuiTableFlags_SizingStretchSame)) {
            group("Time of day", t.hours);
            group("Weekday", t.days);
            group("Game of the session", t.nth);
            group("The game before", t.after);
            ImGui::EndTable();
        }
    }
    endPanel();
}

// ---------- friends ----------

static void friendsPanel(float w) {
    if (!friendsData.is_array() || friendsData.empty()) return;
    std::vector<const json*> on;
    for (const json& f : friendsData) if (str(f, "status") != "offline") on.push_back(&f);
    if (beginPanel("friends", w)) {
        heading("Friends", std::to_string(on.size()) + " online  ·  click to view stats");
        if (on.empty()) muted("None of your friends are online right now.");
        for (size_t i = 0; i < on.size() && i < 12; i++) {
            const json& f = *on[i];
            std::string name = str(f, "name"), activity = str(f, "activity"), status = str(f, "status");
            ImGui::PushID((int)i);
            ImVec2 o = ImGui::GetCursorScreenPos();
            float rw = ImGui::GetContentRegionAvail().x;
            if (ImGui::InvisibleButton("f", ImVec2(rw, 40)) && name.find('#') != std::string::npos) lookup(name);
            bool hov = ImGui::IsItemHovered();
            tip("View " + name.substr(0, name.find('#')) + "'s stats", name);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (hov) dl->AddRectFilled(o, ImVec2(o.x + rw, o.y + 40), IM_COL32(255, 255, 255, 14), 6);
            std::string icon = "/lol-game-data/assets/v1/profile-icons/" + std::to_string((int)num(f, "icon")) + ".jpg";
            if (ImTextureID t = image(icon)) dl->AddImageRounded(t, ImVec2(o.x + 4, o.y + 4), ImVec2(o.x + 36, o.y + 36), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 16);
            ImVec4 dot = activity == "In game" ? rgb(0x3ddc84) : !activity.empty() ? T().accent : status == "online" ? rgb(0x3ddc84) : status == "away" ? rgb(0xf0a030) : MUTED;
            dl->AddCircleFilled(ImVec2(o.x + 33, o.y + 33), 6, U(T().bottom));
            dl->AddCircleFilled(ImVec2(o.x + 33, o.y + 33), 4.5f, U(dot));
            dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 46, o.y + 2), U(TEXT), name.substr(0, name.find('#')).c_str());
            std::string sub = activity.empty() ? capWord(status) : activity;
            if (int c = (int)num(f, "champion")) sub += "  ·  " + champName(c);
            dl->AddText(ImVec2(o.x + 46, o.y + 21), U(activity.empty() ? MUTED : dot), sub.c_str());
            ImGui::PopID();
        }
        if (on.size() > 12) muted("and %d more online", (int)on.size() - 12);
    }
    endPanel();
}

static void leaderboardPanel(float w) {
    if (!boardData.is_array() || boardData.size() < 2) return; // just you: nothing to compare
    if (beginPanel("board", w)) {
        heading("Leaderboard", "you and your friends  ·  solo/duo");
        int shown = 0;
        for (size_t i = 0; i < boardData.size(); i++) {
            const json& f = boardData[i];
            bool me = truthy(f, "me");
            if (shown >= 10 && !me) continue; // top 10, plus you wherever you are
            shown++;
            std::string name = str(f, "name");
            ImGui::PushID((int)i);
            ImVec2 o = ImGui::GetCursorScreenPos();
            float rw = ImGui::GetContentRegionAvail().x;
            if (ImGui::InvisibleButton("b", ImVec2(rw, 22)) && !me) lookup(name);
            if (!me) tip("View " + name.substr(0, name.find('#')) + "'s stats");
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (me) dl->AddRectFilled(o, ImVec2(o.x + rw, o.y + 22), U(T().accent, 0.12f), 4);
            else if (ImGui::IsItemHovered()) dl->AddRectFilled(o, ImVec2(o.x + rw, o.y + 22), IM_COL32(255, 255, 255, 14), 4);
            dl->AddText(ImVec2(o.x + 4, o.y + 3), U(MUTED), std::to_string(i + 1).c_str());
            dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 28, o.y + 3), U(TEXT), name.substr(0, name.find('#')).c_str());
            std::string rank = str(f, "rank");
            float rx = o.x + rw - ImGui::CalcTextSize(rank.c_str()).x - 4;
            dl->AddText(ImVec2(rx, o.y + 3), U(tierColor(str(f, "tier"))), rank.c_str());
            if (!str(f, "tier").empty()) rankEmblem(dl, ImVec2(rx - 14, o.y + 11), 10, str(f, "tier"), "", 0);
            ImGui::PopID();
        }
    }
    endPanel();
}

// ---------- report card (pops up after each game; also from a game's details) ----------

static void shimmerBox(float w, float h, float round = 8);
// ---------- gold and kill timeline (report card) ----------

static std::unordered_map<long long, std::shared_ptr<Pending>> timelineReq;

static std::string clock(double ms) { char b[16]; snprintf(b, sizeof b, "%d:%02d", (int)(ms / 60000), (int)(ms / 1000) % 60); return b; }
static std::string goldText(double v) { char b[24]; if (fabs(v) >= 1000) snprintf(b, sizeof b, "%.1fk", fabs(v) / 1000); else snprintf(b, sizeof b, "%.0f", fabs(v)); return b; }

static void goldTimeline(const Row& r) {
    auto& q = timelineReq[r.gameId];
    if (!q) q = fetch("/api/timeline/" + std::to_string(r.gameId));
    ImGui::Spacing();
    float w = ImGui::GetContentRegionAvail().x, u = ImGui::GetFontSize() / 17.f, h = 150 * u;
    if (!q->ready()) { heading("Gold lead"); shimmerBox(w, h); return; }
    const json& d = q->resp.js;
    const json &pts = arr(d, "points"), &evs = arr(d, "events");
    if (q->resp.status != 200 || pts.size() < 2) {
        // no record for this game, or the client wasn't there to ask: say which, and let the second kind try again next time
        muted("%s", q->resp.status == 404 || q->resp.status == 502 ? "No gold timeline: the client has no minute-by-minute record of this game." : "The gold timeline needs the League client open.");
        bool again = q->resp.status != 404 && (q->resp.status != 502 || (double)time(nullptr) * 1000 - r.created < 2 * 3600000.0); // a game that just ended may not be filed yet
        static double retry = 0;
        if (again && now() > retry) retry = now() + 10, q.reset();
        return;
    }
    double end = std::max(1.0, num(pts.back(), "t")), hi = 500, bestLead = 0, worst = 0;
    for (const json& p : pts) hi = std::max(hi, fabs(num(p, "lead"))), bestLead = std::max(bestLead, num(p, "lead")), worst = std::min(worst, num(p, "lead"));
    double last = num(pts.back(), "lead");
    std::string sub = "ended " + goldText(last) + (last >= 0 ? " ahead" : " behind");
    if (r.win && worst <= -2000) sub += "  ·  came back from " + goldText(worst) + " down";
    else if (!r.win && bestLead >= 2000) sub += "  ·  was " + goldText(bestLead) + " ahead at best";
    heading("Gold lead", sub);

    ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("gold", ImVec2(w, h));
    bool hov = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float lane = 22 * u, x0 = o.x + 46 * u, x1 = o.x + w - 8, y0 = o.y + lane, y1 = o.y + h - 20 * u, mid = (y0 + y1) / 2, half = (y1 - y0) / 2 - 2;
    auto X = [&](double t) { return x0 + (float)(std::clamp(t / end, 0.0, 1.0)) * (x1 - x0); };
    auto Y = [&](double v) { return mid - (float)(v / hi) * half; };
    dl->AddRectFilled(o, ImVec2(o.x + w, o.y + h), U(ImVec4(0, 0, 0, 1), 0.28f), 8);
    for (double m = 5 * 60000; m < end; m += 5 * 60000) {
        dl->AddLine(ImVec2(X(m), y0), ImVec2(X(m), y1), U(TEXT, 0.07f));
        std::string s = std::to_string((int)(m / 60000)) + "m";
        dl->AddText(fBody, 13 * u, ImVec2(X(m) - 8 * u, y1 + 3 * u), U(MUTED, 0.8f), s.c_str());
    }
    dl->AddText(fBody, 13 * u, ImVec2(o.x + 6, y0 - 4 * u), U(WIN), ("+" + goldText(hi)).c_str());
    dl->AddText(fBody, 13 * u, ImVec2(o.x + 6, y1 - 12 * u), U(LOSS), ("-" + goldText(hi)).c_str());
    // filled curve: blue while you're ahead, red while behind, split exactly where it crosses zero
    auto seg = [&](double t0, double v0, double t1, double v1) {
        ImVec4 c = v0 + v1 >= 0 ? WIN : LOSS;
        ImVec2 a(X(t0), Y(v0)), b(X(t1), Y(v1));
        ImDrawListFlags was = dl->Flags;
        dl->Flags &= ~ImDrawListFlags_AntiAliasedFill; // soft edges would leave a dark seam between slices
        dl->AddQuadFilled(a, b, ImVec2(b.x, mid), ImVec2(a.x, mid), U(c, 0.28f));
        dl->Flags = was;
        dl->AddLine(a, b, U(c), 2.5f);
    };
    for (size_t i = 0; i + 1 < pts.size(); i++) {
        double t0 = num(pts[i], "t"), t1 = num(pts[i + 1], "t"), v0 = num(pts[i], "lead"), v1 = num(pts[i + 1], "lead");
        if (v0 * v1 < 0) { double tc = t0 + (t1 - t0) * v0 / (v0 - v1); seg(t0, v0, tc, 0); seg(tc, 0, t1, v1); }
        else seg(t0, v0, t1, v1);
    }
    dl->AddLine(ImVec2(x0, mid), ImVec2(x1, mid), U(TEXT, 0.35f));
    // kills as ticks around the zero line, yours taller and gold-ringed; objectives as badges along the top
    const json* near_ = nullptr;
    float nd = 9 * u, mx = ImGui::GetIO().MousePos.x, my = ImGui::GetIO().MousePos.y;
    static const std::map<std::string, std::pair<const char*, const char*>> OBJ = {{"tower", {"T", "Tower"}}, {"inhibitor", {"I", "Inhibitor"}}, {"dragon", {"D", "Dragon"}},
                                                                                   {"baron", {"B", "Baron"}}, {"herald", {"H", "Rift Herald"}}, {"grubs", {"G", "Voidgrub"}}};
    for (const json& e : evs) {
        std::string kind = str(e, "kind"), me = str(e, "me");
        bool ours = truthy(e, "ours");
        ImVec4 c = ours ? WIN : LOSS;
        float x = X(num(e, "t"));
        if (kind == "kill") {
            float dir = ours ? -1.f : 1.f;
            if (me.empty()) dl->AddLine(ImVec2(x, mid + dir * 2), ImVec2(x, mid + dir * 7 * u), U(c, 0.55f), 1.5f);
            else {
                ImVec2 p(x, mid + dir * (me == "assist" ? 10 : 15) * u);
                dl->AddLine(ImVec2(x, mid), p, U(c, 0.8f), 1.5f);
                dl->AddCircleFilled(p, (me == "assist" ? 3.f : 5.f) * u, U(c));
                if (me != "assist") dl->AddCircle(p, 5.5f * u, U(me == "kill" ? T().accent : TEXT), 0, 1.5f);
            }
        } else if (auto it = OBJ.find(kind); it != OBJ.end()) {
            ImVec2 p(x, o.y + 11 * u);
            dl->AddLine(ImVec2(x, y0 - 2), ImVec2(x, y1), U(c, 0.16f));
            dl->AddCircleFilled(p, 8 * u, U(c, 0.95f));
            ImVec2 ts = fBold->CalcTextSizeA(12 * u, FLT_MAX, 0, it->second.first);
            dl->AddText(fBold, 12 * u, ImVec2(p.x - ts.x / 2, p.y - ts.y / 2), U(rgb(0x06101f)), it->second.first);
        }
        bool top = my < y0; // over the badges pick objectives, over the chart pick kills
        if (hov && (kind != "kill") == top && fabsf(x - mx) < nd) nd = fabsf(x - mx), near_ = &e;
    }
    if (hov && mx >= x0) {
        double t = (mx - x0) / (x1 - x0) * end, v = last;
        for (size_t i = 0; i + 1 < pts.size(); i++) {
            double t0 = num(pts[i], "t"), t1 = num(pts[i + 1], "t");
            if (t >= t0 && t <= t1) { v = num(pts[i], "lead") + (num(pts[i + 1], "lead") - num(pts[i], "lead")) * (t - t0) / std::max(1.0, t1 - t0); break; }
        }
        dl->AddLine(ImVec2(mx, y0), ImVec2(mx, y1), U(TEXT, 0.35f));
        dl->AddCircleFilled(ImVec2(mx, Y(v)), 4, U(TEXT));
        std::string s = clock(t) + "   " + goldText(v) + (v >= 0 ? " ahead" : " behind");
        if (near_) {
            const json& e = *near_;
            std::string kind = str(e, "kind"), me = str(e, "me");
            s += "\n" + clock(num(e, "t")) + "   ";
            if (kind == "kill") {
                int k = (int)num(e, "killer");
                std::string a = me == "kill" ? "You" : k ? champName(k) : "Something", b = me == "death" ? "you" : champName((int)num(e, "victim"));
                s += a + " killed " + b + (me == "assist" ? " (you assisted)" : "");
            } else s += std::string(truthy(e, "ours") ? "Your team took: " : "Enemy team took: ") + OBJ.at(kind).second;
        }
        ImGui::SetTooltip("%s", s.c_str());
    }
    muted("Dots: your kills, deaths and assists  ·  T tower  I inhibitor  D dragon  B baron  H herald  G grubs");
}

static void reportCardWindow() {
    if (!reportGame) return;
    const Row* r = nullptr;
    for (const Row& x : rows) if (x.gameId == reportGame) r = &x;
    if (!r) for (const Row& x : season) if (x.gameId == reportGame) r = &x;
    if (!r) { reportGame = 0; return; }

    // compare with your other games on this champion, or all your games if there are too few
    const std::vector<Row>& pool = season.empty() ? real : season;
    std::vector<const Row*> same, all;
    for (const Row& x : pool) if (x.gameId != r->gameId) { all.push_back(&x); if (x.champ == r->champ) same.push_back(&x); }
    const std::vector<const Row*>& base = same.size() >= 3 ? same : all;
    std::string vs = same.size() >= 3 ? "your " + std::to_string(same.size()) + " other games on " + champName(r->champ) : "your last " + std::to_string(all.size()) + " games";

    struct Stat { const char* label; double val, avg, best; bool higher; int dec; };
    auto mk = [&](const char* label, auto f, bool higher, int dec) {
        double sum = 0, best = higher ? -1e9 : 1e9;
        for (auto* x : base) { double v = f(*x); sum += v; best = higher ? std::max(best, v) : std::min(best, v); }
        return Stat{label, f(*r), base.empty() ? 0 : sum / base.size(), best, higher, dec};
    };
    auto pm = [](double v, const Row& x) { return v / std::max(x.mins, 1.0); };
    std::vector<Stat> stats = {
        mk("KDA", [](const Row& x) { return x.kda(); }, true, 2),
        mk("CS per minute", [&](const Row& x) { return pm(x.cs, x); }, true, 1),
        mk("Damage per minute", [&](const Row& x) { return pm(x.dmg, x); }, true, 0),
        mk("Gold per minute", [&](const Row& x) { return pm(x.gold, x); }, true, 0),
        mk("Vision per minute", [&](const Row& x) { return pm(x.vision, x); }, true, 2),
        mk("Deaths", [](const Row& x) { return (double)x.de; }, false, 0),
    };
    // modes without wards (ARAM, Mayhem, Arena): a vision row would only show a meaningless -100% and drag the grade down
    std::erase_if(stats, [](const Stat& st) { return !strcmp(st.label, "Vision per minute") && st.avg < 0.1; });
    // grade: average of how each stat compares with your own norm
    double score = 0;
    int counted = 0;
    for (const Stat& st : stats) {
        if (st.avg <= 0 && st.higher) continue;
        double ratio = st.higher ? st.val / st.avg : (std::max(st.avg, 0.5) / std::max(st.val, 0.5));
        score += std::clamp(ratio, 0.4, 1.8), counted++;
    }
    score = counted ? score / counted + (r->win ? 0.05 : 0) : 1;
    const char* grade = base.size() < 3 ? "?" : score >= 1.35 ? "S+" : score >= 1.22 ? "S" : score >= 1.1 ? "A" : score >= 0.97 ? "B" : score >= 0.85 ? "C" : "D";
    ImVec4 gc = grade[0] == 'S' ? rgb(0xf2d27a) : grade[0] == 'A' ? rgb(0x3ddc84) : grade[0] == 'B' ? rgb(0x5aa9ff) : grade[0] == 'C' ? MUTED : grade[0] == 'D' ? LOSS : TEXT;

    ImGui::OpenPopup("report");
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::min(640.f, ds.x - 40), 0));
    ImGui::SetNextWindowPos(ImVec2(ds.x / 2, ds.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    bool keep = true;
    ImGui::PushStyleColor(ImGuiCol_PopupBg, U(T().bottom, 0.98f));
    if (ImGui::BeginPopupModal("report", &keep, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize)) {
        float w = ImGui::GetContentRegionAvail().x, hh = 170;
        ImVec2 o = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(o, ImVec2(o.x + w, o.y + hh), U(P(0.55f)), 10);
        artFill(dl, champArt(r->champ, "uncenteredSplashPath"), o, ImVec2(o.x + w, o.y + hh), 0.85f, 10);
        dl->AddRectFilledMultiColor(o, ImVec2(o.x + w, o.y + hh), U(T().bottom, 0.95f), U(T().bottom, 0.1f), U(T().bottom, 0.1f), U(T().bottom, 0.95f));
        ImGui::SetCursorScreenPos(ImVec2(o.x + 16, o.y + 18));
        ImGui::BeginGroup();
        muted("REPORT CARD");
        ImGui::PushFont(fBig);
        textCol(r->win ? WIN : LOSS, r->win ? "Victory" : "Defeat");
        ImGui::PopFont();
        ImGui::PushFont(fBold);
        ImGui::Text("%s   %d / %d / %d", champName(r->champ).c_str(), r->k, r->de, r->a);
        ImGui::PopFont();
        muted("%s  ·  %dm  ·  %s", r->queue.c_str(), (int)r->mins, r->when.c_str());
        ImGui::EndGroup();
        // grade badge
        ImVec2 c(o.x + w - 80, o.y + hh / 2);
        dl->AddCircleFilled(c, 54, U(T().bottom, 0.9f), 48);
        dl->AddCircle(c, 54, U(gc), 48, 4);
        ImVec2 ts = fHuge->CalcTextSizeA(fHuge->LegacySize, FLT_MAX, 0, grade);
        dl->AddText(fHuge, fHuge->LegacySize, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), U(gc), grade);
        ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + hh + 10));

        if (base.size() < 3) muted("Play a few more games and LoL Stats will grade each one against your own average.");
        else muted("Compared with %s", vs.c_str());
        ImGui::Spacing();
        std::vector<std::string> badges;
        if (ImGui::BeginTable("rc", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Stat", 0, 2.2f);
            ImGui::TableSetupColumn("This game", 0, 1.2f);
            ImGui::TableSetupColumn("Your average", 0, 1.2f);
            ImGui::TableSetupColumn("", 0, 0.9f);
            ImGui::TableHeadersRow();
            for (const Stat& st : stats) {
                char v[32], a[32];
                snprintf(v, sizeof v, "%.*f", st.dec, st.val);
                snprintf(a, sizeof a, "%.*f", st.dec, st.avg);
                double delta = st.avg > 0 ? (st.val - st.avg) / st.avg : 0;
                bool good = st.higher ? delta >= 0 : delta <= 0;
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::TextUnformatted(st.label);
                ImGui::TableNextColumn(); ImGui::PushFont(fBold); ImGui::TextUnformatted(st.dec ? v : fmtInt(st.val).c_str()); ImGui::PopFont();
                ImGui::TableNextColumn(); muted("%s", base.empty() ? "-" : st.dec ? a : fmtInt(st.avg).c_str());
                ImGui::TableNextColumn();
                if (!base.empty() && st.avg > 0) textCol(fabs(delta) < 0.03 ? MUTED : good ? WIN : LOSS, (delta >= 0 ? "+" : "") + std::to_string((int)std::lround(delta * 100)) + "%");
                if (base.size() >= 3 && (st.higher ? st.val > st.best : st.val < st.best))
                    badges.push_back(std::string(st.higher ? "Best " : "Fewest ") + (st.higher ? st.label : "deaths") + (same.size() >= 3 ? " on " + champName(r->champ) : "") + " in your saved games");
            }
            ImGui::EndTable();
        }
        for (const std::string& b : badges) textCol(T().accent, "*  " + b);
        if (r->multi >= 3) textCol(T().accent, std::string("*  ") + (r->multi >= 5 ? "PENTAKILL" : r->multi == 4 ? "Quadra kill" : "Triple kill"));
        goldTimeline(*r);
        const json& g = obj(prefs, "goals"); // how this game did against your goals
        char gl[96];
        if (double cs = num(g, "cs")) { double v = r->cs / std::max(r->mins, 1.0); snprintf(gl, sizeof gl, "Goal %.1f CS/min: this game %.1f", cs, v); textCol(v >= cs ? WIN : MUTED, gl); }
        if (double kda = num(g, "kda")) { snprintf(gl, sizeof gl, "Goal %.1f KDA: this game %.2f", kda, r->kda()); textCol(r->kda() >= kda ? WIN : MUTED, gl); }
        // augment review: each pick against the players you've met (on this champion when there's enough, else overall)
        std::vector<int> picked = augIds(r->st);
        const json& mm = obj(obj(metData, "modes"), str(r->g, "gameMode").c_str());
        if (!picked.empty() && num(mm, "players") > 0) {
            std::string cid = std::to_string(r->champ);
            const json& onChamp = obj(obj(mm, "byChamp"), cid.c_str());
            auto rate = [&](int id, int& n) { // win rate among players you've met: this champion (5+ games), else everyone
                const json& c = obj(onChamp, std::to_string(id).c_str());
                const json& a = num(c, "n") >= 5 ? c : obj(obj(mm, "augs"), std::to_string(id).c_str());
                n = (int)num(a, "n");
                return n ? num(a, "w") / n : -1.0;
            };
            ImGui::Spacing();
            heading("Your augments", "win rate among players you've met");
            double best = 0;
            int above = 0, known = 0;
            for (int id : picked) {
                int n = 0;
                double rt = rate(id, n);
                ImGui::PushID(id);
                augIcon(id, 22);
                ImGui::SameLine();
                augLink(id);
                ImGui::SameLine();
                if (rt < 0) muted("no data yet");
                else {
                    textCol(rt >= 0.5 ? WIN : LOSS, std::to_string((int)std::lround(rt * 100)) + "%");
                    ImGui::SameLine();
                    muted("(%d games%s)", n, num(obj(onChamp, std::to_string(id).c_str()), "n") >= 5 ? (" on " + champName(r->champ)).c_str() : "");
                    best = std::max(best, rt), known++, above += rt >= 0.5;
                }
                ImGui::PopID();
            }
            if (known) muted("%d of %d picks win more than half the time for players you've met.", above, known);
            // options on this champion that beat your best pick (5+ games each)
            std::vector<std::pair<double, int>> better;
            for (auto& [k, a] : onChamp.items()) {
                int id = std::atoi(k.c_str());
                if (num(a, "n") >= 5 && std::find(picked.begin(), picked.end(), id) == picked.end() && num(a, "w") / num(a, "n") > best)
                    better.push_back({num(a, "w") / num(a, "n"), id});
            }
            std::sort(better.rbegin(), better.rend());
            if (!better.empty()) {
                muted("Higher win rates on %s:", champName(r->champ).c_str());
                for (size_t i = 0; i < better.size() && i < 3; i++) {
                    ImGui::SameLine();
                    ImGui::PushID(better[i].second + 500000);
                    augLink(better[i].second);
                    ImGui::SameLine(0, 4);
                    textCol(WIN, std::to_string((int)std::lround(better[i].first * 100)) + "%");
                    ImGui::PopID();
                }
            }
        }
        ImGui::Spacing();
        if (button("Close", true)) keep = false;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) keep = false;
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    if (!keep) reportGame = 0;
}

// ---------- share card: a picture of your profile for Discord ----------

static void drawShareCard(ImVec2 o, float W, float H) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 b(o.x + W, o.y + H);
    const json& s = obj(D, "summoner");
    const std::vector<Row>& pool = season.empty() ? real : season;
    struct C { int id = 0, n = 0, w = 0; };
    std::map<int, C> by;
    for (const Row& r : pool) { C& c = by[r.champ]; c.id = r.champ, c.n++, c.w += r.win; }
    std::vector<C> top;
    for (auto& [_, c] : by) top.push_back(c);
    std::sort(top.begin(), top.end(), [](const C& a, const C& b) { return a.n > b.n; });

    dl->AddRectFilled(o, b, U(T().bottom), 18);
    if (!top.empty()) artFill(dl, champArt(top[0].id, "uncenteredSplashPath"), ImVec2(o.x + W * 0.35f, o.y), b, 0.6f, 18);
    dl->AddRectFilledMultiColor(ImVec2(o.x + W * 0.35f, o.y), b, U(T().bottom), U(T().bottom, 0.15f), U(T().bottom, 0.15f), U(T().bottom));
    dl->AddRectFilledMultiColor(ImVec2(o.x, o.y + H * 0.55f), b, U(T().bottom, 0), U(T().bottom, 0), U(T().bottom, 0.9f), U(T().bottom, 0.9f));
    dl->AddRect(o, b, U(T().accent, 0.8f), 18, 0, 2.f);

    // who
    ImVec2 c(o.x + 90, o.y + 95);
    std::string icon = "/lol-game-data/assets/v1/profile-icons/" + std::to_string((int)num(s, "profileIconId")) + ".jpg";
    if (ImTextureID t = image(icon)) dl->AddImageRounded(t, ImVec2(c.x - 56, c.y - 56), ImVec2(c.x + 56, c.y + 56), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 56);
    dl->AddCircle(c, 60, U(T().accent), 64, 4);
    std::string lvl = std::to_string((int)num(s, "summonerLevel"));
    ImVec2 ls = ImGui::CalcTextSize(lvl.c_str());
    dl->AddRectFilled(ImVec2(c.x - ls.x / 2 - 10, c.y + 48), ImVec2(c.x + ls.x / 2 + 10, c.y + 70), U(T().bottom), 10);
    dl->AddRect(ImVec2(c.x - ls.x / 2 - 10, c.y + 48), ImVec2(c.x + ls.x / 2 + 10, c.y + 70), U(T().accent), 10);
    dl->AddText(ImVec2(c.x - ls.x / 2, c.y + 49), U(TEXT), lvl.c_str());
    std::string name = str(s, "gameName", str(s, "displayName", "Summoner"));
    dl->AddText(fHuge, 50, ImVec2(o.x + 175, o.y + 42), U(TEXT), name.c_str());
    float nw = fHuge->CalcTextSizeA(50, FLT_MAX, 0, name.c_str()).x;
    if (!str(s, "tagLine").empty()) dl->AddText(fBig, 26, ImVec2(o.x + 185 + nw, o.y + 62), U(MUTED), ("#" + str(s, "tagLine")).c_str());

    // rank
    for (const json& q : arr(obj(D, "ranked"), "queues")) {
        if (str(q, "queueType") != "RANKED_SOLO_5x5") continue;
        std::string tier = str(q, "tier"), div = str(q, "division");
        bool ranked = !tier.empty() && tier != "NONE";
        ImVec4 tc = tierColor(tier);
        ImVec2 m(o.x + 200, o.y + 130);
        rankEmblem(dl, ImVec2(m.x - 2, m.y + 2), 22, ranked ? tier : "", div, 0.6f);
        bool noDiv = tier == "MASTER" || tier == "GRANDMASTER" || tier == "CHALLENGER" || div.empty() || div == "NA";
        std::string rk = ranked ? capWord(tier) + (noDiv ? "" : " " + div) + "  " + std::to_string((int)num(q, "leaguePoints")) + " LP" : "Unranked";
        dl->AddText(fBig, 28, ImVec2(m.x + 30, m.y - 16), U(tc), rk.c_str());
        int w = (int)num(q, "wins"), l = (int)num(q, "losses");
        if (w + l) dl->AddText(ImVec2(m.x + 30, m.y + 16), U(MUTED), ("Solo/Duo  ·  " + std::to_string(w) + "W " + std::to_string(l) + "L  ·  " + std::to_string(pct(w, w + l)) + "% win rate").c_str());
    }

    // season numbers
    int n = (int)pool.size(), wins = 0;
    double K = 0, De = 0, A = 0, cs = 0, mins = 0;
    for (const Row& r : pool) wins += r.win, K += r.k, De += r.de, A += r.a, cs += r.cs, mins += r.mins;
    char kda[16], cpm[16];
    snprintf(kda, sizeof kda, "%.2f", (K + A) / std::max(De, 1.0));
    snprintf(cpm, sizeof cpm, "%.1f", cs / std::max(mins, 1.0));
    std::pair<std::string, std::string> nums[] = {{std::to_string(n), season.empty() ? "recent games" : "games this season"}, {std::to_string(pct(wins, n)) + "%", "win rate"}, {kda, "KDA"}, {cpm, "CS / min"}};
    for (int i = 0; i < 4; i++) {
        ImVec2 p(o.x + 40 + i * 150, o.y + 200);
        dl->AddRectFilled(p, ImVec2(p.x + 138, p.y + 78), U(P(0.55f)), 10);
        dl->AddRect(p, ImVec2(p.x + 138, p.y + 78), U(T().accent, 0.4f), 10);
        dl->AddText(fBig, 32, ImVec2(p.x + 14, p.y + 8), U(i == 1 ? (wins * 2 >= n ? WIN : LOSS) : TEXT), nums[i].first.c_str());
        dl->AddText(ImVec2(p.x + 14, p.y + 48), U(MUTED), nums[i].second.c_str());
    }

    // best champions
    dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 40, o.y + 300), U(T().accent), "MOST PLAYED");
    for (size_t i = 0; i < top.size() && i < 3; i++) {
        ImVec2 p(o.x + 40 + i * 200, o.y + 330);
        if (ImTextureID t = image(champIcon(top[i].id))) dl->AddImageRounded(t, p, ImVec2(p.x + 56, p.y + 56), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 10);
        dl->AddRect(p, ImVec2(p.x + 56, p.y + 56), U(T().accent, 0.7f), 10, 0, 2.f);
        dl->AddText(fBold, fBold->LegacySize, ImVec2(p.x + 66, p.y + 6), U(TEXT), champName(top[i].id).c_str());
        dl->AddText(ImVec2(p.x + 66, p.y + 30), U(MUTED), (std::to_string(top[i].n) + " games  ·  " + std::to_string(pct(top[i].w, top[i].n)) + "%").c_str());
    }

    // recent form strip
    int stripN = std::min<int>(20, (int)rows.size());
    for (int i = 0; i < stripN; i++) {
        const Row& r = rows[stripN - 1 - i];
        ImVec2 p(o.x + 40 + i * 16, o.y + H - 52);
        dl->AddRectFilled(p, ImVec2(p.x + 12, p.y + 22), U(r.remake ? REMAKE : r.win ? WIN : LOSS), 3);
    }
    if (stripN) dl->AddText(ImVec2(o.x + 40 + stripN * 16 + 8, o.y + H - 50), U(MUTED), "last games");
    std::string foot = "LoL Stats by CandyCaneChaos  ·  " + dateText((double)time(nullptr) * 1000, "%b %d, %Y");
    ImVec2 fs = ImGui::CalcTextSize(foot.c_str());
    dl->AddText(ImVec2(b.x - fs.x - 24, b.y - 38), U(TEXT, 0.75f), foot.c_str());
}

// ---------- weekly recap: the last 7 days against the 7 before ----------

struct Week { int n = 0, w = 0; double K = 0, De = 0, A = 0, cs = 0, mins = 0; std::map<int, std::pair<int, int>> champs; std::vector<const Row*> games; };
static Week weekOf(double from, double to) {
    Week x;
    for (const Row& r : season.empty() ? real : season) {
        if (r.created < from || r.created >= to) continue;
        x.n++, x.w += r.win, x.K += r.k, x.De += r.de, x.A += r.a, x.cs += r.cs, x.mins += r.mins;
        x.champs[r.champ].first++, x.champs[r.champ].second += r.win;
        x.games.push_back(&r);
    }
    return x;
}

// The week's best champion: 2+ games, highest win rate, then most games; else the most played.
static void weekBest(const Week& cur, int& bestChamp, int& bn, int& bw) {
    bestChamp = bn = bw = 0;
    for (auto& [c, nw] : cur.champs)
        if (nw.first >= 2 && (!bestChamp || nw.second * bn > bw * nw.first || (nw.second * bn == bw * nw.first && nw.first > bn))) bestChamp = c, bn = nw.first, bw = nw.second;
    if (!bestChamp) for (auto& [c, nw] : cur.champs) if (nw.first > bn) bestChamp = c, bn = nw.first, bw = nw.second;
}
static int rankValue(const json& p);
// Solo/Duo LP change across the 7 days before nowMs, from the saved snapshots; "-" when unknown.
static std::string weekLp(double nowMs) {
    const double day = 86400000.0;
    const json *first = nullptr, *last = nullptr;
    for (const json& p : lpHistory) {
        if (str(p, "queue") != "RANKED_SOLO_5x5") continue;
        if (num(p, "t") < nowMs - 7 * day) first = &p; // the last snapshot before the week starts
        else { if (!first) first = &p; last = &p; }
    }
    if (!first || !last || first == last) return "-";
    int d = rankValue(*last) - rankValue(*first);
    return (d > 0 ? "+" : "") + std::to_string(d);
}

static void drawRecapCard(ImVec2 o, float W, float H) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 b(o.x + W, o.y + H);
    double nowMs = (double)time(nullptr) * 1000, day = 86400000.0;
    Week cur = weekOf(nowMs - 7 * day, nowMs + day), prev = weekOf(nowMs - 14 * day, nowMs - 7 * day);
    int bestChamp, bn, bw;
    weekBest(cur, bestChamp, bn, bw);

    dl->AddRectFilled(o, b, U(T().bottom), 18);
    if (bestChamp) artFill(dl, champArt(bestChamp, "uncenteredSplashPath"), ImVec2(o.x + W * 0.35f, o.y), b, 0.55f, 18);
    dl->AddRectFilledMultiColor(ImVec2(o.x + W * 0.35f, o.y), b, U(T().bottom), U(T().bottom, 0.15f), U(T().bottom, 0.15f), U(T().bottom));
    dl->AddRect(o, b, U(T().accent, 0.8f), 18, 0, 2.f);

    std::string name = str(obj(D, "summoner"), "gameName", "Summoner");
    dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 40, o.y + 30), U(T().accent), "WEEKLY RECAP");
    dl->AddText(fHuge, 44, ImVec2(o.x + 40, o.y + 52), U(TEXT), (name + "'s week").c_str());
    dl->AddText(ImVec2(o.x + 42, o.y + 104), U(MUTED), (dateText(nowMs - 6 * day, "%b %d") + " - " + dateText(nowMs, "%b %d, %Y")).c_str());

    if (!cur.n) {
        dl->AddText(fBig, 26, ImVec2(o.x + 40, o.y + 200), U(MUTED), "No games in the last 7 days.");
        return;
    }
    std::string lpText = weekLp(nowMs);
    char kda[16], cpm[16], hrs[16];
    snprintf(kda, sizeof kda, "%.2f", (cur.K + cur.A) / std::max(cur.De, 1.0));
    snprintf(cpm, sizeof cpm, "%.1f", cur.cs / std::max(cur.mins, 1.0));
    snprintf(hrs, sizeof hrs, "%dh %02dm", (int)cur.mins / 60, (int)cur.mins % 60);
    std::pair<std::string, std::string> nums[] = {{std::to_string(cur.w) + "W " + std::to_string(cur.n - cur.w) + "L", std::to_string(pct(cur.w, cur.n)) + "% win rate"},
                                                  {lpText, "Solo/Duo LP"}, {kda, "KDA"}, {hrs, "played"}};
    for (int i = 0; i < 4; i++) {
        ImVec2 p(o.x + 40 + i * 150, o.y + 150);
        dl->AddRectFilled(p, ImVec2(p.x + 138, p.y + 78), U(P(0.55f)), 10);
        dl->AddRect(p, ImVec2(p.x + 138, p.y + 78), U(T().accent, 0.4f), 10);
        ImVec4 c = i == 0 ? (cur.w * 2 >= cur.n ? WIN : LOSS) : i == 1 && lpText != "-" ? (lpText[0] == '-' ? LOSS : WIN) : TEXT;
        dl->AddText(fBig, 30, ImVec2(p.x + 14, p.y + 8), U(c), nums[i].first.c_str());
        dl->AddText(ImVec2(p.x + 14, p.y + 48), U(MUTED), nums[i].second.c_str());
    }
    // best champion
    dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 40, o.y + 252), U(T().accent), "CHAMPION OF THE WEEK");
    if (ImTextureID t = image(champIcon(bestChamp))) dl->AddImageRounded(t, ImVec2(o.x + 40, o.y + 280), ImVec2(o.x + 96, o.y + 336), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 10);
    dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 106, o.y + 286), U(TEXT), champName(bestChamp).c_str());
    dl->AddText(ImVec2(o.x + 106, o.y + 310), U(MUTED), (std::to_string(bn) + " games  ·  " + std::to_string(pct(bw, bn)) + "% win rate").c_str());
    // most improved stat against the week before (needs 3+ games in both)
    std::string improved = "Play 3+ games two weeks running to see what improved.";
    if (prev.n >= 3 && cur.n >= 3) {
        struct S { const char* name; double now, before; const char* fmt; };
        S st[] = {{"KDA", (cur.K + cur.A) / std::max(cur.De, 1.0), (prev.K + prev.A) / std::max(prev.De, 1.0), "%.2f"},
                  {"CS/min", cur.cs / std::max(cur.mins, 1.0), prev.cs / std::max(prev.mins, 1.0), "%.1f"},
                  {"Win rate", 100.0 * cur.w / cur.n, 100.0 * prev.w / prev.n, "%.0f%%"},
                  {"Deaths per game", -cur.De / cur.n, -prev.De / prev.n, "%.1f"}};
        const S* best = nullptr;
        double gain = 0.02; // at least +2% to count as improved
        for (const S& x : st) if (x.before != 0 && (x.now - x.before) / std::fabs(x.before) > gain) gain = (x.now - x.before) / std::fabs(x.before), best = &x;
        if (best) {
            char a[16], c[16];
            bool neg = !strcmp(best->name, "Deaths per game"); // stored negative so fewer deaths count as better
            snprintf(a, sizeof a, best->fmt, neg ? -best->before : best->before), snprintf(c, sizeof c, best->fmt, neg ? -best->now : best->now);
            improved = std::string(best->name) + ": " + a + " -> " + c + " (+" + std::to_string((int)std::lround(gain * 100)) + "%)";
        } else improved = "Steady week: no stat moved up more than 2%.";
    }
    dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 340, o.y + 252), U(T().accent), "MOST IMPROVED");
    ImGui::PushClipRect(ImVec2(o.x + 340, o.y + 280), ImVec2(b.x - 30, o.y + 340), true);
    dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 340, o.y + 288), U(TEXT), improved.c_str());
    dl->AddText(ImVec2(o.x + 340, o.y + 312), U(MUTED), ("vs the 7 days before (" + std::to_string(prev.n) + " games)").c_str());
    ImGui::PopClipRect();
    // the week's games, oldest to newest
    int k = 0;
    for (auto it = cur.games.rbegin(); it != cur.games.rend() && k < 40; ++it, ++k) {
        ImVec2 p(o.x + 40 + k * 16, o.y + H - 52);
        dl->AddRectFilled(p, ImVec2(p.x + 12, p.y + 22), U((*it)->win ? WIN : LOSS), 3);
    }
    std::string foot = "LoL Stats by CandyCaneChaos";
    ImVec2 fs = ImGui::CalcTextSize(foot.c_str());
    dl->AddText(ImVec2(b.x - fs.x - 24, b.y - 38), U(TEXT, 0.75f), foot.c_str());
}

// ---------- CSV export of every saved game ----------

static std::string exportCsv() { // returns the file's path, or an error starting with "Couldn't"
    std::wstring dir;
    PWSTR docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) dir = std::wstring(docs) + L"\\LoL Stats";
    CoTaskMemFree(docs);
    if (dir.empty()) return "Couldn't find your Documents folder.";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::string nm = str(obj(D, "summoner"), "gameName", "player"), safe;
    for (char ch : nm) safe += (isalnum((unsigned char)ch) || (unsigned char)ch >= 0x80) ? ch : '-';
    std::string file = "LoLStats-" + safe + "-" + dateText((double)time(nullptr) * 1000, "%Y%m%d") + ".csv";
    std::wstring wfile(MultiByteToWideChar(CP_UTF8, 0, file.c_str(), -1, nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, file.c_str(), -1, wfile.data(), (int)wfile.size());
    std::wstring path = dir + L"\\" + wfile.c_str();
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return "Couldn't write the file (is it open in Excel?).";
    auto cell = [](std::string v) { // quote every cell; double any quotes inside
        std::string o = "\"";
        for (char ch : v) o += ch == '"' ? std::string("\"\"") : std::string(1, ch);
        return o + "\"";
    };
    fputs("\xEF\xBB\xBF", f); // UTF-8 marker so Excel shows names in any script correctly
    fputs("Date,Mode,Champion,Result,Kills,Deaths,Assists,CS,Minutes,Damage,Gold,Vision,Role,Augments\r\n", f);
    for (const Row& r : season.empty() ? real : season) {
        std::string augList;
        for (int a : augIds(r.st)) augList += (augList.empty() ? "" : "; ") + augName(a);
        char nums[160];
        snprintf(nums, sizeof nums, "%d,%d,%d,%d,%.1f,%.0f,%.0f,%d", r.k, r.de, r.a, r.cs, r.mins, r.dmg, r.gold, r.vision);
        std::string line = cell(dateText(r.created, "%Y-%m-%d %H:%M")) + "," + cell(r.queue) + "," + cell(champName(r.champ)) + "," + cell(r.win ? "Win" : "Loss") + "," + nums + "," + cell(r.role) + "," + cell(augList) + "\r\n";
        fputs(line.c_str(), f);
    }
    bool ok = !ferror(f);
    fclose(f);
    if (!ok) return "Couldn't write the file.";
    std::string out(WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, out.data(), (int)out.size(), nullptr, nullptr);
    return out.c_str();
}

static void showInFolder(const std::string& path) {
    runInBackground([path] {
        std::wstring w(MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0), 0);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), (int)w.size());
        ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + std::wstring(w.c_str()) + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    });
}

static std::string narrow(const std::wstring& w) {
    std::string out(WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), (int)out.size(), nullptr, nullptr);
    return out.c_str();
}
static std::wstring docsDir() { // Documents\LoL Stats, or "" if Windows won't say where Documents is
    std::wstring dir;
    PWSTR docs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) dir = std::wstring(docs) + L"\\LoL Stats";
    CoTaskMemFree(docs);
    return dir;
}
static std::shared_ptr<Pending> postJson(const std::string& path, const json& body) {
    auto p = std::make_shared<Pending>();
    std::string b = body.dump();
    runInBackground([p, path, b] { p->resp = http("POST", path, b); p->done.store(true, std::memory_order_release); });
    return p;
}

// The weekly recap as a Discord message (plain text; Discord shows **bold**).
static std::string recapText() {
    double nowMs = (double)time(nullptr) * 1000, day = 86400000.0;
    Week cur = weekOf(nowMs - 7 * day, nowMs + day);
    if (!cur.n) return "";
    int best, bn, bw;
    weekBest(cur, best, bn, bw);
    char kda[16];
    snprintf(kda, sizeof kda, "%.2f", (cur.K + cur.A) / std::max(cur.De, 1.0));
    std::string t = "**" + str(obj(D, "summoner"), "gameName", "Summoner") + "'s week** (" + dateText(nowMs - 6 * day, "%b %d") + " - " + dateText(nowMs, "%b %d") + ")\n";
    t += std::to_string(cur.n) + " games  ·  " + std::to_string(cur.w) + "W " + std::to_string(cur.n - cur.w) + "L (" + std::to_string(pct(cur.w, cur.n)) + "%)  ·  KDA " + kda + "\n";
    if (best) t += "Champion of the week: " + champName(best) + " (" + std::to_string(bw) + "-" + std::to_string(bn - bw) + ")\n";
    std::string lp = weekLp(nowMs);
    if (lp != "-") t += "Solo/Duo: " + lp + " LP\n";
    return t + "_LoL Stats_";
}

// Once a week (the first time the window runs on a Monday or later), post the last 7 days to Discord.
static std::shared_ptr<Pending> discordReq;
static std::string discordMsg;
static std::string base64(const std::string& in) {
    static const char* A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(in.size() * 4 / 3 + 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        unsigned n = (unsigned char)in[i] << 16 | (i + 1 < in.size() ? (unsigned char)in[i + 1] << 8 : 0) | (i + 2 < in.size() ? (unsigned char)in[i + 2] : 0);
        out += A[n >> 18 & 63], out += A[n >> 12 & 63], out += i + 1 < in.size() ? A[n >> 6 & 63] : '=', out += i + 2 < in.size() ? A[n & 63] : '=';
    }
    return out;
}
// Posts this week's recap as a picture with one line of text; if the picture can't be made, the whole recap as text.
static void postRecap() {
    std::string text = recapText();
    if (text.empty()) { discordMsg = "No games in the last 7 days to post."; return; }
    discordMsg = "Making the picture...";
    g_card = {900, 480, [](ImVec2 o) { drawRecapCard(o, 900, 480); }, [text](const std::string& png) {
        if (testCopy) { // testing: keep the picture, post nothing
            std::ofstream(std::string(getenv("LOLSTATS_SHOT")) + ".card.png", std::ios::binary) << png;
            return;
        }
        discordReq = postJson("/api/discord", json{{"text", png.empty() ? text : text.substr(0, text.find('\n'))}, {"image", base64(png)}});
    }};
}
static void discordWeekly() {
    if (discordReq && discordReq->ready()) {
        discordMsg = discordReq->resp.status == 200 ? "Posted the weekly recap to Discord." : "Discord: " + str(discordReq->resp.data(), "error", "couldn't post");
        discordReq.reset();
    }
    if (discordReq || g_card.draw || !settings.is_object() || !truthy(settings, "discordRecap") || str(settings, "discordWebhook").empty() || !staticLoaded || D.is_null()) return;
    time_t now = time(nullptr);
    tm lt;
    localtime_s(&lt, &now);
    long long week = ((long long)_mkgmtime(&lt) / 86400 + 3) / 7; // local days since 1970 (a Thursday); +3 starts weeks on Monday
    if (!prefs.contains("discordWeek")) { prefs["discordWeek"] = week, savePrefs(); return; } // first time on: start counting from now
    if ((long long)num(prefs, "discordWeek") >= week) return;
    prefs["discordWeek"] = week, savePrefs(); // once per week, even if the post fails (the message says why)
    if (!recapText().empty()) postRecap();
}

static int shareKind = 0; // 0 = season card, 1 = weekly recap

static void shareCardWindow() {
    if (!shareOpen) return;
    ImGui::OpenPopup("share");
    const float W = 900, H = 480;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x / 2, ds.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, U(rgb(0x0b1220), 0.98f));
    if (ImGui::BeginPopupModal("share", &shareOpen, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize)) {
        heading("Share", "saved as a picture and copied, ready to paste into Discord");
        if (button("Season card", shareKind == 0)) shareKind = 0, g_capture.done = false;
        ImGui::SameLine();
        if (button("Weekly recap", shareKind == 1)) shareKind = 1, g_capture.done = false;
        if (shown.empty() && !season.empty()) {
            ImGui::SameLine();
            if (ImGui::Button("Season wrapped")) shareOpen = false, openStory();
            tip("Season wrapped", "Your saved games as a full-screen story, with a picture to share at the end.");
        }
        ImGui::SameLine(0, 24);
        static std::string csvResult;
        if (ImGui::Button(staticLoaded ? "Export all games (CSV)" : "Loading names...") && staticLoaded) csvResult = exportCsv(); // names first, so augments export by name
        tip("Export to a spreadsheet", "Every game LoL Stats has saved, one row each, to Documents\\LoL Stats. Opens in Excel or Google Sheets.");
        if (!csvResult.empty()) {
            ImGui::SameLine();
            bool bad = csvResult.rfind("Couldn't", 0) == 0;
            textCol(bad ? LOSS : WIN, bad ? csvResult : "Saved.");
            if (!bad) { ImGui::SameLine(); if (ImGui::SmallButton("Show file")) showInFolder(csvResult); }
        }
        ImVec2 o = ImGui::GetCursorScreenPos();
        if (shareKind == 1) drawRecapCard(o, W, H); else drawShareCard(o, W, H);
        ImGui::Dummy(ImVec2(W, H));
        const char* view = getenv("LOLSTATS_SHOT_VIEW"); // testing: save once the art has loaded
        bool autoSave = view && !strcmp(view, "sharesave") && !g_capture.done && !g_capture.pending && now() - renderAt > 8;
        if (button("Save picture + copy", true) || autoSave) {
            std::string nm = str(obj(D, "summoner"), "gameName", "player"), safe;
            for (char ch : nm) safe += (isalnum((unsigned char)ch) || (unsigned char)ch >= 0x80) ? ch : '-';
            g_capture = Capture{};
            g_capture.pending = true, g_capture.x0 = o.x, g_capture.y0 = o.y, g_capture.x1 = o.x + W, g_capture.y1 = o.y + H;
            g_capture.name = std::string(shareKind ? "LoLStats-week-" : "LoLStats-") + safe + "-" + dateText((double)time(nullptr) * 1000, "%Y%m%d-%H%M%S");
        }
        ImGui::SameLine();
        if (ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape)) shareOpen = false;
        if (g_capture.done) {
            ImGui::SameLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4);
            if (g_capture.ok) {
                textCol(WIN, "Saved and copied.");
                ImGui::SameLine();
                if (ImGui::SmallButton("Show in folder")) showInFolder(g_capture.result);
            } else {
                textCol(LOSS, g_capture.result);
            }
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
}

// ---------- season wrapped: a full-screen story of your saved games ----------

struct Story {
    int n = 0, wins = 0, champs = 0, bestStreak = 0, mostDay = 0;
    double hours = 0, from = 0, to = 0, streakFrom = 0, streakTo = 0, dayAt = 0, K = 0, De = 0, A = 0;
    struct C { int id = 0, n = 0, w = 0; };
    std::vector<C> top, augs; // most played champions; most taken augments
    std::vector<std::pair<std::string, C>> mates;
    const Row* best = nullptr; // points into `season`, so the story is remade every frame it's open
    std::vector<int> medals;   // unlocked trophies, best first
};

static Story makeStory() {
    Story s;
    std::map<int, Story::C> by, aug;
    std::map<std::string, Story::C> mates;
    const json& teams = obj(obj(D, "history"), "teams");
    double bestScore = -1, runFrom = 0;
    int run = 0, dayN = 0;
    std::string day;
    for (size_t i = season.size(); i-- > 0;) { // oldest first
        const Row& r = season[i];
        s.n++, s.wins += r.win, s.hours += r.mins / 60, s.K += r.k, s.De += r.de, s.A += r.a;
        auto add = [&](Story::C& c, int id) { c.id = id, c.n++, c.w += r.win; };
        add(by[r.champ], r.champ);
        std::set<int> once;
        for (int a : augIds(r.st)) if (once.insert(a).second) add(aug[a], a);
        for (const json& m : arr(teams, std::to_string(r.gameId).c_str())) if (m.is_string()) add(mates[m.get<std::string>()], 0);
        if (!r.win) run = 0;
        else {
            if (!run++) runFrom = r.created;
            if (run > s.bestStreak) s.bestStreak = run, s.streakFrom = runFrom, s.streakTo = r.created;
        }
        std::string d = dateText(r.created - 5 * 3600000.0, "%Y-%m-%d");
        dayN = d == day ? dayN + 1 : 1, day = d;
        if (dayN > s.mostDay) s.mostDay = dayN, s.dayAt = r.created - 5 * 3600000.0;
        // best game: KDA weighed by how much you were part of, and winning counts
        double score = r.mins < 8 ? 0 : r.kda() * std::sqrt(r.k + r.a * 0.6) * (r.win ? 1.25 : 1);
        if (score > bestScore) bestScore = score, s.best = &r;
    }
    if (s.n) s.from = season.back().created, s.to = season.front().created;
    auto sorted = [](const std::map<int, Story::C>& m) {
        std::vector<Story::C> v;
        for (auto& [_, c] : m) v.push_back(c);
        std::sort(v.begin(), v.end(), [](const Story::C& a, const Story::C& b) { return a.n != b.n ? a.n > b.n : a.w > b.w; });
        return v;
    };
    s.top = sorted(by), s.augs = sorted(aug), s.champs = (int)by.size();
    for (auto& m : mates) if (m.second.n >= 2) s.mates.push_back(m);
    std::sort(s.mates.begin(), s.mates.end(), [](auto& a, auto& b) { return a.second.n != b.second.n ? a.second.n > b.second.n : a.second.w > b.second.w; });
    for (int tier = 3; tier >= 0; tier--) for (int i = 0; i < TROPHY_N; i++) if (trophies[i].got() && TROPHIES[i].tier == tier) s.medals.push_back(i);
    return s;
}

static bool storyOpen = false;
static int storySlide = 0;
static double storyAt = 0; // when the current slide appeared
static void openStory() { storyOpen = true, storySlide = 0, storyAt = now(), g_capture.done = false; }

// Text centred on cx, in any size, with a soft shadow; shrinks to fit maxW.
static void bigText(ImDrawList* dl, ImFont* f, float size, float cx, float y, ImVec4 c, const std::string& s, float maxW = 0) {
    float tw = f->CalcTextSizeA(size, FLT_MAX, 0, s.c_str()).x;
    if (maxW > 0 && tw > maxW) size *= maxW / tw, tw = maxW;
    for (int i = 3; i >= 1; i--) dl->AddText(f, size, ImVec2(cx - tw / 2, y + i * size / 40), U(ImVec4(0, 0, 0, 0.35f * c.w)), s.c_str());
    dl->AddText(f, size, ImVec2(cx - tw / 2, y), U(c), s.c_str());
}

// The picture you can share: everything on one card. No friends' names on it, since it may be posted publicly.
static void drawWrappedCard(ImDrawList* dl, const Story& s, ImVec2 o, float W, float H) {
    float k = W / 900; // drawn at 900x480, scaled
    auto P2 = [&](float x, float y) { return ImVec2(o.x + x * k, o.y + y * k); };
    auto text = [&](ImFont* f, float size, float x, float y, ImVec4 c, const std::string& t) { dl->AddText(f, size * k, P2(x, y), U(c), t.c_str()); };
    ImVec2 b(o.x + W, o.y + H);
    dl->AddRectFilled(o, b, U(T().bottom, 1), 18 * k);
    if (!s.top.empty()) artFill(dl, champArt(s.top[0].id, "uncenteredSplashPath"), P2(330, 0), b, 0.75f, 18 * k);
    dl->AddRectFilledMultiColor(P2(330, 0), b, U(T().bottom), U(T().bottom, 0.1f), U(T().bottom, 0.1f), U(T().bottom));
    dl->AddRectFilledMultiColor(P2(0, 250), b, U(T().bottom, 0), U(T().bottom, 0), U(T().bottom, 0.95f), U(T().bottom, 0.95f));
    dl->AddRect(o, b, U(T().accent, 0.85f), 18 * k, 0, 2.f);
    text(fBold, 17, 40, 28, T().accent, "SEASON WRAPPED  ·  SO FAR");
    std::string name = str(obj(D, "summoner"), "gameName", "Summoner");
    text(fHuge, std::min(48.f, 48.f * 520 * k / std::max(1.f, fHuge->CalcTextSizeA(48 * k, FLT_MAX, 0, name.c_str()).x)), 40, 48, TEXT, name);
    text(fBody, 17, 42, 108, MUTED, dateText(s.from, "%b %d") + " - " + dateText(s.to, "%b %d, %Y"));
    char kda[16];
    snprintf(kda, sizeof kda, "%.2f", (s.K + s.A) / std::max(s.De, 1.0));
    std::pair<std::string, const char*> nums[] = {{fmtInt(s.n), "games"}, {fmtInt(std::floor(s.hours)) + "h", "played"}, {std::to_string(pct(s.wins, s.n)) + "%", "win rate"}, {kda, "KDA"}, {std::to_string(s.bestStreak), "wins in a row"}};
    for (int i = 0; i < 5; i++) {
        float x = 40 + i * 124.f;
        dl->AddRectFilled(P2(x, 148), P2(x + 114, 224), U(P(0.7f)), 10 * k);
        dl->AddRect(P2(x, 148), P2(x + 114, 224), U(T().accent, 0.4f), 10 * k);
        text(fBig, 31, x + 12, 154, TEXT, nums[i].first);
        text(fBody, 16, x + 12, 194, MUTED, nums[i].second);
    }
    text(fBold, 17, 40, 244, T().accent, "MOST PLAYED");
    for (size_t i = 0; i < s.top.size() && i < 3; i++) {
        float x = 40 + i * 200.f;
        if (ImTextureID t = image(champIcon(s.top[i].id))) dl->AddImageRounded(t, P2(x, 272), P2(x + 56, 328), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 10 * k);
        dl->AddRect(P2(x, 272), P2(x + 56, 328), U(T().accent, 0.7f), 10 * k, 0, 2.f);
        text(fBold, 17, x + 66, 278, TEXT, champName(s.top[i].id));
        text(fBody, 16, x + 66, 301, MUTED, std::to_string(s.top[i].n) + " games  ·  " + std::to_string(pct(s.top[i].w, s.top[i].n)) + "%");
    }
    if (s.best) {
        text(fBold, 17, 40, 350, T().accent, "BEST GAME");
        if (ImTextureID t = image(champIcon(s.best->champ))) dl->AddImageRounded(t, P2(40, 378), P2(84, 422), ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE, 8 * k);
        text(fBig, 26, 96, 374, TEXT, std::to_string(s.best->k) + " / " + std::to_string(s.best->de) + " / " + std::to_string(s.best->a));
        text(fBody, 16, 96, 404, MUTED, champName(s.best->champ) + "  ·  " + dateText(s.best->created, "%b %d"));
    }
    text(fBold, 17, 320, 350, T().accent, "TROPHIES  " + std::to_string(s.medals.size()) + " / " + std::to_string(TROPHY_N));
    for (size_t i = 0; i < s.medals.size() && i < 7; i++) { const TrophyDef& d = TROPHIES[s.medals[i]]; medal(dl, P2(346 + i * 58.f, 402), 21 * k, d.tier, d.glyph, true, 1); }
    std::string foot = "LoL Stats by CandyCaneChaos";
    float fw = fBody->CalcTextSizeA(16 * k, FLT_MAX, 0, foot.c_str()).x;
    dl->AddText(fBody, 16 * k, ImVec2(b.x - fw - 22 * k, b.y - 32 * k), U(TEXT, 0.75f), foot.c_str());
}

static void storyWindow() {
    if (!storyOpen) return;
    if (season.empty()) { storyOpen = false; return; } // you looked someone else up
    Story s = makeStory();
    enum { Title, Time, Champs, Best, Streak, Augs, Squad, Medals, Card };
    std::vector<int> slides = {Title, Time, Champs};
    if (s.best) slides.push_back(Best);
    if (s.bestStreak >= 2) slides.push_back(Streak);
    if (!s.augs.empty()) slides.push_back(Augs);
    if (!s.mates.empty()) slides.push_back(Squad);
    if (!s.medals.empty()) slides.push_back(Medals);
    slides.push_back(Card);
    if (const char* v = getenv("LOLSTATS_SHOT_VIEW"); v && !strncmp(v, "story:", 6)) storySlide = atoi(v + 6); // testing
    storySlide = std::clamp(storySlide, 0, (int)slides.size() - 1);
    int kind = slides[storySlide];

    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImVec2 o = vp->WorkPos, sz = vp->WorkSize, e(o.x + sz.x, o.y + sz.y);
    ImGui::OpenPopup("story");
    ImGui::SetNextWindowPos(o);
    ImGui::SetNextWindowSize(sz);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0.f);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, U(T().bottom, 1));
    bool visible = ImGui::BeginPopupModal("story", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    if (!visible) return;

    ImDrawList* dl = ImGui::GetWindowDrawList();
    bool calm = reduceMotion();
    float t = calm ? 10.f : (float)(now() - storyAt), u = std::min(sz.x / 1400, sz.y / 900), cx = o.x + sz.x / 2, cy = o.y + sz.y / 2;
    auto in = [&](float delay, float dur = 0.6f) { float p = std::clamp((t - delay) / dur, 0.f, 1.f); return 1 - powf(1 - p, 3); };
    auto fade = [](ImVec4 c, float a) { c.w *= a; return c; };
    auto line = [&](ImFont* f, float size, float y, ImVec4 c, const std::string& x, float delay) { // rises into place
        float a = in(delay);
        bigText(dl, f, size * u, cx, cy + y * u + (1 - a) * 30 * u, fade(c, a), x, sz.x * 0.92f);
    };
    auto icon = [&](const std::string& path, ImVec2 c, float r, ImVec4 ring, float a) { // round picture with a ring
        if (ImTextureID id = image(path)) dl->AddImageRounded(id, ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ImVec2(0, 0), ImVec2(1, 1), U(ImVec4(1, 1, 1, a)), r);
        else dl->AddCircleFilled(c, r, U(TEXT, 0.08f * a), 64);
        dl->AddCircle(c, r, U(fade(ring, a)), 64, 2.5f * u);
    };

    // backdrop: a champion's splash drifting slowly closer
    int art = 0;
    auto topN = [&](size_t i) { return s.top.empty() ? 0 : s.top[std::min(i, s.top.size() - 1)].id; };
    if (kind == Title || kind == Time) art = topN(0);
    if (kind == Best) art = s.best->champ;
    if (kind == Streak) art = topN(1);
    if (kind == Augs || kind == Squad) art = topN(2);
    drawBackground(dl);
    dl->AddRectFilled(o, e, U(T().bottom, 0.6f)); // the galaxy stays visible but never fights the text
    if (art) {
        float zoom = calm ? 0 : std::min(t, 30.f) * 0.0025f;
        artFill(dl, champArt(art, "uncenteredSplashPath"), ImVec2(o.x - sz.x * zoom, o.y - sz.y * zoom), ImVec2(e.x + sz.x * zoom, e.y + sz.y * zoom), (kind == Best ? 0.9f : 0.7f) * in(0, 0.9f));
        dl->AddRectFilledMultiColor(o, e, U(T().bottom, 0.35f), U(T().bottom, 0.35f), U(T().bottom, 0.95f), U(T().bottom, 0.95f));
    }
    for (int i = 0; i < 90; i++) { // gold dust rising
        float sp = 8 + hash(i, 71) * 26, tt = calm ? 0 : (float)now();
        float y = e.y - fmodf(hash(i, 72) * sz.y + tt * sp, sz.y), x = o.x + hash(i, 73) * sz.x + sinf(tt * 0.4f + i) * 12;
        dl->AddCircleFilled(ImVec2(x, y), (0.7f + hash(i, 74) * 1.8f) * u, U(i % 3 ? T().accent : T().glow, 0.10f + 0.35f * hash(i, 75)));
    }

    std::string name = str(obj(D, "summoner"), "gameName", "Summoner");
    char b[96];
    ImVec4 gold = rgb(0xf0c869);
    switch (kind) {
    case Title: {
        icon("/lol-game-data/assets/v1/profile-icons/" + std::to_string((int)num(obj(D, "summoner"), "profileIconId")) + ".jpg", ImVec2(cx, cy - 190 * u), 74 * u * (0.7f + 0.3f * in(0)), gold, in(0));
        line(fBold, 22, -86, gold, "SEASON WRAPPED  ·  SO FAR", 0.25f);
        line(fHuge, 92, -56, TEXT, name, 0.4f);
        line(fBig, 30, 66, MUTED, fmtInt(s.n) + " saved games, " + dateText(s.from, "%B %d") + " to " + dateText(s.to, "%B %d"), 0.6f);
        line(fBold, 20, 170, TEXT, "Click to start", 1.0f);
        break;
    }
    case Time: {
        line(fBig, 32, -230, MUTED, "You spent", 0);
        line(fHuge, 190, -190, gold, fmtInt(std::floor(s.hours * in(0.2f, 1.4f))) + (s.hours < 2 ? " hour" : " hours"), 0.15f);
        snprintf(b, sizeof b, "in game. That's %.1f full days.", s.hours / 24);
        line(fBig, 32, 48, TEXT, b, 0.7f);
        line(fBig, 28, 130, MUTED, std::to_string(s.wins) + " wins, " + std::to_string(s.n - s.wins) + " losses: a " + std::to_string(pct(s.wins, s.n)) + "% win rate", 1.1f);
        if (s.mostDay >= 3) line(fBig, 28, 178, MUTED, "Biggest day: " + std::to_string(s.mostDay) + " games on " + dateText(s.dayAt, "%B %d"), 1.5f);
        break;
    }
    case Champs: {
        line(fBig, 36, -390, TEXT, "Your champions", 0);
        int n = std::min<int>(5, (int)s.top.size());
        float gap = 14 * u, cw = std::min(236 * u, (sz.x * 0.94f - gap * (n - 1)) / std::max(n, 1)), full = n * cw + (n - 1) * gap;
        for (int i = 0; i < n; i++) {
            const Story::C& c = s.top[i];
            float a = in(0.15f + 0.14f * (n - 1 - i), 0.7f), h = (i == 0 ? 560 : 500 - i * 14) * u; // the favourite lands last and stands tallest
            ImVec2 p(cx - full / 2 + i * (cw + gap), cy - h / 2 + 20 * u + (1 - a) * 60 * u), q(p.x + cw, p.y + h);
            dl->AddRectFilled(p, q, U(P(0.8f * a)), 14 * u);
            artFill(dl, champArt(c.id, "uncenteredSplashPath"), p, q, a, 14 * u);
            dl->AddRectFilledMultiColor(ImVec2(p.x, q.y - 190 * u), q, U(T().bottom, 0), U(T().bottom, 0), U(T().bottom, 0.96f * a), U(T().bottom, 0.96f * a));
            dl->AddRect(p, q, U(i ? T().accent : gold, (i ? 0.5f : 1) * a), 14 * u, 0, (i ? 1.5f : 3) * u);
            float mx = (p.x + q.x) / 2;
            bigText(dl, fBig, 32 * u, mx, q.y - 112 * u, fade(i ? TEXT : gold, a), champName(c.id), cw - 16 * u);
            bigText(dl, fBold, 20 * u, mx, q.y - 68 * u, fade(TEXT, a), std::to_string(c.n) + (c.n == 1 ? " game" : " games"));
            bigText(dl, fBody, 18 * u, mx, q.y - 40 * u, fade(c.w * 2 >= c.n ? WIN : LOSS, a), std::to_string(pct(c.w, c.n)) + "% wins");
        }
        line(fBody, 22, 340, MUTED, std::to_string(s.champs) + " different champions in all", 1.1f);
        break;
    }
    case Best: {
        const Row& r = *s.best;
        line(fBold, 24, -230, gold, "YOUR BEST GAME", 0);
        line(fHuge, 84, -196, TEXT, champName(r.champ), 0.15f);
        line(fHuge, 130, -90, gold, std::to_string(r.k) + " / " + std::to_string(r.de) + " / " + std::to_string(r.a), 0.45f);
        line(fBig, 30, 80, TEXT, fmtInt(r.dmg) + " damage to champions in " + std::to_string((int)r.mins) + " minutes", 0.8f);
        line(fBig, 26, 126, r.win ? WIN : LOSS, std::string(r.win ? "Victory" : "Defeat") + "  ·  " + dateText(r.created, "%B %d") + "  ·  " + r.queue, 1.0f);
        break;
    }
    case Streak: {
        line(fBig, 32, -220, MUTED, "Nobody could stop you for", 0);
        line(fHuge, 170, -180, gold, std::to_string((int)std::lround(s.bestStreak * in(0.2f, 1.1f))) + " wins", 0.15f);
        line(fBig, 32, 36, TEXT, "in a row", 0.5f);
        int n = std::min(s.bestStreak, 20);
        float q = 44 * u, x = cx - (n * (q + 8 * u) - 8 * u) / 2;
        for (int i = 0; i < n; i++) {
            float a = in(0.5f + 0.08f * i, 0.35f), r = q / 2 * a;
            ImVec2 c(x + i * (q + 8 * u) + q / 2, cy + 130 * u);
            dl->AddRectFilled(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), U(WIN, a), 8 * u);
            ImVec2 ts = fBold->CalcTextSizeA(22 * u, FLT_MAX, 0, "W");
            if (a > 0.8f) dl->AddText(fBold, 22 * u, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), U(rgb(0x06101f)), "W");
        }
        std::string f = dateText(s.streakFrom, "%B %d"), g = dateText(s.streakTo, "%B %d");
        line(fBody, 22, 180, MUTED, f == g ? "all on " + f : f + " to " + g, 1.2f);
        break;
    }
    case Augs: {
        line(fBig, 32, -270, MUTED, "The augment you couldn't resist", 0);
        const Story::C& a0 = s.augs[0];
        auto draw = [&](int id, ImVec2 c, float r, float a) {
            auto it = augs.find(id);
            for (int g = 5; g >= 1; g--) dl->AddCircleFilled(c, r * (1 + g * 0.1f), U(fade(augCol(id), 0.06f * a)), 64);
            dl->AddCircleFilled(c, r, U(P(0.9f * a)), 64);
            icon(it == augs.end() ? "" : it->second.icon, c, r, augCol(id), a);
        };
        draw(a0.id, ImVec2(cx, cy - 110 * u), 92 * u * (0.7f + 0.3f * in(0.15f)), in(0.15f));
        line(fHuge, 70, 10, augCol(a0.id), augName(a0.id), 0.4f);
        line(fBig, 28, 100, TEXT, "taken in " + std::to_string(a0.n) + (a0.n == 1 ? " game" : " games") + ", winning " + std::to_string(pct(a0.w, a0.n)) + "%", 0.6f);
        int n = std::min<int>(4, (int)s.augs.size() - 1);
        for (int i = 0; i < n; i++) {
            float a = in(0.9f + 0.12f * i), x = cx + (i - (n - 1) / 2.f) * 230 * u;
            draw(s.augs[i + 1].id, ImVec2(x, cy + 215 * u), 34 * u, a);
            bigText(dl, fBold, 19 * u, x, cy + 258 * u, fade(TEXT, a), augName(s.augs[i + 1].id), 220 * u);
            bigText(dl, fBody, 17 * u, x, cy + 284 * u, fade(MUTED, a), std::to_string(s.augs[i + 1].n) + (s.augs[i + 1].n == 1 ? " game" : " games"));
        }
        break;
    }
    case Squad: {
        line(fBig, 32, -270, MUTED, "You weren't alone", 0);
        auto& [who, c] = s.mates[0];
        line(fHuge, 96, -220, gold, who.substr(0, who.find('#')), 0.15f);
        line(fBig, 30, -90, TEXT, std::to_string(c.n) + " games together, winning " + std::to_string(pct(c.w, c.n)) + "%", 0.5f);
        for (size_t i = 1; i < s.mates.size() && i < 6; i++) {
            auto& [mate, m] = s.mates[i];
            float a = in(0.7f + 0.12f * i), y = cy + (-20 + (float)i * 58) * u, w = 620 * u;
            ImVec2 p(cx - w / 2 - (1 - a) * 60 * u, y), q(p.x + w, y + 48 * u);
            dl->AddRectFilled(p, q, U(P(0.75f * a)), 10 * u);
            dl->AddRectFilled(p, ImVec2(p.x + w * m.n / (float)c.n * a, q.y), U(T().accent, 0.22f * a), 10 * u);
            std::string nm = mate.substr(0, mate.find('#')), v = std::to_string(m.n) + " games  ·  " + std::to_string(pct(m.w, m.n)) + "%";
            dl->AddText(fBold, 22 * u, ImVec2(p.x + 16 * u, y + 10 * u), U(fade(TEXT, a)), nm.c_str());
            dl->AddText(fBody, 20 * u, ImVec2(q.x - 16 * u - fBody->CalcTextSizeA(20 * u, FLT_MAX, 0, v.c_str()).x, y + 12 * u), U(fade(MUTED, a)), v.c_str());
        }
        break;
    }
    case Medals: {
        line(fBig, 36, -300, TEXT, "You unlocked " + std::to_string(s.medals.size()) + " of " + std::to_string(TROPHY_N) + " trophies", 0);
        int n = std::min<int>(10, (int)s.medals.size()), per = std::min(5, n);
        for (int i = 0; i < n; i++) {
            const TrophyDef& d = TROPHIES[s.medals[i]];
            int row = i / per, inRow = std::min(per, n - row * per);
            float a = in(0.2f + 0.1f * i), x = cx + (i % per - (inRow - 1) / 2.f) * 236 * u, y = cy + (-120 + row * 250) * u;
            medal(dl, ImVec2(x, y), 68 * u * (0.6f + 0.4f * a), d.tier, d.glyph, true, 1, a);
            bigText(dl, fBold, 22 * u, x, y + 92 * u, fade(TEXT, a), d.name, 220 * u);
            bigText(dl, fBody, 17 * u, x, y + 122 * u, fade(MUTED, a), d.how, 226 * u);
        }
        break;
    }
    case Card: {
        float a = in(0, 0.7f), W = std::floor(std::min({1200 * u, sz.x * 0.9f, (sz.y - 260 * u) * 900 / 480})), H = std::floor(W * 480 / 900);
        ImVec2 p(std::floor(cx - W / 2), std::floor(cy - H / 2 - 20 * u + (1 - a) * 40 * u));
        drawWrappedCard(dl, s, p, W, H);
        ImGuiStyle& st = ImGui::GetStyle();
        float by = p.y + H + 16 * u, bw = ImGui::CalcTextSize("Save picture + copy").x + ImGui::CalcTextSize("Watch again").x + st.FramePadding.x * 4 + st.ItemSpacing.x;
        ImGui::SetCursorScreenPos(ImVec2(cx - bw / 2, by));
        if (button("Save picture + copy", true)) {
            std::string safe;
            for (char ch : name) safe += (isalnum((unsigned char)ch) || (unsigned char)ch >= 0x80) ? ch : '-';
            g_capture = Capture{};
            g_capture.pending = true, g_capture.x0 = p.x, g_capture.y0 = p.y, g_capture.x1 = p.x + W, g_capture.y1 = p.y + H;
            g_capture.name = "LoLStats-wrapped-" + safe + "-" + dateText((double)time(nullptr) * 1000, "%Y%m%d-%H%M%S");
        }
        ImGui::SameLine();
        if (ImGui::Button("Watch again")) storySlide = 0, storyAt = now();
        if (g_capture.done) {
            std::string m = g_capture.ok ? "Saved to Pictures\\LoL Stats and copied, ready to paste into Discord." : g_capture.result;
            dl->AddText(ImVec2(cx - ImGui::CalcTextSize(m.c_str()).x / 2, by + ImGui::GetFrameHeight() + 8), U(g_capture.ok ? WIN : LOSS), m.c_str());
        }
        break;
    }
    }

    // where you are, and how to move
    int n = (int)slides.size();
    float bw = std::min(90 * u, (sz.x * 0.7f) / n), x0 = cx - (n * bw + (n - 1) * 6 * u) / 2;
    for (int i = 0; i < n; i++) {
        ImVec2 p(x0 + i * (bw + 6 * u), o.y + 22 * u);
        dl->AddRectFilled(p, ImVec2(p.x + bw, p.y + 4 * u), U(i <= storySlide ? gold : TEXT, i <= storySlide ? 0.95f : 0.22f), 2 * u);
    }
    const char* hint = kind == Card ? "Left arrow to go back  ·  Esc to close" : "Click or press Space for the next one  ·  Left arrow to go back  ·  Esc to close";
    dl->AddText(ImVec2(cx - ImGui::CalcTextSize(hint).x / 2, e.y - 34 * u), U(MUTED, 0.7f), hint);
    ImGui::SetCursorScreenPos(ImVec2(e.x - ImGui::CalcTextSize("Close").x - ImGui::GetStyle().FramePadding.x * 2 - 18, o.y + 14));
    bool close = ImGui::Button("Close") || ImGui::IsKeyPressed(ImGuiKey_Escape);
    int go = 0;
    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_Space)) go = 1;
    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_Backspace)) go = -1;
    if (ImGui::IsMouseClicked(0) && !ImGui::IsAnyItemHovered() && kind != Card && now() - storyAt > 0.15) go = ImGui::GetIO().MousePos.x < o.x + sz.x * 0.25f ? -1 : 1; // the left quarter goes back
    int to = std::clamp(storySlide + go, 0, n - 1);
    if (to != storySlide) storySlide = to, storyAt = now(), g_capture.done = false;
    if (close) storyOpen = false, ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ---------- today's session ----------

static double dayStartMs() { // a gaming day runs from 5 AM, so a late night still counts as "today"
    time_t t = time(nullptr);
    tm lt{};
    localtime_s(&lt, &t);
    if (lt.tm_hour < 5) {
        t -= 86400;
        localtime_s(&lt, &t);
    }
    lt.tm_hour = 5, lt.tm_min = lt.tm_sec = 0;
    return (double)mktime(&lt) * 1000;
}

static json soloNow() { // your current Solo/Duo rank as an LP point
    for (const json& q : arr(obj(D, "ranked"), "queues"))
        if (str(q, "queueType") == "RANKED_SOLO_5x5" && !str(q, "tier").empty() && str(q, "tier") != "NONE")
            return json{{"tier", str(q, "tier")}, {"div", str(q, "division")}, {"lp", num(q, "leaguePoints")}};
    return json();
}

static void todayPanel(float w, float h) {
    double start = dayStartMs();
    const std::vector<Row>& pool = season.empty() ? real : season;
    std::vector<const Row*> today;
    for (const Row& r : pool) if (r.created >= start) today.push_back(&r);
    bool last = false; // no games yet today: show the last day you played instead of an empty panel
    if (today.empty() && !pool.empty()) {
        double t0 = pool[0].created, s0 = start;
        while (s0 > t0) s0 -= 86400000.0;
        for (const Row& r : pool) if (r.created >= s0 && r.created < s0 + 86400000.0) today.push_back(&r);
        last = !today.empty();
        if (last) start = s0;
    }
    if (beginPanel("today", w, h)) {
        if (last) heading("Last session", dateText(start, "%A, %b %d") + "  ·  no games yet today");
        else heading("Today's session", "since 5 AM");
        if (today.empty()) muted("No games yet today. Good luck out there!");
        else {
            int wins = 0;
            double mins = 0;
            for (auto* r : today) wins += r->win, mins += r->mins;
            int n = (int)today.size();
            ImGui::PushFont(fBig);
            textCol(WIN, std::to_string(wins) + "W");
            ImGui::SameLine(0, 6);
            textCol(LOSS, std::to_string(n - wins) + "L");
            ImGui::PopFont();
            ImGui::SameLine(0, 18);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);
            muted("%d%% win rate  ·  %dh %02dm played", pct(wins, n), (int)mins / 60, (int)mins % 60);
            // LP today: the last snapshot before today (or the first one today) against now
            const json *base = nullptr, *cur = nullptr;
            for (const json& p : arr(obj(D, "history"), "lp")) {
                if (str(p, "queue") != "RANKED_SOLO_5x5") continue;
                if (num(p, "t") < start || !base) base = &p;
                cur = &p;
            }
            if (base && cur && base != cur) {
                int d = rankValue(*cur) - rankValue(*base);
                ImGui::SameLine(0, 18);
                textCol(d >= 0 ? WIN : LOSS, (d >= 0 ? "+" : "") + std::to_string(d) + (last ? " LP that day" : " LP today"));
            }
            // the games as champion icons in one row, oldest -> newest, with a win/loss ring; KDA under each when it fits
            ImGui::Spacing();
            float avail = ImGui::GetContentRegionAvail().x, cell = std::clamp(avail / n, 40.f, 66.f);
            int shownN = n <= (int)(avail / cell) ? n : std::max(1, (int)((avail - 90) / cell)), skip = n - shownN; // too many: the newest, + a count
            bool labels = cell >= ImGui::CalcTextSize("10/10/10").x + 6;
            float R = cell * 0.4f;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            for (int i = 0; i < shownN; i++) {
                const Row* r = today[shownN - 1 - i];
                if (i) ImGui::SameLine(0, 0);
                ImVec2 p = ImGui::GetCursorScreenPos();
                ImGui::PushID(i);
                if (ImGui::InvisibleButton("t", ImVec2(cell, R * 2 + (labels ? 24 : 6)))) reportGame = r->gameId;
                float in = intro(0.3f + i * 0.05f, 0.5f);
                ImVec2 c(p.x + cell / 2, p.y + R + 1);
                ImVec4 rc = r->win ? WIN : LOSS;
                dl->AddCircleFilled(c, R + 1, U(rc, 0.18f * in));
                if (ImTextureID t = image(champIcon(r->champ))) dl->AddImageRounded(t, ImVec2(c.x - R + 3, c.y - R + 3), ImVec2(c.x + R - 3, c.y + R - 3), ImVec2(0, 0), ImVec2(1, 1), U(ImVec4(1, 1, 1, in)), R);
                dl->AddCircle(c, R - 1.5f, U(rc, in), 0, 2.5f);
                char k[24];
                snprintf(k, sizeof k, "%d/%d/%d", r->k, r->de, r->a);
                ImVec2 ks = ImGui::CalcTextSize(k);
                if (labels) dl->AddText(ImVec2(c.x - ks.x / 2, p.y + R * 2 + 4), U(MUTED, in), k);
                tip(champName(r->champ) + (r->win ? "  ·  Victory" : "  ·  Defeat"), std::string(k) + "  ·  " + r->when + "  ·  click for the report card");
                ImGui::PopID();
            }
            if (skip) { ImGui::SameLine(); muted("+%d earlier", skip); }
            // best game: the highest KDA, wins first
            const Row* best = nullptr;
            for (auto* r : today) if (!best || r->win > best->win || (r->win == best->win && r->kda() > best->kda())) best = r;
            if (best && n >= 2) {
                ImGui::Spacing();
                imageBox(champIcon(best->champ), 22, 11);
                ImGui::SameLine();
                textCol(T().accent, "Best game:");
                ImGui::SameLine();
                ImGui::Text("%s  %d/%d/%d  ·  %.2f KDA  ·  %s dmg", champName(best->champ).c_str(), best->k, best->de, best->a, best->kda(), compact(best->dmg).c_str());
            }
            bool tilt = !last && n >= 3 && !today[0]->win && !today[1]->win && !today[2]->win;
            if (tilt && (!prefs.contains("tiltNudge") || truthy(prefs, "tiltNudge")))
                textCol(rgb(0xf0a030), "3 losses in a row. Maybe take a short break: stretch, grab some water.");
        }
    }
    endPanel();
}

// ---------- goals ----------

static bool goalsEdit = false;
static const char* GOAL_RANKS[] = {"None", "Iron IV", "Iron III", "Iron II", "Iron I", "Bronze IV", "Bronze III", "Bronze II", "Bronze I", "Silver IV", "Silver III",
                                   "Silver II", "Silver I", "Gold IV", "Gold III", "Gold II", "Gold I", "Platinum IV", "Platinum III", "Platinum II", "Platinum I",
                                   "Emerald IV", "Emerald III", "Emerald II", "Emerald I", "Diamond IV", "Diamond III", "Diamond II", "Diamond I", "Master"};
static int goalRankValue(int idx) { return idx >= 29 ? 2800 : (idx - 1) * 100; } // index 1 = Iron IV = 0

static double recentAvg(int n, double (*f)(const Row&)) {
    double s = 0;
    int k = 0;
    for (const Row& r : real) { if (k == n) break; s += f(r), k++; }
    return k ? s / k : 0;
}

static void goalsPanel(float w, float h) {
    const json& g = obj(prefs, "goals");
    if (beginPanel("goals", w, h)) {
        heading("Goals");
        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 50);
        if (ImGui::SmallButton(g.empty() ? "Set" : "Edit")) goalsEdit = true;
        int rk = (int)num(g, "rank");
        double cs = num(g, "cs"), kda = num(g, "kda"), wr = num(g, "wr");
        if (!rk && !cs && !kda && !wr) muted("Pick something to work toward: a rank, CS per minute, KDA or win rate.");
        float bw = ImGui::GetContentRegionAvail().x;
        auto line = [&](const std::string& label, float frac, const std::string& detail) {
            ImGui::TextUnformatted(label.c_str());
            ImGui::SameLine();
            muted("%s", detail.c_str());
            bar(frac * intro(0.4f), bw, 6, frac >= 1 ? WIN : T().accent);
        };
        if (rk) {
            json now = soloNow();
            int target = goalRankValue(rk), cur = now.is_null() ? 0 : rankValue(now), from = (int)num(g, "rankFrom", cur);
            float f = cur >= target ? 1 : target > from ? (float)(cur - from) / (target - from) : 0;
            line(std::string("Reach ") + GOAL_RANKS[rk], std::max(0.f, f), cur >= target ? "reached!" : std::to_string(target - cur) + " LP to go");
        }
        char lb[48], b[64];
        if (cs) {
            double v = recentAvg(10, [](const Row& r) { return r.cs / std::max(r.mins, 1.0); });
            snprintf(lb, sizeof lb, "%.1f CS per minute", cs), snprintf(b, sizeof b, "%.1f now (last 10 games)", v);
            line(lb, (float)(v / cs), b);
        }
        if (kda) {
            double v = recentAvg(10, [](const Row& r) { return r.kda(); });
            snprintf(lb, sizeof lb, "%.1f KDA", kda), snprintf(b, sizeof b, "%.2f now (last 10 games)", v);
            line(lb, (float)(v / kda), b);
        }
        if (wr) {
            double v = recentAvg(20, [](const Row& r) { return r.win ? 100.0 : 0.0; });
            snprintf(lb, sizeof lb, "%d%% win rate", (int)wr), snprintf(b, sizeof b, "%.0f%% now (last 20 games)", v);
            line(lb, (float)(v / wr), b);
        }
    }
    endPanel();
}

static void goalsWindow() {
    if (!goalsEdit) return;
    ImGui::OpenPopup("Goals");
    ImGui::SetNextWindowSize(ImVec2(420, 0));
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Goals", &goalsEdit, ImGuiWindowFlags_AlwaysAutoResize)) {
        static int rk = 0;
        static float cs = 0, kda = 0;
        static int wr = 0;
        if (ImGui::IsWindowAppearing()) {
            const json& g = obj(prefs, "goals");
            rk = (int)num(g, "rank"), cs = (float)num(g, "cs"), kda = (float)num(g, "kda"), wr = (int)num(g, "wr");
        }
        muted("Leave a goal at 0 (or None) to skip it.");
        ImGui::Combo("Solo/Duo rank", &rk, GOAL_RANKS, IM_ARRAYSIZE(GOAL_RANKS));
        ImGui::SliderFloat("CS per minute", &cs, 0, 10, cs ? "%.1f" : "off");
        ImGui::SliderFloat("KDA", &kda, 0, 8, kda ? "%.1f" : "off");
        ImGui::SliderInt("Win rate %", &wr, 0, 80, wr ? "%d%%" : "off");
        if (button("Save", true)) {
            json now = soloNow();
            int fromOld = (int)num(obj(prefs, "goals"), "rankFrom", -1);
            prefs["goals"] = json{{"rank", rk}, {"cs", std::round(cs * 10) / 10}, {"kda", std::round(kda * 10) / 10}, {"wr", wr},
                                  {"rankFrom", fromOld >= 0 && rk == (int)num(obj(prefs, "goals"), "rank") ? fromOld : (now.is_null() ? 0 : rankValue(now))}};
            savePrefs();
            goalsEdit = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) goalsEdit = false;
        ImGui::EndPopup();
    }
}

// ---------- augments (ARAM: Mayhem and Arena, from your saved games) ----------

static void augmentSection() {
    struct A { int n = 0, w = 0; };
    std::map<int, A> one;
    std::map<std::pair<int, int>, A> two;
    std::map<int, std::map<int, A>> perChamp;
    int games = 0;
    for (const Row& r : season.empty() ? real : season) {
        auto ids = augIds(r.st);
        if (ids.empty()) continue;
        games++;
        std::sort(ids.begin(), ids.end());
        for (size_t i = 0; i < ids.size(); i++) {
            one[ids[i]].n++, one[ids[i]].w += r.win;
            perChamp[r.champ][ids[i]].n++, perChamp[r.champ][ids[i]].w += r.win;
            for (size_t j = i + 1; j < ids.size(); j++) two[{ids[i], ids[j]}].n++, two[{ids[i], ids[j]}].w += r.win;
        }
    }
    if (games < 3) return;
    // the players you've met: for each augment, the game mode it was picked most in
    struct M { int n = 0, w = 0, of = 0; };
    auto met = [](int id) {
        M best;
        for (auto& [mode, mm] : obj(metData, "modes").items()) {
            const json& a = obj(obj(mm, "augs"), std::to_string(id).c_str());
            if ((int)num(a, "n") > best.n) best = {(int)num(a, "n"), (int)num(a, "w"), (int)num(mm, "players")};
        }
        return best;
    };
    int metPlayers = (int)num(metData, "players"), metRead = (int)num(metData, "read");
    std::string sub = std::to_string(games) + " of your games with augments";
    if (metRead > 0) {
        int picks = 0;
        for (auto& [mode, mm] : obj(metData, "modes").items()) picks += (int)num(mm, "players");
        sub += "  ·  Met: " + fmtInt(picks) + " games of " + fmtInt(metRead) + " players you've played with or against";
        if (metRead < metPlayers) {
            std::string why = str(metData, "why");
            if (truthy(metData, "scanning")) sub += " (reading " + std::to_string(metRead) + "/" + std::to_string(metPlayers) + ")";
            else sub += " (read " + std::to_string(metRead) + "/" + std::to_string(metPlayers) + (why.empty() ? "; continues on the next refresh" : ": " + why) + ")";
        }
    } else if (metPlayers > 0) sub += "  ·  reading the games of " + std::to_string(metPlayers) + " players you've met...";
    heading("Augments", sub);
    if (button("Open the augment book", true)) bookOpen = true;
    float gap = ImGui::GetStyle().ItemSpacing.x, lw = pageW * 0.5f - gap / 2;

    std::vector<std::pair<int, A>> list(one.begin(), one.end());
    std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.second.n != b.second.n ? a.second.n > b.second.n : a.second.w > b.second.w; });
    if (list.size() > 10) list.resize(10);
    if (beginPanel("augs1", lw)) {
        heading("Your most picked");
        bool showMet = metRead > 0;
        if (ImGui::BeginTable("au", showMet ? 5 : 3, ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("Augment", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Games");
            ImGui::TableSetupColumn("Your win");
            if (showMet) ImGui::TableSetupColumn("Met pick"), ImGui::TableSetupColumn("Met win");
            ImGui::TableHeadersRow();
            for (auto& [id, a] : list) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(id);
                augIcon(id, 22);
                ImGui::PopID();
                ImGui::SameLine();
                augLink(id);
                ImGui::TableNextColumn(); ImGui::Text("%d", a.n);
                ImGui::TableNextColumn(); textCol(a.w * 2 >= a.n ? WIN : LOSS, std::to_string(pct(a.w, a.n)) + "%");
                bar(a.w / (float)a.n * intro(0.4f), 60, 4, a.w * 2 >= a.n ? WIN : LOSS);
                if (showMet) {
                    M m = met(id);
                    ImGui::TableNextColumn();
                    if (m.n) { ImGui::Text("%d%%", pct(m.n, m.of)); tip(fmtInt(m.n) + " of " + fmtInt(m.of) + " games by players you've met"); }
                    else muted("-");
                    ImGui::TableNextColumn();
                    if (m.n >= 5) {
                        textCol(m.w * 2 >= m.n ? WIN : LOSS, std::to_string(pct(m.w, m.n)) + "%");
                        tip(fmtInt(m.w) + " wins in " + fmtInt(m.n) + " games");
                    } else muted("-");
                }
            }
            ImGui::EndTable();
        }
    }
    endPanel();
    ImGui::SameLine();

    std::vector<std::pair<std::pair<int, int>, A>> pairs;
    for (auto& [k, a] : two) if (a.n >= 2) pairs.push_back({k, a});
    std::sort(pairs.begin(), pairs.end(), [](auto& a, auto& b) {
        double x = a.second.w / (double)a.second.n, y = b.second.w / (double)b.second.n;
        return x != y ? x > y : a.second.n > b.second.n;
    });
    if (pairs.size() > 6) pairs.resize(6);
    if (beginPanel("augs2", pageW - lw - gap)) {
        heading("Best together", "augment pairs you took 2+ times");
        if (pairs.empty()) muted("Take the same two augments together twice and they'll show up here.");
        for (auto& [k, a] : pairs) {
            ImGui::PushID(k.first * 7919 + k.second);
            augIcon(k.first, 22);
            ImGui::SameLine(0, 2);
            augIcon(k.second, 22);
            ImGui::SameLine();
            ImGui::TextUnformatted((augName(k.first) + " + " + augName(k.second)).c_str());
            ImGui::SameLine();
            muted("%d games  ·", a.n);
            ImGui::SameLine();
            textCol(a.w * 2 >= a.n ? WIN : LOSS, std::to_string(pct(a.w, a.n)) + "%");
            ImGui::PopID();
        }
        // best augment on each of your most-played augment champions
        std::vector<std::pair<int, int>> champsByGames;
        for (auto& [c, m] : perChamp) { int n = 0; for (auto& [_, a] : m) n = std::max(n, a.n); champsByGames.push_back({n, c}); }
        std::sort(champsByGames.rbegin(), champsByGames.rend());
        bool title = false;
        for (size_t i = 0; i < champsByGames.size() && i < 4; i++) {
            int c = champsByGames[i].second, best = 0;
            A ba;
            for (auto& [id, a] : perChamp[c])
                if (a.n >= 2 && (a.w * ba.n > ba.w * a.n || (a.w * ba.n == ba.w * a.n && a.n > ba.n) || !best)) best = id, ba = a;
            if (!best) continue;
            if (!title) { ImGui::Spacing(); heading("Best on your champions"); title = true; }
            ImGui::PushID(c);
            imageBox(champIcon(c), 22, 11);
            ImGui::SameLine();
            ImGui::TextUnformatted(champName(c).c_str());
            ImGui::SameLine();
            augIcon(best, 22);
            ImGui::SameLine();
            augLink(best);
            ImGui::SameLine();
            muted("%d games  ·  %d%%", ba.n, pct(ba.w, ba.n));
            ImGui::PopID();
        }
        // the augments that win most for everyone you've met (ARAM: Mayhem, 50+ picks so luck evens out)
        std::vector<std::pair<double, int>> top;
        const json& kiwi = obj(obj(metData, "modes"), "KIWI");
        for (auto& [k, a] : obj(kiwi, "augs").items())
            if (num(a, "n") >= 50) top.push_back({num(a, "w") / num(a, "n"), std::atoi(k.c_str())});
        std::sort(top.rbegin(), top.rend());
        if (!top.empty()) {
            ImGui::Spacing();
            heading("Top win rates in Mayhem", "players you've met, augments picked 50+ times");
            for (size_t i = 0; i < top.size() && i < 5; i++) {
                int id = top[i].second;
                const json& a = obj(obj(kiwi, "augs"), std::to_string(id).c_str());
                M m{(int)num(a, "n"), (int)num(a, "w")};
                ImGui::PushID(id + 900000);
                augIcon(id, 22);
                ImGui::SameLine();
                augLink(id);
                ImGui::SameLine();
                muted("%s games  ·", fmtInt(m.n).c_str());
                ImGui::SameLine();
                textCol(WIN, std::to_string(pct(m.w, m.n)) + "%");
                ImGui::PopID();
            }
        }
    }
    endPanel();
}

// ---------- augment page: one augment across the players you've met and your own games ----------

static void augmentPage() {
    static int shownFor = 0;
    static std::shared_ptr<Pending> req;
    static json detail;
    if (!openAug) { shownFor = 0; return; }
    if (shownFor != openAug) shownFor = openAug, detail = json(), req = fetch("/api/metaug?id=" + std::to_string(openAug));
    if (req && req->ready()) { if (req->resp.status == 200) detail = req->resp.data(); req.reset(); }
    ImGui::OpenPopup("aug");
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::min(640.f, ds.x - 60), std::min(720.f, ds.y - 80)), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(ds.x / 2, ds.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    bool keep = true;
    int id = openAug;
    ImGui::PushStyleColor(ImGuiCol_PopupBg, U(T().bottom, 0.98f));
    if (ImGui::BeginPopupModal("aug", &keep, ImGuiWindowFlags_NoTitleBar)) {
        augIcon(id, 56);
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::PushFont(fBig); textCol(augCol(id), augName(id)); ImGui::PopFont();
        auto it = augs.find(id);
        if (it != augs.end() && !it->second.rarity.empty()) {
            std::string r = it->second.rarity; // "kGold" -> "Gold"
            if (r.size() > 1 && r[0] == 'k') r = r.substr(1);
            muted("%s augment", r.c_str());
        }
        ImGui::EndGroup();
        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - 30);
        if (ImGui::Button(" X ")) keep = false;
        ImGui::Spacing();

        // your own games with it
        int n = 0, w = 0;
        std::map<int, int> onChamp;
        for (const Row& r : season.empty() ? real : season) {
            auto ids = augIds(r.st);
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) continue;
            n++, w += r.win, onChamp[r.champ]++;
        }
        heading("You");
        if (!n) muted("You haven't taken this augment in your saved games.");
        else {
            ImGui::Text("%d games  ·", n);
            ImGui::SameLine();
            textCol(w * 2 >= n ? WIN : LOSS, std::to_string(pct(w, n)) + "% win rate");
            for (auto& [c, k] : onChamp) {
                ImGui::PushID(c);
                imageBox(champIcon(c), 22, 11);
                tip(champName(c) + ": " + std::to_string(k) + (k == 1 ? " game" : " games"));
                ImGui::PopID();
                ImGui::SameLine();
            }
            ImGui::NewLine();
        }

        ImGui::Spacing();
        int mn = (int)num(detail, "n"), mw = (int)num(detail, "w");
        heading("Players you've met", mn ? fmtInt(mn) + " games with this augment" : "");
        if (detail.is_null()) muted("Loading...");
        else if (!mn) muted("None of the players you've met have taken it yet.");
        else {
            textCol(mw * 2 >= mn ? WIN : LOSS, std::to_string(pct(mw, mn)) + "% win rate");
            auto top = [&](const char* key, int minN, size_t count, auto draw) {
                std::vector<std::tuple<double, int, int, int>> list;
                for (auto& [k, a] : obj(detail, key).items())
                    if (num(a, "n") >= minN) list.push_back({num(a, "w") / num(a, "n"), std::atoi(k.c_str()), (int)num(a, "n"), (int)num(a, "w")});
                std::sort(list.rbegin(), list.rend());
                if (list.empty()) muted("Not enough games yet (each needs %d+).", minN);
                for (size_t i = 0; i < list.size() && i < count; i++) {
                    auto [rate, k, cn, cw] = list[i];
                    ImGui::PushID(k);
                    draw(k);
                    ImGui::SameLine();
                    muted("%d games  ·", cn);
                    ImGui::SameLine();
                    textCol(cw * 2 >= cn ? WIN : LOSS, std::to_string(pct(cw, cn)) + "%");
                    ImGui::PopID();
                }
            };
            ImGui::Spacing();
            heading("Best champions with it", "5+ games");
            top("champs", 5, 8, [](int c) { imageBox(champIcon(c), 22, 11); ImGui::SameLine(); ImGui::TextUnformatted(champName(c).c_str()); });
            ImGui::Spacing();
            heading("Best paired with", "taken together 5+ times");
            top("pairs", 5, 8, [](int a) { augIcon(a, 22); ImGui::SameLine(); augLink(a); });
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) keep = false;
        ImGui::EndPopup();
    }
    ImGui::PopStyleColor();
    if (!keep) { if (openAug == id) openAug = 0; ImGui::CloseCurrentPopup(); }
}

// ---------- collections: the augment book, the champion wall and the banner picker ----------

static bool beginGallery(const char* id, bool& open, const std::string& title, const std::string& sub) {
    ImGui::OpenPopup(id);
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::min(1320.f, ds.x - 40), ds.y - 50), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(ds.x / 2, ds.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, U(T().bottom, 0.985f));
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize)) { ImGui::PopStyleColor(); return false; }
    ImVec2 at = ImGui::GetCursorPos();
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize(" X ").x - ImGui::GetStyle().FramePadding.x * 2);
    if (ImGui::Button(" X ") || ImGui::IsKeyPressed(ImGuiKey_Escape)) open = false;
    ImGui::SetCursorPos(at);
    heading(title.c_str());
    muted("%s", sub.c_str());
    return true;
}
static void endGallery(bool open) {
    if (!open) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    ImGui::PopStyleColor();
}

// Text centred on cx, on two lines if it's too long for one, shrunk if even that isn't enough.
static void centred(ImDrawList* dl, ImFont* f, float fs, float cx, float y, float maxW, ImVec4 c, const std::string& s) {
    std::vector<std::string> lines = {s};
    auto width = [&](const std::string& x) { return f->CalcTextSizeA(fs, FLT_MAX, 0, x.c_str()).x; };
    if (width(s) > maxW) {
        size_t cut = std::string::npos;
        for (size_t i = s.find(' '); i != std::string::npos; i = s.find(' ', i + 1))
            if (cut == std::string::npos || std::abs((int)i * 2 - (int)s.size()) < std::abs((int)cut * 2 - (int)s.size())) cut = i;
        if (cut != std::string::npos) lines = {s.substr(0, cut), s.substr(cut + 1)};
    }
    for (const std::string& l : lines) {
        float w = width(l), k = std::min(1.f, maxW / std::max(w, 1.f));
        dl->AddText(f, fs * k, ImVec2(cx - w * k / 2, y), U(c), l.c_str());
        y += fs * 1.08f;
    }
}

// Lays out equal cards in a scrolling area and calls draw(index, top left) for the ones on screen only,
// so a long wall never loads hundreds of pictures at once. Returns the clicked card, or -1.
static int cardGrid(const char* id, int count, float want, float ratio, const std::function<void(int, ImDrawList*, ImVec2, ImVec2, bool)>& draw) {
    int clicked = -1;
    ImGui::BeginChild(id, ImVec2(0, 0), 0, 0);
    float gap = 12 * ImGui::GetFontSize() / 17, w = ImGui::GetContentRegionAvail().x - 6;
    int cols = std::max(2, (int)((w + gap) / (want + gap)));
    float cw = std::floor((w - gap * (cols - 1)) / cols), ch = std::floor(cw * ratio);
    ImVec2 o = ImGui::GetCursorPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int i = 0; i < count; i++) {
        ImGui::SetCursorPos(ImVec2(o.x + (i % cols) * (cw + gap), o.y + 4 + (i / cols) * (ch + gap)));
        if (!ImGui::IsRectVisible(ImVec2(cw, ch))) continue;
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("card", ImVec2(cw, ch))) clicked = i;
        bool hov = ImGui::IsItemHovered();
        if (hov) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        if (hov && !reduceMotion()) a.y -= 3, b.y -= 3;
        draw(i, dl, a, b, hov);
        ImGui::PopID();
    }
    ImGui::SetCursorPos(ImVec2(o.x, o.y + 4 + (count + cols - 1) / cols * (ch + gap)));
    ImGui::Dummy(ImVec2(1, 1));
    ImGui::EndChild();
    return clicked;
}

// Mayhem's augments are numbered 1000 to 3999. shortcut: Riot's list doesn't say which are in the current patch, so
// a few may be retired; if that bothers people, count only ones somebody you've met has taken.
static std::vector<int> bookIds(const std::string& rarity) {
    std::vector<int> ids;
    for (auto& [id, a] : augs)
        if (((id >= 1000 && id < 4000) || mayhemAugs.count(id)) && a.rarity != "kEventChoice" && (rarity.empty() || a.rarity == rarity)) ids.push_back(id);
    return ids;
}
static int bookTaken(const std::vector<int>& ids) {
    int n = 0;
    for (int id : ids) n += (int)mayhemAugs.count(id);
    return n;
}

static void augmentBook() {
    if (!bookOpen || openAug) return; // an augment's own page opens on top; the book comes back after it
    static const char *RN[] = {"All", "Prismatic", "Gold", "Silver"}, *RK[] = {"", "kPrismatic", "kGold", "kSilver"};
    static int tier = 0, show = 0;
    if (const char* v = getenv("LOLSTATS_SHOT_VIEW"); v && !strcmp(v, "bookmissing")) show = 2;
    std::vector<int> all = bookIds("");
    int have = bookTaken(all);
    if (beginGallery("book", bookOpen, "Augment book", std::to_string(have) + " of " + std::to_string(all.size()) + " Mayhem augments taken in your saved games. Click one for its page.")) {
        bar((float)have / std::max<size_t>(all.size(), 1), ImGui::GetContentRegionAvail().x, 7, T().accent);
        ImGui::Spacing();
        for (int i = 0; i < 4; i++) {
            std::vector<int> ids = bookIds(RK[i]);
            if (i) ImGui::SameLine();
            if (button((std::string(RN[i]) + "  " + std::to_string(bookTaken(ids)) + "/" + std::to_string(ids.size()) + "##tier").c_str(), tier == i)) tier = i;
        }
        static const char* SN[] = {"Everything", "Taken", "Not yet"};
        for (int i = 0; i < 3; i++) {
            ImGui::SameLine(0, i ? -1 : 28);
            if (button(SN[i], show == i)) show = i;
        }
        std::vector<int> ids;
        for (int id : bookIds(RK[tier])) if (!show || (show == 1) == (mayhemAugs.count(id) > 0)) ids.push_back(id);
        std::sort(ids.begin(), ids.end(), [](int a, int b) { // taken first, most games first; the rest by rarity and name
            auto x = mayhemAugs.find(a), y = mayhemAugs.find(b);
            int n = x == mayhemAugs.end() ? 0 : x->second.n, m = y == mayhemAugs.end() ? 0 : y->second.n;
            if (n != m) return n > m;
            auto rank = [](const std::string& r) { return r == "kPrismatic" ? 0 : r == "kGold" ? 1 : 2; };
            int p = rank(augs[a].rarity), q = rank(augs[b].rarity);
            return p != q ? p < q : std::tie(augs[a].name, a) < std::tie(augs[b].name, b);
        });
        if (!staticLoaded) muted("Loading the augments...");
        else if (ids.empty()) muted(show == 2 ? "You've taken every one of these. Wow." : "None here yet.");
        float u = ImGui::GetFontSize() / 17.f;
        int hit = cardGrid("cards", (int)ids.size(), 148 * u, 1.26f, [&](int i, ImDrawList* dl, ImVec2 a, ImVec2 b, bool hov) {
            const Asset& x = augs[ids[i]];
            auto it = mayhemAugs.find(ids[i]);
            bool got = it != mayhemAugs.end();
            ImVec4 c = rarityColor(x.rarity);
            float w = b.x - a.x, h = b.y - a.y, cx = (a.x + b.x) / 2, R = w * 0.29f;
            ImVec2 m(cx, a.y + h * 0.37f);
            dl->AddRectFilled(a, b, U(rgb(0x0a0f1a), 0.95f), 12);
            if (got) {
                int v0 = dl->VtxBuffer.Size;
                dl->AddRectFilled(a, b, IM_COL32_WHITE, 12);
                ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, a, ImVec2(a.x, b.y), U(ImVec4(c.x * 0.42f, c.y * 0.42f, c.z * 0.42f, 1)), U(rgb(0x0c1220)));
                for (int k = 7; k >= 1; k--) dl->AddCircleFilled(m, R * (0.95f + k * 0.075f), U(c, hov ? 0.07f : 0.045f), 48);
            }
            if (ImTextureID t = image(x.big)) dl->AddImageRounded(t, ImVec2(m.x - R, m.y - R), ImVec2(m.x + R, m.y + R), ImVec2(0, 0), ImVec2(1, 1), got ? IM_COL32_WHITE : IM_COL32(120, 140, 175, 62), R);
            dl->AddCircle(m, R, U(c, got ? 1 : 0.22f), 64, got ? 2.5f : 1.2f);
            if (got && x.rarity == "kPrismatic" && !reduceMotion()) { // light running round the ring
                float s = (float)now() * 0.9f + i * 0.7f;
                dl->PathArcTo(m, R, s, s + 0.9f, 20), dl->PathStroke(IM_COL32(255, 255, 255, 190), 0, 2.5f);
            }
            centred(dl, fBold, 16 * u, cx, a.y + h * 0.685f, w - 14 * u, got ? TEXT : ImVec4(MUTED.x, MUTED.y, MUTED.z, 0.75f), x.name.empty() ? "Augment " + std::to_string(ids[i]) : x.name);
            if (got) {
                const AugRec& r = it->second;
                centred(dl, fBody, 14.5f * u, cx, b.y - 23 * u, w - 10 * u, r.w * 2 >= r.n ? WIN : LOSS, std::to_string(r.n) + (r.n == 1 ? " game  " : " games  ") + std::to_string(pct(r.w, r.n)) + "%");
                if (r.first >= challengeWeek) { // first taken this week
                    dl->AddRectFilled(ImVec2(a.x + 8, a.y + 8), ImVec2(a.x + 8 + 42 * u, a.y + 8 + 19 * u), U(T().accent), 6);
                    dl->AddText(fBold, 13 * u, ImVec2(a.x + 8 + 7 * u, a.y + 8 + 1.5f * u), U(T().bottom), "NEW");
                }
            }
            dl->AddRect(a, b, U(c, hov ? 0.95f : got ? 0.5f : 0.13f), 12, 0, hov ? 2.f : 1.f);
        });
        if (hit >= 0) openAug = ids[hit];
        endGallery(bookOpen);
    }
}

// ---------- skins: names, art and ownership, read when a gallery first needs them ----------

struct Skin { int id = 0; std::string name, tile, splash, rarity; bool base = false, owned = false; int champ() const { return id / 1000; } };
static std::vector<Skin> skins;
static bool skinsLive = false; // ownership is known (League was open)
static void loadSkins() {
    static std::shared_ptr<Pending> req;
    static double retry = 0;
    if (req && req->ready()) {
        json j = req->resp.status == 200 ? req->resp.data() : json();
        if (!arr(j, "skins").empty()) {
            skins.clear();
            for (const json& s : arr(j, "skins")) skins.push_back({(int)num(s, "id"), str(s, "name"), str(s, "tile"), str(s, "splash"), str(s, "rarity"), truthy(s, "base"), truthy(s, "owned")});
            skinsLive = truthy(j, "live");
        }
        req.reset(), retry = now() + (skins.empty() ? 10 : 60);
    }
    if (!req && (skins.empty() || !skinsLive) && now() >= retry) req = fetch("/api/skins");
}
static bool ownsChampion(int id) {
    static const json* from = nullptr; // D's list, indexed again only when D changes
    static std::string tag;
    static std::set<int> own;
    const json& list = arr(D, "owned");
    if (from != &list || tag != lastTag) {
        from = &list, tag = lastTag, own.clear();
        for (const json& c : list) if (!obj(c, "ownership").contains("owned") || truthy(obj(c, "ownership"), "owned")) own.insert((int)num(c, "id"));
    }
    return own.count(id) > 0;
}

static void championWall() {
    if (!wallOpen || !openMastery.is_null()) return;
    loadSkins();
    static int order = 0, show = 0;
    struct C { int id = 0, n = 0, w = 0; const json* m = nullptr; double pts = 0; bool own = false; };
    std::map<int, C> by;
    for (auto& [id, _] : champs) if (id > 0 && id < 10000) by[id].id = id, by[id].own = ownsChampion(id); // higher ids are special-mode copies
    for (const json& m : arr(D, "mastery")) if (auto it = by.find((int)num(m, "championId")); it != by.end()) it->second.m = &m, it->second.pts = num(m, "championPoints");
    for (const Row& r : season) if (auto it = by.find(r.champ); it != by.end()) it->second.n++, it->second.w += r.win;
    int own = 0, played = 0;
    for (auto& [_, c] : by) own += c.own, played += c.n > 0;
    if (beginGallery("wall", wallOpen, "Champion wall", std::to_string(own) + " of " + std::to_string(by.size()) + " champions owned  ·  " + std::to_string(played) + " played in your saved games. Click one for its page.")) {
        static const char *ON[] = {"Mastery", "Most played", "A to Z"}, *SN[] = {"All", "Owned", "Not owned", "Never played"};
        for (int i = 0; i < 3; i++) { if (i) ImGui::SameLine(); if (button(ON[i], order == i)) order = i; }
        for (int i = 0; i < 4; i++) { ImGui::SameLine(0, i ? -1 : 28); if (button(SN[i], show == i)) show = i; }
        std::unordered_map<int, const Skin*> art;
        for (const Skin& s : skins) if (s.base) art[s.champ()] = &s;
        std::vector<C> list;
        for (auto& [_, c] : by) if (!show || (show == 1 && c.own) || (show == 2 && !c.own) || (show == 3 && !c.n)) list.push_back(c);
        std::sort(list.begin(), list.end(), [](const C& a, const C& b) {
            if (order == 0 && a.pts != b.pts) return a.pts > b.pts;
            if (order == 1 && a.n != b.n) return a.n > b.n;
            return champName(a.id) < champName(b.id);
        });
        if (list.empty()) muted(show == 2 ? "You own every champion." : "None here.");
        float u = ImGui::GetFontSize() / 17.f;
        int hit = cardGrid("cards", (int)list.size(), 158 * u, 1.16f, [&](int i, ImDrawList* dl, ImVec2 a, ImVec2 b, bool hov) {
            const C& c = list[i];
            float w = b.x - a.x, h = b.y - a.y;
            int lvl = c.m ? (int)num(*c.m, "championLevel") : 0;
            ImVec4 rim = lvl >= 10 ? METAL[3][1] : lvl >= 7 ? METAL[2][1] : lvl >= 4 ? METAL[1][1] : METAL[0][1]; // prismatic, gold, silver, bronze by mastery
            dl->AddRectFilled(a, b, U(rgb(0x0a0f1a)), 12);
            auto it = art.find(c.id);
            if (ImTextureID t = it == art.end() ? 0 : image(it->second->tile)) {
                float cut = (1 - w / h) / 2;
                dl->AddImageRounded(t, a, b, ImVec2(cut, 0), ImVec2(1 - cut, 1), c.own ? IM_COL32_WHITE : IM_COL32(85, 105, 145, 110), 12);
            }
            ImVec2 f(a.x, a.y + h * 0.5f);
            dl->AddRectFilledMultiColor(f, ImVec2(b.x, b.y - 12), U(T().bottom, 0), U(T().bottom, 0), U(T().bottom, 0.82f), U(T().bottom, 0.82f));
            dl->AddRectFilled(ImVec2(a.x, b.y - 12), b, U(T().bottom, 0.82f), 12, ImDrawFlags_RoundCornersBottom);
            centred(dl, fBold, 17 * u, (a.x + b.x) / 2, b.y - 47 * u, w - 12 * u, c.own ? TEXT : MUTED, champName(c.id));
            std::string sub = c.n ? std::to_string(c.n) + (c.n == 1 ? " game  " : " games  ") + std::to_string(pct(c.w, c.n)) + "%" : c.own ? "Not played yet" : "Not owned";
            centred(dl, fBody, 14.5f * u, (a.x + b.x) / 2, b.y - 25 * u, w - 10 * u, !c.n ? MUTED : c.w * 2 >= c.n ? WIN : LOSS, sub);
            if (lvl) {
                std::string l = "M" + std::to_string(lvl);
                float tw = fBold->CalcTextSizeA(15 * u, FLT_MAX, 0, l.c_str()).x;
                dl->AddRectFilled(ImVec2(a.x + 8, a.y + 8), ImVec2(a.x + 22 + tw, a.y + 9 + 21 * u), U(T().bottom, 0.85f), 7);
                dl->AddRect(ImVec2(a.x + 8, a.y + 8), ImVec2(a.x + 22 + tw, a.y + 9 + 21 * u), U(rim), 7);
                dl->AddText(fBold, 15 * u, ImVec2(a.x + 15, a.y + 8 + 1.5f * u), U(METAL[lvl >= 10 ? 3 : lvl >= 7 ? 2 : lvl >= 4 ? 1 : 0][0]), l.c_str());
            }
            dl->AddRect(a, b, U(lvl ? rim : MUTED, hov ? 1 : lvl ? 0.6f : 0.15f), 12, 0, hov ? 2.5f : 1.3f);
        });
        if (hit >= 0) openMastery = list[hit].m ? *list[hit].m : json{{"championId", list[hit].id}};
        endGallery(wallOpen);
    }
}

// The banner behind your profile: {"id", "splash"} in prefs["banner"][your puuid], or nothing for the automatic one.
static const json& myBanner() { return obj(obj(prefs, "banner"), str(obj(D, "summoner"), "puuid").c_str()); }
static void bannerPicker() {
    if (!bannerOpen) return;
    loadSkins();
    static char find[48] = "";
    std::string me = str(obj(D, "summoner"), "puuid");
    int cur = (int)num(myBanner(), "id");
    if (beginGallery("banner", bannerOpen, "Your banner", skinsLive ? "Pick any skin you own as the background of your profile." : "League is closed, so only your champions' classic art is listed. Open League to see your skins.")) {
        auto set = [&](const Skin* s) {
            if (!prefs["banner"].is_object()) prefs["banner"] = json::object();
            if (s) prefs["banner"][me] = json{{"id", s->id}, {"splash", s->splash}};
            else prefs["banner"].erase(me);
            savePrefs();
            bannerOpen = false;
        };
        if (button("Automatic (your most played)", !cur)) set(nullptr);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(260);
        ImGui::InputTextWithHint("##find", "Find a skin or champion", find, sizeof find);
        auto lower = [](std::string s) { for (char& ch : s) ch = (char)tolower((unsigned char)ch); return s; };
        std::string want = lower(find);
        std::vector<const Skin*> list;
        for (const Skin& s : skins)
            if ((s.base ? ownsChampion(s.champ()) : s.owned) && (want.empty() || lower(s.name + " " + champName(s.champ())).find(want) != std::string::npos)) list.push_back(&s);
        std::stable_sort(list.begin(), list.end(), [](const Skin* a, const Skin* b) { return a->base < b->base; }); // skins first, classic art after
        if (skins.empty()) muted("Loading the skins...");
        else if (list.empty()) muted("Nothing matches.");
        float u = ImGui::GetFontSize() / 17.f;
        int hit = cardGrid("cards", (int)list.size(), 196 * u, 0.8f, [&](int i, ImDrawList* dl, ImVec2 a, ImVec2 b, bool hov) {
            const Skin& s = *list[i];
            bool on = s.id == cur;
            dl->AddRectFilled(a, b, U(rgb(0x0a0f1a)), 12);
            if (ImTextureID t = image(s.tile)) dl->AddImageRounded(t, a, b, ImVec2(0, 0.04f), ImVec2(1, 0.84f), IM_COL32_WHITE, 12);
            dl->AddRectFilledMultiColor(ImVec2(a.x, b.y - 60 * u), ImVec2(b.x, b.y - 12), U(T().bottom, 0), U(T().bottom, 0), U(T().bottom, 0.85f), U(T().bottom, 0.85f));
            dl->AddRectFilled(ImVec2(a.x, b.y - 12), b, U(T().bottom, 0.85f), 12, ImDrawFlags_RoundCornersBottom);
            ImVec2 ts = fBold->CalcTextSizeA(16 * u, FLT_MAX, 0, s.name.c_str());
            float k = std::min(1.f, (b.x - a.x - 16) / std::max(ts.x, 1.f));
            dl->AddText(fBold, 16 * u * k, ImVec2((a.x + b.x - ts.x * k) / 2, b.y - 27 * u), U(TEXT), s.name.c_str());
            dl->AddRect(a, b, U(T().accent, on || hov ? 1 : 0.25f), 12, 0, on ? 3.f : hov ? 2.f : 1.f);
        });
        if (hit >= 0) set(list[hit]);
        endGallery(bannerOpen);
    }
}

// ---------- duo partners ----------

// Champion pool: your strongest and toughest champions (3+ saved games; ARAM spreads games thin), against your overall win rate.
static void poolPanel(float w) {
    const std::vector<Row>& pool = season.empty() ? real : season;
    struct C { int id = 0, n = 0, w = 0; };
    std::map<int, C> by;
    int all = 0, allW = 0;
    for (const Row& r : pool) { C& c = by[r.champ]; c.id = r.champ, c.n++, c.w += r.win; all++, allW += r.win; }
    std::vector<C> enough;
    for (auto& [_, c] : by) if (c.n >= 3) enough.push_back(c);
    if (enough.size() < 3 || !all) return;
    std::sort(enough.begin(), enough.end(), [](const C& a, const C& b) { return a.w * b.n != b.w * a.n ? a.w * b.n > b.w * a.n : a.n > b.n; });
    int avg = pct(allW, all);
    if (beginPanel("pool", w)) {
        heading("Champion pool", "3+ games  ·  you win " + std::to_string(avg) + "% overall");
        auto line = [&](const C& c) {
            imageBox(champIcon(c.id), 22, 4);
            ImGui::SameLine();
            ImGui::TextUnformatted(champName(c.id).c_str());
            ImGui::SameLine();
            int p = pct(c.w, c.n);
            textCol(p >= avg ? WIN : LOSS, std::to_string(p) + "%");
            ImGui::SameLine();
            muted("of %d", c.n);
        };
        muted("Strongest");
        for (size_t i = 0; i < enough.size() && i < 3; i++) if (pct(enough[i].w, enough[i].n) > avg) line(enough[i]);
        std::vector<C> tough;
        for (size_t i = enough.size(); i-- > 3 && tough.size() < 3;) if (pct(enough[i].w, enough[i].n) < avg) tough.push_back(enough[i]);
        if (!tough.empty()) {
            ImGui::Spacing();
            muted("Toughest");
            for (const C& c : tough) line(c);
        }
        const C& b = enough[0];
        if (pct(b.w, b.n) > avg) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0);
            muted("You win %d points more on %s than on average. When you have the pick, it's your safest choice.", pct(b.w, b.n) - avg, champName(b.id).c_str());
            ImGui::PopTextWrapPos();
        }
    }
    endPanel();
}

static void duoPanel(float w) {
    const json& teams = obj(obj(D, "history"), "teams");
    if (teams.empty()) return;
    struct A { int n = 0, w = 0; };
    std::map<std::string, A> by;
    for (const Row& r : season) for (const json& name : arr(teams, std::to_string(r.gameId).c_str())) if (name.is_string()) { A& a = by[name.get<std::string>()]; a.n++, a.w += r.win; }
    std::vector<std::pair<std::string, A>> list;
    for (auto& [n, a] : by) if (a.n >= 2) list.push_back({n, a});
    if (list.empty()) return;
    std::sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.second.n != b.second.n ? a.second.n > b.second.n : a.second.w > b.second.w; });
    if (list.size() > 8) list.resize(8);
    std::set<std::string> friends;
    if (friendsData.is_array()) for (const json& f : friendsData) friends.insert(str(f, "name"));
    if (beginPanel("duos", w)) {
        heading("Duo partners", "on your team 2+ times  ·  click to view");
        for (size_t i = 0; i < list.size(); i++) {
            auto& [name, a] = list[i];
            ImGui::PushID((int)i);
            ImVec2 o = ImGui::GetCursorScreenPos();
            float rw = ImGui::GetContentRegionAvail().x;
            if (ImGui::InvisibleButton("d", ImVec2(rw, 26))) lookup(name);
            if (ImGui::IsItemHovered()) ImGui::GetWindowDrawList()->AddRectFilled(o, ImVec2(o.x + rw, o.y + 26), U(TEXT, 0.06f), 5);
            tip("View " + name.substr(0, name.find('#')) + "'s stats", name);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            std::string nm = name.substr(0, name.find('#'));
            dl->AddText(fBold, fBold->LegacySize, ImVec2(o.x + 4, o.y + 3), U(TEXT), nm.c_str());
            float nx = o.x + 10 + fBold->CalcTextSizeA(fBold->LegacySize, FLT_MAX, 0, nm.c_str()).x;
            if (friends.count(name)) dl->AddText(ImVec2(nx, o.y + 4), U(T().accent), "friend");
            std::string st = std::to_string(a.n) + " games  ·  " + std::to_string(pct(a.w, a.n)) + "%";
            dl->AddText(ImVec2(o.x + rw - ImGui::CalcTextSize(st.c_str()).x - 4, o.y + 4), U(a.w * 2 >= a.n ? WIN : LOSS), st.c_str());
            ImGui::PopID();
        }
    }
    endPanel();
}

// ---------- you vs the player you're looking at ----------


static void compareSection() {
    if (shown.empty() || myReal.empty() || real.empty()) return;
    struct S { double wr, kda, csm, dpm, gpm, vis; int top; std::string rank; };
    auto sum = [](const std::vector<Row>& rs, const json& d) {
        S s{};
        double k = 0, de = 0, a = 0, cs = 0, dmg = 0, gold = 0, vis = 0, mins = 0;
        int w = 0;
        std::map<int, int> cnt;
        for (const Row& r : rs) w += r.win, k += r.k, de += r.de, a += r.a, cs += r.cs, dmg += r.dmg, gold += r.gold, vis += r.vision, mins += r.mins, cnt[r.champ]++;
        double n = std::max<double>(1, rs.size());
        mins = std::max(mins, 1.0);
        s.wr = 100.0 * w / n, s.kda = (k + a) / std::max(de, 1.0), s.csm = cs / mins, s.dpm = dmg / mins, s.gpm = gold / mins, s.vis = vis / n;
        int best = 0;
        for (auto& [c, x] : cnt) if (x > best) best = x, s.top = c;
        s.rank = "Unranked";
        for (const json& q : arr(obj(d, "ranked"), "queues"))
            if (str(q, "queueType") == "RANKED_SOLO_5x5" && !str(q, "tier").empty() && str(q, "tier") != "NONE")
                s.rank = capWord(str(q, "tier")) + " " + str(q, "division") + "  " + std::to_string((int)num(q, "leaguePoints")) + " LP";
        return s;
    };
    S me = sum(myReal, myD), them = sum(real, D);
    std::string theirName = str(obj(D, "summoner"), "gameName", shown);
    if (beginPanel("compare", pageW)) {
        heading(("You vs " + theirName).c_str(), "your recent games against theirs");
        if (ImGui::BeginTable("cmp", 3, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("");
            ImGui::TableSetupColumn("You");
            ImGui::TableSetupColumn(theirName.c_str());
            ImGui::TableHeadersRow();
            auto row = [&](const char* label, double a, double b, int dec, const char* unit) {
                char x[32], y[32];
                snprintf(x, sizeof x, "%.*f%s", dec, a, unit);
                snprintf(y, sizeof y, "%.*f%s", dec, b, unit);
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); muted("%s", label);
                ImGui::TableNextColumn(); textCol(a > b * 1.02 ? WIN : TEXT, x);
                ImGui::TableNextColumn(); textCol(b > a * 1.02 ? WIN : TEXT, y);
            };
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); muted("Solo/Duo");
            ImGui::TableNextColumn(); ImGui::TextUnformatted(me.rank.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(them.rank.c_str());
            row("Win rate", me.wr, them.wr, 0, "%");
            row("KDA", me.kda, them.kda, 2, "");
            row("CS per minute", me.csm, them.csm, 1, "");
            row("Damage per minute", me.dpm, them.dpm, 0, "");
            row("Gold per minute", me.gpm, them.gpm, 0, "");
            row("Vision per game", me.vis, them.vis, 1, "");
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); muted("Most played");
            ImGui::TableNextColumn(); imageBox(champIcon(me.top), 20, 10); ImGui::SameLine(); ImGui::TextUnformatted(champName(me.top).c_str());
            ImGui::TableNextColumn(); imageBox(champIcon(them.top), 20, 10); ImGui::SameLine(); ImGui::TextUnformatted(champName(them.top).c_str());
            ImGui::EndTable();
        }
    }
    endPanel();
}

// ---------- settings ----------

static void settingsWindow() {
    if (!settingsOpen) return;
    ImGui::OpenPopup("Settings");
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Settings", &settingsOpen, ImGuiWindowFlags_AlwaysAutoResize)) {
        // one tab per topic; each tab scrolls, so Settings fits on small screens
        float bodyH = std::clamp(ImGui::GetIO().DisplaySize.y - 260, 200.f, 380.f);
        auto beginTab = [&](const char* name) {
            if (!ImGui::BeginTabItem(name)) return false;
            ImGui::BeginChild(name, ImVec2(500, bodyH));
            return true;
        };
        auto endTab = [] { ImGui::EndChild(); ImGui::EndTabItem(); };
        ImGui::BeginTabBar("settabs");
        if (settings.is_object()) {
            bool changed = false;
            auto check = [&](const char* label, const char* key) {
                bool v = truthy(settings, key);
                if (ImGui::Checkbox(label, &v)) settings[key] = v, changed = true;
            };
            if (beginTab("Overlay")) {
            heading("Overlay");
            check("Turn on automatically when a game starts", "autoOverlay");
            static const char* POS[] = {"top-right", "top-left", "middle-right", "middle-left"};
            static const char* POSN[] = {"Top right", "Top left", "Middle right", "Middle left"};
            int pi = 0;
            for (int i = 0; i < 4; i++) if (str(settings, "overlayPosition") == POS[i]) pi = i;
            if (ImGui::Combo("Position", &pi, POSN, 4)) settings["overlayPosition"] = POS[pi], changed = true;
            static const int SC[] = {0, 100, 125, 150};
            int si = 1;
            for (int i = 0; i < 4; i++) if ((int)num(settings, "overlayScale") == SC[i]) si = i;
            if (ImGui::Combo("Size", &si, "Auto (match my screen)\0" "100%\0" "125%\0" "150%\0")) settings["overlayScale"] = SC[si], changed = true;
            check("Show most-picked augments in ARAM: Mayhem", "overlayAugments");
            muted("Stats that beat your usual in that mode glow gold.");
            ImGui::Spacing();
            heading("Window");
            check("Closing the window keeps LoL Stats in the tray", "closeToTray");
            endTab();
            }
            if (beginTab("Alerts")) {
            heading("Notifications");
            check("Match found: notify me when League isn't the active window", "queueAlert");
            check("Show a report card after each game", "reportCard");
            bool tilt = !prefs.contains("tiltNudge") || truthy(prefs, "tiltNudge");
            if (ImGui::Checkbox("Suggest a break after 3 losses in a row", &tilt)) prefs["tiltNudge"] = tilt, savePrefs();
            if (ImGui::SmallButton("Test notification")) trayNotify("Match found!", "Your League match is ready. Accept it in the client.");
            endTab();
            }
            if (beginTab("Discord")) {
            heading("Discord");
            check("Post my weekly recap to Discord every Monday", "discordRecap");
            static char hook[300] = "";
            static bool hookLoaded = false;
            if (!hookLoaded) snprintf(hook, sizeof hook, "%s", str(settings, "discordWebhook").c_str()), hookLoaded = true;
            ImGui::SetNextItemWidth(-1);
            ImGui::InputTextWithHint("##hook", "Webhook URL (Server Settings > Integrations > Webhooks)", hook, sizeof hook, ImGuiInputTextFlags_Password);
            if (ImGui::IsItemDeactivatedAfterEdit()) settings["discordWebhook"] = std::string(hook), changed = true;
            std::string h = hook;
            bool okHook = h.rfind("https://discord.com/api/webhooks/", 0) == 0 || h.rfind("https://discordapp.com/api/webhooks/", 0) == 0 ||
                          h.rfind("https://ptb.discord.com/api/webhooks/", 0) == 0 || h.rfind("https://canary.discord.com/api/webhooks/", 0) == 0;
            if (!h.empty() && !okHook) textCol(LOSS, "That isn't a Discord webhook address.");
            else muted("Only you see this address. Posts go to the channel you picked for the webhook.");
            ImGui::BeginDisabled(!okHook || !truthy(settings, "discordRecap") || discordReq != nullptr || g_card.draw);
            if (ImGui::SmallButton("Post this week's recap now")) postRecap();
            ImGui::EndDisabled();
            if (!discordMsg.empty()) { ImGui::SameLine(); muted("%s", discordMsg.c_str()); }
            endTab();
            }
            if (beginTab("Your data")) {
            heading("Your data", "saved games and players you've met");
            static std::shared_ptr<Pending> backupReq;
            static std::string backupMsg, backupFile;
            static std::vector<std::wstring> backups;
            static int pick = 0;
            static bool listed = false;
            std::wstring dir = docsDir();
            if (!listed && !dir.empty()) {
                backups.clear();
                std::error_code ec;
                for (auto& e : std::filesystem::directory_iterator(dir, ec))
                    if (e.path().extension() == L".zip" && e.path().filename().wstring().rfind(L"LoLStats-backup-", 0) == 0) backups.push_back(e.path().wstring());
                std::sort(backups.rbegin(), backups.rend()); // newest first (names carry the date)
                pick = 0, listed = true;
            }
            if (backupReq && backupReq->ready()) {
                json r = backupReq->resp.data();
                if (backupReq->resp.status != 200) backupMsg = str(r, "error", "Something went wrong."), backupFile.clear();
                else if (r.contains("file")) backupMsg = "Saved to Documents\\LoL Stats.", backupFile = str(r, "file");
                else {
                    backupMsg = "Added " + std::to_string((int)num(r, "games")) + " games from the backup.";
                    if (truthy(r, "metSkipped")) backupMsg += " Players-you've-met data was skipped while the scan runs; try again when it finishes.";
                    nextLoad = 0; // reload so the restored games show
                }
                backupReq.reset(), listed = false;
            }
            ImGui::BeginDisabled(backupReq != nullptr || dir.empty());
            if (ImGui::Button("Back up now")) backupReq = postJson("/api/backup", json{{"dir", narrow(dir)}});
            tip("Back up", "Saves your game history and players-you've-met data to a zip in Documents\\LoL Stats. Copy it anywhere safe.");
            if (!backups.empty()) {
                ImGui::SameLine();
                std::vector<std::string> names;
                for (auto& b : backups) names.push_back(narrow(std::filesystem::path(b).filename().wstring()));
                ImGui::SetNextItemWidth(200);
                if (ImGui::BeginCombo("##restore", names[pick].c_str())) {
                    for (int i = 0; i < (int)names.size(); i++) if (ImGui::Selectable(names[i].c_str(), i == pick)) pick = i;
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (ImGui::Button("Restore")) backupReq = postJson("/api/backup", json{{"restore", narrow(backups[pick])}});
                tip("Restore", "Adds the games in this backup to what you have. Nothing you have now is removed.");
            }
            ImGui::EndDisabled();
            if (!backupMsg.empty()) {
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 430);
                muted("%s", backupMsg.c_str());
                ImGui::PopTextWrapPos();
                if (!backupFile.empty()) { ImGui::SameLine(); if (ImGui::SmallButton("Show in folder")) showInFolder(backupFile); }
            }
            endTab();
            }
            if (changed) saveSettings();
        }
        ImGui::EndTabBar();
        if (!settings.is_object()) muted("Loading...");
        ImGui::Spacing();
        muted("LoL Stats %s%s", version.c_str(), updLatest.empty() ? "" : ("  ·  version " + updLatest + " is available").c_str());
        if (ImGui::Button("Close")) settingsOpen = false;
        ImGui::EndPopup();
    }
}

// ---------- frame ----------

static void applyLook() {
    static bool applied = false;
    if (applied) return;
    applied = true;
    TEXT = rgb(0xf0e6d2);
    MUTED = rgb(0xa09b8c);
    PANEL = rgb(0x0a0f1a);
    ImVec4* c = ImGui::GetStyle().Colors;
    ImVec4 ink(1, 1, 1, 1), gold = T().accent;
    auto g = [&](float x) { return ImVec4(gold.x, gold.y, gold.z, x); };
    c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrab] = gold; // widgets in the gold trim, not ImGui's default blue
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = T().top;
    c[ImGuiCol_Border] = g(0.35f);
    c[ImGuiCol_Tab] = g(0.08f), c[ImGuiCol_TabHovered] = g(0.3f), c[ImGuiCol_TabSelected] = g(0.22f), c[ImGuiCol_TabSelectedOverline] = gold;
    c[ImGuiCol_TabDimmed] = g(0.05f), c[ImGuiCol_TabDimmedSelected] = g(0.15f);
    c[ImGuiCol_NavCursor] = gold;
    c[ImGuiCol_CheckboxSelectedBg] = g(0.25f);
    auto a = [&](float x) { return ImVec4(ink.x, ink.y, ink.z, x); };
    c[ImGuiCol_Text] = TEXT;
    c[ImGuiCol_TextDisabled] = MUTED;
    c[ImGuiCol_FrameBg] = ImVec4(0, 0, 0, 0.45f);
    c[ImGuiCol_FrameBgHovered] = a(0.1f);
    c[ImGuiCol_FrameBgActive] = a(0.14f);
    c[ImGuiCol_Button] = a(0.07f);
    c[ImGuiCol_ButtonHovered] = a(0.14f);
    c[ImGuiCol_ButtonActive] = a(0.2f);
    c[ImGuiCol_Header] = a(0.06f);
    c[ImGuiCol_HeaderHovered] = a(0.12f);
    c[ImGuiCol_HeaderActive] = a(0.16f);
    c[ImGuiCol_TableHeaderBg] = a(0.04f);
    c[ImGuiCol_TableRowBgAlt] = a(0.025f);
    c[ImGuiCol_TableBorderLight] = a(0.06f);
    c[ImGuiCol_TableBorderStrong] = a(0.1f);
    c[ImGuiCol_Separator] = a(0.08f);
    c[ImGuiCol_PopupBg] = rgb(0x0b1220, 0.98f);
    c[ImGuiCol_ScrollbarGrab] = a(0.18f);
    c[ImGuiCol_ScrollbarGrabHovered] = a(0.28f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.6f);
}

void dashboardTick() { poll(); }

// Skeleton panels with a light band sweeping across while the first data loads.
static void shimmerBox(float w, float h, float round) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 o = ImGui::GetCursorScreenPos(), b(o.x + w, o.y + h);
    dl->AddRectFilled(o, b, U(TEXT, 0.06f), round);
    if (!reduceMotion()) {
        float sweep = fmodf((float)now() * 0.7f, 1.6f) - 0.3f, X = ImGui::GetMainViewport()->Size.x;
        float cx = sweep * X, bw = 220; // one band across the whole page, so every box shimmers in step
        dl->PushClipRect(o, b, true);
        ImU32 clear = U(TEXT, 0), lit = U(TEXT, 0.10f);
        dl->AddRectFilledMultiColor(ImVec2(cx - bw, o.y), ImVec2(cx, b.y), clear, lit, lit, clear);
        dl->AddRectFilledMultiColor(ImVec2(cx, o.y), ImVec2(cx + bw, b.y), lit, clear, clear, lit);
        dl->PopClipRect();
    }
    ImGui::Dummy(ImVec2(w, h));
}
static void loadingSkeleton(float w) {
    float gap = ImGui::GetStyle().ItemSpacing.x;
    ImGui::BeginGroup(); shimmerBox(96, 96, 48); ImGui::EndGroup(); // icon
    ImGui::SameLine();
    ImGui::BeginGroup(); shimmerBox(260, 30); shimmerBox(180, 18); shimmerBox(220, 18); ImGui::EndGroup();
    ImGui::Spacing();
    shimmerBox(w * 0.58f, 150); ImGui::SameLine(); shimmerBox(w * 0.42f - gap, 150); // today + goals
    shimmerBox(w, 130);                                                                // ranked
    for (int i = 0; i < 5; i++) shimmerBox(w, 64);                                     // match rows
}

static void celebrationOverlay() {
    if (now() - celebrateAt > (celebrateGold ? 3.5 : 4.5) && !celebrateNext.empty()) {
        std::tie(celebrateText, celebrateGold) = celebrateNext.front();
        celebrateNext.pop_front(), celebrateAt = now();
    }
    float age = (float)(now() - celebrateAt), dur = celebrateGold ? 3.5f : 4.5f;
    if (age < 0 || age > dur) return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 sz = ImGui::GetIO().DisplaySize;
    bool calm = reduceMotion();
    float fade = std::min(1.f, (dur - age) / 0.8f);
    ImVec4 gold = rgb(0xf0c869);
    if (celebrateGold && !calm) { // one gold flash (a single fade, far under the 3-flashes-a-second limit) and a burst of sparks
        float f = std::max(0.f, 1 - age / 1.2f);
        for (int i = 0; i < 10; i++) dl->AddCircleFilled(ImVec2(sz.x / 2, sz.y * 0.4f), sz.y * (0.15f + i * 0.1f) * (0.6f + age * 0.4f), U(gold, 0.05f * f), 96);
        for (int i = 0; i < 90; i++) {
            float a = hash(i, 51) * 6.2832f, sp = 200 + hash(i, 52) * 700, d = sp * age * (1 - age * 0.12f);
            ImVec2 c(sz.x / 2 + cosf(a) * d, sz.y * 0.4f + sinf(a) * d + age * age * 90);
            dl->AddCircleFilled(c, 1.5f + hash(i, 53) * 2.5f, U(i % 4 ? gold : ImVec4(1, 1, 1, 1), fade * (1 - age / dur)));
        }
    }
    if (!celebrateGold && !calm) { // confetti falling and tumbling from the top
        static const ImVec4 COL[] = {rgb(0xf0c869), rgb(0x3e9cff), rgb(0xe8505b), rgb(0x5ee3c8), rgb(0xc77dff), rgb(0xffffff)};
        int n = (int)(sz.x / 6);
        for (int i = 0; i < n; i++) {
            float x = hash(i, 61) * sz.x + sinf(age * (1 + hash(i, 62) * 2) + i) * 30;
            float y = -20 + (age - hash(i, 63) * 0.8f) * (220 + hash(i, 64) * 260);
            if (y < -20) continue;
            float rot = age * (2 + hash(i, 65) * 6) + i, w = 4 + hash(i, 66) * 5, h = w * (0.4f + 0.6f * fabsf(sinf(rot * 1.3f))); // flipping paper
            ImVec2 ax(cosf(rot) * w, sinf(rot) * w), ay(-sinf(rot) * h, cosf(rot) * h);
            ImU32 c = U(COL[i % 6], fade * 0.95f);
            dl->AddQuadFilled(ImVec2(x - ax.x - ay.x, y - ax.y - ay.y), ImVec2(x + ax.x - ay.x, y + ax.y - ay.y), ImVec2(x + ax.x + ay.x, y + ax.y + ay.y), ImVec2(x - ax.x + ay.x, y - ax.y + ay.y), c);
        }
    }
    // the banner: pops in, then fades
    ImFont* f = celebrateGold ? fHuge : fH2;
    float pop = calm ? 1 : std::min(1.f, age / 0.25f), scale = 0.6f + 0.4f * pop + (calm ? 0 : 0.08f * sinf(std::min(age, 0.6f) * 5.2f));
    float fs = f->LegacySize * scale * (celebrateGold ? 1.6f : 1.2f);
    ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, 0, celebrateText.c_str());
    if (ts.x > sz.x * 0.8f) fs *= sz.x * 0.8f / ts.x, ts = f->CalcTextSizeA(fs, FLT_MAX, 0, celebrateText.c_str()); // a long trophy name in a small window
    ImVec2 p(sz.x / 2 - ts.x / 2, sz.y * 0.4f - ts.y / 2);
    dl->AddRectFilled(ImVec2(p.x - 40, p.y - 18), ImVec2(p.x + ts.x + 40, p.y + ts.y + 18), U(ImVec4(0.02f, 0.03f, 0.06f, 1), 0.72f * fade), 14);
    dl->AddRect(ImVec2(p.x - 40, p.y - 18), ImVec2(p.x + ts.x + 40, p.y + ts.y + 18), U(celebrateGold ? gold : T().accent, fade), 14, ImDrawFlags_None, 2.f);
    for (int i = 3; i >= 1; i--) dl->AddText(f, fs, ImVec2(p.x, p.y + i), U(celebrateGold ? rgb(0x7a4a10) : ImVec4(0, 0, 0, 1), 0.5f * fade), celebrateText.c_str());
    dl->AddText(f, fs, p, U(celebrateGold ? gold : TEXT, fade), celebrateText.c_str());
}

void dashboardFrame() {
    readReduceMotion();
    applyLook();
    panelCount = 0;
    drawBackground(ImGui::GetBackgroundDrawList());
    ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
    ImGui::Begin("root", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleColor();

    header();
    if (updatedAt) {
        char b[64];
        int ago = (int)((now() - updatedAt) / 60);
        snprintf(b, sizeof b, ago ? "Updated %d min ago" : "Updated just now", ago);
        muted("%s%s", b, shown.empty() ? "" : ("  ·  showing " + shown).c_str());
    }
    ImGui::Separator();

    ImGui::BeginChild("page", ImVec2(0, 0), 0, 0);
    if (const char* v = getenv("LOLSTATS_SHOT_VIEW")) { // testing: show a given part of the page in screenshots
        if (!strncmp(v, "scroll:", 7)) ImGui::SetScrollY((float)atof(v + 7));
        if (!strcmp(v, "game") && !rows.empty()) openGames[rows[0].gameId] = true, ImGui::SetScrollY(1060);
        if (!strcmp(v, "champ") && D.contains("mastery") && !D["mastery"].empty() && openMastery.is_null()) openMastery = D["mastery"][0];
        if ((!strcmp(v, "settings") || !strcmp(v, "cardsettings"))) settingsOpen = true;
        if (!strcmp(v, "report") && !rows.empty() && !reportGame) reportGame = rows[0].gameId;
        if ((!strcmp(v, "share") || !strcmp(v, "sharesave")) && !D.is_null() && !g_capture.done) shareOpen = true;
        if (!strcmp(v, "recap") && !D.is_null()) shareOpen = true, shareKind = 1;
        static bool csvDone = false; // testing: write the CSV once the season has loaded
        if (!strcmp(v, "csv") && !season.empty() && staticLoaded && !csvDone) csvDone = true, fprintf(stderr, "csv: %s\n", exportCsv().c_str());
        if (!strncmp(v, "aug:", 4) && !D.is_null() && !openAug) openAug = atoi(v + 4);
        if (!strcmp(v, "season")) ImGui::SetScrollY(1000);
        static bool told = false;
        if (!strncmp(v, "story:", 6) && !season.empty() && staticLoaded && !told) told = true, openStory();
        if (!strcmp(v, "trophy") && !told && !D.is_null() && now() - renderAt > 6) told = true, celebrate("Trophy unlocked:  Untouchable", true);
        static int gallery = 0; // testing: open a gallery once
        if (!D.is_null() && staticLoaded && !gallery++) {
            if (!strncmp(v, "book", 4)) bookOpen = true;
            if (!strcmp(v, "wall")) wallOpen = true;
            if (!strcmp(v, "banner")) bannerOpen = true;
            if (!strcmp(v, "mybanner")) prefs["banner"][str(obj(D, "summoner"), "puuid")] = json{{"id", 222037}, {"splash", "/lol-game-data/assets/ASSETS/Characters/Jinx/Skins/Skin37/Images/jinx_splash_uncentered_37.jpg"}};
        }
        static bool carded = false;
        if (!strncmp(v, "card", 4) && !carded && staticLoaded && !recapText().empty()) carded = true, postRecap();
        if (D.is_null() || !staticLoaded) gallery = 0;
        if (!strcmp(v, "goals")) goalsEdit = true;
        static bool party = false; // testing: show a celebration
        if (!party && !D.is_null() && (!strcmp(v, "celebrate") || !strcmp(v, "penta")) && now() - renderAt > atof(getenv("LOLSTATS_SHOT_SECONDS") ? getenv("LOLSTATS_SHOT_SECONDS") : "13") - 1.6) party = true, !strcmp(v, "penta") ? celebrate("PENTAKILL", true) : celebrate("Rank up!  Gold II", false);
        static bool compared = false;
        if (!strcmp(v, "compare") && !compared && !myReal.empty() && friendsData.is_array())
            for (const json& f : friendsData) if (str(f, "status") != "offline" && str(f, "name").find('#') != std::string::npos) { lookup(str(f, "name")), compared = true; break; }
    }
    float avail = ImGui::GetContentRegionAvail().x;
    pageW = std::min(avail, 1400.f);
    float indent = (avail - pageW) / 2;
    if (indent > 0) ImGui::Indent(indent);

    if (!errorMsg.empty() && !D.is_null()) { // problem after a good load: a banner, keep the old data
        ImGui::PushStyleColor(ImGuiCol_ChildBg, U(LOSS, 0.18f));
        ImGui::BeginChild("banner", ImVec2(pageW, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::TextUnformatted((errorMsg + (dataReq || nextLoad - now() < 6 ? "  -  retrying automatically." : "")).c_str());
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
    const char* sv = getenv("LOLSTATS_SHOT_VIEW");
    if (D.is_null() || (sv && !strcmp(sv, "loading"))) { // nothing yet: waiting for the client
        const char* msg = errorMsg.empty() ? "Looking for the League client..." : errorMsg.c_str();
        ImGui::SetCursorPosX(indent + (pageW - ImGui::CalcTextSize(msg).x) / 2);
        ImGui::TextUnformatted(msg);
        const char* m2 = "Open League of Legends and log in. This retries automatically.";
        ImGui::SetCursorPosX(indent + (pageW - ImGui::CalcTextSize(m2).x) / 2);
        muted("%s", m2);
        ImGui::Spacing();
        loadingSkeleton(pageW);
    } else {
        scoutSection();
        profileSection();
        ImGui::Spacing();
        if (shown.empty()) { // your own account: today's session and goals side by side
            float gap = ImGui::GetStyle().ItemSpacing.x, tw = pageW * 0.58f;
            int goals = 0; // the two panels share a height that fits every goal set
            for (const char* k : {"rank", "cs", "kda", "wr"}) goals += num(obj(prefs, "goals"), k) != 0;
            float h = std::max(150.f, 62 + goals * 40.f);
            todayPanel(tw, h);
            ImGui::SameLine();
            goalsPanel(pageW - tw - gap, h);
        } else {
            compareSection();
        }
        ImGui::Spacing();
        if (shown.empty()) {
            challengeSection();
            ImGui::Spacing();
        }
        rankedSection();
        ImGui::Spacing();
        formSection();
        ImGui::Spacing();
        if (shown.empty() && !season.empty()) {
            seasonSection();
            whenYouWin();
            ImGui::Spacing();
            trophySection();
            ImGui::Spacing();
            augmentSection();
            ImGui::Spacing();
        }
        float gap = ImGui::GetStyle().ItemSpacing.x, sideW = std::max(320.f, pageW * 0.32f);
        matchHistory(pageW - sideW - gap);
        ImGui::SameLine();
        sideColumn(sideW);
        ImGui::Spacing();
        masterySection();
        ImGui::Spacing();
        muted("LoL Stats %s  ·  This is an unofficial tool and is not endorsed by Riot Games.", version.c_str());
        ImGui::Spacing();
    }
    if (indent > 0) ImGui::Unindent(indent);
    ImGui::EndChild();
    augmentBook(); // before the pages they open, so one Escape doesn't close both
    championWall();
    bannerPicker();
    championPage();
    augmentPage();
    reportCardWindow();
    shareCardWindow();
    storyWindow();
    settingsWindow();
    discordWeekly();
    goalsWindow();
    celebrationOverlay();
    ImGui::End();
}

// ---------- setup ----------

void dashboardInit() {
    loadPrefs();
    float s = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY));
    ImGuiIO& io = ImGui::GetIO();
    // Characters are rendered as they're needed, so any script works: Segoe UI first, then Windows' own
    // Korean, Japanese, Chinese, emoji and symbol fonts fill in what it lacks (player names, status messages).
    auto font = [&](const char* file, float px) {
        ImFont* f = io.Fonts->AddFontFromFileTTF(file, px * s);
        if (!f) return io.Fonts->AddFontDefault();
        for (const char* fb : {"malgun.ttf", "YuGothM.ttc", "msyh.ttc", "seguiemj.ttf", "seguisym.ttf", "seguihis.ttf", "javatext.ttf",
                               "himalaya.ttf", "Nirmala.ttc", "LeelawUI.ttf", "ebrima.ttf"}) { // + historic, Javanese, Tibetan, Indic, Thai, African
            std::string path = std::string("C:\\Windows\\Fonts\\") + fb;
            if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            ImFontConfig cfg;
            cfg.MergeMode = true;
            io.Fonts->AddFontFromFileTTF(path.c_str(), px * s, &cfg);
        }
        return f;
    };
    fBody = font("C:\\Windows\\Fonts\\segoeui.ttf", 17);
    fBold = font("C:\\Windows\\Fonts\\segoeuib.ttf", 17);
    fH2 = font("C:\\Windows\\Fonts\\segoeuib.ttf", 23);
    fBig = font("C:\\Windows\\Fonts\\segoeuib.ttf", 30);
    fHuge = font("C:\\Windows\\Fonts\\segoeuib.ttf", 64);

    ImGuiStyle& st = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    st.WindowPadding = ImVec2(16, 14);
    st.FramePadding = ImVec2(12, 7);
    st.ItemSpacing = ImVec2(12, 8);
    st.ChildRounding = 12, st.FrameRounding = 8, st.PopupRounding = 12, st.WindowRounding = 12, st.GrabRounding = 8, st.ScrollbarRounding = 8;
    st.ChildBorderSize = 1, st.PopupBorderSize = 1, st.ScrollbarSize = 12;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = TEXT;
    c[ImGuiCol_TextDisabled] = MUTED;
    c[ImGuiCol_FrameBg] = ImVec4(0, 0, 0, 0.45f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(1, 1, 1, 0.08f);
    c[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.07f);
    c[ImGuiCol_ButtonHovered] = ImVec4(1, 1, 1, 0.14f);
    c[ImGuiCol_ButtonActive] = ImVec4(1, 1, 1, 0.2f);
    c[ImGuiCol_Header] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.12f);
    c[ImGuiCol_TableHeaderBg] = ImVec4(1, 1, 1, 0.04f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
    c[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.08f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.6f);
    c[ImGuiCol_PopupBg] = rgb(0x0b1220, 0.98f);
    st.ScaleAllSizes(s);
}

bool dashboardCloseToTray() { return settings.is_object() ? truthy(settings, "closeToTray") : true; }
bool dashboardOverlayOn() { return overlayOn; }
void dashboardToggleOverlay() { toggleOverlay(); }
