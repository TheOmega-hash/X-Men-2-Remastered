/* android_menu_ui.h - the Android start menu's drawing (Dear ImGui draw lists; no JNI, so a Windows preview,
 * _tools/menu_preview, renders the same screens). android.cpp owns the window, the events and the choices. */
#pragma once
#include <SDL.h>
#include "android_menu_text.h"

/* the menus' language (LANG_*): set by the caller from <storage>/lang.txt or menu_lang_default(); the picker on
   the start menu's screens changes it */
extern int g_menu_lang;
const char *tr(int id);                      /* T_* in the current language */
int menu_lang_default(void);                 /* the phone's language when the menus have it, else Portuguese */
int menu_lang_from_code(const char *code);   /* "pt", "en-US", ... -> LANG_*, -1 none */
const char *menu_lang_code(int lang);        /* LANG_* -> "pt", "en", ... (for lang.txt) */
void menu_ui_lang_picker(bool open);         /* opens or closes the language list (the preview's pictures) */

struct MenuChoice { const char *label; const char *value; };

/* loads a picture of the app's ui/ folder (cached by the caller); w/h may be null */
typedef SDL_Texture *(*MenuTexFn)(const char *name, int *w, int *h);

struct MenuUi {
    int ch = 0, stg = 0, lives = 0;      /* indexes into the caller's tables */
    bool hd = true, wide = false;
    /* animation, kept between frames */
    float time = 0, hero_t = 1, stage_t = 1, hd_k = 1, wide_k = 0;
    int hero_dir = 1, stage_dir = 1, prev_ch = -1, prev_stg = -1;
};

/* after ImGui::CreateContext and the renderer backend's init: the font, the style, the glow picture */
void menu_ui_init(SDL_Renderer *r, int wh);
void menu_ui_shutdown(void);

/* one screen per frame, between ImGui::NewFrame and ImGui::Render. bg: the backdrop of the first two (may be null) */
void menu_ui_copying(int ww, int wh, SDL_Texture *bg, float progress);
bool menu_ui_need_rom(int ww, int wh, SDL_Texture *bg, const char *status);   /* true: open the file picker */
/* the HD pack (hd_pack.cpp): mode 0 the offer, 1 downloading (progress 0..1), 2 failed; bytes: the download's size,
   update: the folder already has art. Returns 0, 1 download, 2 skip/later, 3 cancel */
int menu_ui_pack(int ww, int wh, SDL_Texture *bg, int mode, long long bytes, bool update, float progress);
/* a newer release (tag): 0, 1 download (open its page), 2 later */
int menu_ui_update(int ww, int wh, SDL_Texture *bg, const char *tag);
bool menu_ui_main(int ww, int wh, MenuUi *s, MenuTexFn tex, const MenuChoice *chars, int nch,
                  const MenuChoice *stages, int nst, const MenuChoice *lives, int nl);   /* true: JOGAR */

/* the pause menu, over the frozen game picture (the caller draws the game, then ImGui). The switches and sliders
   change the fields; the return says what else to do */
enum PauseAction { PAUSE_NONE, PAUSE_CONTINUE, PAUSE_QUIT, PAUSE_WIDE, PAUSE_AUDIO };
struct PauseUi {
    int hero = 5;                                            /* the game's id: 0 beast .. 5 wolverine, 6 magneto */
    bool hd = true, wide = false, snow = true, haze = true, fx = true;
    float volume = 100, size = 100, opacity = 60;            /* % */
    const char *audio_name = nullptr;                        /* the sound output's name, on its chip */
    /* animation, kept while the menu is open */
    float time = 0, open_t = 0, quit_armed = 0, k[5] = { 1, 0, 1, 1, 1 };
};
int menu_ui_pause(int ww, int wh, PauseUi *s, MenuTexFn tex);   /* PauseAction */
