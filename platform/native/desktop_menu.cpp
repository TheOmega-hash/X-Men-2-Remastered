/* desktop_menu.cpp - the Android start menu (android_menu_ui.cpp: the hero big, the stage, lives, HD, wide view) on
 * the PC: a window of its own before the game's, the mouse and keyboard; its choice becomes the game's --options.
 * Shown on a plain start (no test script, no --no-launcher) or with --mobile-menu; --launcher keeps the old one.
 * The pictures: the ui/ folder beside the program, else XMEN2_UI_DIR, else the project's android/ui. */
#include "android_menu_ui.h"
#include "hd_pack.h"
#include "native.h"
#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"
#include "stb_image.h"
#include <SDL.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

std::string g_ui;
SDL_Renderer *g_ren;
std::map<std::string, SDL_Texture *> g_tex;

bool is_dir(const std::string &p) { struct stat st; return stat(p.c_str(), &st) == 0 && (st.st_mode & S_IFDIR); }

std::string find_ui(void)
{
    if (const char *e = getenv("XMEN2_UI_DIR"); e && is_dir(e)) return e;
    std::string base;
    if (char *b = SDL_GetBasePath()) { base = b; SDL_free(b); }
    for (const char *rel : { "ui", "../../../android/ui", "../../../../android/ui", "../../android/ui" })
        if (is_dir(base + rel)) return base + rel;
    return "";
}

SDL_Texture *tex(const char *name, int *w, int *h)
{
    SDL_Texture *t = nullptr;
    auto it = g_tex.find(name);
    if (it != g_tex.end()) t = it->second;
    else {
        int iw, ih, c;
        unsigned char *d = stbi_load((g_ui + "/" + name).c_str(), &iw, &ih, &c, 4);
        if (d) {
            t = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, iw, ih);
            if (t) { SDL_UpdateTexture(t, nullptr, d, iw * 4); SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND); SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear); }
            stbi_image_free(d);
        }
        g_tex[name] = t;
    }
    if (t && (w || h)) { int iw, ih; SDL_QueryTexture(t, nullptr, nullptr, &iw, &ih); if (w) *w = iw; if (h) *h = ih; }
    return t;
}

const MenuChoice k_chars[] = { { "Wolverine (HD)", "wolverine" }, { "Cyclops", "cyclops" }, { "Beast", "beast" },
    { "Gambit", "gambit" }, { "Nightcrawler", "nightcrawler" }, { "Psylocke", "psylocke" }, { "Magneto", "magneto" } };
const MenuChoice k_stages[] = { { "Sib\xC3\xA9ria (HD)", "0" }, { "Sentinels", "sentinels" }, { "Sentinels B1", "sentinels_b1" },
    { "Avalon", "avalon" }, { "Bani Maza", "banimaza" }, { "Savage Land", "savage" }, { "Espa\xC3\xA7o", "space" }, { "Clone Factory", "clone" } };
const MenuChoice k_lives[] = { { "Normal", "0" }, { "5", "5" }, { "20", "20" }, { "Infinitas", "inf" } };

std::string lang_path(void)
{
    std::string base;
    if (char *b = SDL_GetPrefPath("xmen2", "XMen2HD")) { base = b; SDL_free(b); }
    return base + "lang.txt";
}

/* the menu; false: the player closed it */
bool run(std::string *opts)
{
    if (SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) return false;
    g_ui = find_ui();
    if (g_ui.empty()) { fprintf(stderr, "[menu] no ui/ folder: the mobile menu needs its pictures\n"); return false; }
    g_menu_lang = menu_lang_default();
    if (FILE *f = fopen(lang_path().c_str(), "r")) {
        char b[16] = {}; if (fgets(b, sizeof b, f)) { b[strcspn(b, "\r\n")] = 0; int l = menu_lang_from_code(b); if (l >= 0) g_menu_lang = l; }
        fclose(f);
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    int mw = 1600, mh = 900;
    SDL_Rect usable;
    if (SDL_GetDisplayUsableBounds(0, &usable) == 0) {   /* a small screen (a 1366x768 laptop): what fits, still 16:9 */
        mw = std::min(mw, usable.w - 20);
        mh = std::min(mh, usable.h - 50);
        if (mw * 9 > mh * 16) mw = mh * 16 / 9; else mh = mw * 9 / 16;
    }
    SDL_Window *win = SDL_CreateWindow("X-Men 2 HD", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, mw, mh,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    SDL_Renderer *r = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC) : nullptr;
    if (!r) return false;
    g_ren = r;
    int ww, wh;
    SDL_GetRendererOutputSize(r, &ww, &wh);
    IMGUI_CHECKVERSION();
    ImGuiContext *prev = ImGui::GetCurrentContext();
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGui_ImplSDL2_InitForSDLRenderer(win, r);
    ImGui_ImplSDLRenderer2_Init(r);
    menu_ui_init(r, wh);
    MenuUi ui;
    bool play = false, quit = false;
    const int lang0 = g_menu_lang;
    /* the HD pack: checked while the menu shows; a new one is offered once (XMEN2_PACK_CHECK=0: never) */
    const char *hd_env = getenv("XMEN2_HD_DIR"), *pk = getenv("XMEN2_PACK_CHECK");
    if (!(pk && *pk == '0')) {
        std::string exe;   /* options_exe_dir isn't set yet (the options are read after this menu) */
        if (char *bp = SDL_GetBasePath()) { exe = bp; SDL_free(bp); }
        while (!exe.empty() && (exe.back() == '/' || exe.back() == '\\')) exe.pop_back();
        hdpack_check(hd_env && *hd_env ? std::string(hd_env) : exe + "/hdtex");
    }
    while (!play && !quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            ImGui_ImplSDL2_ProcessEvent(&e);
            if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_ESCAPE)) quit = true;
            if (e.type == SDL_KEYDOWN && (e.key.keysym.scancode == SDL_SCANCODE_RETURN || e.key.keysym.scancode == SDL_SCANCODE_KP_ENTER)) {
                int ph = hdpack_phase();
                if (ph != HDP_OFFER && ph != HDP_DOWNLOADING && ph != HDP_FAILED && !hdpack_app_update()) play = true;
            }
        }
        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        SDL_GetRendererOutputSize(r, &ww, &wh);
        const int ph = hdpack_phase();
        if (ph == HDP_OFFER && getenv("XMEN2_PACK_AUTO")) hdpack_download();   /* scripted installs and tests */
        if (ph == HDP_OFFER || ph == HDP_DOWNLOADING || ph == HDP_FAILED) {
            int mode = ph == HDP_DOWNLOADING ? 1 : ph == HDP_FAILED ? 2 : 0;
            int a = menu_ui_pack(ww, wh, nullptr, mode, hdpack_need_bytes(), hdpack_has_pack(), hdpack_progress());
            if (a == 1) hdpack_download();
            else if (a == 2) hdpack_skip();
            else if (a == 3) hdpack_cancel();
            play = false;
        } else if (const char *upd = hdpack_app_update()) {   /* a newer release on GitHub */
            int a = menu_ui_update(ww, wh, nullptr, upd);
            if (a == 1) { SDL_OpenURL(hdpack_app_url()); hdpack_app_dismiss(); }
            else if (a == 2) hdpack_app_dismiss();
            play = false;
        } else if (menu_ui_main(ww, wh, &ui, tex, k_chars, (int)(sizeof k_chars / sizeof *k_chars), k_stages,
                         (int)(sizeof k_stages / sizeof *k_stages), k_lives, (int)(sizeof k_lives / sizeof *k_lives)))
            play = true;
        ImGui::Render();
        SDL_SetRenderDrawColor(r, 8, 10, 20, 255);
        SDL_RenderClear(r);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), r);
        SDL_RenderPresent(r);
    }
    if (hdpack_phase() == HDP_DOWNLOADING) hdpack_cancel();   /* closed during the download: the parts done stay */
    if (g_menu_lang != lang0)
        if (FILE *f = fopen(lang_path().c_str(), "w")) { fputs(menu_lang_code(g_menu_lang), f); fclose(f); }
    char b[256];
    snprintf(b, sizeof b, "start_char=%s,start_stage=%s,lives=%s,hd_textures=%s,widescreen=%s,high_fps=0,magneto=%s",
             k_chars[ui.ch].value, k_stages[ui.stg].value, k_lives[ui.lives].value, ui.hd ? "4" : "0", ui.wide ? "16:9" : "0",
             strcmp(k_chars[ui.ch].value, "magneto") ? "0" : "1");
    *opts = b;
    menu_ui_shutdown();
    for (auto &kv : g_tex) if (kv.second) SDL_DestroyTexture(kv.second);
    g_tex.clear();
    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev);
    SDL_DestroyRenderer(r);
    SDL_DestroyWindow(win);
    return play;
}

}   // namespace

/* main() first (not on Android): the menu on a plain start or --mobile-menu; argv gets --no-launcher --options <choice>.
   false: the player closed the menu (the program ends) */
bool desktop_menu_prepare(int *argc, char ***argv)
{
    bool want = false, plain = true;
    for (int i = 1; i < *argc; i++) {
        const char *a = (*argv)[i];
        if (!strcmp(a, "--mobile-menu")) want = true;
        else if (!strcmp(a, "--benchmark") || !strcmp(a, "--input-script") || !strcmp(a, "--no-launcher") || !strcmp(a, "--launcher") ||
                 !strncmp(a, "--netplay", 9) || !strcmp(a, "--options") || !strcmp(a, "--session")) plain = false;
    }
    if (!want && !plain) return true;
    if (getenv("XMEN2_LAUNCHER_DRYRUN")) return true;
    std::string opts;
    if (!run(&opts)) return false;
    fprintf(stderr, "[menu] play %s\n", opts.c_str());
    static std::vector<std::string> args;
    static std::vector<char *> av;
    args.clear(); av.clear();
    for (int i = 0; i < *argc; i++) if (strcmp((*argv)[i], "--mobile-menu")) args.push_back((*argv)[i]);
    args.push_back("--no-launcher"); args.push_back("--options"); args.push_back(opts);
    for (auto &s : args) av.push_back(&s[0]);
    av.push_back(nullptr);
    *argc = (int)args.size();
    *argv = av.data();
    return true;
}
