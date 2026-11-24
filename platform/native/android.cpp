/* android.cpp - the Android build's own parts (only compiled there; android/make_project.py):
 *   android_prepare  the app's data (the ROM and the HD pack, from the APK's assets on the first start, then from
 *                    the app's storage), the touch menu (character, stage, HD, lives, wide view; the game then starts
 *                    straight in the stage), and the command line it hands to main()
 *   touch_*          the on-screen pad during play: a D-pad on the left, A B C on the right, START at the top
 */
#if defined(__ANDROID__)
#include <SDL.h>
#include <jni.h>
#include <android/log.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"
#include "stb_image.h"
#include <algorithm>
#include <map>
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"
#include "launcher_fonts.h"
#include "android_menu_ui.h"
#include "hd_pack.h"
#include "../../segagenesisrecomp/runner/video/genesis_bus.h"
#include "xmen2_options.h"
extern "C" {
#include "../../segagenesisrecomp/runner/audio.h"
}
void options_toggle_widescreen(void);
extern "C" int g_hd_fx_user;
extern "C" int g_hd_snow_user, g_hd_haze_user, g_hd_fx_user;

#define LOG(...) do { __android_log_print(ANDROID_LOG_INFO, "xmen2", __VA_ARGS__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)
#include <signal.h>
#include <dlfcn.h>
#include <unwind.h>
#include <fcntl.h>
#include <time.h>

static int s_log_fd = -1;

static void wr(const char *t) { if (s_log_fd >= 0) { ssize_t r = write(s_log_fd, t, strlen(t)); (void)r; } }

static bool mkdirs(const std::string &path);
struct BtState { int n; };
static _Unwind_Reason_Code bt_step(struct _Unwind_Context *ctx, void *arg)
{
    BtState *st = (BtState *)arg;
    uintptr_t pc = _Unwind_GetIP(ctx);
    if (!pc || st->n++ > 40) return _URC_END_OF_STACK;
    Dl_info di;
    char line[400];
    if (dladdr((void *)pc, &di) && di.dli_fname) {
        const char *f = strrchr(di.dli_fname, '/');
        snprintf(line, sizeof line, "  #%02d %s +0x%lx %s\n", st->n, f ? f + 1 : di.dli_fname, (unsigned long)(pc - (uintptr_t)di.dli_fbase),
                 di.dli_sname ? di.dli_sname : "");
    } else snprintf(line, sizeof line, "  #%02d 0x%lx\n", st->n, (unsigned long)pc);
    wr(line);
    return _URC_NO_REASON;
}

static void crash_handler(int sig, siginfo_t *si, void *)
{
    char line[160];
    snprintf(line, sizeof line, "\n*** CRASH signal %d at address %p\n", sig, si ? si->si_addr : nullptr);
    wr(line);
    BtState st = { 0 };
    _Unwind_Backtrace(bt_step, &st);
    wr("*** end\n");
    signal(sig, SIG_DFL);
    raise(sig);
}

static void log_open(void)
{
    const char *dirs[] = { "/storage/emulated/0/Android/media/com.xmen2.hd", "/sdcard/Android/media/com.xmen2.hd" };
    for (const char *d : dirs) {
        mkdirs(d);
        std::string f = std::string(d) + "/xmen2_log.txt";
        rename(f.c_str(), (std::string(d) + "/xmen2_log_anterior.txt").c_str());   /* the run before (a crash's backtrace) stays */
        int fd = open(f.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { s_log_fd = fd; break; }
    }
    if (s_log_fd < 0) return;
    dup2(s_log_fd, 2);
    dup2(s_log_fd, 1);
    setvbuf(stderr, nullptr, _IONBF, 0);
    setvbuf(stdout, nullptr, _IONBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    static char altstack[65536];
    stack_t ss = { altstack, 0, sizeof altstack };
    sigaltstack(&ss, nullptr);
    for (int sg : { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE }) sigaction(sg, &sa, nullptr);
    time_t now = time(nullptr);
    fprintf(stderr, "X-Men 2 HD log, %s", ctime(&now));
}

static std::string s_base;
static bool mkdirs(const std::string &path);
static float s_pad_scale = 1.0f, s_pad_alpha = 1.0f;
static int s_volume = 100;
static int s_audio_drv = 0;   /* the sound's way out: 0 OpenSL ES, 1 AAudio, 2 Java AudioTrack */
static const char *const k_audio_drv[] = { "openslES", "AAudio", "android" };
static const char *const k_audio_drv_name[] = { "OpenSL ES", "AAudio", "Java" };   /* after tr(T_P_AUDIO_OUT) */
static bool s_menu_req, s_settings_applied;

static void settings_load(void)
{
    FILE *f = fopen((s_base + "/ui.txt").c_str(), "r");
    if (!f) return;
    int snow = 1, haze = 1, drv = 0, fx = 1;
    if (fscanf(f, "%f %f %d %d %d %d %d", &s_pad_scale, &s_pad_alpha, &s_volume, &snow, &haze, &drv, &fx) >= 3) { g_hd_snow_user = snow; g_hd_haze_user = haze; g_hd_fx_user = fx; }
    if (drv >= 0 && drv < 3) s_audio_drv = drv;
    fclose(f);
}

static void settings_save(void)
{
    if (FILE *f = fopen((s_base + "/ui.txt").c_str(), "w")) {
        fprintf(f, "%.3f %.3f %d %d %d %d %d\n", s_pad_scale, s_pad_alpha, s_volume, g_hd_snow_user, g_hd_haze_user, s_audio_drv, g_hd_fx_user);
        fclose(f);
    }
}

/* the menus' language: <storage>/lang.txt ("pt", "en", ...); none yet: the phone's */
static void lang_load(void)
{
    char b[16] = {};
    if (FILE *f = fopen((s_base + "/lang.txt").c_str(), "r")) { if (!fgets(b, sizeof b, f)) b[0] = 0; fclose(f); }
    int l = menu_lang_from_code(b);
    g_menu_lang = l >= 0 ? l : menu_lang_default();
}
static void lang_save(void)
{
    if (FILE *f = fopen((s_base + "/lang.txt").c_str(), "w")) { fprintf(f, "%s\n", menu_lang_code(g_menu_lang)); fclose(f); }
}

static bool mkdirs(const std::string &path)
{
    for (size_t i = 1; i <= path.size(); i++)
        if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
    return true;
}

static long file_size(const std::string &p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0 ? (long)st.st_size : -1;
}

/* assets/manifest.txt: "size path" per line; each file is copied to the app's storage once (or when its size changed) */
static std::vector<std::pair<std::string, long>> manifest(void)
{
    std::vector<std::pair<std::string, long>> out;
    SDL_RWops *rw = SDL_RWFromFile("manifest.txt", "rb");
    if (!rw) return out;
    Sint64 n = SDL_RWsize(rw);
    std::string text((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) SDL_RWread(rw, &text[0], 1, (size_t)n);
    SDL_RWclose(rw);
    size_t at = 0;
    while (at < text.size()) {
        size_t e = text.find('\n', at);
        std::string line = text.substr(at, e == std::string::npos ? std::string::npos : e - at);
        at = e == std::string::npos ? text.size() : e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t sp = line.find(' ');
        if (sp == std::string::npos) continue;
        out.push_back({ line.substr(sp + 1), atol(line.substr(0, sp).c_str()) });
    }
    return out;
}

static bool copy_asset(const std::string &rel, const std::string &dst)
{
    SDL_RWops *in = SDL_RWFromFile(rel.c_str(), "rb");
    if (!in) return false;
    mkdirs(dst.substr(0, dst.rfind('/')));
    FILE *f = fopen((dst + ".part").c_str(), "wb");
    if (!f) { SDL_RWclose(in); return false; }
    static char buf[1 << 20];
    size_t n;
    while ((n = SDL_RWread(in, buf, 1, sizeof buf)) > 0) fwrite(buf, 1, n, f);
    fclose(f);
    SDL_RWclose(in);
    return rename((dst + ".part").c_str(), dst.c_str()) == 0;
}

/* ---- pictures of the interface (assets/ui, copied to the app's storage) -------------------------- */
static std::map<std::string, SDL_Texture *> s_ui;
static SDL_Renderer *s_ui_ren;
static SDL_Texture *ui_tex(SDL_Renderer *r, const std::string &name, int *w = nullptr, int *h = nullptr)
{
    if (r != s_ui_ren) { s_ui.clear(); s_ui_ren = r; }   /* another renderer: the old textures went with the old one */
    auto it = s_ui.find(name);
    SDL_Texture *t = nullptr;
    if (it != s_ui.end()) t = it->second;
    else {
        int iw, ih, c;
        unsigned char *d = stbi_load((s_base + "/ui/" + name).c_str(), &iw, &ih, &c, 4);
        if (d) {
            t = SDL_CreateTexture(r, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, iw, ih);
            if (t) { SDL_UpdateTexture(t, nullptr, d, iw * 4); SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND); SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear); }
            stbi_image_free(d);
        }
        s_ui[name] = t;
    }
    if (t && (w || h)) { int iw, ih; SDL_QueryTexture(t, nullptr, nullptr, &iw, &ih); if (w) *w = iw; if (h) *h = ih; }
    return t;
}
static const char *const k_hero_by_id[7] = { "beast", "cyclops", "gambit", "nightcrawler", "psylocke", "wolverine", "magneto" };   /* the game's ids */

/* ---- the menu ------------------------------------------------------------------------------------ */
typedef MenuChoice Choice;   /* android_menu_ui.h */
static const Choice k_chars[] = { { "Wolverine (HD)", "wolverine" }, { "Cyclops", "cyclops" }, { "Beast", "beast" },
    { "Gambit", "gambit" }, { "Nightcrawler", "nightcrawler" }, { "Psylocke", "psylocke" }, { "Magneto", "magneto" } };
static const Choice k_stages[] = { { "Sib\xC3\xA9ria (HD)", "0" }, { "Sentinels", "sentinels" }, { "Sentinels B1", "sentinels_b1" },
    { "Avalon", "avalon" }, { "Bani Maza", "banimaza" }, { "Savage Land", "savage" }, { "Espa\xC3\xA7o", "space" }, { "Clone Factory", "clone" } };
static const Choice k_lives[] = { { "Normal", "0" }, { "5", "5" }, { "20", "20" }, { "Infinitas", "inf" } };

static bool big_button(const char *label, ImVec2 size, ImU32 col)
{
    ImGui::PushStyleColor(ImGuiCol_Button, col);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, col);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, (col & 0x00FFFFFF) | 0xFF000000);
    float need = ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2;
    bool shrink = size.x > 0 && need > size.x;   /* a long label (other languages): a smaller type, not cut */
    if (shrink) ImGui::PushFont(nullptr, ImGui::GetFontSize() * size.x / need);
    bool r = ImGui::Button(label, size);
    if (shrink) ImGui::PopFont();
    ImGui::PopStyleColor(3);
    return r;
}

static SDL_Texture *load_bg(SDL_Renderer *r, int *w, int *h)
{
    SDL_RWops *rw = SDL_RWFromFile("menu_bg.bmp", "rb");
    if (!rw) return nullptr;
    SDL_Surface *s = SDL_LoadBMP_RW(rw, 1);
    if (!s) return nullptr;
    *w = s->w; *h = s->h;
    SDL_Texture *t = SDL_CreateTextureFromSurface(r, s);
    SDL_FreeSurface(s);
    return t;
}

/* the player's own game file: the APK carries no ROM. SDLActivity.pickRom opens Android's file picker, checks the
   SHA-1 and writes files/rom.smd; files/rom_status.txt says how it went */
static bool rom_present(void) { return file_size(s_base + "/rom.smd") > 0; }
static std::string rom_status(void)
{
    std::string s;
    if (FILE *f = fopen((s_base + "/rom_status.txt").c_str(), "r")) {
        char b[256]; size_t n = fread(b, 1, sizeof b - 1, f); b[n] = 0; s = b; fclose(f);
    }
    return s;
}
static void pick_rom(void)
{
    remove((s_base + "/rom_status.txt").c_str());
    JNIEnv *env = (JNIEnv *)SDL_AndroidGetJNIEnv();
    jobject act = (jobject)SDL_AndroidGetActivity();
    if (!env || !act) return;
    jclass cls = env->GetObjectClass(act);
    jmethodID m = env->GetStaticMethodID(cls, "pickRom", "()V");
    if (m) env->CallStaticVoidMethod(cls, m); else env->ExceptionClear();
    env->DeleteLocalRef(cls); env->DeleteLocalRef(act);
}

/* the menu's pictures, for android_menu_ui.cpp */
static SDL_Renderer *s_menu_ren;
static SDL_Texture *menu_tex(const char *name, int *w, int *h) { return ui_tex(s_menu_ren, name, w, h); }

/* the menu and the first start's copying; false: the player left */
static bool run_menu(std::string *opts)
{
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    SDL_Window *win = SDL_CreateWindow("X-Men 2 HD", 0, 0, 0, 0, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Renderer *r = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC) : nullptr;
    if (!r) return false;
    int ww, wh;
    SDL_GetRendererOutputSize(r, &ww, &wh);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui_ImplSDL2_InitForSDLRenderer(win, r);
    ImGui_ImplSDLRenderer2_Init(r);
    menu_ui_init(r, wh);   /* android_menu_ui.cpp: the font, the style; the screens are drawn there */
    s_menu_ren = r;
    int bw = 0, bh = 0;
    SDL_Texture *bg = load_bg(r, &bw, &bh);

    /* the first start: the data out of the APK */
    std::vector<std::pair<std::string, long>> todo;
    for (auto &f : manifest())
        if (file_size(s_base + "/" + f.first) != f.second) todo.push_back(f);
    size_t done = 0;
    MenuUi ui;   /* hero, stage, lives, HD, wide view: chosen in android_menu_ui.cpp */
    hdpack_check(s_base + "/hdtex");   /* the HD pack from GitHub: checked while the menu shows */
    bool play = false, quit = false;
    int lang_saved = g_menu_lang;
    while (!play && !quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL2_ProcessEvent(&e);
            if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_AC_BACK)) quit = true;
        }
        if (done < todo.size()) {                     /* a few files per frame keeps the screen alive */
            Uint32 t0 = SDL_GetTicks();
            while (done < todo.size() && SDL_GetTicks() - t0 < 30) {
                if (!copy_asset(todo[done].first, s_base + "/" + todo[done].first)) LOG("cannot copy %s", todo[done].first.c_str());
                done++;
            }
        }
        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        SDL_GetRendererOutputSize(r, &ww, &wh);
        if (done < todo.size()) menu_ui_copying(ww, wh, bg, todo.empty() ? 1.0f : (float)done / (float)todo.size());
        else if (int ph = hdpack_phase(); ph == HDP_OFFER || ph == HDP_DOWNLOADING || ph == HDP_FAILED) {
            int a = menu_ui_pack(ww, wh, bg, ph == HDP_DOWNLOADING ? 1 : ph == HDP_FAILED ? 2 : 0, hdpack_need_bytes(),
                                 hdpack_has_pack(), hdpack_progress());
            if (a == 1) hdpack_download();
            else if (a == 2) hdpack_skip();
            else if (a == 3) hdpack_cancel();
        } else if (const char *upd = hdpack_app_update()) {   /* a newer release on GitHub */
            int a = menu_ui_update(ww, wh, bg, upd);
            if (a == 1) { SDL_OpenURL(hdpack_app_url()); hdpack_app_dismiss(); }
            else if (a == 2) hdpack_app_dismiss();
        } else if (!rom_present()) {   /* first the player's own copy of the game */
            std::string st = rom_status();
            if (menu_ui_need_rom(ww, wh, bg, st.c_str())) pick_rom();
        } else if (menu_ui_main(ww, wh, &ui, menu_tex, k_chars, (int)(sizeof k_chars / sizeof *k_chars), k_stages,
                                (int)(sizeof k_stages / sizeof *k_stages), k_lives, (int)(sizeof k_lives / sizeof *k_lives)))
            play = true;
        ImGui::Render();
        SDL_SetRenderDrawColor(r, 8, 10, 20, 255);
        SDL_RenderClear(r);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), r);
        SDL_RenderPresent(r);
        if (g_menu_lang != lang_saved) { lang_saved = g_menu_lang; lang_save(); }   /* the picker changed it */
    }
    if (hdpack_phase() == HDP_DOWNLOADING) hdpack_cancel();
    const int ch = ui.ch, stg = ui.stg, lives = ui.lives;
    const bool hd = ui.hd, wide = ui.wide;
    char b[256];
    snprintf(b, sizeof b, "start_char=%s,start_stage=%s,lives=%s,hd_textures=%s,widescreen=%s,high_fps=0,magneto=%s", k_chars[ch].value,
             k_stages[stg].value, k_lives[lives].value, hd ? "3" : "0", wide ? "16:9" : "0",
             strcmp(k_chars[ch].value, "magneto") ? "0" : "1");   /* Magneto chosen: he stays in the later selects */
    *opts = b;
    menu_ui_shutdown();
    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    if (bg) SDL_DestroyTexture(bg);
    SDL_DestroyRenderer(r);
    SDL_DestroyWindow(win);
    return play;
}

/* main() calls this first: the command line for the game, or false when the player left the menu */
bool android_prepare(int *argc, char ***argv)
{
    log_open();
    LOG("android_prepare: start");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) return false;
    const char *ext = SDL_AndroidGetExternalStoragePath();
    s_base = ext ? ext : SDL_AndroidGetInternalStoragePath();
    mkdirs(s_base);
    chdir(s_base.c_str());
    setenv("XMEN2_HD_DIR", (s_base + "/hdtex").c_str(), 1);
    settings_load();
    lang_load();
    LOG("language: %s", menu_lang_code(g_menu_lang));
    SDL_SetHint(SDL_HINT_AUDIODRIVER, k_audio_drv[s_audio_drv]);   /* before the game opens the sound */
    LOG("audio driver wanted: %s", k_audio_drv[s_audio_drv]);
    std::string opts;
    LOG("storage: %s", s_base.c_str());
    if (!run_menu(&opts)) { LOG("menu: left"); return false; }
    LOG("menu: play %s", opts.c_str());
    static std::vector<std::string> args;
    static std::vector<char *> av;
    args = { s_base + "/xmen2", s_base + "/rom.smd", "--no-launcher", "--options", opts };
    for (auto &a : args) av.push_back(&a[0]);
    av.push_back(nullptr);
    *argc = (int)args.size();
    *argv = av.data();
    LOG("start: %s", opts.c_str());
    return true;
}

/* ---- the touch pad -------------------------------------------------------------------------------- */
struct Finger { SDL_FingerID id; float x, y; };
static std::vector<Finger> s_fingers;
static int s_w = 1, s_h = 1;

static void menu_button(int w, int h, float *x, float *y, float *r)
{
    *r = h * 0.055f; *x = w - *r * 1.6f; *y = *r * 1.6f;
}

void touch_event(const SDL_Event &e)
{
    if (e.type == SDL_FINGERDOWN) {
        float bx, by, br;
        menu_button(s_w, s_h, &bx, &by, &br);
        float dx = e.tfinger.x * s_w - bx, dy = e.tfinger.y * s_h - by;
        if (dx * dx + dy * dy < br * br * 2.5f) { s_menu_req = true; return; }
    }
    if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_AC_BACK) { s_menu_req = true; return; }
    if (e.type == SDL_FINGERDOWN || e.type == SDL_FINGERMOTION) {
        for (auto &f : s_fingers)
            if (f.id == e.tfinger.fingerId) { f.x = e.tfinger.x; f.y = e.tfinger.y; return; }
        s_fingers.push_back({ e.tfinger.fingerId, e.tfinger.x, e.tfinger.y });
    } else if (e.type == SDL_FINGERUP) {
        for (size_t i = 0; i < s_fingers.size(); i++)
            if (s_fingers[i].id == e.tfinger.fingerId) { s_fingers.erase(s_fingers.begin() + i); break; }
    }
}

/* the layout in pixels of the output (fractions of the height so it suits any phone) */
struct Btn { float x, y, r; uint16_t bit; uint32_t col; const char *name; };
static void layout(int w, int h, float *dx, float *dy, float *dr, Btn b[4])
{
    float u = (float)h * s_pad_scale;
    *dr = u * 0.17f; *dx = u * 0.26f; *dy = h - u * 0.27f;
    float br = u * 0.085f;
    b[0] = { w - u * 0.53f, h - u * 0.17f, br, GPAD_A, 0x3060E0, "A" };
    b[1] = { w - u * 0.33f, h - u * 0.27f, br, GPAD_B, 0x30C040, "B" };
    b[2] = { w - u * 0.13f, h - u * 0.40f, br, GPAD_C, 0xE04040, "C" };
    u = (float)h;
    b[3] = { w * 0.5f, u * 0.07f, u * 0.05f, GPAD_START, 0xC0C0C0, "START" };
}

extern "C" int players_hud_char(int k);
extern "C" int hd_p1_hero(void);   /* hd.cpp */   /* players.cpp: each player's character this frame, -1 none */

uint16_t touch_pad(void)
{
    float dx, dy, dr; Btn b[4];
    layout(s_w, s_h, &dx, &dy, &dr, b);
    uint16_t p = 0;
    for (const Finger &f : s_fingers) {
        float x = f.x * s_w, y = f.y * s_h;
        float ox = x - dx, oy = y - dy, d = std::sqrt(ox * ox + oy * oy);
        if (d < dr * 1.6f && x < s_w * 0.45f) {        /* the D-pad: 8 directions, a small dead centre */
            if (d > dr * 0.22f) {
                float a = std::atan2(oy, ox);          /* 0 = right, pi/2 = down */
                const float k = 0.3927f * 1.15f;       /* a little over 22.5 deg: diagonals are easy */
                if (std::fabs(a) < 3.1416f / 2 - k) p |= GPAD_RIGHT;
                if (std::fabs(a) > 3.1416f / 2 + k) p |= GPAD_LEFT;
                if (a > k && a < 3.1416f - k) p |= GPAD_DOWN;
                if (a < -k && a > -3.1416f + k) p |= GPAD_UP;
            }
            continue;
        }
        for (int i = 0; i < 4; i++) {
            float bx = x - b[i].x, by = y - b[i].y;
            if (bx * bx + by * by < b[i].r * b[i].r * 1.8f) p |= b[i].bit;
        }
    }
    return p;
}

static void circle(SDL_Renderer *r, float cx, float cy, float rad, uint32_t rgb, int a)
{
    a = (int)(a * s_pad_alpha);
    const int N = 40;
    SDL_Vertex v[N + 2];
    SDL_Color c = { (Uint8)(rgb >> 16), (Uint8)(rgb >> 8), (Uint8)rgb, (Uint8)a };
    v[0] = { { cx, cy }, c, { 0, 0 } };
    for (int i = 0; i <= N; i++) {
        float t = i * 6.2832f / N;
        v[i + 1] = { { cx + std::cos(t) * rad, cy + std::sin(t) * rad }, c, { 0, 0 } };
    }
    int idx[N * 3];
    for (int i = 0; i < N; i++) { idx[i * 3] = 0; idx[i * 3 + 1] = i + 1; idx[i * 3 + 2] = i + 2; }
    SDL_RenderGeometry(r, nullptr, v, N + 2, idx, N * 3);
}

/* every 5 s: the real frame rate and the audio's state, to the log */
static void perf_log(void)
{
    static Uint32 t0 = 0, frames = 0;
    static AudioStats last;
    frames++;
    Uint32 now = SDL_GetTicks();
    if (!t0) { t0 = now; audio_get_stats(&last); return; }
    if (now - t0 < 5000) return;
    AudioStats st;
    audio_get_stats(&st);
    const char *drv = SDL_GetCurrentAudioDriver();
    fprintf(stderr, "[perf] %.1f fps | audio %s: flushes %u underruns %u dropped %u, low %u ms, peak %d, volume %d\n",
            frames * 1000.0 / (now - t0), drv ? drv : "none", st.total_flushes - last.total_flushes,
            st.underrun_flushes - last.underrun_flushes, st.dropped_flushes - last.dropped_flushes, st.min_queued_bytes,
            audio_take_peak(), s_volume);
    last = st; frames = 0; t0 = now;
}

void touch_draw(SDL_Renderer *r, int w, int h)
{
    perf_log();
    s_w = w; s_h = h;
    float dx, dy, dr; Btn b[4];
    layout(w, h, &dx, &dy, &dr, b);
    uint16_t p = touch_pad();
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    circle(r, dx, dy, dr, 0x202030, 90);
    const float arm = dr * 0.62f;                       /* the D-pad's four arms */
    struct { float x, y; uint16_t bit; } arms[4] = { { dx, dy - arm, GPAD_UP }, { dx, dy + arm, GPAD_DOWN },
                                                      { dx - arm, dy, GPAD_LEFT }, { dx + arm, dy, GPAD_RIGHT } };
    for (auto &a : arms) circle(r, a.x, a.y, dr * 0.3f, 0xFFFFFF, (p & a.bit) ? 150 : 55);
    circle(r, dx, dy, dr * 0.18f, 0xFFFFFF, 40);
    for (int i = 0; i < 4; i++) circle(r, b[i].x, b[i].y, b[i].r, b[i].col, (p & b[i].bit) ? 200 : 85);
    {   /* each move's icon on its button, for the hero in play: A his power, B his attack, C the jump */
        int id = hd_p1_hero();                 /* the hero in play, from his animation */
        if (id < 0 || id > 6) id = players_hud_char(1);
        if (id < 0 || id > 6) id = g_opt.start_char > 0 ? g_opt.start_char - 1 : 5;
        const std::string hero = k_hero_by_id[id];
        const std::string names[3] = { "icon_" + hero + "_power.png", "icon_" + hero + "_attack.png", "icon_jump.png" };
        for (int i = 0; i < 3; i++) {
            SDL_Texture *t = ui_tex(r, names[i]);
            if (!t) continue;
            float rr = b[i].r * ((p & b[i].bit) ? 0.98f : 0.92f);
            SDL_FRect d = { b[i].x - rr, b[i].y - rr, rr * 2, rr * 2 };
            SDL_SetTextureAlphaMod(t, (Uint8)(255 * std::min(1.0f, s_pad_alpha * ((p & b[i].bit) ? 1.0f : 0.8f))));
            SDL_RenderCopyF(r, t, nullptr, &d);
        }
    }
    float mx, my, mr;                                   /* the menu button: three bars */
    menu_button(w, h, &mx, &my, &mr);
    float keep = s_pad_alpha; s_pad_alpha = 1.0f;
    circle(r, mx, my, mr, 0x101020, 150);
    SDL_SetRenderDrawColor(r, 255, 255, 255, 220);
    for (int i = -1; i <= 1; i++) {
        SDL_FRect bar = { mx - mr * 0.5f, my + i * mr * 0.36f - mr * 0.08f, mr, mr * 0.16f };
        SDL_RenderFillRectF(r, &bar);
    }
    s_pad_alpha = keep;
    if (!s_settings_applied) { s_settings_applied = true; audio_set_master_volume(s_volume); }
}

/* ---- the in-game menu: the game waits (host_input) while it is open ------------------------------- */
bool android_menu_wanted(void) { bool r = s_menu_req; s_menu_req = false; return r; }

/* the pause menu's pictures (portraits) */
static SDL_Renderer *s_pause_ren;
static SDL_Texture *pause_tex(const char *name, int *w, int *h) { return ui_tex(s_pause_ren, name, w, h); }

/* draw_game puts the last game picture on the renderer. false: the player chose to leave the game.
   The screen itself is android_menu_ui.cpp's menu_ui_pause (the start menu's look) */
bool android_ingame_menu(SDL_Renderer *r, void (*draw_game)(void))
{
    static bool ready = false;
    int ww, wh;
    SDL_GetRendererOutputSize(r, &ww, &wh);
    if (!ready) {
        ready = true;
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGui_ImplSDL2_InitForSDLRenderer(SDL_RenderGetWindow(r), r);
        ImGui_ImplSDLRenderer2_Init(r);
        menu_ui_init(r, wh);
    }
    s_pause_ren = r;
    audio_set_playback_enabled(0);
    s_fingers.clear();
    PauseUi ui;
    ui.hero = hd_p1_hero();
    if (ui.hero < 0 || ui.hero > 6) ui.hero = players_hud_char(1);
    if (ui.hero < 0 || ui.hero > 6) ui.hero = g_opt.start_char > 0 ? g_opt.start_char - 1 : 5;
    ui.hd = g_opt.hd_textures > 0; ui.wide = g_opt.widescreen != 0;
    ui.snow = g_hd_snow_user != 0; ui.haze = g_hd_haze_user != 0; ui.fx = g_hd_fx_user != 0;
    for (int i = 0; i < 5; i++) ui.k[i] = (i == 0 ? ui.hd : i == 1 ? ui.wide : i == 2 ? ui.snow : i == 3 ? ui.haze : ui.fx) ? 1.0f : 0.0f;
    ui.volume = (float)s_volume; ui.size = s_pad_scale * 100; ui.opacity = s_pad_alpha * 100;
    bool open = true, leave = false;
    Uint64 last = SDL_GetTicks64();
    while (open) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL2_ProcessEvent(&e);
            if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_AC_BACK) open = false;
            if (e.type == SDL_QUIT) { open = false; leave = true; }
        }
        Uint64 now = SDL_GetTicks64();
        ImGui::GetIO().DeltaTime = std::max(0.001f, std::min(0.1f, (now - last) / 1000.0f));
        last = now;
        ui.audio_name = k_audio_drv_name[s_audio_drv];
        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        int act = menu_ui_pause(ww, wh, &ui, pause_tex);
        ImGui::Render();
        if (act == PAUSE_CONTINUE) open = false;
        if (act == PAUSE_QUIT) { open = false; leave = true; }
        if (act == PAUSE_WIDE) options_toggle_widescreen();
        if (act == PAUSE_AUDIO) {   /* another way out for the sound, at once */
            s_audio_drv = (s_audio_drv + 1) % 3;
            audio_close();
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            SDL_SetHint(SDL_HINT_AUDIODRIVER, k_audio_drv[s_audio_drv]);
            int ok = SDL_InitSubSystem(SDL_INIT_AUDIO) == 0 && audio_reopen() == 0;
            const char *got = SDL_GetCurrentAudioDriver();
            fprintf(stderr, "[audio] driver %s: %s (%s)\n", k_audio_drv[s_audio_drv], ok ? "open" : "failed", got ? got : SDL_GetError());
            audio_set_master_volume(s_volume);
            audio_set_playback_enabled(0);
        }
        g_opt.hd_textures = ui.hd ? 3 : 0;   /* phones: 3x (less to draw and to send to the GPU each frame) */
        g_hd_snow_user = ui.snow; g_hd_haze_user = ui.haze; g_hd_fx_user = ui.fx;
        s_pad_scale = ui.size / 100; s_pad_alpha = ui.opacity / 100;
        int vol = (int)(ui.volume + 0.5f);
        if (vol != s_volume) { s_volume = vol; audio_set_master_volume(vol); }
        SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
        SDL_RenderClear(r);
        draw_game();
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), r);
        SDL_RenderPresent(r);
    }
    settings_save();
    audio_set_playback_enabled(1);
    return !leave;
}
#endif
