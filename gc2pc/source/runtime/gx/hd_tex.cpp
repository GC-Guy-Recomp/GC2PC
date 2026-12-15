/* Optional HD texture packs, compatible with Dolphin's custom-texture naming:
 *   tex1_<w>x<h>[_m]_<XXH64 of the raw GX texture bytes>[_<XXH64 of the used TLUT range>]_<GX format number>.png
 * Replacements are converted to GX RGBA8 layout and handed to Aurora in place of the original texture. */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <filesystem>
#include <algorithm>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <deque>
#include <unordered_set>
#ifndef TTYD_MOCK_GX
#include <SDL3/SDL.h>
#endif
#include "hd_tex.h"
#define BCDEC_IMPLEMENTATION
#include "third_party/bcdec.h"

static std::unordered_map<std::string, std::string> g_files;      /* lowercase base name -> path */
static std::unordered_map<std::string, std::vector<uint8_t>> g_loaded;
static std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> g_dims;
static int g_dir_count = 0;
/* Decoding a replacement (PNG inflate + GX re-encode) takes milliseconds per texture; done on the game thread it stalls
 * every scene change.  Worker threads decode them and the texture cache picks the result up on a later frame. */
struct HdReady { std::vector<uint8_t> px; uint32_t w = 0, h = 0; bool ok = false; };
static std::mutex g_q_mtx;
static std::condition_variable g_q_cv;
static std::deque<std::pair<std::string, std::string>> g_queue;    /* name, path */
static std::unordered_set<std::string> g_queued;
static std::unordered_map<std::string, HdReady> g_ready;
static unsigned g_gen = 0;
static bool g_workers_started = false;
static unsigned g_hits = 0, g_misses = 0;

/* ------------------------------------------------------------------ XXH64 (seed 0) */
static const uint64_t P1 = 11400714785074694791ULL, P2 = 14029467366897019727ULL, P3 = 1609587929392839161ULL,
                      P4 = 9650029242287828579ULL, P5 = 2870177450012600261ULL;
static inline uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static inline uint64_t rd64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t round1(uint64_t acc, uint64_t in) { acc += in * P2; acc = rotl(acc, 31); return acc * P1; }
static inline uint64_t merge(uint64_t acc, uint64_t v) { v = round1(0, v); acc ^= v; return acc * P1 + P4; }
uint64_t hdtex_xxh64(const uint8_t* p, size_t len) {
    const uint8_t* end = p + len; uint64_t h;
    if (len >= 32) {
        uint64_t v1 = P1 + P2, v2 = P2, v3 = 0, v4 = 0 - P1;
        const uint8_t* lim = end - 32;
        do { v1 = round1(v1, rd64(p)); v2 = round1(v2, rd64(p + 8)); v3 = round1(v3, rd64(p + 16)); v4 = round1(v4, rd64(p + 24)); p += 32; } while (p <= lim);
        h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
        h = merge(h, v1); h = merge(h, v2); h = merge(h, v3); h = merge(h, v4);
    } else h = P5;
    h += (uint64_t)len;
    while (p + 8 <= end) { h ^= round1(0, rd64(p)); h = rotl(h, 27) * P1 + P4; p += 8; }
    if (p + 4 <= end) { h ^= (uint64_t)rd32(p) * P1; h = rotl(h, 23) * P2 + P3; p += 4; }
    while (p < end) { h ^= (*p++) * P5; h = rotl(h, 11) * P1; }
    h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
    return h;
}

/* ------------------------------------------------------------------ helpers */
static void geometry(uint32_t fmt, uint32_t& bw, uint32_t& bh, uint32_t& bytes_per_block) {
    switch (fmt) {
    case 0: case 8: case 14: bw = 8; bh = 8; bytes_per_block = 32; break;      /* I4, C4, CMPR */
    case 1: case 2: case 9: bw = 8; bh = 4; bytes_per_block = 32; break;       /* I8, IA4, C8 */
    case 6: bw = 4; bh = 4; bytes_per_block = 64; break;                       /* RGBA8 */
    default: bw = 4; bh = 4; bytes_per_block = 32; break;                      /* IA8, RGB565, RGB5A3, C14X2 */
    }
}
uint32_t hdtex_texture_size(uint32_t w, uint32_t h, uint32_t fmt) {
    uint32_t bw, bh, bpb; geometry(fmt, bw, bh, bpb);
    uint32_t ew = (w + bw - 1) / bw * bw, eh = (h + bh - 1) / bh * bh;
    return (ew / bw) * (eh / bh) * bpb;
}

static std::string lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }

extern "C" int hdtex_init(const char* dir) {
    g_files.clear(); g_loaded.clear(); g_dims.clear(); g_hits = g_misses = 0;
    { std::lock_guard<std::mutex> lk(g_q_mtx); g_queue.clear(); g_queued.clear(); g_ready.clear(); g_gen++; }
    if (!dir || !*dir) return 0;
    namespace fs = std::filesystem;
    std::error_code ec; int png = 0, other = 0;
    if (!fs::exists(dir, ec)) { fprintf(stderr, "[hdtex] texture pack folder not found: %s\n", dir); return 0; }
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::string name = it->path().filename().string(), ext = lower(it->path().extension().string());
        std::string base = lower(name.substr(0, name.size() - ext.size()));
        if (base.compare(0, 5, "tex1_") != 0) continue;
        if (ext == ".png" || ext == ".dds") { g_files.emplace(base, it->path().string()); png++; }
        else other++;
    }
    fprintf(stderr, "[hdtex] %s: %d replacement textures indexed (PNG/DDS)%s\n", dir, png, other ? " (other file types ignored)" : "");
    g_dir_count = png;
    return png;
}

static void encode_gx(const std::vector<uint8_t>& rgba, uint32_t W, uint32_t H, std::vector<uint8_t>& out) {
    uint32_t pw = (W + 3) & ~3u, ph = (H + 3) & ~3u;
    out.assign((size_t)pw * ph * 4, 0);
    for (uint32_t y = 0; y < ph; y++) for (uint32_t x = 0; x < pw; x++) {
        const uint8_t* p = &rgba[((size_t)(y < H ? y : H - 1) * W + (x < W ? x : W - 1)) * 4];   /* clamp-pad */
        size_t tile = ((size_t)(y >> 2) * (pw >> 2) + (x >> 2)) * 64, in = (size_t)((y & 3) * 4 + (x & 3));
        out[tile + in * 2] = p[3]; out[tile + in * 2 + 1] = p[0];                 /* AR block */
        out[tile + 32 + in * 2] = p[1]; out[tile + 32 + in * 2 + 1] = p[2];       /* GB block */
    }
}
static bool read_png(const std::string& path, std::vector<uint8_t>& rgba, uint32_t& W, uint32_t& H) {
#ifdef TTYD_MOCK_GX
    (void)path; (void)rgba; (void)W; (void)H; return false;
#else
    SDL_Surface* s = SDL_LoadPNG(path.c_str());
    if (!s) return false;
    SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(s);
    if (!c) return false;
    W = (uint32_t)c->w; H = (uint32_t)c->h;
    rgba.resize((size_t)W * H * 4);
    for (uint32_t y = 0; y < H; y++) memcpy(&rgba[(size_t)y * W * 4], (const uint8_t*)c->pixels + (size_t)y * c->pitch, (size_t)W * 4);
    SDL_DestroySurface(c);
    return true;
#endif
}
/* DDS: uncompressed 24/32-bit, BC1-BC5 and BC7 (top mip level only) */
static inline uint32_t le32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static bool read_dds(const std::string& path, std::vector<uint8_t>& rgba, uint32_t& W, uint32_t& H) {
    FILE* f = fopen(path.c_str(), "rb"); if (!f) return false;
    std::vector<uint8_t> d; { fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET); if (n < 128) { fclose(f); return false; } d.resize((size_t)n); if (fread(d.data(), 1, (size_t)n, f) != (size_t)n) { fclose(f); return false; } fclose(f); }
    if (memcmp(d.data(), "DDS ", 4) != 0) return false;
    H = le32(&d[12]); W = le32(&d[16]);
    uint32_t pfflags = le32(&d[80]), fourcc = le32(&d[84]), bits = le32(&d[88]), rm = le32(&d[92]), gm = le32(&d[96]), bm = le32(&d[100]), am = le32(&d[104]);
    size_t off = 128; int bc = 0;    /* bc: 1..5, 7 ; 0 = uncompressed */
    bool bgra_swap = false, raw = false;
    if (!W || !H || W > 16384 || H > 16384) return false;
    if (pfflags & 4) {               /* FOURCC */
        auto is = [&](const char* s) { return memcmp(&fourcc, s, 4) == 0; };
        if (is("DXT1")) bc = 1; else if (is("DXT3")) bc = 2; else if (is("DXT5")) bc = 3;
        else if (is("ATI1") || is("BC4U")) bc = 4; else if (is("ATI2") || is("BC5U")) bc = 5;
        else if (is("DX10")) {
            if (d.size() < 148) return false;
            uint32_t dxgi = le32(&d[128]); off = 148;
            switch (dxgi) {
            case 70: case 71: case 72: bc = 1; break; case 73: case 74: case 75: bc = 2; break; case 76: case 77: case 78: bc = 3; break;
            case 79: case 80: case 81: bc = 4; break; case 82: case 83: case 84: bc = 5; break; case 97: case 98: case 99: bc = 7; break;
            case 28: case 29: raw = true; bits = 32; rm = 0xff; gm = 0xff00; bm = 0xff0000; am = 0xff000000; break;
            case 87: case 91: raw = true; bits = 32; rm = 0xff0000; gm = 0xff00; bm = 0xff; am = 0xff000000; break;
            case 88: case 93: raw = true; bits = 32; rm = 0xff0000; gm = 0xff00; bm = 0xff; am = 0; break;
            default: fprintf(stderr, "[hdtex] unsupported DDS format %u in %s\n", dxgi, path.c_str()); return false;
            }
        } else { fprintf(stderr, "[hdtex] unsupported DDS fourCC in %s\n", path.c_str()); return false; }
    } else if ((pfflags & 0x40) && (bits == 32 || bits == 24)) raw = true;     /* RGB */
    else if ((pfflags & 0x20000) && bits == 8) raw = true;                       /* luminance */
    else { fprintf(stderr, "[hdtex] unsupported DDS pixel format in %s\n", path.c_str()); return false; }
    (void)bgra_swap;
    rgba.assign((size_t)W * H * 4, 255);
    if (bc) {
        uint32_t bw = (W + 3) / 4, bh = (H + 3) / 4; size_t bs = (bc == 1 || bc == 4) ? 8 : 16;
        if (off + (size_t)bw * bh * bs > d.size()) return false;
        for (uint32_t by = 0; by < bh; by++) for (uint32_t bx = 0; bx < bw; bx++) {
            const uint8_t* src = &d[off + ((size_t)by * bw + bx) * bs];
            uint8_t blk[16 * 4];
            if (bc == 1) bcdec_bc1(src, blk, 16); else if (bc == 2) bcdec_bc2(src, blk, 16); else if (bc == 3) bcdec_bc3(src, blk, 16);
            else if (bc == 7) bcdec_bc7(src, blk, 16);
            else if (bc == 4) { uint8_t r[16]; bcdec_bc4(src, r, 4); for (int i = 0; i < 16; i++) { blk[i*4] = blk[i*4+1] = blk[i*4+2] = r[i]; blk[i*4+3] = 255; } }
            else { uint8_t rg[32]; bcdec_bc5(src, rg, 8); for (int i = 0; i < 16; i++) { blk[i*4] = rg[i*2]; blk[i*4+1] = rg[i*2+1]; blk[i*4+2] = 0; blk[i*4+3] = 255; } }
            for (int yy = 0; yy < 4; yy++) for (int xx = 0; xx < 4; xx++) {
                uint32_t x = bx * 4 + (uint32_t)xx, y = by * 4 + (uint32_t)yy; if (x >= W || y >= H) continue;
                memcpy(&rgba[((size_t)y * W + x) * 4], &blk[(yy * 4 + xx) * 4], 4);
            }
        }
        return true;
    }
    (void)raw;
    size_t bpp = bits / 8; if (bpp == 0 || off + (size_t)W * H * bpp > d.size()) return false;
    auto shift = [](uint32_t m) { int s = 0; while (m && !(m & 1)) { m >>= 1; s++; } return s; };
    for (size_t i = 0; i < (size_t)W * H; i++) {
        uint32_t v = 0; for (size_t k = 0; k < bpp; k++) v |= (uint32_t)d[off + i * bpp + k] << (8 * k);
        uint8_t* o = &rgba[i * 4];
        if (bits == 8) { o[0] = o[1] = o[2] = (uint8_t)v; o[3] = 255; continue; }
        o[0] = (uint8_t)((v & rm) >> shift(rm)); o[1] = (uint8_t)((v & gm) >> shift(gm)); o[2] = (uint8_t)((v & bm) >> shift(bm));
        o[3] = am ? (uint8_t)((v & am) >> shift(am)) : 255;
    }
    return true;
}
/* Largest replacement side kept (GC2PC_HDMAX, default 2048): a 4096x4096 replacement is 64 MB of video memory and
 * 64 MB of RAM for one texture; packs made for 4K hold hundreds of them (Super Mario Strikers ran out of video memory). */
static uint32_t hd_max_side() {
    static uint32_t m = [] { const char* e = getenv("GC2PC_HDMAX"); long v = e ? atol(e) : 0; return (uint32_t)(v >= 64 ? v : 2048); }();
    return m;
}
static void halve(std::vector<uint8_t>& rgba, uint32_t& W, uint32_t& H) {   /* 2x2 box filter */
    const uint32_t w = W > 1 ? W / 2 : 1, h = H > 1 ? H / 2 : 1;
    std::vector<uint8_t> o((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) for (int c = 0; c < 4; c++) {
        const uint32_t x0 = W > 1 ? 2 * x : x, y0 = H > 1 ? 2 * y : y, x1 = W > 1 ? x0 + 1 : x0, y1 = H > 1 ? y0 + 1 : y0;
        unsigned s = rgba[((size_t)y0 * W + x0) * 4 + c] + rgba[((size_t)y0 * W + x1) * 4 + c] + rgba[((size_t)y1 * W + x0) * 4 + c] + rgba[((size_t)y1 * W + x1) * 4 + c];
        o[((size_t)y * w + x) * 4 + c] = (uint8_t)((s + 2) / 4);
    }
    rgba.swap(o); W = w; H = h;
}
static bool load_image(const std::string& path, std::vector<uint8_t>& gx, uint32_t& W, uint32_t& H) {
    std::vector<uint8_t> rgba; bool ok;
    std::string ext = lower(path.size() > 4 ? path.substr(path.size() - 4) : "");
    ok = ext == ".dds" ? read_dds(path, rgba, W, H) : read_png(path, rgba, W, H);
    if (!ok) return false;
    while ((W > hd_max_side() || H > hd_max_side()) && W >= 2 && H >= 2) halve(rgba, W, H);
    encode_gx(rgba, W, H, gx);
    return true;
}

static void hd_worker() {
    for (;;) {
        std::pair<std::string, std::string> job; unsigned gen;
        { std::unique_lock<std::mutex> lk(g_q_mtx); g_q_cv.wait(lk, [] { return !g_queue.empty(); });
          job = std::move(g_queue.front()); g_queue.pop_front(); gen = g_gen; }
        HdReady r; r.ok = load_image(job.second, r.px, r.w, r.h);
        if (!r.ok) fprintf(stderr, "[hdtex] failed to load %s\n", job.second.c_str());
        std::lock_guard<std::mutex> lk(g_q_mtx);
        if (gen == g_gen) g_ready[job.first] = std::move(r);
    }
}
static void start_workers() {
    if (g_workers_started) return;
    g_workers_started = true;
    unsigned n = std::thread::hardware_concurrency(); n = n > 2 ? std::min(n - 1, 4u) : 1;
    for (unsigned i = 0; i < n; i++) std::thread(hd_worker).detach();
}

/* pending (optional) is set to 1 when a replacement exists but is still being decoded: ask again on a later frame */
extern "C" const void* hdtex_find(const uint8_t* data, uint32_t w, uint32_t h, uint32_t fmt, int mip,
                                  const uint8_t* tlut, uint32_t tlut_entries, uint32_t* ow, uint32_t* oh, int* pending) {
    if (pending) *pending = 0;
    /* diagnostics: GC2PC_TEXNAMES=1 writes each texture's raw GX bytes once to texdump/<w>x<h>_<hash>_<fmt>.bin (pack making) */
    static const int dump = getenv("GC2PC_TEXNAMES") != nullptr;
    if (dump) { static std::unordered_set<uint64_t> seen; const uint32_t sz = hdtex_texture_size(w, h, fmt); const uint64_t hh = hdtex_xxh64(data, sz);
        if (seen.insert(hh ^ ((uint64_t)fmt << 56)).second && seen.size() < 4000) { std::filesystem::create_directories("texdump"); char fn[160]; snprintf(fn, sizeof fn, "texdump/%ux%u_%016llx_%u.bin", w, h, (unsigned long long)hh, fmt);
            if (FILE* f = fopen(fn, "wb")) { fwrite(data, 1, sz, f); fclose(f); } } }
    if (g_files.empty()) return nullptr;
    uint32_t size = hdtex_texture_size(w, h, fmt);
    uint64_t th = hdtex_xxh64(data, size);
    char name[160]; int n = snprintf(name, sizeof name, "tex1_%ux%u%s_%016llx", w, h, mip ? "_m" : "", (unsigned long long)th);
    if (fmt == 8 || fmt == 9 || fmt == 10) {                /* paletted: hash only the palette range the texture actually uses */
        if (!tlut || !tlut_entries) { g_misses++; return nullptr; }
        uint32_t mn = 0xffff, mx = 0;
        if (fmt == 8) for (uint32_t i = 0; i < size; i++) { uint32_t lo = data[i] & 15, hi = data[i] >> 4; mn = std::min({mn, lo, hi}); mx = std::max({mx, lo, hi}); }
        else if (fmt == 9) for (uint32_t i = 0; i < size; i++) { mn = std::min<uint32_t>(mn, data[i]); mx = std::max<uint32_t>(mx, data[i]); }
        else for (uint32_t i = 0; i + 1 < size; i += 2) { uint32_t v = ((data[i] << 8) | data[i + 1]) & 0x3fff; mn = std::min(mn, v); mx = std::max(mx, v); }
        if (mx >= tlut_entries) mx = tlut_entries - 1;
        if (mn > mx) mn = mx;
        uint64_t lh = hdtex_xxh64(tlut + 2 * mn, 2 * (size_t)(mx + 1 - mn));
        n += snprintf(name + n, sizeof name - n, "_%016llx", (unsigned long long)lh);
    }
    snprintf(name + n, sizeof name - n, "_%u", fmt);
    auto f = g_files.find(name);
    if (f == g_files.end()) { g_misses++; return nullptr; }
    auto l = g_loaded.find(name);
    if (l == g_loaded.end()) {
        std::unique_lock<std::mutex> lk(g_q_mtx);
        auto r = g_ready.find(name);
        if (r == g_ready.end()) {
            if (g_queued.insert(name).second) { g_queue.emplace_back(name, f->second); start_workers(); g_q_cv.notify_one(); }
            if (pending) *pending = 1;
            return nullptr;
        }
        HdReady got = std::move(r->second); g_ready.erase(r); g_queued.erase(name);
        lk.unlock();
        if (!got.ok) { g_files.erase(f); return nullptr; }
        static const size_t budget = [] { const char* e = getenv("GC2PC_HDRAM_MB"); long v = e ? atol(e) : 0; return (size_t)(v >= 128 ? v : 3072) << 20; }();
        static size_t loaded = 0; static bool warned = false;
        if (loaded + got.px.size() > budget) {   /* every replacement stays in RAM (the renderer may re-read it): bounded */
            if (!warned) { warned = true; fprintf(stderr, "[hdtex] replacement textures reached %zu MB (GC2PC_HDRAM_MB): further ones use the original\n", loaded >> 20); }
            g_files.erase(f); return nullptr;
        }
        loaded += got.px.size();
        g_dims[name] = {got.w, got.h};
        l = g_loaded.emplace(name, std::move(got.px)).first;
    }
    g_hits++;
    auto d = g_dims[name]; *ow = d.first; *oh = d.second;
    return l->second.data();
}
extern "C" void hdtex_stats(unsigned* hits, unsigned* misses) { *hits = g_hits; *misses = g_misses; }
