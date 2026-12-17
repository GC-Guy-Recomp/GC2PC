/* T99z98 gc2pc_retroach (GC2PC_NO_RETROACH=1: off): RetroAchievements in the converted games, Casual mode only.
 *
 * RetroAchievements lets recompiled / decompiled PC ports use the existing achievement sets in Casual mode without approval
 * (December 2026), as long as the sets are not changed and the program sends a header that identifies it.  Hardcore mode is not
 * offered to such projects, so it is never turned on here.
 *
 * - The library is RetroAchievements' own rcheevos (runtime/rcheevos, MIT).  It reads the achievement conditions, checks them
 *   against the game's memory once per retrace and talks to retroachievements.org.
 * - Memory: an achievement looks at the GameCube's 24 MB of main RAM ($00000000 = 0x80000000).  gc2pc keeps the game's RAM at
 *   its real addresses and in the console's byte order (g_mem), so the library reads it as it reads Dolphin's.
 * - Which game: RetroAchievements knows a GameCube disc by an MD5 over the disc header, the apploader and the main program's
 *   segments as rcheevos reads them from the disc image.  The extracted folder holds exactly those bytes (sys\boot.bin, bi2.bin,
 *   apploader.img, main.dol at the offset boot.bin gives), so a disc image is put together from them (zeros between them) and
 *   rcheevos' own GameCube hash is run over it.  Checked: Super Mario Sunshine (USA) gives 051e73a951c34842b45641dc4de39f51, the
 *   hash RetroAchievements lists for that disc.
 * - Sign-in: the gc2pc launcher (or the GameCube Menu's Launcher Settings) signs in once and keeps the user name and the token
 *   RetroAchievements gives back in retroachievements.ini in the gc2pc folder (never the password).  Without it nothing runs.
 * - In the game: "Achievement unlocked" pop-ups with the badge, progress / challenge indicators, and F1 > RetroAchievements (the
 *   list of the game's achievements, pop-ups on / off).  Unlocks that cannot be sent (no internet) are kept and sent later.
 * - The header: User-Agent "gc2pc/<version> (GameCube static recompiler; Windows) rcheevos/<version>". */
#include "achievements.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <ctime>
#include <string>
#include <vector>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <atomic>
#include <filesystem>
#include <SDL3/SDL.h>
#include <aurora/imgui.h>
#include "imgui.h"
extern "C" {
#include "rc_client.h"
#include "rc_hash.h"
#include "rc_consoles.h"
}
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#else
#include <unistd.h>
#endif

extern "C" uint8_t* g_mem;              /* runtime/rt.c: the game's RAM, host base for guest 0x80000000 */
extern "C" int hle_launcher_mode(void);  /* the GameCube Menu */

#define GC2PC_RA_VERSION "3.1.1"

namespace ra {
std::mutex g_mx;                       /* the pop-ups, the status line, the settings */
rc_client_t* g_client = nullptr;
std::atomic<bool> g_game_loaded{false};
std::string g_status = "Not signed in (gc2pc launcher > RetroAchievements)";
std::string g_user, g_token, g_ua;
bool g_popups = true, g_enabled = true, g_settings_read = false;

bool on() { static int v = -1; if (v < 0) v = getenv("GC2PC_NO_RETROACH") == NULL; return v != 0; }
void status(const std::string& s) { std::lock_guard<std::mutex> l(g_mx); g_status = s; }
void log(const char* fmt, const std::string& a = std::string(), const std::string& b = std::string()) {
    fprintf(stderr, "[ra] T99z98 gc2pc_retroach: "); fprintf(stderr, fmt, a.c_str(), b.c_str()); fprintf(stderr, "\n"); fflush(stderr); }

/* ---------------------------------------------------------------- settings: retroachievements.ini in the gc2pc folder */
std::string ini_path() {
    namespace fs = std::filesystem; std::error_code ec; const fs::path here = fs::current_path(ec);
    if (fs::exists(here / "GameCube_Menu_tools.ps1", ec)) return (here / "retroachievements.ini").string();
    const fs::path up = here.parent_path().parent_path();
    if (fs::exists(up / "GameCube_Menu_tools.ps1", ec)) return (up / "retroachievements.ini").string();
    return (here / "retroachievements.ini").string();
}
std::string trim(std::string s) { while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = 0; while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++; return s.substr(i); }
void read_settings() {
    g_settings_read = true;
    FILE* f = fopen(ini_path().c_str(), "rb"); if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        const std::string t = trim(line); if (t.empty() || t[0] == ';' || t[0] == '#') continue;
        const size_t eq = t.find('='); if (eq == std::string::npos) continue;
        std::string k = trim(t.substr(0, eq)); const std::string v = trim(t.substr(eq + 1)); for (auto& c : k) c = (char)tolower((unsigned char)c);
        if (k == "user") g_user = v; else if (k == "token") g_token = v;
        else if (k == "popups") g_popups = v != "0"; else if (k == "enabled") g_enabled = v != "0";
    }
    fclose(f);
}
void write_key(const char* key, const std::string& val) {   /* one key; the launcher writes the others */
    const std::string p = ini_path(); std::string text;
    if (FILE* f = fopen(p.c_str(), "rb")) { char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) text.append(b, n); fclose(f); }
    std::string out; bool done = false; size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos); std::string line = text.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
        const std::string t = trim(line); const size_t eq = t.find('=');
        if (!done && eq != std::string::npos && t[0] != ';') { std::string k = trim(t.substr(0, eq)); for (auto& c : k) c = (char)tolower((unsigned char)c);
            if (k == key) { line = std::string(key) + "=" + val; if (!line.empty() && text.find("\r\n") != std::string::npos) line += "\r"; done = true; } }
        out += line; if (e == std::string::npos) break; out += "\n"; pos = e + 1;
    }
    if (!done) { if (!out.empty() && out.back() != '\n') out += "\n"; out += std::string(key) + "=" + val + "\n"; }
    if (FILE* f = fopen(p.c_str(), "wb")) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
}

/* ---------------------------------------------------------------- HTTP (in the background) */
#ifdef _WIN32
std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n); return w;
}
bool http(const std::string& url, const char* post, const char* ctype, std::string& body, int& code) {
    code = 0; body.clear();
    const std::wstring wurl = widen(url);
    wchar_t host[256] = {}, path[4096] = {}, extra[4096] = {};
    URL_COMPONENTS uc; memset(&uc, 0, sizeof uc); uc.dwStructSize = sizeof uc;
    uc.lpszHostName = host; uc.dwHostNameLength = 255; uc.lpszUrlPath = path; uc.dwUrlPathLength = 4095; uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 4095;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) return false;
    HINTERNET s = WinHttpOpen(widen(g_ua).c_str(), 4 /* WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY (Windows 8.1+) */, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) s = WinHttpOpen(widen(g_ua).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return false;
    WinHttpSetTimeouts(s, 10000, 10000, 20000, 30000);
    bool ok = false;
    if (HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0)) {
        const std::wstring obj = std::wstring(path) + extra;
        if (HINTERNET r = WinHttpOpenRequest(c, post ? L"POST" : L"GET", obj.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)) {
            const std::wstring hdr = post ? L"Content-Type: " + widen(ctype ? ctype : "application/x-www-form-urlencoded") + L"\r\n" : std::wstring();
            const DWORD plen = post ? (DWORD)strlen(post) : 0;
            if (WinHttpSendRequest(r, hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str(), hdr.empty() ? 0 : (DWORD)-1L, (LPVOID)post, plen, plen, 0)
                && WinHttpReceiveResponse(r, nullptr)) {
                DWORD st = 0, sz = sizeof st;
                WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
                code = (int)st; ok = true;
                for (;;) {
                    DWORD avail = 0; if (!WinHttpQueryDataAvailable(r, &avail) || !avail) break;
                    std::vector<char> buf(avail); DWORD got = 0;
                    if (!WinHttpReadData(r, buf.data(), avail, &got) || !got) break;
                    body.append(buf.data(), got);
                }
            }
            WinHttpCloseHandle(r);
        }
        WinHttpCloseHandle(c);
    }
    WinHttpCloseHandle(s);
    return ok;
}
#else
/* not Windows (the test rig): curl */
bool http(const std::string& url, const char* post, const char* ctype, std::string& body, int& code) {
    code = 0; body.clear();
    std::string cmd = "curl -s -m 30 -A '" + g_ua + "' -w '\\n%{http_code}' ";
    if (post) cmd += std::string("-H 'Content-Type: ") + (ctype ? ctype : "application/x-www-form-urlencoded") + "' --data-binary @- ";
    cmd += "'" + url + "'";
    std::string tmp; if (post) { char nm[64]; snprintf(nm, sizeof nm, "/tmp/gc2pc_ra_%d_%p", (int)getpid(), (void*)&tmp); tmp = nm;
        if (FILE* f = fopen(nm, "wb")) { fwrite(post, 1, strlen(post), f); fclose(f); } cmd += " < " + tmp; }
    FILE* p = popen(cmd.c_str(), "r"); if (!p) return false;
    char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, p)) > 0) body.append(b, n); pclose(p);
    if (!tmp.empty()) remove(tmp.c_str());
    const size_t nl = body.rfind('\n'); if (nl == std::string::npos) return false;
    code = atoi(body.c_str() + nl + 1); body.resize(nl); return code > 0;
}
#endif

/* rcheevos asks for a request; it is done on its own thread and the answer handed back */
void RC_CCONV server_call(const rc_api_request_t* req, rc_client_server_callback_t cb, void* data, rc_client_t*) {
    std::string url = req->url ? req->url : "", post = req->post_data ? req->post_data : "", ctype = req->content_type ? req->content_type : "";
    const bool has_post = req->post_data != nullptr;
    std::thread([url, post, ctype, has_post, cb, data]() {
        std::string body; int code = 0;
        const bool ok = http(url, has_post ? post.c_str() : nullptr, ctype.empty() ? nullptr : ctype.c_str(), body, code);
        rc_api_server_response_t r; memset(&r, 0, sizeof r);
        r.body = body.c_str(); r.body_length = body.size(); r.http_status_code = ok ? code : RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
        cb(&r, data);
    }).detach();
}

/* ---------------------------------------------------------------- the game's memory */
uint32_t RC_CCONV read_memory(uint32_t address, uint8_t* buffer, uint32_t num_bytes, rc_client_t*) {
    const uint32_t kRam = 0x01800000u;   /* 24 MB */
    if (!g_mem || address >= kRam) return 0;
    if (num_bytes > kRam - address) num_bytes = kRam - address;
    memcpy(buffer, g_mem + address, num_bytes);
    return num_bytes;
}

/* ---------------------------------------------------------------- the disc image the hash is computed over */
struct VDisc { std::vector<uint8_t> head; uint64_t dol_off = 0; std::vector<uint8_t> dol; int64_t pos = 0; uint64_t size = 0; };
std::string g_game_dir;
bool read_file(const std::string& p, std::vector<uint8_t>& out) {
    FILE* f = fopen(p.c_str(), "rb"); if (!f) return false;
    fseek(f, 0, SEEK_END); const long n = ftell(f); fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? (size_t)n : 0); const bool ok = n > 0 && fread(out.data(), 1, out.size(), f) == out.size(); fclose(f); return ok;
}
void* RC_CCONV vd_open(const char*) {
    auto* d = new VDisc; std::vector<uint8_t> boot, bi2, app;
    const std::string s = g_game_dir + "/sys/";
    if (!read_file(s + "boot.bin", boot) || boot.size() < 0x440 || !read_file(s + "bi2.bin", bi2) || bi2.size() < 0x2000
        || !read_file(s + "apploader.img", app) || !read_file(s + "main.dol", d->dol)) { delete d; return nullptr; }
    d->head.assign(0x2440 + app.size(), 0);
    memcpy(d->head.data(), boot.data(), 0x440); memcpy(d->head.data() + 0x440, bi2.data(), 0x2000); memcpy(d->head.data() + 0x2440, app.data(), app.size());
    d->dol_off = (uint64_t)boot[0x420] << 24 | (uint64_t)boot[0x421] << 16 | (uint64_t)boot[0x422] << 8 | boot[0x423];
    d->size = std::max<uint64_t>(d->head.size(), d->dol_off + d->dol.size()) + (64u << 20);   /* room for reads past the end */
    return d;
}
void RC_CCONV vd_seek(void* h, int64_t off, int origin) { auto* d = (VDisc*)h; d->pos = origin == SEEK_SET ? off : origin == SEEK_CUR ? d->pos + off : (int64_t)d->size + off; }
int64_t RC_CCONV vd_tell(void* h) { return ((VDisc*)h)->pos; }
size_t RC_CCONV vd_read(void* h, void* buf, size_t n) {
    auto* d = (VDisc*)h; uint8_t* o = (uint8_t*)buf; memset(o, 0, n);   /* between the files: zeros */
    const uint64_t a = (uint64_t)d->pos, b = a + n;
    auto put = [&](uint64_t start, const std::vector<uint8_t>& v) {
        const uint64_t s = std::max(a, start), e = std::min(b, start + v.size()); if (s < e) memcpy(o + (s - a), v.data() + (s - start), (size_t)(e - s)); };
    put(d->dol_off, d->dol); put(0, d->head);   /* the header and apploader come first on the disc */
    d->pos += (int64_t)n; return n;
}
void RC_CCONV vd_close(void* h) { delete (VDisc*)h; }
std::string disc_hash(const std::string& game_dir) {
    g_game_dir = game_dir;
    rc_hash_filereader_t rd; memset(&rd, 0, sizeof rd);
    rd.open = vd_open; rd.seek = vd_seek; rd.tell = vd_tell; rd.read = vd_read; rd.close = vd_close;
    rc_hash_init_custom_filereader(&rd);
    char h[33] = {};
    if (!rc_hash_generate_from_file(h, RC_CONSOLE_GAMECUBE, "gc2pc-disc")) return std::string();
    return h;
}

/* ---------------------------------------------------------------- pop-ups */
struct Popup {
    std::string head, title, text; unsigned points = 0; uint64_t t0 = 0; float secs = 5.f; bool trophy = false;
    std::shared_ptr<std::string> badge;   /* the PNG once downloaded */
    std::shared_ptr<std::atomic<bool>> badge_ready;
    ImTextureID tex = 0; bool tex_tried = false;
};
std::deque<Popup> g_pop;
struct Indicator { uint32_t id = 0; std::string text; };
std::vector<Indicator> g_challenge; std::string g_progress; uint64_t g_progress_t = 0;
void fetch_badge(Popup& p, const char* url) {
    if (!url || !*url) return;
    p.badge = std::make_shared<std::string>(); p.badge_ready = std::make_shared<std::atomic<bool>>(false);
    auto b = p.badge; auto rdy = p.badge_ready; const std::string u = url;
    std::thread([b, rdy, u]() { std::string body; int code = 0; if (http(u, nullptr, nullptr, body, code) && code == 200) *b = body; rdy->store(true); }).detach();
}
void popup(const std::string& head, const std::string& title, const std::string& text, unsigned points, const char* badge_url, bool trophy, float secs = 5.f) {
    std::lock_guard<std::mutex> l(g_mx);
    if (!g_popups) return;
    Popup p; p.head = head; p.title = title; p.text = text; p.points = points; p.trophy = trophy; p.secs = secs;
    fetch_badge(p, badge_url);
    g_pop.push_back(p); if (g_pop.size() > 8) g_pop.pop_front();
}

/* ---------------------------------------------------------------- events */
void RC_CCONV on_event(const rc_client_event_t* e, rc_client_t* c) {
    switch (e->type) {
    case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED: if (const rc_client_achievement_t* a = e->achievement) {
        log("achievement unlocked: %s%s", a->title ? a->title : "?");
        popup("Achievement unlocked", a->title ? a->title : "", a->description ? a->description : "", a->points, a->badge_url, true); }
        break;
    case RC_CLIENT_EVENT_GAME_COMPLETED: { const rc_client_game_t* g = rc_client_get_game_info(c);
        popup("Game completed", g && g->title ? g->title : "", "Every achievement of this game is unlocked (Casual).", 0, g ? g->badge_url : nullptr, true, 8.f); }
        break;
    case RC_CLIENT_EVENT_ACHIEVEMENT_CHALLENGE_INDICATOR_SHOW: if (e->achievement) { std::lock_guard<std::mutex> l(g_mx);
        g_challenge.push_back({e->achievement->id, e->achievement->title ? e->achievement->title : ""}); } break;
    case RC_CLIENT_EVENT_ACHIEVEMENT_CHALLENGE_INDICATOR_HIDE: if (e->achievement) { std::lock_guard<std::mutex> l(g_mx);
        for (size_t i = 0; i < g_challenge.size(); i++) if (g_challenge[i].id == e->achievement->id) { g_challenge.erase(g_challenge.begin() + (long)i); break; } } break;
    case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_SHOW:
    case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_UPDATE: if (e->achievement) { std::lock_guard<std::mutex> l(g_mx);
        g_progress = std::string(e->achievement->title ? e->achievement->title : "") + "  " + e->achievement->measured_progress; g_progress_t = SDL_GetTicks(); } break;
    case RC_CLIENT_EVENT_ACHIEVEMENT_PROGRESS_INDICATOR_HIDE: { std::lock_guard<std::mutex> l(g_mx); g_progress.clear(); } break;
    case RC_CLIENT_EVENT_SERVER_ERROR: if (e->server_error) log("server error: %s (%s)", e->server_error->error_message ? e->server_error->error_message : "?", e->server_error->api ? e->server_error->api : "?");
        break;
    case RC_CLIENT_EVENT_DISCONNECTED: popup("RetroAchievements", "No connection", "Unlocks are kept and sent when the connection is back.", 0, nullptr, false); break;
    case RC_CLIENT_EVENT_RECONNECTED: popup("RetroAchievements", "Connected again", "The kept unlocks were sent.", 0, nullptr, false); break;
    default: break;
    }
}
void RC_CCONV on_log(const char* msg, const rc_client_t*) { fprintf(stderr, "[ra] rcheevos: %s\n", msg); }

void summary_line() {
    if (!g_client) return;
    const rc_client_game_t* g = rc_client_get_game_info(g_client);
    rc_client_user_game_summary_t s; memset(&s, 0, sizeof s); rc_client_get_user_game_summary(g_client, &s);
    char b[512]; snprintf(b, sizeof b, "%s: %u of %u achievements unlocked (Casual)", g && g->title ? g->title : "?", s.num_unlocked_achievements, s.num_core_achievements);
    status(b);
}
void RC_CCONV on_game(int result, const char* err, rc_client_t* c, void*) {
    if (result == RC_OK) {
        g_game_loaded = true;
        const rc_client_game_t* g = rc_client_get_game_info(c);
        rc_client_user_game_summary_t s; memset(&s, 0, sizeof s); rc_client_get_user_game_summary(c, &s);
        summary_line();
        log("game: %s (%s)", g && g->title ? g->title : "?", g && g->hash ? g->hash : "");
        if (s.num_core_achievements) {
            char t[160]; snprintf(t, sizeof t, "%u of %u achievements unlocked", s.num_unlocked_achievements, s.num_core_achievements);
            popup("RetroAchievements", g && g->title ? g->title : "", t, 0, g ? g->badge_url : nullptr, false, 6.f);
        } else status(std::string(g && g->title ? g->title : "This game") + ": no achievements yet");
    } else if (result == RC_NO_GAME_LOADED) {
        status("This disc is not known to RetroAchievements (its hash is in the game's log)");
        log("this disc is not known to RetroAchievements%s%s", "", "");
    } else { status(std::string("Could not load the game's achievements: ") + (err ? err : "?")); log("loading the game failed: %s%s", err ? err : "?"); }
}
std::string g_hash;
void RC_CCONV on_login(int result, const char* err, rc_client_t* c, void*) {
    if (result != RC_OK) {
        status(result == RC_INVALID_CREDENTIALS || result == RC_EXPIRED_TOKEN ? "Sign-in expired: sign in again (gc2pc launcher > RetroAchievements)"
                                                                               : std::string("Could not sign in: ") + (err ? err : "?") + " (retried when the game starts again)");
        log("sign-in failed: %s%s", err ? err : "?");
        return;
    }
    const rc_client_user_t* u = rc_client_get_user_info(c);
    log("signed in as %s%s", u && u->display_name ? u->display_name : "?");
    if (g_hash.empty()) { status("Signed in; this game could not be identified (its disc files are missing)"); return; }
    status("Signed in; loading the game's achievements...");
    rc_client_begin_load_game(c, g_hash.c_str(), on_game, nullptr);
}
}   // namespace ra

/* ---------------------------------------------------------------- the runtime's side */
void gc2pc_ra_start(const char* game_dir) {
    using namespace ra;
    if (!on() || hle_launcher_mode()) return;
    { std::lock_guard<std::mutex> l(g_mx); read_settings(); }
    if (!g_enabled) { status("Off (F1 > RetroAchievements)"); return; }
    if (g_user.empty() || g_token.empty()) { status("Not signed in (gc2pc launcher > RetroAchievements)"); log("not signed in: RetroAchievements is not used%s%s"); return; }
    g_hash = game_dir ? disc_hash(game_dir) : std::string();
    log("disc hash %s%s", g_hash.empty() ? "(could not be computed: sys\\boot.bin, bi2.bin, apploader.img, main.dol)" : g_hash.c_str());
    g_client = rc_client_create(read_memory, server_call);
    if (!g_client) { status("RetroAchievements could not start"); return; }
    rc_client_enable_logging(g_client, RC_CLIENT_LOG_LEVEL_WARN, on_log);
    rc_client_set_hardcore_enabled(g_client, 0);   /* Casual only: recompiled ports may not use Hardcore */
    rc_client_set_event_handler(g_client, on_event);
    char clause[128] = ""; rc_client_get_user_agent_clause(g_client, clause, sizeof clause);
    g_ua = std::string("gc2pc/" GC2PC_RA_VERSION " (GameCube static recompiler; ")
#ifdef _WIN32
        + "Windows) "
#else
        + "Linux) "
#endif
        + clause;
    status("Signing in...");
    rc_client_begin_login_with_token(g_client, g_user.c_str(), g_token.c_str(), on_login, nullptr);
}
void gc2pc_ra_frame() {
    if (ra::g_client) rc_client_do_frame(ra::g_client);   /* also before the game is loaded: it processes the queued work */
}
void gc2pc_ra_idle() {
    if (ra::g_client) rc_client_idle(ra::g_client);
}
void gc2pc_ra_shutdown() {
    if (!ra::g_client) return;
    rc_client_unload_game(ra::g_client);   /* the session ends (unlocks still pending stay pending on the server's side) */
}
std::string gc2pc_ra_status() {
    if (!ra::on()) return "Off (GC2PC_NO_RETROACH)";
    if (ra::g_game_loaded) ra::summary_line();
    std::lock_guard<std::mutex> l(ra::g_mx); return ra::g_status;
}
std::vector<Gc2pcRaRow> gc2pc_ra_rows() {
    std::vector<Gc2pcRaRow> out;
    if (!ra::g_client || !ra::g_game_loaded) return out;
    rc_client_achievement_list_t* list = rc_client_create_achievement_list(ra::g_client, RC_CLIENT_ACHIEVEMENT_CATEGORY_CORE, RC_CLIENT_ACHIEVEMENT_LIST_GROUPING_LOCK_STATE);
    if (!list) return out;
    for (uint32_t b = 0; b < list->num_buckets; b++)
        for (uint32_t i = 0; i < list->buckets[b].num_achievements; i++) {
            const rc_client_achievement_t* a = list->buckets[b].achievements[i];
            Gc2pcRaRow r; r.title = a->title ? a->title : ""; r.description = a->description ? a->description : ""; r.points = a->points;
            r.unlocked = (a->unlocked & RC_CLIENT_ACHIEVEMENT_UNLOCKED_SOFTCORE) != 0; r.progress = a->measured_progress;
            out.push_back(r);
        }
    rc_client_destroy_achievement_list(list);
    return out;
}
bool gc2pc_ra_popups() { std::lock_guard<std::mutex> l(ra::g_mx); if (!ra::g_settings_read) ra::read_settings(); return ra::g_popups; }
void gc2pc_ra_set_popups(bool on) { std::lock_guard<std::mutex> l(ra::g_mx); ra::g_popups = on; ra::write_key("popups", on ? "1" : "0"); }
bool gc2pc_ra_enabled() { std::lock_guard<std::mutex> l(ra::g_mx); if (!ra::g_settings_read) ra::read_settings(); return ra::g_enabled; }
void gc2pc_ra_set_enabled(bool on) { std::lock_guard<std::mutex> l(ra::g_mx); ra::g_enabled = on; ra::write_key("enabled", on ? "1" : "0"); }

/* pop-ups at the bottom right, one at a time, 5 s each (fading); progress / challenge lines at the top right */
void gc2pc_ra_draw() {
    using namespace ra;
    if (!g_client || !ImGui::GetCurrentContext()) return;
    std::lock_guard<std::mutex> l(g_mx);
    ImDrawList* dl = ImGui::GetForegroundDrawList(); const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float s = ds.y / 720.f < 0.75f ? 0.75f : ds.y / 720.f; ImFont* f = ImGui::GetFont();
    const uint64_t now = SDL_GetTicks();
    while (!g_pop.empty()) {
        Popup& p = g_pop.front();
        if (!p.t0) p.t0 = now;
        const float t = (float)(now - p.t0) / 1000.f;
        if (t > p.secs) { g_pop.pop_front(); continue; }
        if (!p.tex && !p.tex_tried && p.badge_ready && p.badge_ready->load()) {
            p.tex_tried = true;
            if (!p.badge->empty()) if (SDL_Surface* s0 = SDL_LoadPNG_IO(SDL_IOFromConstMem(p.badge->data(), p.badge->size()), true)) {
                if (SDL_Surface* c = SDL_ConvertSurface(s0, SDL_PIXELFORMAT_RGBA32)) {
                    std::vector<uint8_t> px((size_t)c->w * c->h * 4);
                    for (int y = 0; y < c->h; y++) memcpy(&px[(size_t)y * c->w * 4], (const uint8_t*)c->pixels + (size_t)y * c->pitch, (size_t)c->w * 4);
                    p.tex = aurora_imgui_add_texture((uint32_t)c->w, (uint32_t)c->h, px.data()); SDL_DestroySurface(c); }
                SDL_DestroySurface(s0); }
        }
        const float a = t < 0.3f ? t / 0.3f : t > p.secs - 0.6f ? (p.secs - t) / 0.6f : 1.f; const int A = (int)(255 * (a < 0 ? 0 : a));
        const float w = 420 * s, h = 86 * s, x = ds.x - w - 24 * s, y = ds.y - h - 24 * s, ic = 64 * s;
        dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), IM_COL32(18, 16, 30, (int)(A * 0.92f)), 8 * s);
        dl->AddRect(ImVec2(x, y), ImVec2(x + w, y + h), p.trophy ? IM_COL32(230, 190, 70, A) : IM_COL32(120, 100, 220, A), 8 * s, 0, 2 * s);
        const ImVec2 i0(x + 11 * s, y + 11 * s);
        if (p.tex) dl->AddImage(p.tex, i0, ImVec2(i0.x + ic, i0.y + ic), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, A));
        else {   /* a trophy */
            const ImU32 g = IM_COL32(230, 190, 70, A); const float cx = i0.x + ic * 0.5f;
            dl->AddRectFilled(ImVec2(cx - ic * 0.28f, i0.y + ic * 0.12f), ImVec2(cx + ic * 0.28f, i0.y + ic * 0.5f), g, ic * 0.2f, ImDrawFlags_RoundCornersBottom);
            dl->AddRectFilled(ImVec2(cx - ic * 0.06f, i0.y + ic * 0.5f), ImVec2(cx + ic * 0.06f, i0.y + ic * 0.74f), g);
            dl->AddRectFilled(ImVec2(cx - ic * 0.22f, i0.y + ic * 0.74f), ImVec2(cx + ic * 0.22f, i0.y + ic * 0.86f), g, 2 * s);
        }
        const float tx = i0.x + ic + 12 * s; const float tw = x + w - tx - 10 * s;
        dl->AddText(f, 14 * s, ImVec2(tx, y + 8 * s), p.trophy ? IM_COL32(230, 190, 70, A) : IM_COL32(170, 160, 240, A), p.head.c_str());
        if (p.points) { char pts[32]; snprintf(pts, sizeof pts, "%u points", p.points); const ImVec2 sz = f->CalcTextSizeA(14 * s, FLT_MAX, 0, pts);
            dl->AddText(f, 14 * s, ImVec2(x + w - sz.x - 12 * s, y + 8 * s), IM_COL32(230, 190, 70, A), pts); }
        dl->AddText(f, 18 * s, ImVec2(tx, y + 26 * s), IM_COL32(255, 255, 255, A), p.title.c_str(), nullptr, tw);
        dl->AddText(f, 13 * s, ImVec2(tx, y + 50 * s), IM_COL32(200, 200, 215, A), p.text.c_str(), nullptr, tw);
        break;   /* one at a time */
    }
    float y = 20 * s;
    auto line = [&](const std::string& t, ImU32 col) {
        const ImVec2 sz = f->CalcTextSizeA(14 * s, FLT_MAX, 0, t.c_str()); const float x = ds.x - sz.x - 30 * s;
        dl->AddRectFilled(ImVec2(x - 8 * s, y - 4 * s), ImVec2(ds.x - 20 * s, y + sz.y + 4 * s), IM_COL32(18, 16, 30, 200), 6 * s);
        dl->AddText(f, 14 * s, ImVec2(x, y), col, t.c_str()); y += sz.y + 12 * s; };
    if (g_popups) {
        if (!g_progress.empty() && now - g_progress_t < 4000) line(g_progress, IM_COL32(200, 200, 255, 255));
        for (const Indicator& c : g_challenge) line("Challenge: " + c.text, IM_COL32(230, 190, 70, 255));
    }
}
