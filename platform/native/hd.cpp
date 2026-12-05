/* hd.cpp - hd_textures (see hd.h and docs/HD_TEXTURES.md).
 *
 * The pack: a folder (hdtex/ beside the program, or XMEN2_HD_DIR) of PNGs named for the 8x8 pattern
 * they replace: p<key>.png, key = FNV-1a 64 of the pattern's 32 bytes as the game has them in VRAM
 * (so the same art serves every place and every flip the tile is drawn in), or
 * p<key>_c<palette hash>.png for art that applies only while the tile is drawn with that palette
 * line. Any square size is taken (resampled to 8 x scale). A pixel with alpha 0 is the original's.
 * index.tsv (beside them) gives the palette a base PNG was painted with: `key<TAB>16 ARGB in hex`;
 * when the game draws the tile with another palette (a fade, a flash, another character's colors)
 * each painted pixel moves by the difference between the two palette entries nearest its color.
 *
 * hd_dump=1 writes the tiles the game draws to hdtex/_dump (tools/hdtex.py makes the sheets from them)
 * and F8 saves the frame on the screen, with its per-pixel tile tags, to hdtex/_snap/NNNN for painting
 * over (tools/hdtex.py slice turns the painted picture back into tile PNGs).
 */
#include <algorithm>
#include <filesystem>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <array>
#include <map>
#include <future>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include <vector>
#include <fstream>
#include <iterator>

#define STBI_WINDOWS_UTF8
#define STBIW_WINDOWS_UTF8
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image.h"
#include "src/webp/decode.h"
#include "stb_image_write.h"

extern "C" {
#include "video/genesis_vdp.h"
#include "video/genesis_machine.h"
}
#include "hd.h"
#include "host_sdl.h"
#include "native.h"
#include "xmen2_options.h"

namespace fs = std::filesystem;

#define FB_W 512
#define FB_H 480

static bool s_window;          /* host_open ran */
static int  s_scale;           /* 0 until read */
static bool s_dump;
static bool s_ready;           /* the pack is read */
static std::string s_dir;

/* ---- the pack ------------------------------------------------------------------------------- */

struct Entry {
    std::string base;
    std::unordered_map<uint32_t, std::string> variant;   /* palette hash -> file */
    bool has_ref = false;
    uint32_t ref[16] = {};
};
static const uint8_t *s_vram;   /* the VDP's VRAM of the frame being drawn */
static std::unordered_map<uint64_t, Entry> s_pack;

struct Baked { std::vector<uint32_t> px; bool none = true; };
struct BKey {
    uint64_t key; uint32_t pal;
    bool operator==(const BKey &o) const { return key == o.key && pal == o.pal; }
};
struct BKeyHash { size_t operator()(const BKey &k) const { return (size_t)(k.key * 0x9E3779B97F4A7C15ull ^ ((uint64_t)k.pal << 17 | k.pal)); } };
static std::unordered_map<BKey, Baked, BKeyHash> s_baked;

static uint64_t fnv64(const uint8_t *p, int n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}

/* the palette line's identity: its colors 1-15 (color 0 is transparent) */
static uint32_t pal_hash(const uint32_t *line)
{
    uint32_t h = 2166136261u;
    for (int i = 1; i < 16; i++) { h ^= line[i] & 0xFFFFFFu; h *= 16777619u; }
    return h;
}

static void read_index(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        unsigned long long key = 0;
        int off = 0;
        if (sscanf(line, "%16llx\t%n", &key, &off) < 1 || !off) continue;
        uint32_t ref[16];
        const char *s = line + off;
        int k = 0;
        for (; k < 16; k++) {
            char *e;
            unsigned long v = strtoul(s, &e, 16);
            if (e == s) break;
            ref[k] = (uint32_t)v | 0xFF000000u;
            s = e;
            while (*s == ' ' || *s == '\t') s++;
        }
        if (k != 16) continue;
        Entry &e = s_pack[key];
        memcpy(e.ref, ref, sizeof ref);
        e.has_ref = true;
    }
    fclose(f);
}

static void pack_open(void)
{
    if (s_ready) return;
    s_ready = true;
    const char *env = getenv("XMEN2_HD_DIR");
    s_dir = env && *env ? env : options_exe_dir() + "/hdtex";
    int files = 0;
    std::error_code ec;
    if (fs::is_directory(s_dir, ec)) {
        for (const fs::directory_entry &de : fs::directory_iterator(s_dir, ec)) {
            if (!de.is_regular_file()) continue;
            std::string n = de.path().filename().string();
            unsigned long long key;
            unsigned pal;
            int used = 0;
            if (n.size() > 4 && sscanf(n.c_str(), "p%16llx%n", &key, &used) == 1 && used == 17) {
                std::string rest = n.substr(17);
                if (rest == ".png") { s_pack[key].base = de.path().string(); files++; }
                else if (sscanf(rest.c_str(), "_c%8x.png", &pal) == 1) { s_pack[key].variant[pal] = de.path().string(); files++; }
            }
        }
        read_index(s_dir + "/index.tsv");
    }
    fprintf(stderr, "[hd] %s: %d tile images, x%d%s\n", s_dir.c_str(), files, hd_scale(), s_dump ? ", dumping" : "");
}

/* a PNG as ARGB resampled (nearest) to n x n */
static bool load_png(const std::string &path, int n, std::vector<uint32_t> &out)
{
    int w, h, c;
    unsigned char *d = stbi_load(path.c_str(), &w, &h, &c, 4);
    if (!d) { fprintf(stderr, "[hd] cannot read %s: %s\n", path.c_str(), stbi_failure_reason()); return false; }
    out.resize((size_t)n * n);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            const unsigned char *p = d + ((size_t)(y * h / n) * w + (size_t)(x * w / n)) * 4;
            out[(size_t)y * n + x] = (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
        }
    stbi_image_free(d);
    return true;
}

static const Baked *resolve(uint64_t key, int tile, const uint32_t *line, uint32_t ph)
{
    BKey bk = { key, ph };
    auto it = s_baked.find(bk);
    if (it != s_baked.end()) return &it->second;
    Baked &b = s_baked[bk];
    auto pe = s_pack.find(key);
    if (pe == s_pack.end()) return &b;
    const Entry &e = pe->second;
    int n = 8 * s_scale;
    auto v = e.variant.find(ph);
    if (v != e.variant.end()) {
        b.none = !load_png(v->second, n, b.px);   /* painted for this very palette: as is */
        return &b;
    }
    if (e.base.empty() || !load_png(e.base, n, b.px)) return &b;
    b.none = false;
    if (!e.has_ref) return &b;
    bool same = true;
    for (int i = 1; i < 16; i++) same &= (e.ref[i] & 0xFFFFFFu) == (line[i] & 0xFFFFFFu);
    if (same) return &b;
    /* each painted texel moves by how much the palette entry its 1x pixel uses changed (the pattern says
       which: s_vram + tile * 32), so a fade darkens it, a flash lightens it, another character's colors
       recolor it, and a tile left as it was (seeded) comes out exactly as the game draws it */
    const uint8_t *pat = s_vram + tile * 32;
    for (int ty = 0; ty < n; ty++)
        for (int tx = 0; tx < n; tx++) {
            uint32_t &c = b.px[(size_t)ty * n + tx];
            if (!(c >> 24)) continue;
            int px = tx / s_scale, py = ty / s_scale;
            int nib = (px & 1) ? (pat[py * 4 + (px >> 1)] & 15) : (pat[py * 4 + (px >> 1)] >> 4);
            if (!nib) continue;
            auto mv = [&](int ch, int sh) {
                int v2 = ch + (int)((line[nib] >> sh) & 255) - (int)((e.ref[nib] >> sh) & 255);
                return (uint32_t)(v2 < 0 ? 0 : v2 > 255 ? 255 : v2);
            };
            c = (c & 0xFF000000u) | mv((c >> 16) & 255, 16) << 16 | mv((c >> 8) & 255, 8) << 8 | mv(c & 255, 0);
        }
    return &b;
}

/* ---- the frame ------------------------------------------------------------------------------ */

struct Target { const uint32_t *fb = nullptr; std::vector<uint32_t> hd; };
static Target s_t[4];   /* 0: the main 1x buffer (hd_set_main), the others: in-between frames' */
static int s_cur = 0;
static uint32_t s_tags[FB_W];
static bool s_miss_on = getenv("XMEN2_HD_MISS") != nullptr;
static int frame_tiles(long def, int frame)   /* SprFrame.tileCount (+$11) of a frame of a sprite definition in the ROM */
{
    if (frame < 0 || frame > 254 || def <= 0 || def > 0x3FF000) return 0;
    return g_rom[def + 0x24 + frame * 0x14 + 0x11];
}
static int s_pose_bank = -1;   /* XMEN2_POSE_SWEEP: bank being shown, -1 = not sweeping */
static long s_p1_def; static int s_p1_frame = -1, s_p1_t0 = 0, s_p1_nt = 0;   /* player 1's sprite this frame (hd_pose_log) */
static std::unordered_set<int> s_miss_tiles, s_p1_tiles_seen;   /* XMEN2_HD_MISS */
static bool read_rgba(const std::string &path, int &w, int &h, std::vector<uint32_t> &out);
struct CharOverlay { bool ok = false; int w = 0, h = 0, aiu = 0, aiv = 0; std::vector<uint32_t> px; float ref_lum = -1, gain = 1; };   /* gain: a fade (HUD) */   /* at the HD scale */
static std::unordered_map<int, CharOverlay> s_ovl;
static int s_wsdx;   /* ws_render_shift() of the frame being drawn (R8: sprites move with the render camera) */
struct PlayerDraw { bool valid = false; int x = 0, y = 0, flags = 0, frame = 0, tile0 = 0, nt = 0; long def = 0; const CharOverlay *ov = nullptr; uint64_t stamp = 0; };
static PlayerDraw s_pd;
static bool s_snap_req;   /* (defined with the snapshot code) */
static uint8_t m8(uint32_t a);
static uint16_t m16(uint32_t a);
static inline bool in_player_tiles(int tile);
static void objects_begin(void);
struct CharOverlay;
static const CharOverlay *spr_overlay(long def, int frame);
static int s_p1_px_cur, s_p1_px_prev;   /* player 1 pixels hidden for his picture: this frame, the last one */   /* player 1's sprite this frame (hd_player_draw), cleared when the frame is done */
static const uint8_t *s_vdp_under_idx;  /* the VDP's account of what plane A / a sprite covers (hd_set_under), this scanline */
static const uint32_t *s_vdp_under_tag;
void hd_set_under(const uint8_t *idx, const uint32_t *tags) { s_vdp_under_idx = idx; s_vdp_under_tag = tags; }
static thread_local const uint8_t *s_under_idx;   /* the row being drawn (hd_row_work) */
static thread_local const uint32_t *s_under_tag;
/* one stored row: drawn later, in parallel (hd_frame_end) */
struct RowVdp { uint8_t reg[24]; uint16_t vsram[40]; int hs[2]; int sw; };
struct RowStore { bool used = false, has_under = false; int n = 0; uint32_t argb[FB_W], tags[FB_W], utag[FB_W]; uint8_t uidx[FB_W];
                  uint32_t cram[64]; RowVdp v; };
static std::vector<RowStore> s_rows;
static thread_local const RowVdp *s_rowv;
static uint32_t s_stamp, s_key_stamp[2048];
static uint64_t s_key[2048];
static uint32_t s_cram_copy[64];
/* palette entries the game animates (a few change at once: blinking lamps and signs), not a fade (all of them): their pixels
   keep the HD art as it is (no 1x pattern stamped on it) and, bright, light the scene (fx: a source, glow and light) */
static uint8_t s_pal_anim[64];
static float s_pal_lo[64], s_pal_hi[64];
static uint32_t s_pal_prev[64];
static bool s_pal_have;
static std::string s_pal_scene;
static uint8_t s_tile_anim[2048];   /* tiles whose picture the game rewrites in play (a blinking lamp), not a load */
static uint64_t s_tile_hash[2048];
static std::vector<uint32_t> s_lamp;   /* FB_W x FB_H: a lit lamp pixel drawn from the art: the game's colour there, how lit in the top byte */
static inline float lum_of(uint32_t c) { return 0.299f * ((c >> 16) & 255) + 0.587f * ((c >> 8) & 255) + 0.114f * (c & 255); }
static void pal_anim_begin(void);
static void position_begin(void);
static bool pos_b_active(void);   /* plane B has position art this frame */
static bool s_snow_on;   /* procedural blizzard on this frame (below, after the position code) */
static void snow_begin(void);
static void snow_blend_row(int row, int n, const uint32_t *tags, uint32_t *dst, int pitch, int S);
static thread_local bool s_cer_force, s_cer_any;   /* s_cer_any: even where plane B has nothing (the face's pieces in plane A) */
static bool s_cerebro_scene;   /* plane B is a Cerebro screen */   /* Cerebro: the art as it is (no hole/sky rules) */
static bool s_select_black;  /* PlayerSelect_Run sets the Cerebro text state to 7 */
static bool s_fx_on;                                   /* the light effects this frame */
static float s_fx_tint[3] = { 1, 1, 1 }, s_fx_rim[3] = { 0, 0, 0 };   /* characters: the stage's light (from the last frame) */
static void fx_row_source(int row, int n, const uint32_t *tags, const uint32_t *dst, int pitch, int S);
static void fx_begin(void);
namespace { struct HwDraw { int x, y, flags; const CharOverlay *ov; }; }
static std::vector<HwDraw> s_hw;   /* hardware sprites with a picture this frame */
namespace { struct Beam { float ax, ay, bx, by, th, fx = 0, fy = 0, fr = 0; }; }   /* fx,fy,fr: the flash at his eye (fr 0: none) */   /* a segment: A (his side) -> B, th its thickness */
static std::vector<Beam> s_beams;   /* Cyclops' optic blasts this frame (1x screen coordinates) */
namespace { struct BeamSq { float cx, cy; int W, tile, sx, sy; }; }
static std::vector<BeamSq> s_beam_sq;   /* red squares (16/24 px): a diagonal blast's pieces when they line up */
static void beam_row(int row, int n, uint32_t *dst, int pitch, int S);
static void beam_refine(void);
static void beam_src_row(int row, int n, float *o);
static int8_t s_dither_col[2048];                      /* a tile that is a checkerboard of one colour: that colour, else -1 */
static uint8_t s_shadow_m[FB_W * FB_H];                /* this frame's dithered (half transparent) sprite pixels (1x) */
static uint32_t s_shadow_c[FB_W * FB_H];               /* their colour */
static uint8_t s_shadow_row[FB_H];
static void put_px_over(uint32_t *o, int pitch, int S, uint32_t tag, const uint32_t *hd);
static thread_local std::vector<uint8_t> s_ovmask;   /* this row's HD pictures (overlays): how opaque, per HD pixel (n*S x S); the blizzard's veil follows it */
static thread_local bool s_beneath_fg;   /* position_pixel beneath: plane A's art instead of plane B's (a translucent plane B over it) */
static bool position_pixel(int row, int x, int n, uint32_t base, uint32_t tag, uint32_t *out, int pitch, int scale, bool beneath = false);
static bool s_in_frame;

bool hd_enabled(void)
{
    static int test = -1;
    if (test < 0) test = getenv("XMEN2_HD_TEST") != nullptr;
    return (g_opt.hd_textures > 0 || g_opt.hd_dump) && (s_window || test);
}

void hd_window_open(void) { s_window = true; }

int hd_scale(void)
{
    if (!s_scale) s_scale = g_opt.hd_textures >= 2 && g_opt.hd_textures <= 4 ? g_opt.hd_textures : 4;
    return s_scale;
}

void hd_set_main(const uint32_t *fb1x) { s_t[0].fb = fb1x; s_cur = 0; }

void hd_set_target(const uint32_t *fb1x)
{
    s_cur = -1;
    if (!fb1x) return;
    for (int i = 0; i < 4; i++)
        if (s_t[i].fb == fb1x) { s_cur = i; return; }
    for (int i = 1; i < 4; i++)
        if (!s_t[i].fb) { s_t[i].fb = fb1x; s_cur = i; return; }
}

static uint64_t tile_key(int tile)
{
    if (s_key_stamp[tile] != s_stamp) {
        s_key[tile] = fnv64(s_vram + tile * 32, 32);
        s_key_stamp[tile] = s_stamp;
    }
    return s_key[tile];
}

/* hd_dump */
static std::unordered_set<uint64_t> s_seen;
static std::unordered_map<uint64_t, uint32_t> s_best;   /* tile key -> the palette brightness its picture has */
static bool s_dump_ready;
static std::string s_dump_dir;

static void write_png(const std::string &path, const uint32_t *argb, int w, int h, int stride)
{
    std::vector<uint8_t> rgba((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = argb[(size_t)y * stride + x];
            uint8_t *p = &rgba[((size_t)y * w + x) * 4];
            p[0] = (uint8_t)(c >> 16); p[1] = (uint8_t)(c >> 8); p[2] = (uint8_t)c; p[3] = (uint8_t)(c >> 24);
        }
    if (!stbi_write_png(path.c_str(), w, h, 4, rgba.data(), w * 4)) fprintf(stderr, "[hd] cannot write %s\n", path.c_str());
}

static void dump_tile(int tile, int pal, uint32_t ph, const uint32_t *line)
{
    uint64_t key = tile_key(tile);
    uint64_t id = key ^ ((uint64_t)ph * 0x9E3779B97F4A7C15ull);
    if (!s_seen.insert(id).second) return;
    if (!s_dump_ready) {
        s_dump_ready = true;
        s_dump_dir = s_dir + "/_dump";
        std::error_code ec;
        fs::create_directories(s_dump_dir + "/tiles", ec);
        if (FILE *f = fopen((s_dump_dir + "/index.tsv").c_str(), "r")) {   /* what an earlier run wrote */
            char l[1024];
            while (fgets(l, sizeof l, f)) {
                unsigned long long k;
                unsigned p;
                if (sscanf(l, "%16llx\t%8x", &k, &p) == 2) s_seen.insert((uint64_t)k ^ ((uint64_t)p * 0x9E3779B97F4A7C15ull));
            }
            fclose(f);
        }
        if (!s_seen.insert(id).second) return;
    }
    char name[64];
    snprintf(name, sizeof name, "/tiles/p%016llx.png", (unsigned long long)key);
    std::string path = s_dump_dir + name;
    /* the picture is the tile in the brightest palette seen (a fade-in's first frames are dark) */
    uint32_t lum = 0;
    for (int i = 1; i < 16; i++) lum += ((line[i] >> 16) & 255) + ((line[i] >> 8) & 255) + (line[i] & 255);
    auto best = s_best.find(key);
    bool write = best == s_best.end() ? !fs::exists(path) : lum > best->second;
    if (best == s_best.end() || lum > best->second) s_best[key] = lum;
    if (write) {
        uint32_t px[64];
        const uint8_t *p = s_vram + tile * 32;
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) {
                int nib = (x & 1) ? (p[y * 4 + (x >> 1)] & 15) : (p[y * 4 + (x >> 1)] >> 4);
                px[y * 8 + x] = nib ? (line[nib] | 0xFF000000u) : 0;
            }
        write_png(path, px, 8, 8, 8);
    }
    if (FILE *f = fopen((s_dump_dir + "/index.tsv").c_str(), "a")) {
        fprintf(f, "%016llx\t%08x\t", (unsigned long long)key, ph);
        for (int i = 0; i < 16; i++) fprintf(f, "%s%06x", i ? " " : "", line[i] & 0xFFFFFFu);
        fprintf(f, "\t%d\n", pal);
        fclose(f);
    }
}

/* F8: the frame, for painting over */
static bool s_snap_on;
static std::vector<uint32_t> s_snap_tags, s_snap_px;
void hd_request_snapshot(void) { s_snap_req = true; host_osd("HD SNAPSHOT: NEXT FRAME"); }

static std::string scene_name(void);
static void pal_anim_begin(void)
{
    const std::string sc = scene_name();
    if (sc != s_pal_scene) { s_pal_scene = sc; memset(s_pal_anim, 0, sizeof s_pal_anim); memset(s_tile_anim, 0, sizeof s_tile_anim); s_pal_have = false; }
    if (s_vram) {   /* the tiles rewritten this frame: a few (an animation), not a level's load */
        static uint16_t chl[2048]; int ch = 0;
        for (int t = 0; t < 2048; t++) {
            uint64_t hh = 0xCBF29CE484222325ull;
            for (int i = 0; i < 32; i++) { hh ^= s_vram[t * 32 + i]; hh *= 0x100000001B3ull; }
            if (s_pal_have && hh != s_tile_hash[t]) chl[ch++] = (uint16_t)t;
            s_tile_hash[t] = hh;
        }
        if (ch > 0 && ch <= 96) for (int k = 0; k < ch; k++) s_tile_anim[chl[k]] = 1;
    }
    if (s_pal_have) {
        int ch = 0;
        for (int i = 0; i < 64; i++) if ((s_cram_copy[i] ^ s_pal_prev[i]) & 0xFFFFFFu) ch++;
        if (ch > 0 && ch <= 6)
            for (int i = 0; i < 64; i++)
                if (((s_cram_copy[i] ^ s_pal_prev[i]) & 0xFFFFFFu) && !s_pal_anim[i]) { s_pal_anim[i] = 1; s_pal_lo[i] = s_pal_hi[i] = lum_of(s_pal_prev[i]); }
    }
    for (int i = 0; i < 64; i++)
        if (s_pal_anim[i]) { const float l = lum_of(s_cram_copy[i]); s_pal_lo[i] = std::min(s_pal_lo[i], l); s_pal_hi[i] = std::max(s_pal_hi[i], l); }
    memcpy(s_pal_prev, s_cram_copy, sizeof s_pal_prev); s_pal_have = true;
    if (s_lamp.size() != (size_t)FB_W * FB_H) s_lamp.assign((size_t)FB_W * FB_H, 0u);
}

uint32_t *hd_frame_begin(int h, const uint8_t *vram, const uint32_t *cram_argb)
{
    s_in_frame = false;
    if (!hd_enabled() || s_cur < 0) return nullptr;
    pack_open();
    s_dump = g_opt.hd_dump != 0;
    int S = hd_scale();
    Target &t = s_t[s_cur];
    size_t need = (size_t)FB_W * S * FB_H * S;
    if (t.hd.size() != need) t.hd.assign(need, 0xFF000000u);
    s_vram = vram;
    s_stamp++;
    memcpy(s_cram_copy, cram_argb, sizeof s_cram_copy);
    pal_anim_begin();
    s_snap_on = s_snap_req && s_cur == 0;
    if (s_snap_on) {
        s_snap_req = false;
        s_snap_tags.assign((size_t)FB_W * FB_H, 0);
        s_snap_px.assign((size_t)FB_W * FB_H, 0);
    }
    s_miss_tiles.clear(); s_p1_tiles_seen.clear();
    s_wsdx = ws_render_shift();
    position_begin();
    snow_begin();
    fx_begin();
    objects_begin();
    (void)h;
    s_in_frame = true;
    return s_tags;
}

/* one 1x pixel as an S x S block at o: the tile's HD texels (flipped as the game flipped the tile), or the
   pixel's own color where there is no art or the art is transparent */
static void put_px_over(uint32_t *o, int pitch, int S, uint32_t tag, const uint32_t *hd)
{
    const int N = 8 * S;
    int hf = (int)GVDP_TAG_HFLIP(tag), vf = (int)GVDP_TAG_VFLIP(tag);
    int sx = (int)GVDP_TAG_X(tag) * S, sy = (int)GVDP_TAG_Y(tag) * S;
    for (int by = 0; by < S; by++) {
        const uint32_t *hr = hd + (size_t)(sy + (vf ? S - 1 - by : by)) * N + sx;
        for (int bx = 0; bx < S; bx++) {
            uint32_t c = hr[hf ? S - 1 - bx : bx], a = c >> 24;
            uint32_t &q = o[(size_t)by * pitch + bx];
            if (a == 255) { q = c; continue; }
            if (a == 0) continue;
            uint32_t r = (((c >> 16) & 255) * a + ((q >> 16) & 255) * (255 - a)) / 255;
            uint32_t g = (((c >> 8) & 255) * a + ((q >> 8) & 255) * (255 - a)) / 255;
            uint32_t b = ((c & 255) * a + (q & 255) * (255 - a)) / 255;
            q = 0xFF000000u | r << 16 | g << 8 | b;
        }
    }
}

static void put_px(uint32_t *o, int pitch, int S, uint32_t base, uint32_t tag, const uint32_t *hd)
{
    if (!hd) {
        for (int by = 0; by < S; by++)
            for (int bx = 0; bx < S; bx++) o[(size_t)by * pitch + bx] = base;
        return;
    }
    const int N = 8 * S;
    int hf = (int)GVDP_TAG_HFLIP(tag), vf = (int)GVDP_TAG_VFLIP(tag);
    int sx = (int)GVDP_TAG_X(tag) * S, sy = (int)GVDP_TAG_Y(tag) * S;
    for (int by = 0; by < S; by++) {
        const uint32_t *hr = hd + (size_t)(sy + (vf ? S - 1 - by : by)) * N + sx;
        for (int bx = 0; bx < S; bx++) {
            uint32_t c = hr[hf ? S - 1 - bx : bx];
            uint32_t a = c >> 24;
            if (a == 255) { o[(size_t)by * pitch + bx] = c; continue; }
            if (a == 0) { o[(size_t)by * pitch + bx] = base; continue; }
            uint32_t r = (((c >> 16) & 255) * a + ((base >> 16) & 255) * (255 - a)) / 255;
            uint32_t g = (((c >> 8) & 255) * a + ((base >> 8) & 255) * (255 - a)) / 255;
            uint32_t b = ((c & 255) * a + (base & 255) * (255 - a)) / 255;
            o[(size_t)by * pitch + bx] = 0xFF000000u | r << 16 | g << 8 | b;
        }
    }
}

/* ---- whole-character overlay ---------------------------------------------------------------------- */
static const CharOverlay *overlay_get(int bank, int frame)
{
    if (g_opt.hd_textures <= 0 || !hd_enabled()) return nullptr;
    const int key = bank * 256 + frame, S = hd_scale();
    auto it = s_ovl.find(key);
    if (it != s_ovl.end()) return it->second.ok ? &it->second : nullptr;
    CharOverlay &o = s_ovl[key];
    char name[64];
    snprintf(name, sizeof name, "/_char/wolverine/b%d_f%02d", bank, frame);
    std::string base = s_dir + name;
    FILE *f = fopen((base + ".txt").c_str(), "r");
    int scale = 0, aiu = 0, aiv = 0;
    bool got = f && fscanf(f, "%d %d %d", &scale, &aiu, &aiv) == 3;
    if (f) fclose(f);
    std::vector<uint32_t> img; int w = 0, h = 0;
    if (!got || scale < 1 || !read_rgba(base + ".png", w, h, img)) return nullptr;
    if (scale == S) { o.w = w; o.h = h; o.aiu = aiu; o.aiv = aiv; o.px = std::move(img); }
    else {   /* nearest resample to the HD scale */
        o.w = std::max(1, w * S / scale); o.h = std::max(1, h * S / scale); o.aiu = aiu * S / scale; o.aiv = aiv * S / scale;
        o.px.resize((size_t)o.w * o.h);
        for (int y = 0; y < o.h; y++) for (int x = 0; x < o.w; x++) o.px[(size_t)y * o.w + x] = img[(size_t)(y * scale / S) * w + x * scale / S];
    }
    o.ok = true;
    return &o;
}

/* ---- smoother animation (11/2026): in-between pictures on the way to the next pose ---------------------------------
   <pack>/_tween/<dir>/next.txt, lines "A B H K": after pose A comes pose B, A lasts H game frames (steadily), K pictures
   between them, <pack>/_tween/<dir>/A_B_k.png + .txt (k = 1..K, the overlay format). While A shows, t frames into it,
   the picture floor(t * (K + 1) / H) is drawn (0 = A itself). A pose the table does not know, or a jump to another pose,
   shows as before. <dir>: wolverine_b<bank> or the object pictures' folder. XMEN2_TWEEN=0: off. XMEN2_ANIM_LOG: every
   pose change of player 1 on stderr ("[anim] dir A B frames_held"), the table's source (_tools/tween_table.py). */
static std::string spr_dir_of(long def, uint64_t *base);
static bool ovl_load(const std::string &base, CharOverlay &o)
{
    FILE *f = fopen((base + ".txt").c_str(), "r");
    int scale = 0, aiu = 0, aiv = 0;
    bool got = f && fscanf(f, "%d %d %d", &scale, &aiu, &aiv) == 3;
    if (f) fclose(f);
    std::vector<uint32_t> img; int w = 0, h = 0;
    if (!got || scale < 1 || !read_rgba(base + ".png", w, h, img)) return false;
    const int S = hd_scale();
    if (scale == S) { o.w = w; o.h = h; o.aiu = aiu; o.aiv = aiv; o.px = std::move(img); }
    else {
        o.w = std::max(1, w * S / scale); o.h = std::max(1, h * S / scale); o.aiu = aiu * S / scale; o.aiv = aiv * S / scale;
        o.px.resize((size_t)o.w * o.h);
        for (int y = 0; y < o.h; y++) for (int x = 0; x < o.w; x++) o.px[(size_t)y * o.w + x] = img[(size_t)(y * scale / S) * w + x * scale / S];
    }
    o.ok = true;
    return true;
}
struct TweenNext { int b, h, k; };
static std::string s_tw_for = "\x01";                                          /* the pack the tables were read for */
static std::unordered_map<std::string, std::unordered_map<int, TweenNext>> s_tw_next;
static std::unordered_map<std::string, CharOverlay> s_tw_ovl;
static std::string s_an_dir;                                                   /* player 1's pose now and since when */
static int s_an_frame = -1;
static uint64_t s_an_start;
static const std::unordered_map<int, TweenNext> &tween_table(const std::string &dir)
{
    if (s_tw_for != s_dir) { s_tw_for = s_dir; s_tw_next.clear(); s_tw_ovl.clear(); }
    auto it = s_tw_next.find(dir);
    if (it != s_tw_next.end()) return it->second;
    auto &t = s_tw_next[dir];
    if (FILE *f = fopen((s_dir + "/_tween/" + dir + "/next.txt").c_str(), "r")) {
        int a, b, h, k;
        while (fscanf(f, "%d %d %d %d", &a, &b, &h, &k) == 4) if (h > 0 && k > 0 && k < 16) t[a] = TweenNext{ b, h, k };
        fclose(f);
    }
    return t;
}
static const CharOverlay *tween_pose(const std::string &dir, int frame, const CharOverlay *ov)
{
    static const bool off = getenv("XMEN2_TWEEN") && !strcmp(getenv("XMEN2_TWEEN"), "0");
    if (off || !ov || dir.empty()) return ov;
    const auto &t = tween_table(dir);
    auto it = t.find(frame);
    if (it == t.end()) return ov;
    const TweenNext &n = it->second;
    const uint64_t held = machine_frame_no() - s_an_start;
    const int k = (int)(held * (uint64_t)(n.k + 1) / (uint64_t)n.h);
    if (k < 1 || k > n.k) return ov;
    char name[96];
    snprintf(name, sizeof name, "/_tween/%s/%d_%d_%d", dir.c_str(), frame, n.b, k);
    auto ot = s_tw_ovl.find(name);
    if (ot == s_tw_ovl.end()) { ot = s_tw_ovl.emplace(name, CharOverlay{}).first; ovl_load(s_dir + name, ot->second); }
    return ot->second.ok ? &ot->second : ov;
}

/* player 1's hero by his animation banks (0 Beast .. 6 Magneto, Player_CharIndexOf's order), -1 unknown: the touch icons */
static int s_p1_hero = -1;
extern "C" int hd_p1_hero(void) { return s_p1_hero; }
static int hero_of_def(long def)
{
    switch (def) {
    case 0x18434E: case 0x18DF2C: return 0;
    case 0x1E3C74: return 1;
    case 0x1D075E: case 0x1D6C3A: case 0x1DB59C: return 2;
    case 0x1A7CC6: case 0x1B0A56: case 0x1B494A: return 3;
    case 0x1BA020: case 0x1C0CF4: case 0x1C3B80: return 4;
    case 0x197C44: case 0x1A3654: return 5;
    case 0x145862: case 0x14F99E: case 0x152CEA: return 6;
    }
    return -1;
}
extern "C" void hd_player_draw(int x, int y, int flags, long def, int frame, int tile0)
{
    { int hh = hero_of_def(def); if (hh >= 0) s_p1_hero = hh; }
    s_pd.valid = true; s_pd.x = x; s_pd.y = y; s_pd.flags = flags; s_pd.def = def; s_pd.frame = frame; s_pd.tile0 = tile0; s_pd.stamp = machine_frame_no();
    {   /* the rows drawn may be the previous pose's (the table read at a frame's end is the next one's): its tiles hidden too,
           or the pieces past the new pose's count show in 1x around the picture (a halo) */
        static int prev_t0 = -1, prev_nt = 0;
        const int nt = frame_tiles(def, frame);
        s_pd.nt = (prev_t0 == tile0) ? std::max(nt, prev_nt) : nt;
        prev_t0 = tile0; prev_nt = nt;
    }
    int bank = def == 0x1A3654 ? 1 : def == 0x197C44 ? 0 : -1;
    s_pd.ov = (bank >= 0 && frame >= 0 && frame < 255 && s_pose_bank < 0) ? overlay_get(bank, frame) : nullptr;
    if (!s_pd.ov && s_pose_bank < 0 && frame >= 0 && frame < 255) s_pd.ov = spr_overlay(def, frame);   /* any other hero: the object pictures */
    {   /* the pose and since when; then the in-between picture on the way to the next one */
        std::string dir;
        if (bank >= 0) dir = "wolverine_b" + std::to_string(bank);
        else if (hero_of_def(def) >= 0) { uint64_t sb; dir = spr_dir_of(def, &sb); }
        const uint64_t now = machine_frame_no();
        if (dir != s_an_dir || frame != s_an_frame) {
            static const bool log = getenv("XMEN2_ANIM_LOG") != nullptr;
            if (log && dir == s_an_dir && !dir.empty() && s_an_frame >= 0)
                fprintf(stderr, "[anim] %s %d %d %llu\n", dir.c_str(), s_an_frame, frame, (unsigned long long)(now - s_an_start));
            s_an_dir = dir; s_an_frame = frame; s_an_start = now;
        }
        if (s_pose_bank < 0) s_pd.ov = tween_pose(dir, frame, s_pd.ov);
    }
    { static int dbg = 0; if (getenv("XMEN2_OVL_DEBUG") && dbg++ < 6) fprintf(stderr, "[ovl] def=%lx bank=%d frame=%d ov=%p dir=%s x=%d y=%d flags=%x\n", def, bank, frame, (const void *)s_pd.ov, s_dir.c_str(), x, y, flags & 255); }
}

/* _hide_tiles.txt in the pack: one tile key (hex, as in p<key>.png) per line; those sprite tiles are not drawn in HD */
static bool hidden_tile(uint64_t key)
{
    static std::unordered_set<uint64_t> keys;
    static std::string loaded_for = "\x01";
    if (loaded_for != s_dir) {
        loaded_for = s_dir;
        keys.clear();
        if (FILE *f = fopen((s_dir + "/_hide_tiles.txt").c_str(), "r")) {
            unsigned long long k;
            while (fscanf(f, "%llx", &k) == 1) keys.insert((uint64_t)k);
            fclose(f);
        }
    }
    return !keys.empty() && keys.count(key);
}

static std::atomic<uint64_t> s_pd_hi_seen{0};   /* last frame player 1's sprite won over a high-priority plane (so it is high too) */
static inline bool player_hi(void) { uint64_t f = s_pd_hi_seen.load(std::memory_order_relaxed); return f && machine_frame_no() <= f + 30; }
static inline bool in_player_tiles(int tile) { return s_pd.valid && tile >= s_pd.tile0 && tile < s_pd.tile0 + s_pd.nt; }

/* what is under a pixel (the VDP's account) as an S x S block at out: plane B's position art, else the tile's HD art, else its color */
/* ---- every object's picture (Spr_Draw) ---------------------------------------------------------------- */
struct ObjDraw { int x, y, flags, frame, lo, hi; long def; const CharOverlay *ov; };
static std::vector<ObjDraw> s_obj_new, s_obj;     /* drawn since the last rendered frame / used for this one */
static uint64_t s_obj_stamp;
static std::unordered_map<long long, CharOverlay> s_sovl;
static uint8_t s_hide_tile[2048];                  /* tiles whose object has a picture this frame */
static bool s_spr_capture = getenv("XMEN2_SPR_CAPTURE") != nullptr, s_spr_log = getenv("XMEN2_SPR_LOG") != nullptr;
static std::unordered_set<long long> s_spr_seen, s_spr_shot;
static std::string s_spr_pending;                  /* the tag of the snapshot asked for, with its obj.txt */
static ObjDraw s_spr_pending_obj;

/* a definition the game copied to RAM sits at an address that depends on what was loaded before it (another hero, the
   order things appeared: ff673e or ff6784 for the same ninja). It is known by its frames' geometry instead: the box of
   each frame's pieces (left, top, width, height, as obj_render crops it), against _spr/<dir>/geo.txt ("frame L T W H") */
static int s_obj_type = 0x18;   /* the drawing's piece format (hd_obj_draw): $20 6-byte pieces, else 8-byte */
static bool frame_geo(long def, int frame, int type, int g[4])
{
    const uint32_t fa = (uint32_t)def + 0x24u + (uint32_t)frame * 0x14u;
    const int count = m8(fa + 0x10);
    if (count <= 0 || count > 64) return false;
    const uint32_t pieces = (uint32_t)def + m16(fa + 0x12);
    int L = 1 << 30, T = 1 << 30, R = -(1 << 30), B = -(1 << 30);
    for (int i = 0; i < count; i++) {
        int x, y, attr;
        if (type == 0x20) { uint32_t a = pieces + 6u * i; x = (int8_t)m8(a); y = (int8_t)m8(a + 1); attr = (int16_t)m16(a + 2); }
        else { uint32_t a = pieces + 8u * i; x = (int16_t)m16(a); y = (int16_t)m16(a + 2); attr = (int16_t)m16(a + 4); }
        int size = attr & 0xF, w = ((size >> 2) & 3) + 1, h = (size & 3) + 1;
        L = std::min(L, x); T = std::min(T, y); R = std::max(R, x + w * 8); B = std::max(B, y + h * 8);
    }
    g[0] = L; g[1] = T; g[2] = R - L; g[3] = B - T;
    return g[2] > 0 && g[3] > 0 && g[2] <= 512 && g[3] <= 512;
}
struct GeoDir { std::string dir; std::unordered_map<int, std::array<int, 4>> fr; };
static std::vector<GeoDir> s_geo;
static bool s_geo_loaded;
static std::unordered_map<uint64_t, std::string> s_geo_pick;   /* the frames' geometry -> the set chosen */
static std::string spr_dir_of(long def, uint64_t *base)
{
    char hex[16]; snprintf(hex, sizeof hex, "%06lx", def);
    *base = (uint64_t)def;
    if (def < 0xFF0000) return hex;
    if (!s_geo_loaded) {
        s_geo_loaded = true;
        std::error_code ec;
        for (const auto &e : fs::directory_iterator(s_dir + "/_spr", ec)) {
            FILE *f = fopen((e.path().string() + "/geo.txt").c_str(), "r");
            if (!f) continue;
            GeoDir gd; gd.dir = e.path().filename().string();
            int fr, a, b2, c, d;
            while (fscanf(f, "%d %d %d %d %d", &fr, &a, &b2, &c, &d) == 5) gd.fr[fr] = { a, b2, c, d };
            fclose(f);
            s_geo.push_back(std::move(gd));
        }
    }
    int g[8][4]; bool ok[8];
    uint64_t h = 0xCBF29CE484222325ull;
    for (int f = 0; f < 8; f++) {
        ok[f] = frame_geo(def, f, s_obj_type, g[f]);
        for (int k = 0; k < 4; k++) h = (h ^ (uint64_t)(ok[f] ? g[f][k] + 1000 : 0)) * 0x100000001B3ull;
    }
    *base = h;
    auto pk = s_geo_pick.find(h);
    if (pk != s_geo_pick.end()) return pk->second.empty() ? std::string(hex) : pk->second;
    /* the set whose recorded frames all match (most matches wins); the address's own folder when it matches too */
    std::string best; int best_n = 0;
    for (const GeoDir &gd : s_geo) {
        int n = 0; bool bad = false;
        for (int f = 0; f < 8 && !bad; f++) {
            auto it = gd.fr.find(f);
            if (it == gd.fr.end()) continue;
            if (!ok[f] || it->second[0] != g[f][0] || it->second[1] != g[f][1] || it->second[2] != g[f][2] || it->second[3] != g[f][3]) bad = true;
            else n++;
        }
        if (!bad && (n > best_n || (n == best_n && n > 0 && gd.dir == hex))) { best = gd.dir; best_n = n; }
    }
    if (best.empty()) {   /* nothing matches: another object at this address (its folder's geometry differs), no picture */
        std::error_code ec;
        if (fs::exists(s_dir + "/_spr/" + hex + "/geo.txt", ec)) best = "_none_";
    }
    s_geo_pick[h] = best;
    if (getenv("XMEN2_SPR_LOG") && best != hex) fprintf(stderr, "[spr] RAM set %s drawn with %s's pictures (%d frames match)\n", hex, best.empty() ? "no" : best.c_str(), best_n);
    return best.empty() ? std::string(hex) : best;
}

static const CharOverlay *spr_overlay(long def, int frame)
{
    if (g_opt.hd_textures <= 0 || !hd_enabled()) return nullptr;
    uint64_t sbase;
    const std::string dir = spr_dir_of(def, &sbase);
    long long key = (long long)((sbase * 0x9E3779B97F4A7C15ull) ^ (uint64_t)(frame & 255));
    auto it = s_sovl.find(key);
    if (it != s_sovl.end()) return it->second.ok ? &it->second : nullptr;
    CharOverlay &o = s_sovl[key];
    char name[96];
    snprintf(name, sizeof name, "/_spr/%s/f%03d", dir.c_str(), frame);
    std::string base = s_dir + name;
    FILE *f = fopen((base + ".txt").c_str(), "r");
    int scale = 0, aiu = 0, aiv = 0;
    bool got = f && fscanf(f, "%d %d %d", &scale, &aiu, &aiv) == 3;
    if (f) fclose(f);
    std::vector<uint32_t> img; int w = 0, h = 0;
    if (!got || scale < 1 || !read_rgba(base + ".png", w, h, img)) return nullptr;
    const int S = hd_scale();
    if (scale == S) { o.w = w; o.h = h; o.aiu = aiu; o.aiv = aiv; o.px = std::move(img); }
    else {
        o.w = std::max(1, w * S / scale); o.h = std::max(1, h * S / scale); o.aiu = aiu * S / scale; o.aiv = aiv * S / scale;
        o.px.resize((size_t)o.w * o.h);
        for (int y = 0; y < o.h; y++) for (int x = 0; x < o.w; x++) o.px[(size_t)y * o.w + x] = img[(size_t)(y * scale / S) * w + x * scale / S];
    }
    o.ok = true;
    return &o;
}


/* draw one frame of an object from its pieces (68000 addresses: ROM or RAM definition) and the VRAM, unflipped */
static void obj_render(long def, int frame, int type, int flags, int tile0)
{
    static const char *dir = getenv("XMEN2_SPR_RENDER");
    if (!dir) return;
    static std::unordered_set<long long> done;
    static std::unordered_map<long long, uint64_t> last;   /* the game frame it was last drawn in */
    long long key = ((long long)def << 8) | (frame & 255);
    if (done.count(key)) return;
    const uint64_t now = machine_frame_no();
    auto lit = last.find(key);
    bool steady = lit != last.end() && lit->second + 1 == now;   /* drawn last frame too: its tiles are in VRAM now */
    last[key] = now;
    if (!steady) return;
    const uint8_t *vram = g_machine.vdp.vram;
    if (!vram) return;
    const uint32_t fa = (uint32_t)def + 0x24u + (uint32_t)frame * 0x14u;
    const int count = m8(fa + 0x10);
    const uint32_t pieces = (uint32_t)def + m16(fa + 0x12);
    struct Piece { int x, y, w, h, tile; bool hf, vf; };
    std::vector<Piece> ps;
    int t = tile0;
    for (int i = 0; i < count; i++) {
        Piece pc{};
        int attr, size;
        if (type == 0x20) {
            uint32_t a = pieces + 6u * i;
            pc.x = (int8_t)m8(a); pc.y = (int8_t)m8(a + 1); attr = (int16_t)m16(a + 2);
            if (attr & 0x4000) return;                 /* tiles not uploaded yet */
            pc.tile = m16(a + 4) & 0x7FF;
        } else {
            uint32_t a = pieces + 8u * i;
            pc.x = (int16_t)m16(a); pc.y = (int16_t)m16(a + 2); attr = (int16_t)m16(a + 4);
            pc.tile = t & 0x7FF;
        }
        size = attr & 0xF;
        pc.w = ((size >> 2) & 3) + 1; pc.h = (size & 3) + 1;
        pc.hf = (attr & 0x800) != 0; pc.vf = (attr & 0x1000) != 0;
        if (type != 0x20) t += pc.w * pc.h;
        ps.push_back(pc);
    }
    if (ps.empty()) return;
    int L = 1 << 30, T = 1 << 30, R = -(1 << 30), B = -(1 << 30);
    for (const Piece &pc : ps) { L = std::min(L, pc.x); T = std::min(T, pc.y); R = std::max(R, pc.x + pc.w * 8); B = std::max(B, pc.y + pc.h * 8); }
    const int W = R - L, H = B - T;
    if (W <= 0 || H <= 0 || W > 512 || H > 512) return;
    std::vector<uint32_t> img((size_t)W * H, 0);
    const uint32_t *pal = s_cram_copy + (flags & 3) * 16;
    for (size_t i = ps.size(); i-- > 0;) {             /* the first piece is in front: drawn last */
        const Piece &pc = ps[i];
        for (int cx = 0; cx < pc.w; cx++)
            for (int cy = 0; cy < pc.h; cy++) {
                int tc = pc.hf ? pc.w - 1 - cx : cx, tr = pc.vf ? pc.h - 1 - cy : cy;
                const uint8_t *tl = vram + ((pc.tile + tc * pc.h + tr) & 0x7FF) * 32;
                for (int py = 0; py < 8; py++)
                    for (int px = 0; px < 8; px++) {
                        int sx = pc.hf ? 7 - px : px, sy = pc.vf ? 7 - py : py;
                        uint8_t b = tl[sy * 4 + (sx >> 1)];
                        int nib = (sx & 1) ? (b & 15) : (b >> 4);
                        if (!nib) continue;
                        int X = pc.x + cx * 8 + px - L, Y = pc.y + cy * 8 + py - T;
                        img[(size_t)Y * W + X] = pal[nib] | 0xFF000000u;
                    }
            }
    }
    {   /* a palette flash or fade (mostly black or one flat color): try again another time */
        size_t on = 0, dark = 0;
        std::unordered_set<uint32_t> cols;
        for (uint32_t c : img) if (c >> 24) { on++; if (((c >> 16) & 255) + ((c >> 8) & 255) + (c & 255) < 40) dark++; if (cols.size() < 8) cols.insert(c); }
        if (!on || dark * 10 > on * 6 || cols.size() < 3) return;
    }
    done.insert(key);
    char sub[128];
    snprintf(sub, sizeof sub, "/%06lx/%03d", def, frame);
    std::string out = std::string(dir) + sub;
    std::error_code ec; fs::create_directories(out, ec);
    write_png(out + "/crop.png", img.data(), W, H, W);
    if (FILE *f = fopen((out + "/meta.json").c_str(), "w")) {
        fprintf(f, "{\"def_\": \"%06lx\", \"frame\": %d, \"L\": %d, \"T\": %d, \"src\": \"render\", \"px\": %d}", def, frame, L, T, W * H);
        fclose(f);
    }
}
extern "C" void hd_obj_draw(int x, int y, int flags, long def, int frame, int type, int tile_lo, int tile_hi)
{
    if (!hd_enabled()) return;
    {   /* XMEN2_DEF_DUMP=hexaddr:path: the 8 KB at that object definition once (a RAM copy: find its ROM source) */
        static const char *dd = getenv("XMEN2_DEF_DUMP");
        static bool dumped = false;
        if (dd && !dumped && strtol(dd, nullptr, 16) == def) {
            const char *path = strchr(dd, ':');
            if (path) if (FILE *f = fopen(path + 1, "wb")) {
                for (uint32_t i = 0; i < 8192; i++) { uint8_t b = m8((uint32_t)def + i); fwrite(&b, 1, 1, f); }
                fclose(f); dumped = true;
            }
        }
    }
    obj_render(def, frame, type, flags, tile_lo);
    s_obj_type = type;
    ObjDraw d{ x, y, flags, frame, tile_lo, tile_hi, def, spr_overlay(def, frame) };
    s_obj_new.push_back(d);
    long long key = ((long long)def << 8) | (frame & 255);
    if (s_spr_log && s_spr_seen.insert(key).second)
        fprintf(stderr, "[spr] f%llu def=%06lx type=%x frame=%d tiles=%d..%d at %d,%d flags=%x pic=%d\n", (unsigned long long)machine_frame_no(),
                def, type, frame, tile_lo, tile_hi, x, y, flags & 255, d.ov ? 1 : 0);
    static const bool cap_missing = getenv("XMEN2_SPR_CAPTURE_MISSING") != nullptr;   /* only the objects with no HD picture */
    if (s_spr_capture && (!cap_missing || !d.ov) && s_spr_pending.empty() && !s_spr_shot.count(key) && !s_snap_req) {
        /* wholly on screen: the frame's box (ROM or RAM definition) inside 320 x 224 */
        uint32_t fa = (uint32_t)def + 0x24u + (uint32_t)frame * 0x14u;
        int l = (int8_t)m8(fa), t = (int8_t)m8(fa + 1), r = (int8_t)m8(fa + 2), b = (int8_t)m8(fa + 3);
        if ((flags & 0x10)) { int l2 = -r, r2 = -l; l = l2; r = r2; }
        if (x + l >= 2 && x + r <= 318 && y + t >= 2 && y + b <= 222) {
            s_spr_shot.insert(key);
            char tagname[64]; snprintf(tagname, sizeof tagname, "spr_%06lx_f%03d", def, frame);
            s_spr_pending = tagname; s_spr_pending_obj = d;
            s_snap_req = true;
        }
    }
}

static inline bool hidden_spr_tile(int tile) { return (tile >= 0 && tile < 2048 && s_hide_tile[tile]) || in_player_tiles(tile); }

static void objects_begin(void)
{
    if (!s_obj_new.empty()) { s_obj.swap(s_obj_new); s_obj_new.clear(); s_obj_stamp = machine_frame_no(); }
    else if (machine_frame_no() > s_obj_stamp + 12) s_obj.clear();
    memset(s_hide_tile, 0, sizeof s_hide_tile);
    /* the rows drawn may be the previous pose's (the table read at a frame's end is the next one's): an object's tiles
       of its last pose are hidden too, or its pieces past the new pose's show in 1x around the picture (Magneto's cape) */
    static std::vector<std::pair<long, std::pair<int, int>>> prev;
    std::vector<std::pair<long, std::pair<int, int>>> cur;
    for (const ObjDraw &d : s_obj)
        if (d.ov && s_pose_bank < 0) {
            for (int t = std::max(0, d.lo); t <= std::min(2047, d.hi); t++) s_hide_tile[t] = 1;
            for (const auto &pv : prev)
                if (pv.first == d.def)
                    for (int t = std::max(0, pv.second.first); t <= std::min(2047, pv.second.second); t++) s_hide_tile[t] = 1;
            cur.push_back({ d.def, { d.lo, d.hi } });
        }
    prev.swap(cur);
}

/* a plane pixel drawn in front of the player (priority) */
static inline bool front_px(uint32_t tg)
{
    int layer = tg ? (int)GVDP_TAG_LAYER(tg) : 0;
    bool hi = (tg >> 23) & 1u;
    return (layer == 1 && hi) || (layer == 2 && hi && !s_snow_on);
}

/* what is under a player pixel as an S x S block at out. In a hole of a front plane's checker (the game's fake
   transparency: snow, grates) that plane's own art, so the HD front stays whole; else the VDP's account of what is under */
static void under_block(int row, int x, int n, const uint32_t *tags, uint32_t *out, int pitch, int S, const uint32_t *cram, const uint32_t *ph, bool use_pack)
{
    uint32_t ut = s_under_tag[x], ubase = cram[s_under_idx[x]] | 0xFF000000u;
    int layer = (int)GVDP_TAG_LAYER(ut);
    /* a high player 1 (seen over a high plane) has no plane in front of him: no checker hole either (the Space stage's
       high wall around Magneto showed plane B's dark sky in a 1x outline) */
    bool dither = !(in_player_tiles((int)GVDP_TAG_TILE(tags[x])) && player_hi()) &&
                  ((x > 0 && front_px(tags[x - 1])) || (x + 1 < n && front_px(tags[x + 1])));
    if (dither) {
        if (position_pixel(row, x, n, ubase, 0, out, pitch, S, true)) return;
        uint32_t nb = (x > 0 && front_px(tags[x - 1])) ? tags[x - 1] : tags[x + 1];   /* no position art: the neighbor's tile color */
        (void)nb;
    }
    if (layer == 1 || (layer == 2 && s_snow_on)) {
        if (position_pixel(row, x, n, ubase, ut, out, pitch, S, true)) return;
    } else if (layer == 2) {   /* plane A under a hidden sprite (the Sentinels' panels): plane A's own HD art, else a 1x halo */
        if (position_pixel(row, x, n, ubase, ut, out, pitch, S, false)) return;
    }
    const uint32_t *uhd = nullptr;
    if (use_pack && layer >= 1 && layer <= 2) {
        int t = (int)GVDP_TAG_TILE(ut), pl = (int)GVDP_TAG_PAL(ut);
        const Baked *b = resolve(tile_key(t), t, cram + pl * 16, ph[pl]);
        if (!b->none) uhd = b->px.data();
    }
    put_px(out, pitch, S, ubase, layer ? ut : 0, uhd);
}

/* the picture over one 1x row of the HD frame (S sub-rows). How much of the player shows at a column is the share of
   uncovered pixels around it (4 columns, this row and the last): a solid occluder hides him, the game's checker of a
   front plane shows him at half strength, the edges are soft */
static void overlay_row_at(const CharOverlay *o, int ox, int oy, int oflags, int row, int n, const uint32_t *tags, uint32_t *dst, int pitch, int S, bool hi_open = false);
static inline bool hidden_spr_tile(int tile);
/* how much of an object shows at each column of a row: the share of uncovered pixels around it (4 columns, this row and the
   last); a solid occluder hides it, the game's checker shows it at half, the edges are soft */
static void cov_row(int row, int n, uint16_t *cov, bool hi_open)
{
    uint8_t cur[FB_W + 4], prev[FB_W + 4];
    auto open_px = [hi_open](uint32_t tg) {
        int layer = tg ? (int)GVDP_TAG_LAYER(tg) : 0;
        bool hi = ((tg >> 23) & 1u) && !hi_open;   /* a high sprite (player 1 seen over a high plane): no plane covers it */
        return (uint8_t)(layer == 0 || (layer == 1 && (!hi || (!s_snow_on && s_dither_col[GVDP_TAG_TILE(tg) & 2047] >= 0))) || (layer == 2 && (s_snow_on || !hi)) || (layer == 3 && hidden_spr_tile((int)GVDP_TAG_TILE(tg))));   /* a checkered plane B over him (fluid): he shows, tinted later */
    };
    /* the blizzard's flake (plane A) over a front plane B pixel (a pillar in front of him): covered, as the pillar is */
    auto open_at = [&](const RowStore &rs, int c) {
        const uint32_t tg = rs.tags[c];
        if (s_snow_on && tg && GVDP_TAG_LAYER(tg) == 2 && rs.has_under && rs.utag) {
            const uint32_t ut = rs.utag[c];
            if (ut && GVDP_TAG_LAYER(ut) == 1 && ((ut >> 23) & 1u)) return (uint8_t)0;
        }
        return open_px(tg);
    };
    for (int c = 0; c < n; c++) cur[c] = open_at(s_rows[row], c);
    const bool has_prev = row > 0 && s_rows[row - 1].used;
    if (has_prev) { for (int c = 0; c < n; c++) prev[c] = open_at(s_rows[row - 1], c); }
    for (int c = 0; c < n; c++) {
        int sum = 0, cnt = 0;
        for (int d = -1; d <= 2; d++) {
            int k = c + d;
            if (k < 0 || k >= n) continue;
            sum += cur[k]; cnt++;
            if (has_prev) { sum += prev[k]; cnt++; }
        }
        int cv = sum * 255 / cnt;
        if (cur[c] && cv < 128) cv = 128;        /* a hole of a checker: half, never less */
        if (!cur[c] && cv > 160) cv = 160;       /* covered: at most a hint of the object */
        cov[c] = (uint16_t)cv;
    }
}
static void overlay_row(int row, int n, const uint32_t *tags, uint32_t *dst, int pitch, int S)
{
    overlay_row_at(s_pd.ov, s_pd.x - s_wsdx, s_pd.y, s_pd.flags, row, n, tags, dst, pitch, S, player_hi());   /* the wide view's render camera shift */
}
static void overlay_row_at(const CharOverlay *o, int ox, int oy, int oflags, int row, int n, const uint32_t *tags, uint32_t *dst, int pitch, int S, bool hi_open)
{
    const int sw = s_rowv ? s_rowv->sw : gvdp_screen_width(&g_machine.vdp), margin = (n - sw) / 2;
    const bool hflip = (oflags & 0x10) != 0, vflip = (oflags & 0x08) != 0;
    const int axS = ox * S, ayS = oy * S;
    {   /* nothing of the picture on this row: done */
        int v0 = vflip ? o->aiv - 1 - (row * S + S - 1 - ayS) : o->aiv + (row * S - ayS);
        int v1 = vflip ? o->aiv - 1 - (row * S - ayS) : o->aiv + (row * S + S - 1 - ayS);
        if (v1 < 0 || v0 >= o->h) return;
    }
    uint16_t cov[FB_W], covp[FB_W];
    cov_row(row, n, cov, hi_open);
    if (row > 0 && s_rows[row - 1].used) cov_row(row - 1, n, covp, hi_open); else memcpy(covp, cov, sizeof(uint16_t) * (size_t)n);
    for (int by = 0; by < S; by++) {
        int Y = row * S + by, v = vflip ? o->aiv - 1 - (Y - ayS) : o->aiv + (Y - ayS);
        if (v < 0 || v >= o->h) continue;
        uint32_t *d = dst + (size_t)by * pitch;
        const uint32_t *src = &o->px[(size_t)v * o->w];
        for (int u = 0; u < o->w; u++) {
            uint32_t c = src[u];
            uint32_t a = c >> 24;
            if (!a) continue;
            int X = hflip ? axS - 1 - (u - o->aiu) : axS + (u - o->aiu);
            int Xb = X + margin * S;                     /* the HD column in the frame buffer */
            if (Xb < 0 || Xb >= n * S) continue;
            /* bilinear between 1x pixel centers: this row and the last, this column and the next */
            float fx = (Xb + 0.5f) / S - 0.5f, fy = (by + 0.5f) / S + 0.5f;
            int c0 = (int)fx; if (c0 < 0) c0 = 0; if (c0 > n - 2) c0 = n - 2;
            float tx = fx - c0; if (tx < 0) tx = 0; if (tx > 1) tx = 1;
            float ty = fy > 1 ? 1 : fy;
            float top = covp[c0] * (1 - tx) + covp[c0 + 1] * tx, bot = cov[c0] * (1 - tx) + cov[c0 + 1] * tx;
            int cv = (int)(top * (1 - ty) + bot * ty);
            if (cv <= 8) continue;
            a = a * (uint32_t)cv / 255;
            if (!a) continue;
            if (s_fx_on && !(oflags & 0x100)) {   /* the stage's light on the character: a tint, and a rim where the picture ends above */
                int va = vflip ? v + S : v - S;
                bool rim = va < 0 || va >= o->h || (o->px[(size_t)va * o->w + u] >> 24) < 96;
                float k = 0.22f;
                int ch[3] = { (int)((c >> 16) & 255), (int)((c >> 8) & 255), (int)(c & 255) };
                for (int i = 0; i < 3; i++) {
                    float f = ch[i] * (1 - k + k * s_fx_tint[i]) + (rim ? s_fx_rim[i] : 0.f);
                    ch[i] = f > 255 ? 255 : (int)f;
                }
                c = (c & 0xFF000000u) | (uint32_t)ch[0] << 16 | (uint32_t)ch[1] << 8 | (uint32_t)ch[2];
            }
            if (o->gain < 0.97f || o->gain > 1.03f) {
                const float gn = o->gain;
                c = (c & 0xFF000000u) | (uint32_t)std::min(255.f, ((c >> 16) & 255) * gn) << 16 | (uint32_t)std::min(255.f, ((c >> 8) & 255) * gn) << 8 | (uint32_t)std::min(255.f, (c & 255) * gn);
            }
            if (!s_ovmask.empty()) { uint8_t &m = s_ovmask[(size_t)by * (size_t)n * S + Xb]; if (a > m) m = (uint8_t)a; }
            uint32_t &q = d[Xb];
            if (a >= 255) { q = c | 0xFF000000u; continue; }
            uint32_t r = (((c >> 16) & 255) * a + ((q >> 16) & 255) * (255 - a)) / 255;
            uint32_t g = (((c >> 8) & 255) * a + ((q >> 8) & 255) * (255 - a)) / 255;
            uint32_t b = ((c & 255) * a + (q & 255) * (255 - a)) / 255;
            q = 0xFF000000u | r << 16 | g << 8 | b;
        }
    }
}

static void hd_row_work(int row)
{
    RowStore &rs = s_rows[row];
    const uint32_t *argb1x = rs.argb, *tags = rs.tags, *cram = rs.cram;
    const int n = rs.n;
    s_under_idx = rs.has_under ? rs.uidx : nullptr; s_under_tag = rs.utag; s_rowv = &rs.v;
    const int S = hd_scale(), pitch = FB_W * S;
    uint32_t *dst = s_t[s_cur].hd.data() + (size_t)row * S * pitch;
    uint32_t ph[4];
    for (int i = 0; i < 4; i++) ph[i] = pal_hash(cram + i * 16);
    int last_tile = -1, last_pal = -1;
    int cer_tile = -1, cer_pal = -1; bool cer_text = false;   /* Cerebro: is this plane A tile the game's text */
    const Baked *last = nullptr;
    const bool use_pack = g_opt.hd_textures > 0;
    if (s_snow_on) s_ovmask.assign((size_t)n * S * S, 0); else s_ovmask.clear();
    for (int x = 0; x < n; x++) {
        uint32_t base = argb1x[x] | 0xFF000000u, tag = tags[x];
        const uint32_t *hd = nullptr;
        uint32_t *out = dst + (size_t)x * S;
        if (s_select_black && GVDP_TAG_LAYER(tag) != 3) {
            const int sw = s_rowv ? s_rowv->sw : n, sx = x - (n - sw) / 2;
            if (sx >= 34 && sx < 290 && row >= 20 && row < 184) {
                const int r = (base >> 16) & 255, g = (base >> 8) & 255, b = base & 255;
                const bool text = GVDP_TAG_LAYER(tag) == 2 && ((g > r + 60 && g > b + 60) || (r > g + 70 && r > b + 50));
                put_px(out, pitch, S, text ? base : 0xFF000000u, 0, nullptr);
                continue;
            }
        }
        if (tag) {
            int tile = (int)GVDP_TAG_TILE(tag), pal = (int)GVDP_TAG_PAL(tag);
            if (tile != last_tile || pal != last_pal) {
                last_tile = tile; last_pal = pal;
                last = nullptr;
                if (use_pack) {
                    const Baked *b = resolve(tile_key(tile), tile, cram + pal * 16, ph[pal]);
                    last = b->none ? nullptr : b;
                }
            }
            if (last) hd = last->px.data();
        }
        /* the backdrop color where no plane draws (holes in the map): the stage's position art lies there too */
        if (!tag && pos_b_active()) {
            s_cer_force = s_cerebro_scene;
            bool ok = position_pixel(row, x, n, base, 0, out, pitch, S, true);
            s_cer_force = false;
            if (ok) continue;
        }
        /* a sprite tile the pack hides (_hide_tiles.txt: decoration the HD art already draws) or player 1 under his picture:
           what lies under it */
        if (s_under_idx && GVDP_TAG_LAYER(tag) == 3 &&
            ((s_pd.ov && in_player_tiles((int)GVDP_TAG_TILE(tag))) || s_hide_tile[GVDP_TAG_TILE(tag) & 2047])) {
            if (s_under_tag && in_player_tiles((int)GVDP_TAG_TILE(tag))) {
                uint32_t ut = s_under_tag[x]; int ul = ut ? (int)GVDP_TAG_LAYER(ut) : 0;
                if ((ul == 1 || ul == 2) && ((ut >> 23) & 1u)) s_pd_hi_seen.store(machine_frame_no(), std::memory_order_relaxed);
            }
            under_block(row, x, n, tags, out, pitch, S, cram, ph, use_pack);   /* the picture goes over it (overlay_row) */
            continue;
        }
        if ((s_snow_on || s_pose_bank >= 0) && GVDP_TAG_LAYER(tag) == 2 && s_under_idx) {
            /* the game's own flake: show what it covers (a sprite's HD art, else plane B's art) */
            uint32_t ut = s_under_tag[x], ubase = cram[s_under_idx[x]] | 0xFF000000u;
            if (!s_snow_on && GVDP_TAG_LAYER(ut) != 3) goto plain;   /* sweeping without the blizzard: leave the flake */
            if (GVDP_TAG_LAYER(ut) == 3 && ((s_pd.ov && in_player_tiles((int)GVDP_TAG_TILE(ut))) || s_hide_tile[GVDP_TAG_TILE(ut) & 2047])) {   /* a flake over an object with a picture: the picture draws it */
                if (position_pixel(row, x, n, ubase, 0, out, pitch, S, true)) continue;
                put_px(out, pitch, S, ubase, 0, nullptr);
                continue;
            }
            if (GVDP_TAG_LAYER(ut) == 3) {
                const uint32_t *uhd = nullptr;
                if (use_pack) {
                    int ut_tile = (int)GVDP_TAG_TILE(ut), ut_pal = (int)GVDP_TAG_PAL(ut);
                    const Baked *b = resolve(tile_key(ut_tile), ut_tile, cram + ut_pal * 16, ph[ut_pal]);
                    if (!b->none) uhd = b->px.data();
                }
                put_px(out, pitch, S, ubase, ut, uhd);
                continue;
            }
            if (position_pixel(row, x, n, ubase, ut, out, pitch, S, true)) continue;
            {   /* no position art there: the plane's own tile picture, as its neighbours have */
                const uint32_t *uhd = nullptr;
                int ul = (int)GVDP_TAG_LAYER(ut);
                if (use_pack && ul >= 1 && ul <= 2) {
                    int t2 = (int)GVDP_TAG_TILE(ut), p2 = (int)GVDP_TAG_PAL(ut);
                    const Baked *b2 = resolve(tile_key(t2), t2, cram + p2 * 16, ph[p2]);
                    if (!b2->none) uhd = b2->px.data();
                }
                put_px(out, pitch, S, ubase, uhd ? ut : 0, uhd);
            }
            continue;
        }
        plain:
        if (s_cerebro_scene && GVDP_TAG_LAYER(tag) == 2) {   /* Cerebro: the face's pieces in the front plane, from the face's art */
            if (position_pixel(row, x, n, base, tag, out, pitch, S)) continue;   /* the frame and panels: plane A's own art */
            const int sw = s_rowv ? s_rowv->sw : n, sx = x - (n - sw) / 2;
            const int tt = (int)GVDP_TAG_TILE(tag), tp = (int)GVDP_TAG_PAL(tag);
            if (tt != cer_tile || tp != cer_pal) {   /* a tile of the game's text (any green or red letter pixel): all of it as the game draws it */
                cer_tile = tt; cer_pal = tp; cer_text = false;
                for (int i = 0; i < 64 && s_vram && !cer_text; i++) {
                    const uint8_t by = s_vram[(tt & 2047) * 32 + i / 2];
                    const int nib = (i & 1) ? (by & 15) : (by >> 4);
                    if (!nib) continue;
                    const uint32_t c = cram[tp * 16 + nib];
                    const int r = (c >> 16) & 255, g = (c >> 8) & 255, bb = c & 255;
                    cer_text = (g > r + 60 && g > bb + 60) || (r > g + 70 && r > bb + 50);
                }
            }
            if (!cer_text && sx >= 34 && sx < 290 && row >= 20 && row < 184) {
                s_cer_force = true; s_cer_any = true;   /* every piece of the face, dark ones too */
                bool ok = position_pixel(row, x, n, base, 0, out, pitch, S, true);
                s_cer_force = false; s_cer_any = false;
                if (ok) continue;
            }
        }
        if (GVDP_TAG_LAYER(tag) == 3 && s_under_idx) {
            const int tile = (int)GVDP_TAG_TILE(tag), dc = s_dither_col[tile & 2047];
            if (dc > 0 && tile < 1900) {   /* a dithered shadow: what is under it, darkened later (soft) */
                /* the game's half transparency (shadows, flashes): what is under it, the colour blended soft later */
                uint32_t sc = base;   /* this pixel's own colour */
                under_block(row, x, n, tags, out, pitch, S, cram, ph, use_pack);
                s_shadow_m[row * FB_W + x] = 1; s_shadow_c[row * FB_W + x] = sc; s_shadow_row[row] = 1;
                continue;
            }
            if (hd) {   /* the HD tile over the scene under it: its soft edges blend with the scene */
                under_block(row, x, n, tags, out, pitch, S, cram, ph, use_pack);
                put_px_over(out, pitch, S, tag, hd);
                continue;
            }
        }
        if (GVDP_TAG_LAYER(tag) == 1 && ((tag >> 23) & 1u) && s_dither_col[GVDP_TAG_TILE(tag) & 2047] >= 0) {
            /* plane B's high-priority checkerboard over plane A (the Savage Land's rising fluid): the game's half transparency.
               Plane A's HD art under it, the checker's colour laid soft over it later (shadow_frame), not a 1x checker */
            s_beneath_fg = true;
            const bool ok = position_pixel(row, x, n, base, 0, out, pitch, S, true);
            s_beneath_fg = false;
            if (ok) { s_shadow_m[row * FB_W + x] = 1; s_shadow_c[row * FB_W + x] = base; s_shadow_row[row] = 1; continue; }
        }
        if (!position_pixel(row, x, n, base, tag, out, pitch, S))
            put_px(out, pitch, S, base, tag, hd);
    }
    for (size_t i = s_obj.size(); i-- > 0;)   /* the first drawn is in front: drawn last */
        if (s_obj[i].ov && s_pose_bank < 0) overlay_row_at(s_obj[i].ov, s_obj[i].x - s_wsdx, s_obj[i].y, s_obj[i].flags, row, n, tags, dst, pitch, S);
    for (size_t i = s_hw.size(); i-- > 0;)   /* hardware sprites with a picture: the first in the table is in front */
        overlay_row_at(s_hw[i].ov, s_hw[i].x, s_hw[i].y, s_hw[i].flags, row, n, tags, dst, pitch, S);
    if (s_pd.ov && (s_p1_px_prev > 0 || s_pd.stamp + 1 >= machine_frame_no())) overlay_row(row, n, tags, dst, pitch, S);
    if (!s_beams.empty()) beam_row(row, n, dst, pitch, S);
    if (s_fx_on) fx_row_source(row, n, tags, dst, pitch, S);
    if (s_snow_on) snow_blend_row(row, n, tags, dst, pitch, S);
}

/* ---- the rows: stored by hd_row, drawn in parallel by hd_frame_end -------------------------------------- */
static int hd_threads(void)
{
    static int n = 0;
    if (!n) {
        const char *e = getenv("XMEN2_HD_THREADS");
        int hw = (int)std::thread::hardware_concurrency();
        n = e && *e ? atoi(e) : std::min(8, std::max(1, hw - 1));
        if (n < 1) n = 1;
    }
    return n;
}

namespace {
struct HdPool {
    std::vector<std::thread> th;
    std::mutex m;
    std::condition_variable go, done;
    int gen = 0, busy = 0;
    std::atomic<int> next{0};
    int total = 0;
    const int *rows = nullptr;
    void (*fn)(int) = nullptr;
    void start(int n) {
        for (int i = 0; i < n; i++)
            th.emplace_back([this] {
                int seen = 0;
                for (;;) {
                    {
                        std::unique_lock<std::mutex> l(m);
                        go.wait(l, [&] { return gen != seen; });
                        seen = gen;
                    }
                    work();
                    std::lock_guard<std::mutex> l(m);
                    if (--busy == 0) done.notify_one();
                }
            });
    }
    void work() {
        for (int k; (k = next.fetch_add(1)) < total;) fn(rows[k]);
    }
    void run(const int *r, int n, void (*f)(int) = hd_row_work) {
        if (th.empty()) start(hd_threads() - 1);
        {
            std::lock_guard<std::mutex> l(m);
            rows = r; total = n; fn = f; next = 0; busy = (int)th.size(); gen++;
        }
        go.notify_all();
        work();                                     /* this thread helps */
        std::unique_lock<std::mutex> l(m);
        done.wait(l, [&] { return busy == 0; });
    }
};
}
static HdPool s_pool;

static void rows_draw(void)
{
    static std::vector<int> list;
    list.clear();
    for (int r = 0; r < (int)s_rows.size(); r++) if (s_rows[r].used) list.push_back(r);
    if (list.empty()) return;
    if (hd_threads() <= 1) for (int r : list) hd_row_work(r);
    else s_pool.run(list.data(), (int)list.size());
    for (int r : list) s_rows[r].used = false;
}

void hd_row(int row, const uint32_t *argb1x, const uint32_t *tags, int n, const uint32_t *cram)
{
    if (!s_in_frame || row < 0 || row >= FB_H) return;
    if (n > FB_W) n = FB_W;
    if (s_rows.empty()) s_rows.resize(FB_H);
    RowStore &rs = s_rows[row];
    rs.used = true; rs.n = n;
    memcpy(rs.argb, argb1x, (size_t)n * 4);
    memcpy(rs.tags, tags, (size_t)n * 4);
    rs.has_under = s_vdp_under_idx != nullptr;
    if (rs.has_under) { memcpy(rs.uidx, s_vdp_under_idx, (size_t)n); memcpy(rs.utag, s_vdp_under_tag, (size_t)n * 4); }
    else memset(rs.utag, 0, (size_t)n * 4);
    memcpy(rs.cram, cram, sizeof rs.cram);
    {   /* the VDP state this row is drawn with */
        const GVDP *v = &g_machine.vdp;
        memcpy(rs.v.reg, v->reg, sizeof rs.v.reg);
        for (int i = 0; i < 40; i++) rs.v.vsram[i] = (uint16_t)v->vsram[i];
        rs.v.sw = gvdp_screen_width(v);
        int hmode = v->reg[11] & 3, hi = hmode == 0 ? 0 : hmode == 2 ? row & ~7 : row;
        for (int pl = 0; pl < 2; pl++) {
            uint16_t ha = (uint16_t)(((v->reg[13] & 63) << 10) + hi * 4 + (pl ? 2 : 0));
            rs.v.hs[pl] = ((v->vram[ha] << 8) | v->vram[(uint16_t)(ha + 1)]) & 1023;
        }
    }
    /* sequential: the tile cache (the workers only read it), dumps, counters */
    uint32_t ph[4];
    for (int i = 0; i < 4; i++) ph[i] = pal_hash(cram + i * 16);
    const bool use_pack = g_opt.hd_textures > 0;
    int last_tile = -1, last_pal = -1;
    auto warm = [&](uint32_t t) {
        int tile = (int)GVDP_TAG_TILE(t), pal = (int)GVDP_TAG_PAL(t);
        if (tile == last_tile && pal == last_pal) return (const Baked *)nullptr;
        last_tile = tile; last_pal = pal;
        if (s_dump) dump_tile(tile, pal, ph[pal], cram + pal * 16);
        return use_pack ? resolve(tile_key(tile), tile, cram + pal * 16, ph[pal]) : (const Baked *)nullptr;
    };
    for (int x = 0; x < n; x++) {
        uint32_t tag = tags[x];
        if (tag) {
            const Baked *b = warm(tag);
            int tile = (int)GVDP_TAG_TILE(tag);
            if (GVDP_TAG_LAYER(tag) == 3 && in_player_tiles(tile)) {
                if (s_pd.ov) s_p1_px_cur++;
                if (s_miss_on) { s_p1_tiles_seen.insert(tile); if (b && b->none) s_miss_tiles.insert(tile); }
            }
        }
    }
    if (rs.has_under) { last_tile = -1; for (int x = 0; x < n; x++) if (rs.utag[x]) warm(rs.utag[x]); }
    if (s_snap_on) {
        memcpy(&s_snap_tags[(size_t)row * FB_W], tags, (size_t)n * 4);
        if (s_pose_bank >= 0 && rs.has_under)   /* pose sweep: the sprite under a flake keeps its tag */
            for (int x = 0; x < n; x++)
                if (GVDP_TAG_LAYER(tags[x]) == 2 && GVDP_TAG_LAYER(rs.utag[x]) == 3) s_snap_tags[(size_t)row * FB_W + x] = rs.utag[x];
        memcpy(&s_snap_px[(size_t)row * FB_W], argb1x, (size_t)n * 4);
    }
}

/* the files tools/hdtex.py slice reads: frame.png (to paint over), frame_orig.png (to compare it with),
   tags.bin (XHT1, w, h, scale, then w*h u32 tags, row by row), tiles.tsv (tile number, key), cram.txt, meta.txt */
static void write_snap_dir(const std::string &dir, int w, int h, int S, const uint32_t *hd, int hd_stride,
                           const uint32_t *tags, int tag_stride)
{
    std::error_code ec;
    fs::create_directories(dir, ec);
    write_png(dir + "/frame.png", hd, w * S, h * S, hd_stride);
    write_png(dir + "/frame_orig.png", hd, w * S, h * S, hd_stride);
    if (FILE *f = fopen((dir + "/tags.bin").c_str(), "wb")) {
        uint32_t hdr[4] = { 0x31544858u, (uint32_t)w, (uint32_t)h, (uint32_t)S };
        fwrite(hdr, 4, 4, f);
        for (int y = 0; y < h; y++) fwrite(&tags[(size_t)y * tag_stride], 4, (size_t)w, f);
        fclose(f);
    }
    if (FILE *f = fopen((dir + "/tiles.tsv").c_str(), "w")) {   /* tile number, key, as drawn */
        std::unordered_set<int> done;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                uint32_t t = tags[(size_t)y * tag_stride + x];
                if (!t) continue;
                int tile = (int)GVDP_TAG_TILE(t);
                if (!done.insert(tile).second) continue;
                fprintf(f, "%d\t%016llx\n", tile, (unsigned long long)tile_key(tile));
            }
        fclose(f);
    }
    if (FILE *f = fopen((dir + "/cram.txt").c_str(), "w")) {   /* the 64 colors, line by line */
        for (int i = 0; i < 64; i++) fprintf(f, "%06x%c", s_cram_copy[i] & 0xFFFFFFu, (i & 15) == 15 ? '\n' : ' ');
        fclose(f);
    }
    if (FILE *f = fopen((dir + "/meta.txt").c_str(), "w")) {
        fprintf(f, "width %d\nheight %d\nscale %d\n", w, h, S);
        fclose(f);
    }
}

/* ---- pose sweep: XMEN2_POSE_SWEEP=start,hold forces every Wolverine animation frame in turn ---------
   Player 1's sprite is made to show bank 0 frames 0..62 (Art_EvilWolverineSpr) then bank 1 frames 0..15
   (Art_PlayerSpr3), `hold` frames each from runner frame `start`, and a snapshot is taken at the end of
   each: _snap/pose_b<bank>_f<frame>_NNNN. Presentation/debug only; the game's own state is untouched. */
static char s_pose_tag[48];
static int s_pose_frame = -1, s_pose_tile0 = 0, s_pose_tiles = 0;
extern "C" void hd_pose_log(long def, int frame, int tile0, int tiles)
{
    s_p1_def = def; s_p1_frame = frame; s_p1_t0 = tile0; s_p1_nt = frame_tiles(def, frame);
    static const bool on = getenv("XMEN2_POSE_LOG") != nullptr;
    if (on) fprintf(stderr, "[posel] f%llu def=%lx frame=%d tile0=%d tiles=%d\n", (unsigned long long)machine_frame_no(), def, frame, tile0, tiles);
}
extern "C" int hd_pose_force(int *bank, int *frame, int tile0, int tiles)
{
    if (s_pose_bank < 0) return 0;
    static int n = 0;
    s_pose_tile0 = tile0; s_pose_tiles = frame_tiles(s_pose_bank ? 0x1A3654 : 0x197C44, s_pose_frame);
    *bank = s_pose_bank; *frame = s_pose_frame;
    return 1;
}
static void pose_sweep_step(uint64_t frame)
{
    static int start = -2, hold = 8;
    if (start == -2) {
        const char *e = getenv("XMEN2_POSE_SWEEP");
        start = -1;
        if (e) { int a = 0, b = 8; if (sscanf(e, "%d,%d", &a, &b) >= 1) { start = a; hold = b > 3 ? b : 4; } }
    }
    if (start < 0 || !hd_enabled()) return;
    long next = (long)frame + 1 - start;       /* the frame about to be drawn */
    if (next < 0) { s_pose_bank = -1; return; }
    long p = next / hold, r = next % hold;
    if (p >= 79) { s_pose_bank = -1; s_pose_tag[0] = 0; return; }
    s_pose_bank = p < 63 ? 0 : 1;
    s_pose_frame = p < 63 ? (int)p : (int)p - 63;
    snprintf(s_pose_tag, sizeof s_pose_tag, "pose_b%d_f%02d", s_pose_bank, s_pose_frame);
    if (r == hold - 2) s_snap_req = true;       /* saved with the next frame */
}

static void snapshot_write(int w, int h)
{
    int S = hd_scale();
    std::error_code ec;
    int k = 1;
    char name[96];
    std::string dir;
    const char *tag = !s_spr_pending.empty() ? s_spr_pending.c_str() : s_pose_tag[0] ? s_pose_tag : getenv("XMEN2_HD_SNAP_TAG");   /* tools/hdsweep.py: which stage and character; pose sweep: the pose */
    do { snprintf(name, sizeof name, "/_snap/%s%s%04d", tag ? tag : "", tag ? "_" : "", k++); dir = s_dir + name; } while (fs::exists(dir, ec));
    write_snap_dir(dir, w, h, S, s_t[0].hd.data(), FB_W * S, s_snap_tags.data(), FB_W);
    if (!s_spr_pending.empty()) {   /* the object's origin, flags and tiles: tools cut it out of the frame */
        if (FILE *of = fopen((dir + "/obj.txt").c_str(), "w")) {
            const ObjDraw &d = s_spr_pending_obj;
            fprintf(of, "def %06lx\nframe %d\nox %d\noy %d\nflags %d\nlo %d\nhi %d\n", d.def, d.frame, d.x, d.y, d.flags & 255, d.lo, d.hi);
            fclose(of);
        }
        s_spr_pending.clear();
    }
    if (s_pose_tag[0]) {   /* which VRAM tiles are player 1's sprite: tools pick the Wolverine out of the sprite layer */
        FILE *pf = fopen((dir + "/pose.txt").c_str(), "w");
        if (pf) { fprintf(pf, "bank %d\nframe %d\ntile0 %d\ntiles %d\nox %d\noy %d\nflags %d\n", s_pose_bank, s_pose_frame, s_pose_tile0, s_pose_tiles, s_pd.x, s_pd.y, s_pd.flags); fclose(pf); }
    }
    fprintf(stderr, "[hd] snapshot: %s\n", dir.c_str());
    host_osd("HD SNAPSHOT SAVED");
}

/* ---- the whole level: F7 ------------------------------------------------------------------------
   The game keeps each plane's map in RAM as 32-px blocks (g_FgBlockMap / g_BgBlockMap, W x H cells of
   a block number + flips), each block 4 x 4 tile words (g_FgBlockDefs / g_BgBlockDefs), and has the
   level's tiles in VRAM (Level_LoadMaps). Map_PutColBlockA/B turn a cell into the plane's name table
   words; this does the same for every cell, so the level can be had as one picture without playing it:
   _level/<scene>_<map hash>_planeA and _planeB, each in the snapshot's format. */
static uint8_t m8(uint32_t a)
{
    a &= 0xFFFFFFu;
    if (a < 0x400000u) return g_rom[a];
    if (a >= 0xFF0000u) return xm_ram_peek8(a & 0xFFFFu);
    return 0;
}
static uint16_t m16(uint32_t a) { return (uint16_t)(m8(a) << 8 | m8(a + 1)); }
static uint32_t m32(uint32_t a) { return (uint32_t)m16(a) << 16 | m16(a + 2); }

static std::string scene_name(void)
{
    int idx = (int16_t)m16(0xFFCC64);
    uint32_t p = idx >= 0 && idx < 52 ? m32(0xFFF3AEu + 8u * (uint32_t)idx) & 0xFFFFFFu : 0;
    std::string s;
    if (p && p < 0x400000u)
        while (p < 0x400000u && g_rom[p] && s.size() < 40) {
            char c = (char)g_rom[p++];
            s += (c == ' ' || c == '/' || c == '\\') ? '_' : c;
        }
    return s.empty() ? "boot" : s;
}

/* World-position art: patches are keyed by the complete foreground map hash. Coordinates
   are in the exported map, not screen or wrapped VDP coordinates. The reference crop supplies
   the original color for palette fades. A mismatching live tile is deliberately left alone. */
struct PositionPatch { int x, y, w, h, scale; std::vector<uint32_t> art, ref; bool ref1x = false, piece = false;   /* piece: one of a WebP map's pieces */
    std::vector<int32_t> fill; std::vector<uint8_t> lamp; };   /* lamp (1x): a small steady light of the map (a light source in fx) */   /* fill (1x): for a small hole, the 1x pixel whose art it shows (-1: the sky, the backdrop) */   /* ref1x: the reference at the map's own size (less memory) */
struct PositionPlane { std::vector<PositionPatch> patches; std::string id; uint32_t map=0, defs=0; int w=0, h=0, attr=0;
    std::string scene, missing; std::vector<uint16_t> cells; bool cerebro = false;   /* Cerebro: its face always drawn from the art */
    std::unordered_map<uint16_t, int> home;   /* a cell value -> where it is in the map the art was made from */
    std::future<std::vector<PositionPatch>> loading; std::string loading_id; };   /* the art being read in the background */   /* cells: the map the art was made from (play can change some) */
static PositionPlane s_pos[2];
static bool s_position_root_checked, s_position_root;

static bool read_rgba(const std::string &path, int &w, int &h, std::vector<uint32_t> &out)
{
    if (path.size() > 5 && path.compare(path.size() - 5, 5, ".webp") == 0) {   /* a map in WebP (libwebp's decoder):
                                                                                   decoded straight into ARGB words (BGRA bytes) */
        std::ifstream f(fs::u8path(path), std::ios::binary);
        if (!f) return false;
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (!WebPGetInfo(data.data(), data.size(), &w, &h) || w <= 0 || h <= 0) return false;
        out.resize((size_t)w * h);
        return WebPDecodeBGRAInto(data.data(), data.size(), (uint8_t *)out.data(), out.size() * 4, w * 4) != nullptr;
    }
    int c; unsigned char *p = stbi_load(path.c_str(), &w, &h, &c, 4);
    if (!p || w <= 0 || h <= 0) { if (p) stbi_image_free(p); return false; }
    out.resize((size_t)w * h);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = (uint32_t)p[i*4+3]<<24 | (uint32_t)p[i*4]<<16 | (uint32_t)p[i*4+1]<<8 | p[i*4+2];
    stbi_image_free(p); return true;
}

/* a map in WebP comes in pieces (WebP's limit is 16383 px): the pieces of one scale are joined back into one patch
   before the work on the art (holes, sky, lamps), which then sees the map exactly as the single PNG it was made from */
static void join_pieces(std::vector<PositionPatch> &raw)
{
    std::map<int, std::vector<size_t>> by_scale;
    for (size_t i = 0; i < raw.size(); i++) if (raw[i].piece) by_scale[raw[i].scale].push_back(i);
    std::vector<PositionPatch> joined;
    std::vector<uint8_t> used(raw.size(), 0);
    for (auto &kv : by_scale) {
        const int S = kv.first;
        if (kv.second.size() < 2) continue;
        int x0 = 1 << 30, y0 = 1 << 30, x1 = 0, y1 = 0;   /* the box in 1x pixels */
        for (size_t i : kv.second) {
            const PositionPatch &q = raw[i];
            x0 = std::min(x0, q.x); y0 = std::min(y0, q.y); x1 = std::max(x1, q.x + q.w / S); y1 = std::max(y1, q.y + q.h / S);
        }
        PositionPatch j{}; j.x = x0; j.y = y0; j.scale = S; j.w = (x1 - x0) * S; j.h = (y1 - y0) * S; j.ref1x = S != 1;
        const int W1 = x1 - x0;
        j.art.assign((size_t)j.w * j.h, 0);
        j.ref.assign(j.ref1x ? (size_t)W1 * (y1 - y0) : (size_t)j.w * j.h, 0);
        for (size_t i : kv.second) {
            PositionPatch &q = raw[i];
            const int ox = (q.x - x0) * S, oy = (q.y - y0) * S, qw1 = q.w / S, qh1 = q.h / S;
            for (int yy = 0; yy < q.h; yy++)
                std::copy(q.art.begin() + (size_t)yy * q.w, q.art.begin() + (size_t)(yy + 1) * q.w, j.art.begin() + (size_t)(oy + yy) * j.w + ox);
            if (j.ref1x)
                for (int yy = 0; yy < qh1; yy++)
                    for (int xx = 0; xx < qw1; xx++)
                        j.ref[(size_t)(q.y - y0 + yy) * W1 + (q.x - x0 + xx)] = q.ref1x ? q.ref[(size_t)yy * qw1 + xx] : q.ref[(size_t)(yy * S) * q.w + xx * S];
            else
                for (int yy = 0; yy < q.h; yy++)
                    std::copy(q.ref.begin() + (size_t)yy * q.w, q.ref.begin() + (size_t)(yy + 1) * q.w, j.ref.begin() + (size_t)(oy + yy) * j.w + ox);
            std::vector<uint32_t>().swap(q.art); std::vector<uint32_t>().swap(q.ref);   /* the piece's memory back at once */
            used[i] = 1;
        }
        joined.push_back(std::move(j));
    }
    if (joined.empty()) return;
    std::vector<PositionPatch> out;
    for (size_t i = 0; i < raw.size(); i++) if (!used[i]) out.push_back(std::move(raw[i]));
    for (auto &j : joined) out.push_back(std::move(j));
    raw.swap(out);
}

static void position_begin_plane(bool fg)
{
    PositionPlane &pos = s_pos[fg ? 0 : 1];
    if (pos.loading.valid() && pos.loading.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        std::vector<PositionPatch> v = pos.loading.get();
        if (pos.loading_id == pos.id) {
            pos.patches = std::move(v);
            if (pos.patches.empty()) pos.cells.clear();
        }
    }
    if (!s_position_root_checked) {
        std::error_code ec;
        s_position_root = fs::is_directory(s_dir + "/_position", ec);
        s_position_root_checked = true;
    }
    if (!s_position_root || !g_opt.hd_textures || !m8(fg ? 0xFFC79E : 0xFFC79C)) { pos.patches.clear(); pos.id.clear(); return; }
    uint32_t map = m32(fg ? 0xFFC77C : 0xFFC778) & 0xFFFFFFu, defs = m32(fg ? 0xFFC75A : 0xFFC774) & 0xFFFFFFu;
    int w = (int16_t)m16(fg ? 0xFFC792 : 0xFFC786), h = (int16_t)m16(fg ? 0xFFC788 : 0xFFC784);
    if (!map || !defs || w <= 0 || h <= 0 || w > 512 || h > 128) { pos.patches.clear(); pos.id.clear(); return; }
    uint64_t hash = 0xCBF29CE484222325ull;
    for (int i = 0; i < w*h; ++i) { hash ^= m16(map + 2u * (uint32_t)i); hash *= 0x100000001B3ull; }
    char hashstr[32]; snprintf(hashstr, sizeof hashstr, "_%08x_plane%c", (unsigned)(hash ^ hash >> 32), fg ? 'A' : 'B');
    const std::string scene = scene_name();
    std::string id = scene + hashstr;
    if (id != pos.id && !pos.patches.empty() && pos.scene == scene && pos.map == map && pos.w == w && pos.h == h) {
        /* the same level's map, changed in play (a crate broken, a door opened), no art for the new state: keep the art;
           position_pixel draws the changed cells as the game does */
        std::error_code ec2;
        if (id == pos.missing || !fs::is_directory(s_dir + "/_position/" + id, ec2)) {
            if (id != pos.missing) fprintf(stderr, "[hd] map changed in play (%s): art kept\n", id.c_str());
            pos.missing = id; pos.defs = defs; return;
        }
    }
    pos.map = map; pos.defs = defs; pos.w = w; pos.h = h; pos.attr = m16(fg ? 0xFFC796 : 0xFFC794);
    if (id == pos.id) return;
    pos.id = id; pos.patches.clear(); pos.cells.clear(); pos.scene = scene; pos.cerebro = scene.compare(0, 13, "CerebroScreen") == 0; if (!fg) s_cerebro_scene = pos.cerebro; pos.missing.clear();
    std::error_code ec; std::string dir = s_dir + "/_position/" + id;
    if (!fs::is_directory(dir, ec)) {   /* the same map under another scene's name (the hero select between stages is the
                                           Cerebro screen's map): its art, found by the map's own hash */
        static std::unordered_map<std::string, std::string> by_hash;
        static bool indexed = false;
        if (!indexed) {
            indexed = true;
            std::error_code ec3;
            for (const auto &e : fs::directory_iterator(s_dir + "/_position", ec3)) {
                const std::string n = e.path().filename().string();
                if (n.size() > 16) by_hash.emplace(n.substr(n.size() - 16), n);   /* "_xxxxxxxx_planeA" */
            }
        }
        auto hb = by_hash.find(std::string(hashstr));
        if (hb != by_hash.end()) {
            dir = s_dir + "/_position/" + hb->second;
            if (hb->second.compare(0, 13, "CerebroScreen") == 0) { pos.cerebro = true; if (!fg) s_cerebro_scene = true; }
            fprintf(stderr, "[hd] art by map: %s -> %s\n", id.c_str(), hb->second.c_str());
        }
    }
    if (!fs::is_directory(dir, ec)) { fprintf(stderr, "[hd] no art: %s\n", id.c_str()); return; }
    pos.cells.resize((size_t)w * h);   /* the map as it is now: cells play changes later draw as the game does */
    for (int i = 0; i < w * h; ++i) pos.cells[(size_t)i] = m16(map + 2u * (uint32_t)i);
    pos.home.clear();
    for (int i = 0; i < w * h; ++i) pos.home.emplace(pos.cells[(size_t)i], i);
    auto load = [dir, w, h, id]() {
        std::vector<PositionPatch> v, raw;
        std::error_code ec2;
        for (const auto &entry : fs::directory_iterator(dir, ec2)) {
            if (!entry.is_regular_file()) continue;
            std::string name = entry.path().filename().string();
            int x, y, scale, used = 0;
            if ((sscanf(name.c_str(), "%d_%d_%d.png%n", &x, &y, &scale, &used) != 3 || used != (int)name.size()) &&
                (used = 0, sscanf(name.c_str(), "%d_%d_%d.webp%n", &x, &y, &scale, &used) != 3 || used != (int)name.size())) continue;   /* a piece of the map */
            if (scale < 1 || scale > 8 || x < 0 || y < 0) continue;
            PositionPatch p{}; p.x=x; p.y=y; p.scale=scale;
            int rw, rh;
            if (!read_rgba(entry.path().string(), p.w, p.h, p.art) ||
                !read_rgba(dir + "/" + std::to_string(x) + "_" + std::to_string(y) + "_" + std::to_string(scale) + "_ref.png", rw, rh, p.ref) ||
                !((rw == p.w && rh == p.h) || (rw * scale == p.w && rh * scale == p.h)) || p.w % scale || p.h % scale || x + p.w/scale > w*32 || y + p.h/scale > h*32) {
                fprintf(stderr, "[hd] invalid position patch %s\n", entry.path().string().c_str()); continue;
            }
            p.ref1x = rw * scale == p.w && rw != p.w;
            p.piece = name.size() > 5 && name.compare(name.size() - 5, 5, ".webp") == 0;
            raw.push_back(std::move(p));
        }
        join_pieces(raw);
        for (PositionPatch &p : raw) {
            const int x = p.x, y = p.y, scale = p.scale;
            {   /* small holes: transparent 1x pixels with opaque art within 6 px on both sides (left/right or up/down) */
                const int W1 = p.w / scale, H1 = p.h / scale, R = 6;
                auto opaque = [&](int xx, int yy) {
                    uint32_t c = p.ref1x ? p.ref[(size_t)yy * W1 + xx] : p.ref[(size_t)(yy * scale) * p.w + xx * scale];
                    return (c >> 24) != 0;
                };
                p.fill.assign((size_t)W1 * H1, -1);
                for (int yy = 0; yy < H1; yy++)
                    for (int xx = 0; xx < W1; xx++) {
                        if (opaque(xx, yy)) continue;
                        int l = 0, r = 0, u = 0, d = 0;
                        for (int k = 1; k <= R && !(l && r); k++) {
                            if (!l && xx - k >= 0 && opaque(xx - k, yy)) l = k;
                            if (!r && xx + k < W1 && opaque(xx + k, yy)) r = k;
                        }
                        int src = -1;
                        if (l && r) src = yy * W1 + (l <= r ? xx - l : xx + r);
                        else {
                            for (int k = 1; k <= 3 * R && !(u && d); k++) {   /* vertical gaps (under a ledge) reach further */
                                if (!u && yy - k >= 0 && opaque(xx, yy - k)) u = k;
                                if (!d && yy + k < H1 && opaque(xx, yy + k)) d = k;
                            }
                            if (u && d) src = (u <= d ? yy - u : yy + d) * W1 + xx;
                        }
                        p.fill[(size_t)yy * W1 + xx] = src;
                    }
                /* the flat sky: one colour over a big connected region (>= 8192 px, >= 64x48): fill = -2, the game's colour */
                std::vector<uint32_t> c1((size_t)W1 * H1);
                for (int yy = 0; yy < H1; yy++)
                    for (int xx = 0; xx < W1; xx++)
                        c1[(size_t)yy * W1 + xx] = p.ref1x ? p.ref[(size_t)yy * W1 + xx] : p.ref[(size_t)(yy * scale) * p.w + xx * scale];
                std::vector<uint8_t> seen((size_t)W1 * H1, 0);
                std::vector<int32_t> stk, comp;
                for (int i0 = 0; i0 < W1 * H1; i0++) {
                    if (seen[(size_t)i0] || !(c1[(size_t)i0] >> 24)) continue;
                    const uint32_t c = c1[(size_t)i0];
                    comp.clear(); stk.clear(); stk.push_back(i0); seen[(size_t)i0] = 1;
                    int x0 = W1, x1 = -1, y0 = H1, y1 = -1;
                    while (!stk.empty()) {
                        int i = stk.back(); stk.pop_back(); comp.push_back(i);
                        int xx = i % W1, yy = i / W1;
                        x0 = std::min(x0, xx); x1 = std::max(x1, xx); y0 = std::min(y0, yy); y1 = std::max(y1, yy);
                        const int nb[4] = {xx > 0 ? i - 1 : -1, xx + 1 < W1 ? i + 1 : -1, yy > 0 ? i - W1 : -1, yy + 1 < H1 ? i + W1 : -1};
                        for (int j : nb)
                            if (j >= 0 && !seen[(size_t)j] && c1[(size_t)j] == c) { seen[(size_t)j] = 1; stk.push_back(j); }
                    }
                    if (comp.size() >= 8192 && x1 - x0 >= 63 && y1 - y0 >= 47)
                        for (int i : comp) p.fill[(size_t)i] = -2;
                }
                {   /* steady lamps: a small bright coloured spot much brighter than all around it */
                    auto lum = [](uint32_t c) { return ((c >> 16) & 255) * 0.3f + ((c >> 8) & 255) * 0.59f + (c & 255) * 0.11f; };
                    auto lit = [&](uint32_t c) {
                        if (!(c >> 24)) return false;
                        const int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
                        const int mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b));
                        return mx >= 200 && (mx - mn >= 60 || mn >= 215) && lum(c) >= 140.f;
                    };
                    std::vector<uint8_t> sn((size_t)W1 * H1, 0);
                    for (int i0 = 0; i0 < W1 * H1; i0++) {
                        if (sn[(size_t)i0] || !lit(c1[(size_t)i0])) continue;
                        comp.clear(); stk.clear(); stk.push_back(i0); sn[(size_t)i0] = 1;
                        int x0 = W1, x1 = -1, y0 = H1, y1 = -1, coloured = 0, vivid = 0; float ls = 0;
                        while (!stk.empty() && comp.size() < 200) {
                            int i = stk.back(); stk.pop_back(); comp.push_back(i); ls += lum(c1[(size_t)i]);
                            const uint32_t c = c1[(size_t)i];
                            const int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
                            { const int mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b));
                              if (mx - mn >= 60) coloured++;
                              if ((mx - mn) * 100 >= 35 * std::max(mx, 1)) vivid++; }
                            int xx = i % W1, yy = i / W1;
                            x0 = std::min(x0, xx); x1 = std::max(x1, xx); y0 = std::min(y0, yy); y1 = std::max(y1, yy);
                            for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++) {
                                int qx = xx + ox, qy = yy + oy;
                                if (qx < 0 || qy < 0 || qx >= W1 || qy >= H1) continue;
                                int j = qy * W1 + qx;
                                if (!sn[(size_t)j] && lit(c1[(size_t)j])) { sn[(size_t)j] = 1; stk.push_back(j); }
                            }
                        }
                        const int bw = x1 - x0 + 1, bh = y1 - y0 + 1;   /* compact: a bulb or a screen, not a dash of a rail */
                        if (!stk.empty() || comp.size() < 4 || comp.size() > 72 || bw > 12 || bh > 12 || bw < 2 || bh < 2 ||
                            std::max(bw, bh) * 2 > 5 * std::min(bw, bh) || comp.size() * 100 < (size_t)(45 * bw * bh) || coloured * 2 < (int)comp.size()) continue;
                        const float cl = ls / comp.size();
                        float rs = 0; int rn = 0, ro = 0;   /* the ring 2..4 px around: dark and opaque (a lamp on a wall, not a highlight) */
                        for (int yy = y0 - 4; yy <= y1 + 4; yy++) for (int xx = x0 - 4; xx <= x1 + 4; xx++) {
                            if (xx >= x0 - 1 && xx <= x1 + 1 && yy >= y0 - 1 && yy <= y1 + 1) continue;
                            if (xx < 0 || yy < 0 || xx >= W1 || yy >= H1) continue;
                            const uint32_t c = c1[(size_t)yy * W1 + xx];
                            rn++; if (c >> 24) { ro++; rs += lum(c); }
                            if (lit(c)) ro = -100000;   /* another light right by it: a pattern (stripes, rails), not a lamp */
                        }
                        const float rl = ro > 0 ? rs / ro : 0.f;   /* the ring dark: a lamp on a dark wall (a pale one: near black) */
                        if (rn == 0 || ro * 10 < rn * 8 || rl > cl * 0.5f || rl > (vivid * 2 >= (int)comp.size() ? 70.f : 40.f)) continue;
                        if (p.lamp.empty()) p.lamp.assign((size_t)W1 * H1, 0);
                        for (int i : comp) p.lamp[(size_t)i] = 200;
                    }
                    static const bool lamp_log = getenv("XMEN2_LAMP_LOG") != nullptr;
                    if (lamp_log && !p.lamp.empty()) { int nl = 0; for (uint8_t v : p.lamp) nl += v != 0; fprintf(stderr, "[lamp] %s %d_%d: %d px\n", id.c_str(), x, y, nl); }
                }
                if (id.compare(0, 13, "CerebroScreen") == 0 && id.find("_planeB") != std::string::npos) {
                    /* Cerebro's face: one silhouette, the map's pieces with every gap between them closed (no black blocks
                       in the face): inside, the art at its own place; outside, the black (the sky, edges blended) */
                    const int CR = 10, N1 = W1 * H1;
                    std::vector<uint8_t> m((size_t)N1);
                    std::vector<int> dist((size_t)N1);
                    for (int i = 0; i < N1; i++) m[(size_t)i] = (c1[(size_t)i] >> 24) || p.fill[(size_t)i] >= 0;
                    auto morph = [&](bool dil) {   /* a round brush (chamfer 3-4 distance to the other side) */
                        const uint8_t from = dil ? 1 : 0;
                        for (int i = 0; i < N1; i++) dist[(size_t)i] = m[(size_t)i] == from ? 0 : 1 << 20;
                        auto relax = [&](int xx, int yy, int ox, int oy, int c) {
                            int qx = xx + ox, qy = yy + oy;
                            if (qx < 0 || qy < 0 || qx >= W1 || qy >= H1) return;
                            int &d = dist[(size_t)yy * W1 + xx];
                            d = std::min(d, dist[(size_t)qy * W1 + qx] + c);
                        };
                        for (int yy = 0; yy < H1; yy++)
                            for (int xx = 0; xx < W1; xx++) { relax(xx, yy, -1, 0, 3); relax(xx, yy, 0, -1, 3); relax(xx, yy, -1, -1, 4); relax(xx, yy, 1, -1, 4); }
                        for (int yy = H1 - 1; yy >= 0; yy--)
                            for (int xx = W1 - 1; xx >= 0; xx--) { relax(xx, yy, 1, 0, 3); relax(xx, yy, 0, 1, 3); relax(xx, yy, 1, 1, 4); relax(xx, yy, -1, 1, 4); }
                        for (int i = 0; i < N1; i++) if (dist[(size_t)i] <= 3 * CR) m[(size_t)i] = from;
                    };
                    morph(true); morph(false);
                    std::vector<uint8_t> out((size_t)N1, 0);   /* holes inside the silhouette: not reached from the border */
                    stk.clear();
                    for (int i = 0; i < N1; i++) {
                        int xx = i % W1, yy = i / W1;
                        if ((xx == 0 || yy == 0 || xx == W1 - 1 || yy == H1 - 1) && !m[(size_t)i]) { out[(size_t)i] = 1; stk.push_back(i); }
                    }
                    while (!stk.empty()) {
                        int i = stk.back(); stk.pop_back();
                        int xx = i % W1, yy = i / W1;
                        const int nb[4] = {xx > 0 ? i - 1 : -1, xx + 1 < W1 ? i + 1 : -1, yy > 0 ? i - W1 : -1, yy + 1 < H1 ? i + W1 : -1};
                        for (int j : nb)
                            if (j >= 0 && !out[(size_t)j] && !m[(size_t)j]) { out[(size_t)j] = 1; stk.push_back(j); }
                    }
                    for (int i = 0; i < N1; i++) p.fill[(size_t)i] = out[(size_t)i] ? -2 : i;
                }
            }
            v.push_back(std::move(p));
        }
        std::sort(v.begin(), v.end(), [](const PositionPatch &a, const PositionPatch &b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
        fprintf(stderr, "[hd] position: %s (%zu patches)\n", id.c_str(), v.size());
        return v;
    };
    static const bool sync = getenv("XMEN2_HD_TEST") != nullptr;   /* tests: the same picture every run */
    if (sync) {
        pos.patches = load();
        if (pos.patches.empty()) pos.cells.clear();
    } else {
        pos.loading_id = id;
        pos.loading = std::async(std::launch::async, load);
    }
}

static void position_begin(void) {
    position_begin_plane(true); position_begin_plane(false);
    s_select_black = s_cerebro_scene && (scene_name() == "CerebroScreen_PlayerSelect" || m16(0xFFC6FE) == 7);
}
bool hd_loading(void)
{
    if (g_opt.hd_textures <= 0) return false;
    for (PositionPlane &p : s_pos)
        if (p.loading.valid() && p.loading_id == p.id && p.loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return true;
    return false;
}
static bool pos_b_active(void) { return !s_pos[1].patches.empty(); }

/* ---- procedural blizzard (Siberia) --------------------------------------------------------------------
   The Blizzard's snow is the game's plane A: a tiled flake pattern whose scroll is the camera plus the wind
   (SiberiaB1_StepWind / SiberiaB1_CamApply). With the Siberia map art loaded the flakes are not drawn from
   that pattern: each plane A pixel shows the plane B art that lies under it, and snow is drawn on top at the
   HD resolution: three depths of soft flakes (far and mid behind the sprites, near in front of them but not
   over the HUD), moved by the same scroll the game applies to plane A (wind and camera), the nearer the faster,
   plus a little fall and sway. Presentation only: the 1x picture is unchanged. XMEN2_HD_SNOW=0 turns it off. */
struct Flake { float fx, fy, r, a, sway, w, ph; };
struct SnowLayer { int count; float rmin, rmax, depth, fall, alpha; int buf; };
static const SnowLayer k_snow[3] = {
    { 2200, 0.35f, 0.60f, 0.70f, 1.00f, 0.80f, 0 },   /* a heavier blizzard: more, faster flakes */
    {  900, 0.80f, 1.40f, 1.00f, 1.60f, 0.90f, 0 },
    {  200, 2.00f, 3.80f, 1.70f, 2.60f, 0.50f, 1 },
};
static std::vector<Flake> s_flakes[3];
struct SnowDot { float x, y, rr, a; int buf, W, H; };
static std::vector<SnowDot> s_snow_dots;
static std::vector<std::vector<int>> s_snow_rows;
static double s_snow_ax, s_snow_ay, s_snow_t;
static uint64_t s_snow_frame = ~0ull;
static int s_snow_hs = -1, s_snow_vs = -1;
static std::string s_snow_scene;

static void snow_init(void)
{
    uint32_t r = 0x9E3779B9u;
    auto rnd = [&r]() { r ^= r << 13; r ^= r >> 17; r ^= r << 5; return (r & 0xFFFFFFu) / 16777216.0f; };
    for (int k = 0; k < 3; k++) {
        s_flakes[k].clear();
        for (int i = 0; i < k_snow[k].count; i++) {
            Flake f;
            f.fx = rnd(); f.fy = rnd();
            f.r = k_snow[k].rmin + (k_snow[k].rmax - k_snow[k].rmin) * rnd();
            f.a = k_snow[k].alpha * (0.6f + 0.4f * rnd());
            f.sway = (0.3f + 0.9f * rnd()) * (k == 2 ? 1.6f : 0.7f);
            f.w = 0.02f + 0.05f * rnd(); f.ph = 6.2831853f * rnd();
            s_flakes[k].push_back(f);
        }
    }
}

extern "C" { int g_hd_snow_user = 1, g_hd_haze_user = 1; }   /* the in-game menu (android.cpp): realistic snow, haze */
static void snow_begin(void)
{
    static const bool enabled = !(getenv("XMEN2_HD_SNOW") && getenv("XMEN2_HD_SNOW")[0] == '0');
    const PositionPlane &b = s_pos[1];
    s_snow_on = enabled && g_hd_snow_user && !b.patches.empty() && b.id.compare(0, 9, "SiberiaB1") == 0
                && !b.cerebro && !s_cerebro_scene;   /* the select after a death runs under the stage's name: Cerebro's art, no blizzard */
    if (!s_snow_on) { s_snow_frame = ~0ull; return; }
    if (s_flakes[0].empty()) snow_init();
    const int S = hd_scale();
    const GVDP *v = &g_machine.vdp;
    uint64_t fno = machine_frame_no();
    if (fno != s_snow_frame) {     /* once per game frame: how far plane A's scroll (wind + camera) moved the snow */
        int hmode = v->reg[11] & 3, hi = hmode == 0 ? 0 : hmode == 2 ? 112 & ~7 : 112;
        uint16_t ha = (uint16_t)(((v->reg[13] & 63) << 10) + hi * 4);
        int hs = ((v->vram[ha] << 8) | v->vram[(uint16_t)(ha + 1)]) & 1023, vs = v->vsram[0] & 1023;
        if (s_snow_frame != ~0ull && fno == s_snow_frame + 1 && s_snow_hs >= 0 && b.id == s_snow_scene) {
            s_snow_ax += ((hs - s_snow_hs + 512) & 1023) - 512;            /* content moves right by +d(hs) */
            s_snow_ay -= ((vs - s_snow_vs + 512) & 1023) - 512;           /* and up by +d(vs) */
        }
        if (b.id != s_snow_scene) { s_snow_scene = b.id; s_snow_ax = s_snow_ay = s_snow_t = 0; }
        s_snow_hs = hs; s_snow_vs = vs; s_snow_frame = fno; s_snow_t += 1.0;
    }
    const int sw = gvdp_screen_width(v), sh = machine_screen_height();
    const int W = sw * S, H = sh * S, pitch = FB_W * S;
    (void)pitch;
    /* the flakes' places this frame, listed under every 1x row they touch: the rows draw them (snow_blend_row) */
    s_snow_dots.clear();
    s_snow_rows.resize(FB_H);
    for (auto &l : s_snow_rows) l.clear();
    for (int k = 0; k < 3; k++) {
        const SnowLayer &L = k_snow[k];
        for (const Flake &f : s_flakes[k]) {
            double x = f.fx * W + (L.depth * s_snow_ax + f.sway * sin(s_snow_t * f.w + f.ph)) * S;
            double y = f.fy * H + (L.depth * s_snow_ay + L.fall * s_snow_t) * S;
            x = fmod(x, (double)W); if (x < 0) x += W;
            y = fmod(y, (double)H); if (y < 0) y += H;
            SnowDot d{ (float)x, (float)y, f.r * S, f.a, L.buf, W, H };
            int y0 = std::max(0, (int)(y - d.rr - 1)), y1 = std::min(H - 1, (int)(y + d.rr + 1));
            const int idx = (int)s_snow_dots.size();
            s_snow_dots.push_back(d);
            for (int r = y0 / S; r <= y1 / S && r < FB_H; r++) s_snow_rows[r].push_back(idx);
        }
    }
}

static void snow_blend_row(int row, int n, const uint32_t *tags, uint32_t *dst, int pitch, int S)
{
    /* this row's flakes, drawn into its own S sub-rows (far: behind the sprites, near: in front) */
    thread_local std::vector<uint8_t> farv, nearv;
    const size_t rowlen = (size_t)n * S;
    farv.assign(rowlen * S, 0); nearv.assign(rowlen * S, 0);
    if (row < (int)s_snow_rows.size())
        for (int idx : s_snow_rows[row]) {
            const SnowDot &d = s_snow_dots[idx];
            std::vector<uint8_t> &A = d.buf ? nearv : farv;
            const float rr = d.rr;
            /* the field is one 4:3 screen wide: repeated sideways, it fills a wider (16:9) row too */
            for (int rep = -1; rep <= (int)rowlen / std::max(1, d.W) + 1; rep++) {
            const float cx = d.x + (float)rep * d.W;
            int x0 = std::max(0, (int)(cx - rr - 1)), x1 = std::min((int)rowlen - 1, (int)(cx + rr + 1));
            if (x1 < x0) continue;
            int y0 = std::max(row * S, (int)(d.y - rr - 1)), y1 = std::min(std::min(d.H - 1, row * S + S - 1), (int)(d.y + rr + 1));
            for (int py = y0; py <= y1; py++)
                for (int px = x0; px <= x1; px++) {
                    float dx = px + 0.5f - cx, dy = py + 0.5f - d.y;
                    float d2 = (dx * dx + dy * dy) / (rr * rr);
                    if (d2 >= 1.0f) continue;
                    float t = 1.0f - d2;
                    int add = (int)(d.a * t * t * 255.0f);
                    uint8_t &o = A[(size_t)(py - row * S) * rowlen + px];
                    o = (uint8_t)std::min(255, o + add);
                }
            }
        }
    /* the blizzard's haze: a white veil, thicker in bands that drift with the wind */
    const double t = s_snow_t * 0.02, wx = s_snow_ax * 0.35;
    /* a sprite by its neighbourhood (5x3 1x pixels), not its own pixel: a dithered object (holes in its 1x art, the
       Siberian tank) has a whole HD picture, which must get the same veil everywhere, not a mosaic of thin and thick */
    thread_local std::vector<uint8_t> sprm;
    sprm.assign((size_t)n, 0);
    for (int dy = -1; dy <= 1; dy++) {
        const int r2 = row + dy;
        if (r2 < 0 || r2 >= FB_H || s_rows.empty() || (!s_rows[r2].used && !s_rows[r2].n)) continue;
        const RowStore &rs2 = s_rows[r2];
        const uint32_t *t2 = dy ? rs2.tags : tags;
        const int n2 = dy ? rs2.n : n;
        for (int x = 0; x < n2 && x < n; x++) {
            const uint32_t tg2 = t2[x];
            if (GVDP_TAG_LAYER(tg2) != 3 || GVDP_TAG_TILE(tg2) >= 1900) continue;
            if (hidden_spr_tile((int)GVDP_TAG_TILE(tg2))) continue;   /* a sprite under an HD picture: the picture's own pixels say (s_ovmask) */
            for (int k = std::max(0, x - 2); k <= std::min(n - 1, x + 2); k++) sprm[k] = 1;
        }
    }
    for (int x = 0; x < n; x++) {
        const uint32_t tg = tags[x];
        const bool spr = sprm[x] || (GVDP_TAG_LAYER(tg) == 3 && !hidden_spr_tile((int)GVDP_TAG_TILE(tg)));
        if (GVDP_TAG_LAYER(tg) == 3 && GVDP_TAG_TILE(tg) >= 1900) continue;   /* the HUD stays clean */
        if (spr && row < 40) continue;
        double band = 0.5 + 0.5 * sin((x + wx) * 0.035 + row * 0.012 + t) * sin((x + wx) * 0.011 - row * 0.02 - t * 0.7);
        const int haze_bg = g_hd_haze_user ? (int)(34 + band * 40) : 0, haze_sp = g_hd_haze_user ? (int)(16 + band * 14) : 0;
        for (int by = 0; by < S; by++) {
            size_t i0 = (size_t)by * rowlen + (size_t)x * S;
            for (int bx = 0; bx < S; bx++) {
                /* how much of a sprite this HD pixel is: a tile-drawn sprite by its 1x neighbourhood, an HD picture by its own pixels */
                const int w = spr ? 255 : (s_ovmask.size() > i0 + bx ? s_ovmask[i0 + bx] : 0);
                const int haze = haze_bg + (haze_sp - haze_bg) * w / 255;
                int a1 = farv[i0 + bx] * (255 - w) / 255;
                int a2 = nearv[i0 + bx];
                int a = 255 - (255 - a1) * (255 - a2) / 255;
                a = 255 - (255 - a) * (255 - haze) / 255;
                uint32_t c = dst[(size_t)by * pitch + (size_t)x * S + bx];
                uint32_t r = (((c >> 16) & 255) * (255 - a) + 238 * a) / 255;
                uint32_t g = (((c >> 8) & 255) * (255 - a) + 245 * a) / 255;
                uint32_t bl = ((c & 255) * (255 - a) + 255 * a) / 255;
                dst[(size_t)by * pitch + (size_t)x * S + bx] = 0xFF000000u | r << 16 | g << 8 | bl;
            }
        }
    }
}



static bool position_pixel(int row, int xo, int n, uint32_t base0, uint32_t tag, uint32_t *out, int pitch, int S, bool beneath)
{
    int layer = beneath ? (s_beneath_fg ? 2 : 1) : GVDP_TAG_LAYER(tag);   /* beneath: plane B under a plane A pixel (the procedural blizzard) */
    if (layer != 1 && layer != 2) return false;
    bool fg = layer == 2; PositionPlane &pos = s_pos[fg ? 0 : 1];
    if (pos.patches.empty()) return false;
    const RowVdp *v = s_rowv;
    int sw = v->sw, x = xo - (n-sw)/2;
    int wx=(v->reg[17]&31)*16, wy=(v->reg[18]&31)*8;
    bool wh=(v->reg[17]&0x80) ? x>=wx : x<wx, wv=(v->reg[18]&0x80) ? row>=wy : row<wy;
    if (fg && x>=0 && x<sw && (wh || wv)) return false;
    int hs=v->hs[fg ? 0 : 1];
    int xc=std::max(0,std::min(sw-1,x));
    int vs=v->vsram[(v->reg[11]&4) ? (((xc>>4)*2+(fg ? 0 : 1))%40) : (fg ? 0 : 1)]&1023;
    int wt=(v->reg[16]&3)==3 ? 128 : (v->reg[16]&3)==1 ? 64 : 32;
    int ht=((v->reg[16]>>4)&3)==3 ? 128 : ((v->reg[16]>>4)&3)==1 ? 64 : 32;
    int px=(x-hs)&(wt*8-1), py=(row+vs)&(ht*8-1);
    int sx=(int16_t)m16(fg ? 0xFFC736 : 0xFFC732), sy=(int16_t)m16(fg ? 0xFFC734 : 0xFFC730);
    int ax=(int16_t)m16(fg ? 0xFFC72E : 0xFFC72A), ay=(int16_t)m16(fg ? 0xFFC72C : 0xFFC728);
    int tx=(sx>>3)+(((px>>3)-((sx>>3)+(ax>>3)))&63);
    int ty=(sy>>3)+(((py>>3)-((sy>>3)+(ay>>3)))&31);
    if (!fg && m8(0xFFC74C)) tx=((tx%(pos.w*4))+pos.w*4)%(pos.w*4);
    if (!fg && m8(0xFFC74A)) ty=((ty%(pos.h*4))+pos.h*4)%(pos.h*4);
    int mx=tx*8+(px&7), my=ty*8+(py&7);
    static const bool trace = getenv("XMEN2_HD_POSITION_TRACE") != nullptr;
    static uint64_t traced = UINT64_MAX;
    if (trace && row == 112 && traced != machine_frame_no() && machine_frame_no() % 500 == 0 && (traced = machine_frame_no(), true))
        fprintf(stderr, "[hdpos] frame %llu screen %d,%d map %d,%d scroll %d,%d adj %d,%d\n", (unsigned long long)machine_frame_no(), x, row, mx, my, sx, sy, ax, ay);
    if (mx<0 || my<0 || mx>=pos.w*32 || my>=pos.h*32) return false;
    uint16_t cell=m16(pos.map+2u*(uint32_t)((my/32)*pos.w+mx/32));
    if (!(pos.cerebro && !fg) && !pos.cells.empty() && cell != pos.cells[(size_t)((my/32)*pos.w+mx/32)]) {   /* Cerebro's face (plane B): always its art; its plane A (text) is checked */
        /* changed in play: the art of the same cell elsewhere in the map, else the game's own drawing */
        auto hm = pos.home.find(cell);
        if (hm == pos.home.end()) return false;
        mx = (hm->second % pos.w) * 32 + (mx & 31); my = (hm->second / pos.w) * 32 + (my & 31);
    }
    int cx=(mx/8)&3, cy=(my/8)&3;
    if (cell&0x200) cx^=3; if (cell&0x400) cy^=3;
    uint16_t fl=(uint16_t)(((cell&0x600)<<2)|(pos.attr&0xE000));
    if (cell&0x8000) fl^=0x8000;
    uint16_t word=(uint16_t)((m16(pos.defs+2u*(uint32_t)((cell&511)*16+cy*4+cx))^fl)+(pos.attr&2047));
    if ((!beneath || (tag && GVDP_TAG_LAYER(tag) == 1)) && ((word&2047)!=GVDP_TAG_TILE(tag) || ((word>>13)&3)!=GVDP_TAG_PAL(tag) || ((word>>11)&1)!=GVDP_TAG_HFLIP(tag) || ((word>>12)&1)!=GVDP_TAG_VFLIP(tag))) return false;
    for (const PositionPatch &p : pos.patches) {
        int dx=mx-p.x, dy=my-p.y;
        if (dx<0 || dy<0 || dx>=p.w/p.scale || dy>=p.h/p.scale) continue;
        bool sky_edge = false; float g[3][3]; uint32_t skycol = 0;
        if (!p.fill.empty()) {
            const int W1 = p.w / p.scale, H1 = p.h / p.scale;
            const int32_t f = p.fill[(size_t)dy * W1 + dx];
            bool any_sky = false, any_non = false; int skyn = -1;
            for (int oy = -1; oy <= 1; oy++)
                for (int ox = -1; ox <= 1; ox++) {
                    int xx = std::max(0, std::min(W1 - 1, dx + ox)), yy = std::max(0, std::min(H1 - 1, dy + oy));
                    size_t k = (size_t)yy * W1 + xx;
                    bool sk = p.fill[k] == -2;
                    g[oy + 1][ox + 1] = sk ? 1.f : 0.f;
                    if (sk) { any_sky = true; if (skyn < 0) skyn = (int)k; } else any_non = true;
                }
            static const bool sky_old = getenv("XMEN2_SKY_OLD") != nullptr;
            if (sky_old && f == -2 && !any_non) return false;
            if (f == -2 && !any_non) {   /* the flat sky of the map: the game's own colour */
                /* one colour everywhere (no tile picture over it): the game's own (base: fades follow); beneath (under the
                   player, under a flake) the map's colour itself, not what lies on top of it */
                uint32_t rc = beneath ? (p.ref1x ? p.ref[(size_t)dy * W1 + dx] : p.ref[(size_t)(dy * p.scale) * p.w + dx * p.scale]) | 0xFF000000u
                                      : base0 | 0xFF000000u;
                for (int by = 0; by < S; ++by) for (int bx = 0; bx < S; ++bx) out[(size_t)by * pitch + bx] = rc;
                return true;
            }
            if (any_sky && any_non) {   /* its edge: blended below */
                sky_edge = true;
                auto ref_at = [&](int k) { return p.ref1x ? p.ref[(size_t)k] : p.ref[(size_t)((k / W1) * p.scale) * p.w + (size_t)(k % W1) * p.scale]; };
                uint32_t rs = ref_at(skyn), rt = ref_at(dy * W1 + dx);
                if (beneath || f == -2) skycol = (beneath || f != -2) ? rs : base0;
                else {   /* the sky's colour as the game shows it now (a fade moves base off ref) */
                    skycol = 0xFF000000u;
                    for (int sh = 0; sh <= 16; sh += 8) {
                        int col = (int)((rs >> sh) & 255) + (int)((base0 >> sh) & 255) - (int)((rt >> sh) & 255);
                        skycol |= (uint32_t)std::max(0, std::min(255, col)) << sh;
                    }
                }
                if (f == -2 && !beneath) skycol = base0;
            }
            if (beneath && f != -2) {   /* a hole of the map: the sky keeps the backdrop, a small gap shows its neighbour's art */
                uint32_t r0 = p.ref1x ? p.ref[(size_t)dy * W1 + dx] : p.ref[(size_t)(dy * p.scale) * p.w + dx * p.scale];
                if (!(r0 >> 24)) {
                    if (f < 0 && !s_cer_any) return false;
                    if (!s_cer_force && f >= 0) { dx = f % W1; dy = f / W1; }   /* Cerebro (a dithered face): the art at its own place */
                    sky_edge = false;
                }
            }
        }
        bool anim = false;   /* a blinking palette entry: the art as it is, its brightness a light (s_lamp) */
        if (tag && !beneath && s_vram) {
            const int t = (int)GVDP_TAG_TILE(tag), tpx = (int)GVDP_TAG_X(tag), tpy = (int)GVDP_TAG_Y(tag);
            const uint8_t bt = s_vram[(t * 32 + tpy * 4 + (tpx >> 1)) & 0xFFFF];
            const int nib = (tpx & 1) ? (bt & 15) : (bt >> 4), ci = (int)GVDP_TAG_PAL(tag) * 16 + nib;
            if (nib && (s_pal_anim[ci] || s_tile_anim[t & 2047])) {
                anim = true;
                float w;
                if (s_pal_anim[ci]) { const float span = s_pal_hi[ci] - s_pal_lo[ci]; w = span > 8.f ? (lum_of(base0) - s_pal_lo[ci]) / span : 0.f; }
                else {   /* a rewritten tile: lit as much as it is brighter than the map's reference */
                    const int W1 = p.w / p.scale;
                    const uint32_t r1 = p.ref1x ? p.ref[(size_t)dy * W1 + dx] : p.ref[(size_t)(dy * p.scale) * p.w + dx * p.scale];
                    w = (lum_of(base0) - lum_of(r1)) / 50.f;
                }
                const int r0 = (base0 >> 16) & 255, g0 = (base0 >> 8) & 255, b0 = base0 & 255;
                const int mxc = std::max(r0, std::max(g0, b0)), mnc = std::min(r0, std::min(g0, b0));
                if (mxc < 110 || mxc - mnc < 40) w = 0.f;   /* a light: bright and coloured, not a grey cycle */
                if (row >= 0 && row < FB_H && xo >= 0 && xo < FB_W && !s_lamp.empty()) s_lamp[(size_t)row * FB_W + xo] = (base0 & 0xFFFFFFu) | (uint32_t)(std::max(0.f, std::min(1.f, w)) * 255.f) << 24;
            }
        }
        static const bool no_static_lamp = getenv("XMEN2_NO_STATIC_LAMP") != nullptr;
        if (!no_static_lamp && !anim && !beneath && !p.lamp.empty() && row >= 0 && row < FB_H && xo >= 0 && xo < FB_W && !s_lamp.empty()) {   /* a steady lamp */
            const int W1 = p.w / p.scale;
            const uint8_t lv = p.lamp[(size_t)dy * W1 + dx];
            if (lv) {
                const uint32_t r1 = p.ref1x ? p.ref[(size_t)dy * W1 + dx] : p.ref[(size_t)(dy * p.scale) * p.w + dx * p.scale];
                const float f = std::min(1.f, lum_of(base0) / std::max(1.f, lum_of(r1)));   /* follows the screen's fades */
                s_lamp[(size_t)row * FB_W + xo] = (base0 & 0xFFFFFFu) | (uint32_t)(lv * f * f) << 24;
            }
        }
        for (int by=0; by<S; ++by) for (int bx=0; bx<S; ++bx) {
            size_t i=(size_t)(dy*p.scale+by*p.scale/S)*p.w+dx*p.scale+bx*p.scale/S;
            uint32_t c=p.art[i], ref=p.ref1x ? p.ref[(size_t)dy*(p.w/p.scale)+dx] : p.ref[i];
            /* beneath: the map's own color, no fade; where the map is a hole (ref transparent) the art as it is */
            const bool hole = beneath && !(ref>>24);
            uint32_t alpha = hole ? (c>>24) : (c>>24)*(ref>>24)/255;
            if (hole) ref = c|0xFF000000u;
            const uint32_t base=(beneath || anim) ? (ref|0xFF000000u) : base0;
            if (alpha==255 && ((base^ref)&0xFFFFFFu)==0) { out[(size_t)by*pitch+bx]=c|0xFF000000u; continue; }   /* no fade: the art */
            uint32_t result=0xFF000000u;
            for (int sh=0; sh<=16; sh+=8) {
                int col=(int)((c>>sh)&255)+(int)((base>>sh)&255)-(int)((ref>>sh)&255);
                col=std::max(0,std::min(255,col));
                result |= (uint32_t)((col*alpha+((base>>sh)&255)*(255-alpha))/255)<<sh;
            }
            out[(size_t)by*pitch+bx]=result;
        }
        if (sky_edge)
            for (int by=0; by<S; ++by) for (int bx=0; bx<S; ++bx) {
                float u=(bx+0.5f)/S-0.5f, v=(by+0.5f)/S-0.5f; int ix=u<0?-1:0, iy=v<0?-1:0; float fx=u-ix, fy=v-iy;
                float m=g[iy+1][ix+1]*(1-fx)*(1-fy)+g[iy+1][ix+2]*fx*(1-fy)+g[iy+2][ix+1]*(1-fx)*fy+g[iy+2][ix+2]*fx*fy;
                float a=m<=0.25f?0.f:m>=0.75f?1.f:(m-0.25f)*2.f; a=a*a*(3-2*a);
                if (a<=0.f) continue;
                uint32_t &o=out[(size_t)by*pitch+bx], r=0xFF000000u;
                for (int sh=0; sh<=16; sh+=8)
                    r |= (uint32_t)(((o>>sh)&255)*(1-a)+((skycol>>sh)&255)*a+0.5f)<<sh;
                o=r;
            }
        return true;
    }
    return false;
}

static bool s_level_req;

static bool level_plane(const std::string &scene, bool fg, int S)
{
    const uint32_t map = m32(fg ? 0xFFC77Cu : 0xFFC778u) & 0xFFFFFFu, defs = m32(fg ? 0xFFC75Au : 0xFFC774u) & 0xFFFFFFu;
    const int W = (int16_t)m16(fg ? 0xFFC792u : 0xFFC786u), H = (int16_t)m16(fg ? 0xFFC788u : 0xFFC784u);
    const uint16_t attr = m16(fg ? 0xFFC796u : 0xFFC794u);
    const bool present = m8(fg ? 0xFFC79Eu : 0xFFC79Cu) != 0;
    if (!present || !map || !defs || W <= 0 || H <= 0 || W > 512 || H > 128) return false;
    uint64_t h64 = 0xCBF29CE484222325ull;
    for (int i = 0; i < W * H; i++) { h64 ^= m16(map + 2 * (uint32_t)i); h64 *= 0x100000001B3ull; }
    char name[160];
    const char *suffix = getenv("XMEN2_HD_LEVEL_SUFFIX");   /* another folder for the same level (the picture with the pack's art) */
    snprintf(name, sizeof name, "/_level/%s_%08x_plane%c%s", scene.c_str(), (unsigned)(h64 ^ h64 >> 32), fg ? 'A' : 'B',
             suffix ? suffix : "");
    std::string dir = s_dir + name;
    std::error_code ec;
    if (fs::exists(dir + "/meta.txt", ec) && !getenv("XMEN2_HD_LEVEL_FORCE")) {
        fprintf(stderr, "[hd] level: %s is already there\n", dir.c_str());
        return true;
    }
    /* XMEN2_HD_LEVEL_ATLAS=1: every cell type of the plane's table (0..511, 32 a row) instead of the map: the states a
       map takes in play (a block broken) and has no picture in the map's art */
    static const bool atlas = getenv("XMEN2_HD_LEVEL_ATLAS") != nullptr;
    const int AW = 32, AH = 16, MW = atlas ? AW : W, MH = atlas ? AH : H;
    if (atlas) dir += "_atlas";
    const int pw = MW * 32, ph = MH * 32;
    std::vector<uint32_t> px1((size_t)pw * ph, 0), tags((size_t)pw * ph, 0);
    const uint16_t tbase = attr & 0x7FF;
    for (int by = 0; by < MH; by++)
        for (int bx = 0; bx < MW; bx++) {
            uint16_t cell = atlas ? (uint16_t)(by * AW + bx) : m16(map + 2 * (uint32_t)(by * W + bx));
            uint16_t fl = (uint16_t)((cell & 0x600) << 2 | (attr & 0xE000));
            if (cell & 0x8000) fl ^= 0x8000;
            for (int ty = 0; ty < 4; ty++)
                for (int tx = 0; tx < 4; tx++) {
                    int c = (cell & 0x200) ? tx ^ 3 : tx, r = (cell & 0x400) ? ty ^ 3 : ty;
                    uint16_t word = m16(defs + 2 * (uint32_t)((cell & 0x1FF) * 16 + r * 4 + c));
                    word = (uint16_t)((word ^ fl) + tbase);
                    int ti = word & 0x7FF, pal = (word >> 13) & 3, hf = (word >> 11) & 1, vf = (word >> 12) & 1;
                    for (int y = 0; y < 8; y++)
                        for (int x = 0; x < 8; x++) {
                            int fx = hf ? 7 - x : x, fy = vf ? 7 - y : y;
                            uint8_t byte = s_vram[ti * 32 + fy * 4 + (fx >> 1)];
                            int nib = (fx & 1) ? (byte & 15) : (byte >> 4);
                            if (!nib) continue;
                            size_t at = (size_t)(by * 32 + ty * 8 + y) * pw + bx * 32 + tx * 8 + x;
                            px1[at] = s_cram_copy[pal * 16 + nib] | 0xFF000000u;
                            tags[at] = GVDP_TAGPACK(ti, pal, hf, vf, fx, fy) | ((fg ? 2u : 1u) << 21);
                        }
                }
        }
    /* the HD picture: the pack's art where there is any (as in the game), nothing where the plane is clear */
    const int pitch = pw * S;
    std::vector<uint32_t> hd((size_t)pw * S * ph * S, 0);
    uint32_t phh[4];
    for (int i = 0; i < 4; i++) phh[i] = pal_hash(s_cram_copy + i * 16);
    for (int y = 0; y < ph; y++) {
        int last_tile = -1, last_pal = -1;
        const Baked *last = nullptr;
        for (int x = 0; x < pw; x++) {
            uint32_t tag = tags[(size_t)y * pw + x];
            if (!tag) continue;
            int tile = (int)GVDP_TAG_TILE(tag), pal = (int)GVDP_TAG_PAL(tag);
            if (tile != last_tile || pal != last_pal) {
                last_tile = tile; last_pal = pal;
                last = nullptr;
                if (g_opt.hd_textures > 0) {
                    const Baked *b = resolve(tile_key(tile), tile, s_cram_copy + pal * 16, phh[pal]);
                    last = b->none ? nullptr : b;
                }
            }
            put_px(&hd[(size_t)y * S * pitch + (size_t)x * S], pitch, S, px1[(size_t)y * pw + x], tag,
                   last ? last->px.data() : nullptr);
        }
    }
    write_snap_dir(dir, pw, ph, S, hd.data(), pitch, tags.data(), pw);
    fprintf(stderr, "[hd] level: %s (%d x %d blocks, %d x %d px at %dx)\n", dir.c_str(), W, H, pw, ph, S);
    return true;
}

static void level_export(void)
{
    int S = hd_scale();
    if (const char *e = getenv("XMEN2_HD_LEVEL_SCALE"))
        if (atoi(e) >= 1 && atoi(e) <= 8) S = atoi(e);
    std::string scene = scene_name();
    int n = level_plane(scene, true, S) + level_plane(scene, false, S);
    if (!n) { fprintf(stderr, "[hd] level: no map in this scene (%s)\n", scene.c_str()); host_osd("HD LEVEL: NO MAP HERE"); }
    else host_osd("HD LEVEL SAVED");
}

void hd_request_level(void) { s_level_req = true; host_osd("HD LEVEL: NEXT FRAME"); }

/* ---- whole pictures for hardware sprites (_hw/<key>.png) ---- */
static std::unordered_map<uint64_t, CharOverlay> s_hwovl;
static bool s_hw_dir_checked, s_hw_dir;


/* the HUD's panels are rewritten in VRAM every frame (at the frame's end VRAM holds something else): they are known by
   what the rows were drawn with, the sprite's own pixels in its box */
static uint64_t hud_key(int x, int y, int W, int H, int tile, float *lum = nullptr)
{
    if (s_rows.empty()) return 0;
    double lsum = 0;
    uint64_t k = 0x9E3779B97F4A7C15ull ^ (uint64_t)(W * 16 + H);
    int n = 0;
    for (int yy = y; yy < y + H * 8; yy++) {
        if (yy < 0 || yy >= FB_H) continue;
        const RowStore &rs = s_rows[yy];
        const int mg = (rs.n - rs.v.sw) / 2;
        for (int xx = x; xx < x + W * 8; xx++) {
            int X = xx + mg;
            if (X < 0 || X >= rs.n) continue;
            uint32_t t = rs.tags[X];
            int tt = (int)GVDP_TAG_TILE(t);
            if (GVDP_TAG_LAYER(t) != 3 || tt < tile || tt >= tile + W * H) continue;
            const uint32_t c = rs.argb[X] & 0xFFFFFF;
            int idx = 0;   /* the colour's index in its palette line: the same panel in a fade has the same key */
            const int pl = (int)GVDP_TAG_PAL(t);
            for (int i = 0; i < 16; i++) if ((rs.cram[pl * 16 + i] & 0xFFFFFF) == c) { idx = i + 1; break; }
            k = (k ^ ((uint64_t)idx | (uint64_t)((yy - y) * 64 + (xx - x)) << 8)) * 0x100000001B3ull;
            lsum += ((c >> 16) & 255) * 0.3 + ((c >> 8) & 255) * 0.59 + (c & 255) * 0.11;
            n++;
        }
    }
    if (lum) *lum = n ? (float)(lsum / n) : 0;
    return n >= 8 ? k : 0;
}

static const CharOverlay *hw_overlay(uint64_t key)
{
    auto it = s_hwovl.find(key);
    if (it != s_hwovl.end()) return it->second.ok ? &it->second : nullptr;
    CharOverlay &o = s_hwovl[key];
    char name[64]; snprintf(name, sizeof name, "/_hw/%016llx.png", (unsigned long long)key);
    std::vector<uint32_t> img; int w = 0, h = 0;
    if (!read_rgba(s_dir + name, w, h, img)) return nullptr;
    const int S = hd_scale(), scale = 4;
    if (S == scale) { o.w = w; o.h = h; o.px = std::move(img); }
    else {
        o.w = std::max(1, w * S / scale); o.h = std::max(1, h * S / scale);
        o.px.resize((size_t)o.w * o.h);
        for (int y = 0; y < o.h; y++) for (int x = 0; x < o.w; x++) {   /* box filter down (smooth edges) */
            int x0 = x * scale / S, x1 = std::max(x0 + 1, (x + 1) * scale / S), y0 = y * scale / S, y1 = std::max(y0 + 1, (y + 1) * scale / S);
            uint32_t a = 0, r = 0, g = 0, b = 0, n = 0;
            for (int yy = y0; yy < y1 && yy < h; yy++) for (int xx = x0; xx < x1 && xx < w; xx++) {
                uint32_t c = img[(size_t)yy * w + xx], ca = c >> 24;
                a += ca; r += ((c >> 16) & 255) * ca; g += ((c >> 8) & 255) * ca; b += (c & 255) * ca; n++;
            }
            o.px[(size_t)y * o.w + x] = a ? ((a / n) << 24 | (r / a) << 16 | (g / a) << 8 | (b / a)) : 0;
        }
    }
    o.aiu = 0; o.aiv = 0; o.ok = true;
    return &o;
}

/* the sprite table at the end of the frame: the sprites with a picture */
static void hw_overlays_begin(void)
{
    s_hw.clear();
    s_beams.clear();
    s_beam_sq.clear();
    if (!s_hw_dir_checked) { s_hw_dir_checked = true; std::error_code ec; s_hw_dir = fs::is_directory(s_dir + "/_hw", ec); }
    if (!s_hw_dir || !s_vram || g_opt.hd_textures <= 0) return;
    const GVDP *v = &g_machine.vdp;
    const bool h40 = (v->reg[12] & 0x81) != 0;
    const uint32_t sat = ((uint32_t)v->reg[5] << 9) & (h40 ? 0xFC00u : 0xFE00u);
    int idx = 0;
    for (int nspr = 0; nspr < 80; nspr++) {
        const uint8_t *e = v->vram + ((sat + idx * 8) & 0xFFFF);
        int size = e[2] & 15, link = e[3] & 127;
        uint16_t attr = (uint16_t)(e[4] << 8 | e[5]);
        int x = ((e[6] << 8 | e[7]) & 511) - 128, y = ((e[0] << 8 | e[1]) & 1023) - 128;
        int W = ((size >> 2) & 3) + 1, H = (size & 3) + 1, tile = attr & 2047, pal = (attr >> 13) & 3;
        static const bool beam_on = !getenv("XMEN2_HD_BEAM") || getenv("XMEN2_HD_BEAM")[0] != '0';
        static uint64_t cyc_seen = 0;   /* Cyclops is player 1 (kept a while: his draw is not every frame) */
        static const bool s_beam_log = getenv("XMEN2_BEAM_LOG") != nullptr;
        if (s_pd.valid && s_pd.def == 0x1E3C74) cyc_seen = machine_frame_no();
        const bool strip = (W >= 3 && H <= 2) || (H >= 3 && W <= 2), square = W == H && W >= 2 && W <= 3;
        /* Colour alone also matches red enemies: require the game's actual optic-beam state
           (player 1 + CyclopsBeam offset 0xBC + active offset 0x24). */
        const bool optic_active = s_pd.valid && s_pd.def == 0x1E3C74 && m8(0xFFEB88) != 0;
        if (beam_on && optic_active && x != -128 && cyc_seen && machine_frame_no() - cyc_seen < 120 && tile + W * H <= 1900 && (strip || square)) {
            /* a thin strip (or a square) of mostly red / yellow-white pixels, as the rows were drawn: a piece of the optic blast */
            int red = 0, on = 0;
            for (int yy = std::max(0, y - 3); yy < std::min(FB_H, y + H * 8 + 3) && !s_rows.empty(); yy++) {
                const RowStore &rs = s_rows[yy];
                const int mg = (rs.n - rs.v.sw) / 2;
                for (int xx = std::max(0, x + mg); xx < std::min(rs.n, x + W * 8 + mg); xx++) {
                    if (GVDP_TAG_LAYER(rs.tags[xx]) != 3) continue;
                    {   /* the hero's own pixels (his visor) are not the blast's */
                        int tt = (int)GVDP_TAG_TILE(rs.tags[xx]);
                        if (in_player_tiles(tt) && (tt < tile - 8 || tt >= tile + W * H + 8)) continue;
                    }
                    uint32_t c = rs.argb[xx];
                    int r = (c >> 16) & 255, g = (c >> 8) & 255, bb = c & 255;
                    on++;
                    if ((r > g + 50 && r > bb) || (r > 180 && bb < 170) || (r >= 200 && r >= g && r >= bb)) red++;
                }
            }
            if (s_beam_log) fprintf(stderr, "[beamc] f%llu x=%d y=%d %dx%d red=%d on=%d\n", (unsigned long long)machine_frame_no(), x, y, W, H, red, on);
            if (on > 16 && red * 10 >= on * 6) {
                if (square) {   /* a diagonal blast's piece only once its chain is known (after the table): drawn as usual meanwhile */
                    s_beam_sq.push_back({ x + W * 4.f, y + H * 4.f, W, tile, x, y });
                } else {
                    for (int k = 0; k < W * H; k++) s_hide_tile[(tile + k) & 2047] = 1;
                    const float th = (float)std::min(W, H) * 8;
                    bool merged = false;
                    if (H <= 2) {   /* horizontal */
                        const float y0 = (float)y + H * 4, x0 = (float)x, x1 = (float)x + W * 8;
                        for (Beam &b : s_beams)
                            if (std::fabs(b.ay - b.by) < 0.5f && std::fabs(b.ay - y0) < 8) {
                                float lo = std::min(std::min(b.ax, b.bx), x0), hi = std::max(std::max(b.ax, b.bx), x1);
                                b.ax = lo; b.bx = hi; b.th = std::max(b.th, th); merged = true; break;
                            }
                        if (!merged) s_beams.push_back({ x0, y0, x1, y0, th });
                    } else {        /* vertical: the air blast up or down */
                        const float cx = (float)x + W * 4, y0 = (float)y, y1 = (float)y + H * 8;
                        for (Beam &b : s_beams)
                            if (std::fabs(b.ax - b.bx) < 0.5f && std::fabs(b.ay - b.by) >= 0.5f && std::fabs(b.ax - cx) < 10 &&
                                y0 <= std::max(b.ay, b.by) + 40 && y1 >= std::min(b.ay, b.by) - 40) {
                                float lo = std::min(std::min(b.ay, b.by), y0), hi = std::max(std::max(b.ay, b.by), y1);
                                b.ax = b.bx = (b.ax + cx) * 0.5f; b.ay = lo; b.by = hi; b.th = std::max(b.th, th); merged = true; break;
                            }
                        if (!merged) s_beams.push_back({ cx, y0, cx, y1, th });
                    }
                    idx = link;
                    if (!idx) break;
                    continue;
                }
            }
        }
        if (x != -128) {
            const bool hud = tile + W * H > 1900 || (x < 88 && y > 136);
            const bool panel = tile + W * H > 1900 && y >= 150 && (x < 110 || x >= 190);   /* the HUD's panels: its corners */
            uint64_t key = 0xCBF29CE484222325ull ^ (uint64_t)(W * 16 + H) ^ ((uint64_t)pal << 8);
            bool mine = false;
            for (int k = 0; k < W * H; k++) {
                int t = (tile + k) & 2047;
                if (t < 1900 && (in_player_tiles(t) || s_hide_tile[t])) { mine = true; break; }
                key = (key ^ fnv64(s_vram + t * 32, 32)) * 0x100000001B3ull;
            }
            {   /* XMEN2_SAT_LOG=f0,f1: every sprite of the table in those frames (key, box, tile) */
                static const char *sl = getenv("XMEN2_SAT_LOG");
                long long f0 = 0, f1 = -1;
                if (sl) sscanf(sl, "%lld,%lld", &f0, &f1);
                long long fn = (long long)machine_frame_no();
                if (sl && fn >= f0 && fn <= f1)
                    fprintf(stderr, "[sat] f%lld key=%016llx x=%d y=%d w=%d h=%d tile=%d pal=%d mine=%d\n", fn, (unsigned long long)key, x, y, W * 8, H * 8, tile, pal, mine ? 1 : 0);
            }
            float plum = 0;
            if (panel) { uint64_t hk = hud_key(x, y, W, H, tile, &plum); if (hk) key = hk; }
            const CharOverlay *ov = mine ? nullptr : hw_overlay(key);
            if (ov && panel) {   /* follow the screen's fades */
                CharOverlay *mo = const_cast<CharOverlay *>(ov);
                if (mo->ref_lum < 0) {
                    double ls = 0, aw = 0;
                    for (uint32_t c : mo->px) { double a = (c >> 24) / 255.0; ls += a * (((c >> 16) & 255) * 0.3 + ((c >> 8) & 255) * 0.59 + (c & 255) * 0.11); aw += a; }
                    mo->ref_lum = aw > 0 ? (float)(ls / aw) : 1;
                }
                mo->gain = std::max(0.f, std::min(1.25f, plum / std::max(1.f, mo->ref_lum)));
            }
            if (ov) {
                for (int k = 0; k < W * H; k++) s_hide_tile[(tile + k) & 2047] = 1;
                int fl = ((attr >> 11) & 1) ? 0x10 : 0;   /* overlay_row_at's flags: 0x10 h, 0x08 v */
                if ((attr >> 12) & 1) fl |= 0x08;
                if (hud) fl |= 0x100;   /* no stage light on the HUD */
                s_hw.push_back({ (fl & 0x10) ? x + W * 8 : x, (fl & 0x08) ? y + H * 8 : y, fl, ov });
            }
        }
        idx = link;
        if (!idx) break;
    }
    if (s_beam_sq.size() >= 3 && !s_rows.empty()) {
        /* the air blast on a diagonal: red squares in a staircase. The table read here may be the next frame's, so the
           line is fitted to the pixels the rows were drawn with, of those squares' tiles (their principal axis) */
        static uint8_t in_set[2048];
        memset(in_set, 0, sizeof in_set);
        for (const BeamSq &q : s_beam_sq) for (int k = 0; k < q.W * q.W; k++) in_set[(q.tile + k) & 2047] = 1;
        std::vector<float> pts;
        double mx = 0, my = 0;
        for (int y = 0; y < FB_H; y++) {
            const RowStore &rs = s_rows[y];
            if (!rs.used && !rs.n) continue;
            const int mg = (rs.n - rs.v.sw) / 2;
            for (int x = 0; x < rs.n; x++) {
                const uint32_t t = rs.tags[x];
                const int tt = (int)GVDP_TAG_TILE(t);
                if (GVDP_TAG_LAYER(t) != 3 || tt >= 1900 || !in_set[tt] || in_player_tiles(tt)) continue;
                const uint32_t c = rs.argb[x];
                const int r = (c >> 16) & 255, g = (c >> 8) & 255, bb = c & 255;
                if (!((r > g + 50 && r > bb) || (r > 180 && bb < 170) || (r >= 200 && r >= g && r >= bb))) continue;
                const float X = x - mg + 0.5f, Y = y + 0.5f;
                pts.push_back(X); pts.push_back(Y); mx += X; my += Y;
            }
        }
        const int np = (int)pts.size() / 2;
        if (np >= 40) {
            mx /= np; my /= np;
            double cxx = 0, cyy = 0, cxy = 0;
            for (int i = 0; i < np; i++) { double dx = pts[2 * i] - mx, dy = pts[2 * i + 1] - my; cxx += dx * dx; cyy += dy * dy; cxy += dx * dy; }
            const double ang = 0.5 * std::atan2(2 * cxy, cxx - cyy), tr_ = cxx + cyy, det = cxx * cyy - cxy * cxy;
            const double l1 = tr_ / 2 + std::sqrt(std::max(0.0, tr_ * tr_ / 4 - det)), l2 = tr_ - l1;
            const float ux = (float)std::cos(ang), uy = (float)std::sin(ang);
            float amin = 1e9f, amax = -1e9f;
            for (int i = 0; i < np; i++) { float al = (pts[2 * i] - (float)mx) * ux + (pts[2 * i + 1] - (float)my) * uy; amin = std::min(amin, al); amax = std::max(amax, al); }
            if (getenv("XMEN2_BEAM_LOG")) fprintf(stderr, "[beamd] f%llu px=%d L=%.0f u=%.2f,%.2f elong=%.1f\n", (unsigned long long)machine_frame_no(), np, amax - amin, ux, uy, l1 / std::max(1e-3, l2));
            if (amax - amin >= 24 && l1 > 8 * std::max(1e-3, l2) && std::fabs(ux) >= 0.3f && std::fabs(uy) >= 0.3f) {
                for (const BeamSq &q : s_beam_sq) {
                    for (int k = 0; k < q.W * q.W; k++) s_hide_tile[(q.tile + k) & 2047] = 1;
                    s_hw.erase(std::remove_if(s_hw.begin(), s_hw.end(), [&q](const HwDraw &h) {   /* its _hw picture, if it had one */
                        return (h.x == q.sx || h.x == q.sx + q.W * 8) && (h.y == q.sy || h.y == q.sy + q.W * 8); }), s_hw.end());
                }
                s_beams.clear();   /* the strips found on the way were this blast's pieces */
                s_beams.push_back({ (float)mx + ux * amin, (float)my + uy * amin, (float)mx + ux * amax, (float)my + uy * amax, 8.f });
            }
        }
    }
    if (!s_beams.empty()) beam_refine();
}

/* the table read at the frame's end may already be the next frame's (the blast animates: other tiles, a pixel or two
   higher): the beam is taken from what the rows were drawn with. Red/yellow sprite pixels (palette of the strips) near
   each found beam give its real line, and their tiles are the ones hidden */
static void beam_refine(void)
{
    if (s_rows.empty()) return;
    std::vector<Beam> out;
    for (Beam b : s_beams) {
        if (s_pd.valid) {   /* A: the end at his side (the blast goes away from him) */
            if (std::fabs(b.ay - b.by) < 0.5f) {   /* horizontal: as before, by which side of him it is */
                const bool right = (b.ax + b.bx) * 0.5f >= s_pd.x;
                if ((b.ax <= b.bx) != right) std::swap(b.ax, b.bx);
            } else if (std::hypot(b.bx - s_pd.x, b.by - s_pd.y) < std::hypot(b.ax - s_pd.x, b.ay - s_pd.y)) {
                std::swap(b.ax, b.bx); std::swap(b.ay, b.by);
            }
        }
        const float dx = b.bx - b.ax, dy = b.by - b.ay, L = std::hypot(dx, dy);
        const float ux = L > 0.5f ? dx / L : 1.f, uy = L > 0.5f ? dy / L : 0.f, nx = -uy, ny = ux;
        const float lo = -16, hi = L + 24, side = 16;   /* the box: behind A (the flash at his eye), more past B (the blast's front) */
        float bx0 = 1e9f, bx1 = -1e9f, by0 = 1e9f, by1 = -1e9f;
        for (int k = 0; k < 4; k++) {
            float al = (k & 1) ? hi : lo, pe = (k & 2) ? side : -side;
            float X = b.ax + ux * al + nx * pe, Y = b.ay + uy * al + ny * pe;
            bx0 = std::min(bx0, X); bx1 = std::max(bx1, X); by0 = std::min(by0, Y); by1 = std::max(by1, Y);
        }
        float amin = 1e9f, amax = -1e9f, psum = 0, cnt = 0, pmin = 1e9f, pmax = -1e9f;
        for (int y = std::max(0, (int)std::floor(by0)); y <= std::min(FB_H - 1, (int)std::ceil(by1)); y++) {
            const RowStore &rs = s_rows[y];
            if (!rs.used && !rs.n) continue;
            const int margin = (rs.n - rs.v.sw) / 2;
            for (int x = std::max(0, (int)std::floor(bx0) + margin); x < std::min(rs.n, (int)std::ceil(bx1) + 1 + margin); x++) {
                uint32_t t = rs.tags[x];
                if (GVDP_TAG_LAYER(t) != 3 || (int)GVDP_TAG_TILE(t) >= 1900) continue;
                if (s_pd.valid && in_player_tiles((int)GVDP_TAG_TILE(t))) continue;   /* his body and visor */
                const float px = x - margin + 0.5f - b.ax, py = y + 0.5f - b.ay;
                const float al = px * ux + py * uy, pe = px * nx + py * ny;
                if (al < lo || al > hi || std::fabs(pe) > side) continue;
                uint32_t c = rs.argb[x];
                int r = (c >> 16) & 255, g = (c >> 8) & 255, bl = c & 255;
                if (!((r > g + 50 && r > bl) || (r > 180 && bl < 170) || (r >= 200 && r >= g && r >= bl))) continue;
                s_hide_tile[GVDP_TAG_TILE(t) & 2047] = 1;
                amin = std::min(amin, al); amax = std::max(amax, al); psum += pe; cnt++;
                pmin = std::min(pmin, pe); pmax = std::max(pmax, pe);
            }
        }
        if (cnt < 8) continue;
        const float pm = psum / cnt, a0 = amin - 0.5f, a1 = amax + 0.5f;
        Beam nb{ b.ax + ux * a0 + nx * pm, b.ay + uy * a0 + ny * pm, b.ax + ux * a1 + nx * pm, b.ay + uy * a1 + ny * pm,
                 std::min(7.f, std::max(4.f, (pmax - pmin + 1) * 0.6f)) };
        if (s_pd.valid) {   /* the blast leaves from his visor: A never behind his own body (his pixels on the beam's line) */
            float front = -1e9f;
            for (int y = std::max(0, (int)nb.ay - 48); y <= std::min(FB_H - 1, (int)nb.ay + 48); y++) {
                const RowStore &rs = s_rows[y];
                if (!rs.used && !rs.n) continue;
                const int margin = (rs.n - rs.v.sw) / 2;
                for (int x = std::max(0, (int)nb.ax - 64 + margin); x < std::min(rs.n, (int)nb.ax + 65 + margin); x++) {
                    const uint32_t t = rs.tags[x];
                    if (GVDP_TAG_LAYER(t) != 3 || !in_player_tiles((int)GVDP_TAG_TILE(t))) continue;
                    const float px = x - margin + 0.5f - nb.ax, py = y + 0.5f - nb.ay;
                    const float al = px * ux + py * uy, pe = px * nx + py * ny;
                    if (std::fabs(pe) <= 6 && al < 48) front = std::max(front, al);
                }
            }
            const float L0 = std::hypot(nb.bx - nb.ax, nb.by - nb.ay);
            if (front > 2 && front - 2 < L0 - 8) { nb.ax += ux * (front - 2); nb.ay += uy * (front - 2); }
            if (getenv("XMEN2_BEAM_LOG")) fprintf(stderr, "[beamA] f%llu A=%.0f,%.0f front=%.0f pd.x=%d\n", (unsigned long long)machine_frame_no(), nb.ax, nb.ay, front, s_pd.x);
        }
        if (s_pd.valid) {   /* the flash at his eye is part of his own (HD) frame: found in his 1x pixels just behind A, covered */
            float fsx = 0, fsy = 0, fn = 0;
            for (int y = std::max(0, (int)nb.ay - 16); y <= std::min(FB_H - 1, (int)nb.ay + 16); y++) {
                const RowStore &rs = s_rows[y];
                if (!rs.used && !rs.n) continue;
                const int margin = (rs.n - rs.v.sw) / 2;
                for (int x = std::max(0, (int)nb.ax - 16 + margin); x < std::min(rs.n, (int)nb.ax + 17 + margin); x++) {
                    const uint32_t t = rs.tags[x];
                    if (GVDP_TAG_LAYER(t) != 3 || !in_player_tiles((int)GVDP_TAG_TILE(t))) continue;
                    const float px = x - margin + 0.5f - nb.ax, py = y + 0.5f - nb.ay, al = px * ux + py * uy, pe = px * nx + py * ny;
                    if (al < -14 || al > 4 || std::fabs(pe) > 9) continue;
                    const uint32_t c = rs.argb[x];
                    const int r = (c >> 16) & 255, g = (c >> 8) & 255, bl = c & 255;
                    if (!((r >= 180 && r > g + 60) || (r >= 200 && g >= 180 && bl >= 160))) continue;   /* bright red, or its white heart */
                    fsx += px + nb.ax; fsy += py + nb.ay; fn++;
                }
            }
            if (fn >= 6) { nb.fx = fsx / fn; nb.fy = fsy / fn; nb.fr = std::min(9.f, std::max(4.f, std::sqrt(fn / 3.14159f) * 1.35f)); }
        }
        out.push_back(nb);
    }
    s_beams.swap(out);
}

/* ---- Cyclops' optic blast (see _tools/patch_beam.py) ---- */
/* the columns of row [row, row+1) within `pad` of the beam (pad across, reach along y); false: none */
static bool beam_xrange(const Beam &b, int row, float reach, float pad, float *xlo, float *xhi)
{
    if (row + 1 < std::min(b.ay, b.by) - reach || row > std::max(b.ay, b.by) + reach) return false;
    float x0 = b.ax, x1 = b.bx;
    if (std::fabs(b.by - b.ay) >= 0.5f) {
        float t0 = (row - reach - b.ay) / (b.by - b.ay), t1 = (row + 1 + reach - b.ay) / (b.by - b.ay);
        if (t0 > t1) std::swap(t0, t1);
        t0 = std::max(0.f, t0); t1 = std::min(1.f, t1);
        if (t0 > t1) t0 = t1 = std::min(1.f, std::max(0.f, t0));
        x0 = b.ax + t0 * (b.bx - b.ax); x1 = b.ax + t1 * (b.bx - b.ax);
    }
    *xlo = std::min(x0, x1) - pad; *xhi = std::max(x0, x1) + pad;
    return true;
}

static float beam_profile(const Beam &b, float X, float Y, float *core)   /* X, Y in 1x screen units */
{
    const float dx = b.bx - b.ax, dy = b.by - b.ay, L2 = dx * dx + dy * dy, L = std::sqrt(L2);
    const float along = L > 0.5f ? X * std::fabs(dx) / L + Y * std::fabs(dy) / L : X;
    const float fl = 1.0f + 0.08f * std::sin((float)machine_frame_no() * 1.7f + along * 0.21f);   /* a living flicker */
    const float half = b.th * 0.5f * fl;
    float t = L2 > 0.01f ? ((X - b.ax) * dx + (Y - b.ay) * dy) / L2 : 0.f;   /* past the ends: round caps */
    t = std::min(1.f, std::max(0.f, t));
    float dd = std::hypot(X - (b.ax + t * dx), Y - (b.ay + t * dy));
    *core = std::exp(-(dd * dd) / (half * half * 0.16f));
    float g = std::exp(-(dd * dd) / (half * half * 0.9f));
    {   /* the flash at his eye: a round glow and a white-hot heart where the blast leaves */
        const float fr = b.th * (1.35f + 0.12f * std::sin((float)machine_frame_no() * 2.3f)), da = std::hypot(X - b.ax, Y - b.ay);
        *core = std::max(*core, std::exp(-(da * da) / (fr * fr * 0.10f)));
        g = std::max(g, std::exp(-(da * da) / (fr * fr * 0.8f)));
    }
    return g;
}

static void beam_row(int row, int n, uint32_t *dst, int pitch, int S)
{
    const int sw = s_rowv ? s_rowv->sw : n, margin = (n - sw) / 2;
    for (const Beam &b : s_beams) {
        const float reach = b.th * 2.8f + (b.fr > 0 ? std::hypot(b.fx - b.ax, b.fy - b.ay) + b.fr * 2.4f : 0.f);   /* the flash at the eye too */
        float xlo, xhi;
        if (!beam_xrange(b, row, reach, reach, &xlo, &xhi)) continue;
        int xa = std::max(0, (int)xlo + margin), xb = std::min(n - 1, (int)xhi + margin);
        for (int by = 0; by < S; by++) {
            const float Y = row + (by + 0.5f) / S;
            uint32_t *d = dst + (size_t)by * pitch;
            for (int xx = xa * S; xx <= xb * S + S - 1; xx++) {
                const float X = (xx + 0.5f) / S - margin;
                float core, glow = beam_profile(b, X, Y, &core);
                if (glow < 0.01f && (b.fr <= 0 || std::hypot(X - b.fx, Y - b.fy) > b.fr * 2.4f)) continue;
                uint32_t &q = d[xx];
                float r = ((q >> 16) & 255), g = ((q >> 8) & 255), bl = (q & 255);
                /* red glow added, the white-hot core over it */
                r += 170.f * glow; g += 18.f * glow; bl += 14.f * glow;
                r = r * (1 - core) + 255.f * core; g = g * (1 - core) + 235.f * core; bl = bl * (1 - core) + 200.f * core;
                if (b.fr > 0) {   /* the flash: a soft disc over his frame's 1x-looking one, white-hot to red */
                    const float d = std::hypot(X - b.fx, Y - b.fy), k = d / b.fr;
                    if (k < 2.4f) {
                        const float pulse = 1.0f + 0.06f * std::sin((float)machine_frame_no() * 2.3f);
                        const float a = std::min(1.f, 1.35f * std::exp(-k * k * 0.55f / pulse));
                        const float w = std::exp(-k * k * 2.2f);   /* the white heart */
                        const float cr = 255.f, cg = 70.f + 175.f * w, cb = 50.f + 170.f * w;
                        r = std::min(255.f, r) * (1 - a) + cr * a; g = std::min(255.f, g) * (1 - a) + cg * a; bl = std::min(255.f, bl) * (1 - a) + cb * a;
                    }
                }
                q = 0xFF000000u | (uint32_t)std::min(255.f, r) << 16 | (uint32_t)std::min(255.f, g) << 8 | (uint32_t)std::min(255.f, bl);
            }
        }
    }
}

/* the beam's light for the light effects (glow and the scene lit red) */
static void beam_src_row(int row, int n, float *o)
{
    const int sw = s_rowv ? s_rowv->sw : n, margin = (n - sw) / 2;
    for (const Beam &b : s_beams) {
        float xlo, xhi;
        if (!beam_xrange(b, row, b.th, 0.f, &xlo, &xhi)) continue;
        for (int x = std::max(0, (int)xlo + margin); x <= std::min(n - 1, (int)xhi + margin); x++) {
            float core, glow = beam_profile(b, x + 0.5f - margin, row + 0.5f, &core);
            o[x * 3] = std::max(o[x * 3], 0.42f * glow); o[x * 3 + 1] = std::max(o[x * 3 + 1], 0.05f * glow); o[x * 3 + 2] = std::max(o[x * 3 + 2], 0.03f * glow);
        }
    }
}

/* ---- light effects (see _tools/patch_fx.py): glow, the light of effects on the scene, characters lit by the stage ---- */
extern "C" { int g_hd_fx_user = 1; }   /* the in-game menu (android.cpp) */
static std::vector<float> s_fx_src, s_fx_glow, s_fx_tmp, s_fx_light, s_fx_ltmp;   /* rgb: 1x (FB_W x FB_H), light at 1/4 */
static uint8_t s_fx_rowhas[FB_H];
static int s_fx_n = 0, s_fx_y0 = 0, s_fx_y1 = -1;
static bool s_fx_active;
static const int FX_LQ = 4;   /* the light map: 1/4 of the 1x size */

static void dither_scan(void)
{
    for (int t = 0; t < 2048; t++) {
        const uint8_t *pt = s_vram + t * 32;
        int col = -1, cnt = 0, par = -1; bool ok = true;
        for (int y = 0; y < 8 && ok; y++)
            for (int x = 0; x < 8; x++) {
                uint8_t b = pt[y * 4 + (x >> 1)];
                int nib = (x & 1) ? (b & 15) : (b >> 4);
                if (!nib) continue;
                if (col < 0) col = nib;   /* any colours: the checker is what makes it see-through */
                int pp = (x + y) & 1;
                if (par < 0) par = pp; else if (pp != par) { ok = false; break; }
                cnt++;
            }
        s_dither_col[t] = (int8_t)(ok && cnt >= 4 ? col : -1);
    }
}

static void fx_begin(void)
{
    if (s_vram) dither_scan();
    static const char *e = getenv("XMEN2_HD_FX");
    s_fx_on = g_hd_fx_user && !(e && e[0] == '0') && g_opt.hd_textures > 0;
    if (s_fx_on && s_fx_src.empty()) {
        s_fx_src.assign((size_t)FB_W * FB_H * 3, 0.f); s_fx_glow = s_fx_src; s_fx_tmp = s_fx_src;
        s_fx_light.assign((size_t)(FB_W / FX_LQ + 2) * (FB_H / FX_LQ + 2) * 3, 0.f); s_fx_ltmp = s_fx_light;
    }
    if (!s_fx_on) { s_fx_tint[0] = s_fx_tint[1] = s_fx_tint[2] = 1; s_fx_rim[0] = s_fx_rim[1] = s_fx_rim[2] = 0; }
}

static void fx_row_source(int row, int n, const uint32_t *tags, const uint32_t *dst, int pitch, int S)
{
    float *o = &s_fx_src[(size_t)row * FB_W * 3];
    bool any = false;
    s_fx_n = n;
    for (int x = 0; x < n; x++) {
        o[x * 3] = o[x * 3 + 1] = o[x * 3 + 2] = 0;
        uint32_t t = tags[x];
        if (!s_lamp.empty() && x < FB_W) {   /* a lit lamp of the map (a blinking palette entry): a light source */
            uint32_t &lc = s_lamp[(size_t)row * FB_W + x];
            if (lc >> 24) {   /* the lamp's own lit colour (the game's), as strong as it is lit */
                const float k = (float)(lc >> 24) / 255.f * 1.3f / 255.f;
                o[x * 3] = ((lc >> 16) & 255) * k; o[x * 3 + 1] = ((lc >> 8) & 255) * k; o[x * 3 + 2] = (lc & 255) * k;
                lc = 0; any = true;
                continue;
            }
            lc = 0;
        }
        if (GVDP_TAG_LAYER(t) != 3) continue;
        int tile = (int)GVDP_TAG_TILE(t);
        if (tile >= 1900 || in_player_tiles(tile)) continue;
        int r = 0, g = 0, b = 0;
        for (int by = 0; by < S; by++)
            for (int bx = 0; bx < S; bx++) {
                uint32_t c = dst[(size_t)by * pitch + x * S + bx];
                r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255;
            }
        float k = 1.f / (255.f * S * S), fr = r * k, fg = g * k, fb = b * k;
        float mx = std::max(fr, std::max(fg, fb)), mn = std::min(fr, std::min(fg, fb));
        if (mx < 0.55f) continue;
        float w = (mx - 0.55f) / 0.4f; if (w > 1) w = 1; w = w * w * (3 - 2 * w);
        float sat = mx > 0 ? (mx - mn) / mx : 0;
        w *= 0.45f + 0.55f * sat;
        o[x * 3] = fr * w; o[x * 3 + 1] = fg * w; o[x * 3 + 2] = fb * w;
        any = true;
    }
    if (!s_beams.empty()) { beam_src_row(row, n, o); any = true; }
    s_fx_rowhas[row] = any;
}

/* separable gaussian over rows y0..y1 (and their blur margin) of a w x h rgb map */
static void fx_blur(std::vector<float> &m, std::vector<float> &tmp, int w, int h, int stride, int y0, int y1, int R, float sigma)
{
    float k[64]; float sum = 0;
    for (int i = -R; i <= R; i++) { k[i + R] = expf(-(float)(i * i) / (2 * sigma * sigma)); sum += k[i + R]; }
    for (int i = 0; i <= 2 * R; i++) k[i] /= sum;
    int ya = std::max(0, y0 - R), yb = std::min(h - 1, y1 + R);
    for (int y = std::max(0, y0); y <= std::min(h - 1, y1); y++)
        for (int x = 0; x < w; x++) {
            float a0 = 0, a1 = 0, a2 = 0;
            for (int i = -R; i <= R; i++) {
                int xx = x + i; if (xx < 0 || xx >= w) continue;
                const float *p = &m[((size_t)y * stride + xx) * 3];
                a0 += p[0] * k[i + R]; a1 += p[1] * k[i + R]; a2 += p[2] * k[i + R];
            }
            float *q = &tmp[((size_t)y * stride + x) * 3]; q[0] = a0; q[1] = a1; q[2] = a2;
        }
    for (int y = ya; y <= yb; y++)
        for (int x = 0; x < w; x++) {
            float a0 = 0, a1 = 0, a2 = 0;
            for (int i = -R; i <= R; i++) {
                int yy = y + i; if (yy < std::max(0, y0) || yy > std::min(h - 1, y1)) continue;
                const float *p = &tmp[((size_t)yy * stride + x) * 3];
                a0 += p[0] * k[i + R]; a1 += p[1] * k[i + R]; a2 += p[2] * k[i + R];
            }
            float *q = &m[((size_t)y * stride + x) * 3]; q[0] = a0; q[1] = a1; q[2] = a2;
        }
}

static void fx_apply_row(int row);

/* the soft shadows: the dithered shadow pixels blurred (radius 3 at 1x) darken the HD picture */
static std::vector<float> s_sh_blur, s_sh_tmp, s_sh_col, s_sh_ctmp;   /* mask, and colour x mask (rgb) */
static int s_sh_n;
static void shadow_apply_row(int row)
{
    const int S = hd_scale(), pitch = FB_W * S, n = s_sh_n;
    uint32_t *dst = s_t[s_cur].hd.data() + (size_t)row * S * pitch;
    for (int x = 0; x < n; x++) {
        float m0 = s_sh_blur[(size_t)row * FB_W + x];
        if (m0 < 0.01f) continue;
        int xn = std::min(x + 1, n - 1), xp = std::max(x - 1, 0), yn = std::min(row + 1, FB_H - 1), yp = std::max(row - 1, 0);
        for (int by = 0; by < S; by++) {
            float fy = (by + 0.5f) / S - 0.5f; int yy = fy < 0 ? yp : yn; float wy = fy < 0 ? -fy : fy;
            for (int bx = 0; bx < S; bx++) {
                float fx = (bx + 0.5f) / S - 0.5f; int xx = fx < 0 ? xp : xn; float wx = fx < 0 ? -fx : fx;
                float m = (m0 * (1 - wx) + s_sh_blur[(size_t)row * FB_W + xx] * wx) * (1 - wy) +
                          (s_sh_blur[(size_t)yy * FB_W + x] * (1 - wx) + s_sh_blur[(size_t)yy * FB_W + xx] * wx) * wy;
                float a = 0.6f * std::min(1.f, m * 1.6f);
                const float *cc = &s_sh_col[((size_t)row * FB_W + x) * 3];
                float inv = m0 > 1e-4f ? 1.f / m0 : 0.f;
                uint32_t &q = dst[(size_t)by * pitch + x * S + bx];
                float r = ((q >> 16) & 255) * (1 - a) + cc[0] * inv * a, g = ((q >> 8) & 255) * (1 - a) + cc[1] * inv * a, b = (q & 255) * (1 - a) + cc[2] * inv * a;
                q = 0xFF000000u | (uint32_t)std::min(255.f, r) << 16 | (uint32_t)std::min(255.f, g) << 8 | (uint32_t)std::min(255.f, b);
            }
        }
    }
}

static void shadow_frame(int h)
{
    int y0 = -1, y1 = -1;
    for (int y = 0; y < h && y < FB_H; y++) if (s_shadow_row[y]) { if (y0 < 0) y0 = y; y1 = y; }
    if (y0 < 0) return;
    int n = 0;
    for (int y = y0; y <= y1; y++) n = std::max(n, s_rows[y].n);
    s_sh_n = n;
    if (s_sh_blur.empty()) { s_sh_blur.assign((size_t)FB_W * FB_H, 0.f); s_sh_tmp = s_sh_blur; s_sh_col.assign((size_t)FB_W * FB_H * 3, 0.f); s_sh_ctmp = s_sh_col; }
    const int R = 3;
    float k[2 * R + 1], sum = 0;
    for (int i = -R; i <= R; i++) { k[i + R] = expf(-(float)(i * i) / 4.5f); sum += k[i + R]; }
    for (float &v : k) v /= sum;
    int ya = std::max(0, y0 - R), yb = std::min(h - 1, y1 + R);
    for (int y = ya; y <= yb; y++)
        for (int x = 0; x < n; x++) {
            float a = 0, c0 = 0, c1 = 0, c2 = 0;
            for (int i = -R; i <= R; i++) {
                int xx = x + i; if (xx < 0 || xx >= n || !s_shadow_m[y * FB_W + xx]) continue;
                uint32_t c = s_shadow_c[y * FB_W + xx]; float w = k[i + R];
                a += w; c0 += ((c >> 16) & 255) * w; c1 += ((c >> 8) & 255) * w; c2 += (c & 255) * w;
            }
            s_sh_tmp[(size_t)y * FB_W + x] = a;
            float *t = &s_sh_ctmp[((size_t)y * FB_W + x) * 3]; t[0] = c0; t[1] = c1; t[2] = c2;
        }
    for (int y = ya; y <= yb; y++)
        for (int x = 0; x < n; x++) {
            float a = 0;
            for (int i = -R; i <= R; i++) { int yy = y + i; if (yy >= ya && yy <= yb) a += s_sh_tmp[(size_t)yy * FB_W + x] * k[i + R]; }
            s_sh_blur[(size_t)y * FB_W + x] = a * 2.f;   /* the checker covers half: back to full */
            float c0 = 0, c1 = 0, c2 = 0;
            for (int i = -R; i <= R; i++) {
                int yy = y + i; if (yy < ya || yy > yb) continue;
                const float *t = &s_sh_ctmp[((size_t)yy * FB_W + x) * 3];
                c0 += t[0] * k[i + R]; c1 += t[1] * k[i + R]; c2 += t[2] * k[i + R];
            }
            float *o = &s_sh_col[((size_t)y * FB_W + x) * 3]; o[0] = c0 * 2.f; o[1] = c1 * 2.f; o[2] = c2 * 2.f;
        }
    static std::vector<int> list; list.clear();
    for (int y = ya; y <= yb; y++) list.push_back(y);
    if (hd_threads() <= 1) for (int y : list) shadow_apply_row(y);
    else s_pool.run(list.data(), (int)list.size(), shadow_apply_row);
    for (int y = ya; y <= yb; y++) { memset(&s_shadow_m[y * FB_W], 0, FB_W); s_shadow_row[y] = 0; memset(&s_sh_blur[(size_t)y * FB_W], 0, sizeof(float) * FB_W); }
}

static void fx_frame(int h)
{
    s_fx_active = false;
    if (!s_fx_on || s_rows.empty()) return;
    const int n = s_fx_n;
    if (n <= 0) return;
    /* the stage's light for the characters: the scenery's average colour (sprites left out), slowly */
    {
        double r = 0, g = 0, b = 0; int cnt = 0;
        for (int y = 0; y < h && y < FB_H; y += 4) {
            const RowStore &rs = s_rows[y];
            for (int x = 0; x < rs.n; x += 4) {
                if (GVDP_TAG_LAYER(rs.tags[x]) == 3) continue;
                uint32_t c = rs.argb[x];
                r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; cnt++;
            }
        }
        if (cnt) {
            static float amb[3] = { 128, 128, 128 };
            float a[3] = { (float)(r / cnt), (float)(g / cnt), (float)(b / cnt) };
            for (int i = 0; i < 3; i++) amb[i] += (a[i] - amb[i]) * 0.08f;
            float l = 0.299f * amb[0] + 0.587f * amb[1] + 0.114f * amb[2];
            if (l < 8) l = 8;
            for (int i = 0; i < 3; i++) {
                float t = amb[i] / l; t = std::max(0.7f, std::min(1.35f, t));
                s_fx_tint[i] = t;
                s_fx_rim[i] = std::min(70.f, 22.f + 0.18f * amb[i]) * t;
            }
        }
    }
    int y0 = -1, y1 = -1;
    for (int y = 0; y < h && y < FB_H; y++) if (s_fx_rowhas[y]) { if (y0 < 0) y0 = y; y1 = y; }
    for (int y = 0; y < FB_H; y++) s_fx_rowhas[y] = 0;
    if (y0 < 0) return;
    /* glow: the source blurred at 1x (radius 6) */
    const int R = 6;
    int ga = std::max(0, y0 - R), gb = std::min(h - 1, y1 + R);
    for (int y = ga; y <= gb; y++)
        if (y < y0 || y > y1) memset(&s_fx_src[(size_t)y * FB_W * 3], 0, sizeof(float) * FB_W * 3);
    s_fx_glow.assign(s_fx_glow.size(), 0.f);
    for (int y = y0; y <= y1; y++) memcpy(&s_fx_glow[(size_t)y * FB_W * 3], &s_fx_src[(size_t)y * FB_W * 3], sizeof(float) * n * 3);
    fx_blur(s_fx_glow, s_fx_tmp, n, h, FB_W, y0, y1, R, 3.0f);
    /* light: a quarter-size box of the source, blurred wide (radius 10 there = 40 px at 1x) */
    const int lw = n / FX_LQ + 1, lh = h / FX_LQ + 1, ls = FB_W / FX_LQ + 2;
    s_fx_light.assign(s_fx_light.size(), 0.f);
    for (int y = y0; y <= y1; y++)
        for (int x = 0; x < n; x++) {
            const float *p = &s_fx_src[((size_t)y * FB_W + x) * 3];
            if (p[0] + p[1] + p[2] <= 0) continue;
            float *q = &s_fx_light[((size_t)(y / FX_LQ) * ls + x / FX_LQ) * 3];
            q[0] += p[0] / (FX_LQ * FX_LQ); q[1] += p[1] / (FX_LQ * FX_LQ); q[2] += p[2] / (FX_LQ * FX_LQ);
        }
    fx_blur(s_fx_light, s_fx_ltmp, lw, lh, ls, y0 / FX_LQ, y1 / FX_LQ, 10, 5.0f);
    s_fx_y0 = std::max(0, y0 / FX_LQ * FX_LQ - 11 * FX_LQ); s_fx_y1 = std::min(h - 1, (y1 / FX_LQ + 11) * FX_LQ + FX_LQ - 1);
    s_fx_active = true;
    static std::vector<int> list;
    list.clear();
    for (int y = s_fx_y0; y <= s_fx_y1; y++) list.push_back(y);
    if (hd_threads() <= 1) for (int y : list) fx_apply_row(y);
    else s_pool.run(list.data(), (int)list.size(), fx_apply_row);
}

/* glow and light added to one 1x row of the HD picture (the HUD left as it is) */
static void fx_apply_row(int row)
{
    const int S = hd_scale(), pitch = FB_W * S, n = s_fx_n, ls = FB_W / FX_LQ + 2, h = FB_H;
    uint32_t *dst = s_t[s_cur].hd.data() + (size_t)row * S * pitch;
    const RowStore &rs = s_rows[row];
    const float kG = 1.15f, kL = 0.85f;
    for (int x = 0; x < n; x++) {
        uint32_t t = rs.tags[x];
        if (GVDP_TAG_LAYER(t) == 3 && GVDP_TAG_TILE(t) >= 1900) continue;
        /* the light at this 1x pixel (bilinear in the quarter map) */
        float lx = (x + 0.5f) / FX_LQ - 0.5f, ly = (row + 0.5f) / FX_LQ - 0.5f;
        int ix = std::max(0, (int)lx), iy = std::max(0, (int)ly);
        float tx = std::max(0.f, lx - ix), ty = std::max(0.f, ly - iy);
        int ix1 = std::min(ix + 1, ls - 1), iy1 = std::min(iy + 1, h / FX_LQ);
        float L[3];
        for (int c = 0; c < 3; c++) {
            float a = s_fx_light[((size_t)iy * ls + ix) * 3 + c], b = s_fx_light[((size_t)iy * ls + ix1) * 3 + c];
            float d = s_fx_light[((size_t)iy1 * ls + ix) * 3 + c], e = s_fx_light[((size_t)iy1 * ls + ix1) * 3 + c];
            L[c] = (a * (1 - tx) + b * tx) * (1 - ty) + (d * (1 - tx) + e * tx) * ty;
        }
        /* the glow around this 1x pixel: the 2x2 1x neighbours for the S x S block */
        int xn = std::min(x + 1, n - 1), yn = std::min(row + 1, h - 1), xp = std::max(x - 1, 0), yp = std::max(row - 1, 0);
        const float *g00 = &s_fx_glow[((size_t)row * FB_W + x) * 3];
        float gmax = g00[0] + g00[1] + g00[2];
        const float *gn[4] = { &s_fx_glow[((size_t)yp * FB_W + xp) * 3], &s_fx_glow[((size_t)yp * FB_W + xn) * 3],
                               &s_fx_glow[((size_t)yn * FB_W + xp) * 3], &s_fx_glow[((size_t)yn * FB_W + xn) * 3] };
        for (const float *q : gn) gmax = std::max(gmax, q[0] + q[1] + q[2]);
        if (gmax < 0.004f && L[0] + L[1] + L[2] < 0.004f) continue;
        for (int by = 0; by < S; by++) {
            float fy = (by + 0.5f) / S - 0.5f;
            int yy = fy < 0 ? yp : yn; float wy = fy < 0 ? -fy : fy;
            for (int bx = 0; bx < S; bx++) {
                float fx = (bx + 0.5f) / S - 0.5f;
                int xx = fx < 0 ? xp : xn; float wx = fx < 0 ? -fx : fx;
                const float *a = g00, *b = &s_fx_glow[((size_t)row * FB_W + xx) * 3];
                const float *c2 = &s_fx_glow[((size_t)yy * FB_W + x) * 3], *d = &s_fx_glow[((size_t)yy * FB_W + xx) * 3];
                uint32_t &px = dst[(size_t)by * pitch + x * S + bx];
                int ch[3] = { (int)((px >> 16) & 255), (int)((px >> 8) & 255), (int)(px & 255) };
                /* the light at this HD pixel: bilinear in the quarter map (no 1x steps) */
                float qx = ((x * S + bx + 0.5f) / S) / FX_LQ - 0.5f, qy = ((row * S + by + 0.5f) / S) / FX_LQ - 0.5f;
                int jx = std::max(0, (int)qx), jy = std::max(0, (int)qy);
                float ux = std::max(0.f, std::min(1.f, qx - jx)), uy = std::max(0.f, std::min(1.f, qy - jy));
                int jx1 = std::min(jx + 1, ls - 1), jy1 = std::min(jy + 1, h / FX_LQ);
                for (int c = 0; c < 3; c++) {
                    float G = (a[c] * (1 - wx) + b[c] * wx) * (1 - wy) + (c2[c] * (1 - wx) + d[c] * wx) * wy;
                    float Ls = (s_fx_light[((size_t)jy * ls + jx) * 3 + c] * (1 - ux) + s_fx_light[((size_t)jy * ls + jx1) * 3 + c] * ux) * (1 - uy) +
                               (s_fx_light[((size_t)jy1 * ls + jx) * 3 + c] * (1 - ux) + s_fx_light[((size_t)jy1 * ls + jx1) * 3 + c] * ux) * uy;
                    float v = ch[c] + 255.f * (G * kG + Ls * kL * (0.35f + ch[c] / 255.f));
                    ch[c] = v > 255 ? 255 : (int)v;
                }
                px = 0xFF000000u | (uint32_t)ch[0] << 16 | (uint32_t)ch[1] << 8 | (uint32_t)ch[2];
            }
        }
    }
}

/* XMEN2_HW_CAPTURE: hardware sprites and changed map cells with no HD picture, for the tile pack */
namespace {
struct CapTile { int cx, cy, tile, pal; bool hf, vf; };
}
static const uint32_t *s_cap_cram;
static int s_cap_sx = -9999, s_cap_sy, s_cap_t0, s_cap_nt;   /* the HUD: colours read from the drawn line at the sprite's place */   /* the palette of the line the sprite is on (the game changes it down the screen) */
static void hw_capture_write(const std::string &path, int W, int H, const std::vector<CapTile> &ts)
{
    const uint32_t *cr = s_cap_cram ? s_cap_cram : s_cram_copy;
    std::vector<uint32_t> img((size_t)W * 8 * H * 8, 0);
    for (const CapTile &t : ts) {
        const uint8_t *tl = s_vram + (t.tile & 2047) * 32;
        for (int py = 0; py < 8; py++)
            for (int px = 0; px < 8; px++) {
                int sx = t.hf ? 7 - px : px, sy = t.vf ? 7 - py : py;
                uint8_t b = tl[sy * 4 + (sx >> 1)];
                int nib = (sx & 1) ? (b & 15) : (b >> 4);
                if (!nib) continue;
                uint32_t col = cr[t.pal * 16 + nib] | 0xFF000000u;
                if (s_cap_sx != -9999) {   /* what the screen showed there, when that pixel is this sprite's */
                    int X = s_cap_sx + t.cx * 8 + px, Y = s_cap_sy + t.cy * 8 + py;
                    if (Y >= 0 && Y < FB_H && !s_rows.empty() && X >= 0 && X < s_rows[Y].n) {
                        uint32_t tg = s_rows[Y].tags[X];
                        int tt = (int)GVDP_TAG_TILE(tg);
                        if (GVDP_TAG_LAYER(tg) == 3 && tt >= s_cap_t0 && tt < s_cap_t0 + s_cap_nt) col = s_rows[Y].argb[X] | 0xFF000000u;
                    }
                }
                img[(size_t)(t.cy * 8 + py) * W * 8 + t.cx * 8 + px] = col;
            }
    }
    write_png(path + ".png", img.data(), W * 8, H * 8, W * 8);
    if (FILE *f = fopen((path + ".txt").c_str(), "w")) {
        fprintf(f, "%d %d\n", W, H);
        for (const CapTile &t : ts) {
            fprintf(f, "%d %d %016llx %d %d", t.cx, t.cy, (unsigned long long)fnv64(s_vram + (t.tile & 2047) * 32, 32), t.hf ? 1 : 0, t.vf ? 1 : 0);
            for (int i = 0; i < 16; i++) fprintf(f, " %06x", cr[t.pal * 16 + i] & 0xFFFFFFu);
            fprintf(f, "\n");
        }
        fclose(f);
    }
}

static void hw_capture(void)
{
    static const char *dir = getenv("XMEN2_HW_CAPTURE");
    if (!dir || !s_vram) return;
    static std::unordered_set<uint64_t> done;
    /* gameplay only (a stage with its art, player 1 on screen): no title, briefing, select or text screens */
    const std::string &scn = s_pos[1].patches.empty() ? s_pos[0].scene : s_pos[1].scene;
    static const bool cer = getenv("XMEN2_HW_CAPTURE_CEREBRO") != nullptr;   /* the select's portraits instead (tests) */
    if (cer ? scn.rfind("CerebroScreen", 0) != 0 : ((s_pos[0].patches.empty() && s_pos[1].patches.empty()) || scn.rfind("CerebroScreen", 0) == 0 || !s_pd.valid)) return;
    std::error_code ec; fs::create_directories(dir, ec);
    const GVDP *v = &g_machine.vdp;
    /* the sprite table: its chain of links from sprite 0 */
    const bool h40 = (v->reg[12] & 0x81) != 0;
    const uint32_t sat = ((uint32_t)v->reg[5] << 9) & (h40 ? 0xFC00u : 0xFE00u);
    int idx = 0;
    for (int n = 0; n < 80; n++) {
        const uint8_t *e = v->vram + ((sat + idx * 8) & 0xFFFF);
        int size = e[2] & 15, link = e[3] & 127;
        uint16_t attr = (uint16_t)(e[4] << 8 | e[5]);
        int x = (e[6] << 8 | e[7]) & 511;
        int W = ((size >> 2) & 3) + 1, H = (size & 3) + 1, tile = attr & 2047, pal = (attr >> 13) & 3;
        int y = ((e[0] << 8 | e[1]) & 1023) - 128;
        static const bool hud_only = getenv("XMEN2_HW_CAPTURE_HUD") != nullptr;   /* the HUD's sprites instead of the effects */
        const bool is_hud = tile + W * H > 1900 || (x - 128 < 88 && y > 136);
        bool skip = x == 0 || is_hud != hud_only, any_missing = false;   /* the HUD: its tiles, its corner */
        uint64_t key = 0xCBF29CE484222325ull ^ (uint64_t)(W * 16 + H) ^ ((uint64_t)pal << 8);
        for (int k = 0; k < W * H && !skip; k++) {
            int t = (tile + k) & 2047;
            if (t < 1900 && (in_player_tiles(t) || s_hide_tile[t])) skip = true;   /* the HUD's tiles are never an object's */
            uint64_t tk = fnv64(s_vram + t * 32, 32);
            if (s_pack.find(tk) == s_pack.end()) any_missing = true;
            key = (key ^ tk) * 0x100000001B3ull;
        }
        const bool panel = tile + W * H > 1900 && y >= 150 && (x - 128 < 110 || x - 128 >= 190);
        if (!skip && hud_only && panel) {   /* the HUD: its key and picture from the drawn rows */
            float lum = 0;
            uint64_t hk = hud_key(x - 128, y, W, H, tile, &lum);
            static std::unordered_map<uint64_t, float> best;
            if (hk && !hw_overlay(hk) && lum > best[hk] + 2) {
                best[hk] = lum;
                std::vector<uint32_t> img((size_t)W * 8 * H * 8, 0);
                for (int yy = 0; yy < H * 8; yy++) {
                    int Y = y + yy; if (Y < 0 || Y >= FB_H) continue;
                    const RowStore &rs = s_rows[Y];
                    const int mg = (rs.n - rs.v.sw) / 2;
                    for (int xx = 0; xx < W * 8; xx++) {
                        int X = x - 128 + xx + mg; if (X < 0 || X >= rs.n) continue;
                        uint32_t t = rs.tags[X]; int tt = (int)GVDP_TAG_TILE(t);
                        if (GVDP_TAG_LAYER(t) == 3 && tt >= tile && tt < tile + W * H) img[(size_t)yy * W * 8 + xx] = rs.argb[X] | 0xFF000000u;
                    }
                }
                char name[64]; snprintf(name, sizeof name, "/spr_%016llx.png", (unsigned long long)hk);
                write_png(std::string(dir) + name, img.data(), W * 8, H * 8, W * 8);
            }
            skip = true;
        }
        if (!skip && (any_missing || !hw_overlay(key)) && done.insert(key).second) {
            std::vector<CapTile> ts;
            for (int cx = 0; cx < W; cx++)
                for (int cy = 0; cy < H; cy++) ts.push_back({ cx, cy, (tile + cx * H + cy) & 2047, pal, false, false });
            char name[64]; snprintf(name, sizeof name, "/spr_%016llx", (unsigned long long)key);
            int ry = std::max(0, std::min(FB_H - 1, y + H * 4));
            s_cap_cram = s_rows.empty() ? nullptr : s_rows[ry].cram;
            if (hud_only) { s_cap_sx = x - 128; s_cap_sy = y; s_cap_t0 = tile; s_cap_nt = W * H; }
            hw_capture_write(std::string(dir) + name, W, H, ts);
            s_cap_cram = nullptr; s_cap_sx = -9999;
        }
        idx = link;
        if (!idx) break;
    }
    /* map cells play changed (crates broken, doors opened): drawn from their own tiles */
    for (int fg = 0; fg < 2; fg++) {
        const PositionPlane &pos = s_pos[fg];
        if (pos.cells.empty() || pos.patches.empty() || !pos.map) continue;
        for (int i = 0; i < pos.w * pos.h && i < (int)pos.cells.size(); i++) {
            uint16_t cell = m16(pos.map + 2u * (uint32_t)i);
            if (cell == pos.cells[(size_t)i]) continue;
            std::vector<CapTile> ts;
            uint64_t key = 0x84222325CBF29CE4ull;
            for (int cy = 0; cy < 4; cy++)
                for (int cx = 0; cx < 4; cx++) {
                    int sx = (cell & 0x200) ? 3 - cx : cx, sy = (cell & 0x400) ? 3 - cy : cy;
                    uint16_t fl = (uint16_t)(((cell & 0x600) << 2) | (pos.attr & 0xE000));
                    if (cell & 0x8000) fl ^= 0x8000;
                    uint16_t word = (uint16_t)((m16(pos.defs + 2u * (uint32_t)((cell & 511) * 16 + sy * 4 + sx)) ^ fl) + (pos.attr & 2047));
                    CapTile t{ cx, cy, word & 2047, (word >> 13) & 3, ((word >> 11) & 1) != 0, ((word >> 12) & 1) != 0 };
                    key = (key ^ fnv64(s_vram + t.tile * 32, 32) ^ (uint64_t)(t.pal << 2 | t.hf << 1 | t.vf)) * 0x100000001B3ull;
                    ts.push_back(t);
                }
            if (!done.insert(key).second) continue;
            bool any_missing = false;
            for (const CapTile &t : ts) if (s_pack.find(fnv64(s_vram + t.tile * 32, 32)) == s_pack.end()) any_missing = true;
            if (!any_missing) continue;
            char name[96]; snprintf(name, sizeof name, "/cell_%016llx", (unsigned long long)key);
            hw_capture_write(std::string(dir) + name, 4, 4, ts);
        }
    }
}

/* XMEN2_PLANE_DUMP=DIR: a plane A that is not a streamed map (m8(FFC79E) == 0: the Space stages' walls), the whole plane
   as the VDP holds it (its name table, tiles and palette) -> DIR/<scene>_<hash>_planeA.png (1x) + .txt (the words), once
   per name table content. For making its HD art */
static void plane_dump(void)
{
    static const char *dir = getenv("XMEN2_PLANE_DUMP");
    if (!dir || !s_vram || !s_pos[0].patches.empty() || scene_name().find("Space") == std::string::npos) return;
    const GVDP *v = &g_machine.vdp;
    const int r16 = v->reg[16];
    const int pw = (r16 & 3) == 3 ? 128 : (r16 & 3) == 1 ? 64 : 32, ph = ((r16 >> 4) & 3) == 3 ? 128 : ((r16 >> 4) & 3) == 1 ? 64 : 32;
    const uint32_t base = ((uint32_t)v->reg[2] & 0x38u) << 10;
    uint64_t hash = 0xCBF29CE484222325ull;
    std::vector<uint16_t> words((size_t)pw * ph);
    for (int i = 0; i < pw * ph; i++) {
        const uint32_t a = (base + 2u * (uint32_t)i) & 0xFFFEu;
        words[(size_t)i] = (uint16_t)(s_vram[a] << 8 | s_vram[a + 1]);
        hash = (hash ^ words[(size_t)i]) * 0x100000001B3ull;
    }
    static std::unordered_set<uint64_t> done;
    if (!done.insert(hash).second) return;
    std::vector<uint32_t> img((size_t)pw * 8 * ph * 8, 0);
    for (int cy = 0; cy < ph; cy++)
        for (int cx = 0; cx < pw; cx++) {
            const uint16_t wd = words[(size_t)cy * pw + cx];
            const int tile = wd & 2047, pal = (wd >> 13) & 3; const bool hf = (wd >> 11) & 1, vf = (wd >> 12) & 1;
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++) {
                    const int sx = hf ? 7 - x : x, sy = vf ? 7 - y : y;
                    const uint8_t b = s_vram[(tile * 32 + sy * 4 + (sx >> 1)) & 0xFFFF];
                    const int nib = (sx & 1) ? (b & 15) : (b >> 4);
                    if (nib) img[(size_t)(cy * 8 + y) * pw * 8 + cx * 8 + x] = s_cram_copy[pal * 16 + nib] | 0xFF000000u;
                }
        }
    char name[400];
    snprintf(name, sizeof name, "%s/%s_%08x_planeA", dir, scene_name().c_str(), (unsigned)(hash ^ hash >> 32));
    write_png(std::string(name) + ".png", img.data(), pw * 8, ph * 8, pw * 8);
    if (FILE *f = fopen((std::string(name) + ".txt").c_str(), "w")) {
        fprintf(f, "%d %d f%llu\n", pw, ph, (unsigned long long)machine_frame_no());
        for (int i = 0; i < pw * ph; i++) fprintf(f, "%04x%c", words[(size_t)i], (i % pw) == pw - 1 ? '\n' : ' ');
        fclose(f);
    }
}

namespace xm { void mem_store_slow(uint32_t off, int w, uint32_t v); }
/* XMEN2_P1_WARP=frame:x:y (tests): player 1 put at world pixel x, y at that runner frame (to reach a place the scripts don't) */
static void p1_warp(void)
{
    /* XMEN2_P1_WARP=frame:x:y[:step]: from that frame player 1 walks there step pixels a frame (the camera follows) */
    static long long wf = -1; static int wx, wy, ws = 6; static bool init = false, done = false;
    if (!init) { init = true; if (const char *e = getenv("XMEN2_P1_WARP")) if (sscanf(e, "%lld:%d:%d:%d", &wf, &wx, &wy, &ws) < 3) wf = -1; }
    const uint32_t a = 0xFFEAA8u;
    if (getenv("XMEN2_P1_LOG") && machine_frame_no() % 60 == 0) fprintf(stderr, "[p1] f%llu x=%d y=%d px=%d py=%d cam=%d,%d\n", (unsigned long long)machine_frame_no(), (int)(int32_t)m32(a+8)>>8, (int)(int32_t)m32(a+12)>>8, (int16_t)m16(a+0x10), (int16_t)m16(a+0x12), (int16_t)m16(0xFFC732), (int16_t)m16(0xFFC730));
    if (wf < 0 || done || machine_frame_no() < (uint64_t)wf) return;
    int cx = (int)(int32_t)m32(a + 0x08) >> 8, cy = (int)(int32_t)m32(a + 0x0C) >> 8;
    int nx = cx < wx ? std::min(wx, cx + ws) : std::max(wx, cx - ws);
    int ny = cy < wy ? std::min(wy, cy + ws) : std::max(wy, cy - ws);
    const uint32_t o = a & 0xFFFFu;
    xm::mem_store_slow(o + 0x08, 4, (uint32_t)nx << 8); xm::mem_store_slow(o + 0x0C, 4, (uint32_t)ny << 8);

    if (nx == wx && ny == wy) { done = true; fprintf(stderr, "[warp] f%llu p1 at %d,%d\n", (unsigned long long)machine_frame_no(), nx, ny); }
}

void hd_frame_end(int w, int h)
{
    plane_dump();
    p1_warp();
    if (!s_in_frame) return;
    hw_overlays_begin();
    {   /* XMEN2_PROBE=x,y: the tag of a 1x pixel (layer, tile, palette) at the end of the frame */
        static const char *pr = getenv("XMEN2_PROBE");
        int px, py;
        if (pr && sscanf(pr, "%d,%d", &px, &py) == 2 && py >= 0 && py < FB_H && !s_rows.empty() && px < s_rows[py].n && (getenv("XMEN2_PROBE_F") ? machine_frame_no() == (uint64_t)atoll(getenv("XMEN2_PROBE_F")) : machine_frame_no() % 300 == 0)) {
            uint32_t t = s_rows[py].tags[px];
            fprintf(stderr, "[probe] f%llu %d,%d layer %u tile %u pal %u pri %u\n", (unsigned long long)machine_frame_no(), px, py,
                    (unsigned)GVDP_TAG_LAYER(t), (unsigned)GVDP_TAG_TILE(t), (unsigned)GVDP_TAG_PAL(t), (unsigned)((t >> 23) & 1));
        }
    }
    {   /* XMEN2_PROBE_MAP=x0,y0,x1,y1 (+XMEN2_PROBE_F): the layer of each 1x pixel there, and the sprite tiles */
        static const char *pm = getenv("XMEN2_PROBE_MAP");
        int x0, y0, x1, y1;
        if (pm && sscanf(pm, "%d,%d,%d,%d", &x0, &y0, &x1, &y1) == 4 && getenv("XMEN2_PROBE_F") &&
            machine_frame_no() == (uint64_t)atoll(getenv("XMEN2_PROBE_F")) && !s_rows.empty()) {
            std::map<int, int> tiles;
            for (int y = y0; y <= y1 && y < FB_H; y++) {
                char line[512]; int k = 0;
                for (int x = x0; x <= x1 && x < s_rows[y].n && k < 500; x++) {
                    uint32_t t = s_rows[y].tags[x]; int L = t ? (int)GVDP_TAG_LAYER(t) : 0;
                    line[k++] = (char)('0' + L);
                    if (L == 3) tiles[(int)GVDP_TAG_TILE(t)]++;
                }
                line[k] = 0; fprintf(stderr, "[map] %3d %s\n", y, line);
            }
            for (auto &kv : tiles) fprintf(stderr, "[map] tile %d: %d px, dither %d\n", kv.first, kv.second, s_dither_col[kv.first & 2047]);
        }
    }
    rows_draw();
    shadow_frame(h);
    {   /* XMEN2_P1_LEAK: sprite pixels near player 1's tiles that are not counted as his (shown 1x) */
        static const bool leak = getenv("XMEN2_P1_LEAK") != nullptr;
        if (leak && s_pd.valid && s_pd.ov) {
            std::map<int, int> off;
            for (int y = 0; y < h && y < FB_H; y++)
                for (int x = 0; x < s_rows[y].n; x++) {
                    uint32_t t = s_rows[y].tags[x];
                    if (GVDP_TAG_LAYER(t) != 3) continue;
                    int d = (int)GVDP_TAG_TILE(t) - s_pd.tile0;
                    if (d >= s_pd.nt && d < 160) off[d]++;
                    if (d < 0 && d > -64) off[d]++;
                }
            if (!off.empty()) {
                fprintf(stderr, "[p1leak] f%llu def=%lx frame=%d tile0=%d nt=%d stamp=%llu:", (unsigned long long)machine_frame_no(), s_pd.def, s_pd.frame, s_pd.tile0, s_pd.nt, (unsigned long long)s_pd.stamp);
                for (auto &kv : off) fprintf(stderr, " %d:%d", kv.first, kv.second);
                fprintf(stderr, "\n");
            }
        }
    }
    fx_frame(h);
    s_in_frame = false;
    hw_capture();
    if (s_snap_on) { s_snap_on = false; snapshot_write(w, h); }
    /* the game redraws its sprite list only on some frames: player 1's last draw stays good while his tiles are on screen */
    s_p1_px_prev = s_p1_px_cur; s_p1_px_cur = 0;
    if (s_pd.valid && !s_p1_px_prev && machine_frame_no() > s_pd.stamp + 2) { s_pd.valid = false; s_pd.ov = nullptr; }
    if (s_miss_on && !s_miss_tiles.empty()) {
        static std::unordered_set<long long> reported;
        long long k = ((long long)s_p1_def << 16) | (s_p1_frame & 0xFFFF);
        if (reported.insert(k).second)
            fprintf(stderr, "[hdmiss] f%llu def=%lx frame=%d missing=%zu of %zu tiles\n", (unsigned long long)machine_frame_no(), s_p1_def, s_p1_frame,
                    s_miss_tiles.size(), s_p1_tiles_seen.size());
    }
    if (s_snap_on) { s_snap_on = false; snapshot_write(w, h); }
    if (s_level_req) { s_level_req = false; level_export(); }
}

bool hd_buffer_for(const uint32_t *fb1x, HdBuffer *out)
{
    if (!hd_enabled() || !s_ready) return false;
    if (g_opt.hd_textures <= 0) return false;   /* hd_dump alone shows the 1x picture */
    for (int i = 0; i < 4; i++)
        if (s_t[i].fb == fb1x && !s_t[i].hd.empty()) { out->px = s_t[i].hd.data(); out->scale = hd_scale(); return true; }
    return false;
}

void hd_osd_into(const uint32_t *orig1x, const uint32_t *over1x, int stride, int w, int h, uint32_t *hd, int hd_stride)
{
    const int S = hd_scale();
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = over1x[(size_t)y * stride + x];
            if (c == orig1x[(size_t)y * stride + x]) continue;
            for (int by = 0; by < S; by++)
                for (int bx = 0; bx < S; bx++) hd[(size_t)(y * S + by) * hd_stride + x * S + bx] = c;
        }
}

void hd_shot_if_wanted(uint64_t frame)
{
    pose_sweep_step(frame);
    static const char *snaps = getenv("XMEN2_HD_SNAPS");   /* n,m: F8 is pressed after runner frame n (frame n+1 is saved) */
    if (snaps && hd_enabled())
        for (const char *s = snaps; *s;) {
            char *e;
            unsigned long long n = strtoull(s, &e, 10);
            if (e == s) break;
            if (n == frame) s_snap_req = true;
            s = *e ? e + 1 : e;
        }
    static const char *levels = getenv("XMEN2_HD_LEVELS");   /* n,m: the level maps are saved after runner frame n */
    if (levels && hd_enabled())
        for (const char *s = levels; *s;) {
            char *e;
            unsigned long long n = strtoull(s, &e, 10);
            if (e == s) break;
            if (n == frame) s_level_req = true;
            s = *e ? e + 1 : e;
        }
    static const char *list = getenv("XMEN2_HD_SHOTS"), *dir = getenv("XMEN2_DUMP_DIR");
    if (!list || !dir || !hd_enabled() || s_t[0].hd.empty()) return;
    for (const char *s = list; *s;) {
        char *e;
        unsigned long long n = strtoull(s, &e, 10);
        if (e == s) break;
        if (n == frame) {
            char path[600];
            snprintf(path, sizeof path, "%s/hd%06llu.png", dir, n);
            int S = hd_scale();
            write_png(path, s_t[0].hd.data(), machine_screen_width() * S, machine_screen_height() * S, FB_W * S);
        }
        s = *e ? e + 1 : e;
    }
}
