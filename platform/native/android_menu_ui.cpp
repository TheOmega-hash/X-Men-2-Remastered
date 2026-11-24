/* android_menu_ui.cpp - the Android start menu, drawn with Dear ImGui's draw lists (see android_menu_ui.h).
 * Everything is measured in u = 1/100 of the screen's height, so the layout holds from 4:3 to 21:9:
 *   top: the title; left: the chosen hero big, his name and line; right: a panel with the stage (an HD view,
 *   arrows, dots, swipe), lives (segments), HD and wide view (switches); bottom: the seven heroes as cards and JOGAR.
 */
#include "android_menu_ui.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "launcher_fonts.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

ImFont *g_font;
SDL_Texture *g_glow;
float U = 10;   /* 1/100 of the screen's height */

ImTextureID tid(SDL_Texture *t) { return (ImTextureID)(intptr_t)t; }
ImU32 alpha(ImU32 c, float a)
{
    int al = (int)(((c >> IM_COL32_A_SHIFT) & 0xFF) * a);
    return (c & ~IM_COL32_A_MASK) | ((ImU32)std::clamp(al, 0, 255) << IM_COL32_A_SHIFT);
}
ImU32 mix(ImU32 a, ImU32 b, float t)
{
    ImU32 r = 0;
    for (int s = 0; s < 32; s += 8) {
        float x = ((a >> s) & 0xFF) * (1 - t) + ((b >> s) & 0xFF) * t;
        r |= (ImU32)std::clamp((int)(x + 0.5f), 0, 255) << s;
    }
    return r;
}
float ease(float t) { t = std::clamp(t, 0.0f, 1.0f); return 1 - (1 - t) * (1 - t) * (1 - t); }

#include "android_menu_text.inc"

struct Hero { const char *value; int line; ImU32 accent; };
const Hero k_heroes[] = {
    { "wolverine", T_TAG_WOLVERINE, IM_COL32(255, 196, 40, 255) },
    { "cyclops", T_TAG_CYCLOPS, IM_COL32(255, 86, 86, 255) },
    { "beast", T_TAG_BEAST, IM_COL32(90, 150, 255, 255) },
    { "gambit", T_TAG_GAMBIT, IM_COL32(255, 84, 190, 255) },
    { "nightcrawler", T_TAG_NIGHTCRAWLER, IM_COL32(70, 140, 255, 255) },
    { "psylocke", T_TAG_PSYLOCKE, IM_COL32(186, 96, 255, 255) },
    { "magneto", T_TAG_MAGNETO, IM_COL32(230, 60, 80, 255) },
};
/* the stages whose names have a translation */
std::string plain(const char *label, bool *hd);
std::string stage_name(const MenuChoice &c, bool *hd)
{
    std::string s = plain(c.label, hd);
    if (!strcmp(c.value, "0")) return tr(T_STAGE_SIBERIA);
    if (!strcmp(c.value, "space")) return tr(T_STAGE_SPACE);
    return s;
}
/* the lives' choices: "0" normal and "inf" have words, the numbers stay */
const char *lives_name(const MenuChoice &c)
{
    if (!strcmp(c.value, "0")) return tr(T_LIVES_NORMAL);
    if (!strcmp(c.value, "inf")) return tr(T_LIVES_INF);
    return c.label;
}
const Hero &hero_of(const char *value)
{
    for (const Hero &h : k_heroes)
        if (!strcmp(h.value, value)) return h;
    return k_heroes[0];
}

/* "Wolverine (HD)" -> "Wolverine", hd = true */
std::string plain(const char *label, bool *hd)
{
    std::string s = label;
    size_t p = s.find(" (HD)");
    if (hd) *hd = p != std::string::npos;
    if (p != std::string::npos) s.erase(p);
    return s;
}
std::string upper(std::string s)
{
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'a' && c <= 'z') s[i] = (char)(c - 32);
        else if (c == 0xC3 && i + 1 < s.size()) {   /* UTF-8 a-grave .. thorn (not the division sign): their capitals */
            unsigned char d = (unsigned char)s[i + 1];
            if (d >= 0xA0 && d <= 0xBE && d != 0xB7) s[i + 1] = (char)(d - 0x20);
            i++;
        }
    }
    return s;
}

/* ---- text ---- */
ImVec2 tsize(float size, const char *s, float wrap = 0) { return g_font->CalcTextSizeA(size, FLT_MAX, wrap, s); }
void text(ImDrawList *dl, float size, ImVec2 p, ImU32 col, const char *s, float align = 0, bool bold = false, bool shadow = false, float wrap = 0)
{
    if (align != 0) p.x -= tsize(size, s, wrap).x * align;
    p = ImVec2(floorf(p.x), floorf(p.y));
    if (shadow) dl->AddText(g_font, size, ImVec2(p.x + size * 0.04f, p.y + size * 0.06f), alpha(IM_COL32(0, 0, 0, 170), ((col >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f), s, nullptr, wrap);
    dl->AddText(g_font, size, p, col, s, nullptr, wrap);
    if (bold) dl->AddText(g_font, size, ImVec2(p.x + std::max(1.0f, size * 0.035f), p.y), col, s, nullptr, wrap);
}
/* the largest size up to `size` at which s fits in w */
float fit(float size, const char *s, float w)
{
    float tw = tsize(size, s).x * 1.04f;
    return tw > w ? size * w / tw : size;
}
/* capitals with spacing between the letters (UTF-8) */
void spaced(ImDrawList *dl, float size, ImVec2 p, ImU32 col, const char *s, float track)
{
    for (const char *c = s, *e = s + strlen(s); c < e;) {
        unsigned int cp;
        int n = std::max(1, ImTextCharFromUtf8(&cp, c, e));
        char b[8] = {};
        memcpy(b, c, std::min(n, 7));
        dl->AddText(g_font, size, ImVec2(floorf(p.x), floorf(p.y)), col, b);
        p.x += tsize(size, b).x + track;
        c += n;
    }
}

/* ---- pictures ---- */
void image_cover(ImDrawList *dl, SDL_Texture *t, ImVec2 a, ImVec2 b, ImU32 col, float round = 0, ImDrawFlags fl = 0)
{
    if (!t) return;
    int tw = 1, th = 1;
    SDL_QueryTexture(t, nullptr, nullptr, &tw, &th);
    float W = b.x - a.x, H = b.y - a.y, sc = std::max(W / tw, H / th);
    float us = W / sc / tw, vs = H / sc / th;
    ImVec2 uv0(0.5f - us / 2, 0.5f - vs / 2), uv1(0.5f + us / 2, 0.5f + vs / 2);
    if (round > 0) dl->AddImageRounded(tid(t), a, b, uv0, uv1, col, round, fl);
    else dl->AddImage(tid(t), a, b, uv0, uv1, col);
}
void glow(ImDrawList *dl, ImVec2 c, ImVec2 r, ImU32 col)
{
    if (g_glow) dl->AddImage(tid(g_glow), ImVec2(c.x - r.x, c.y - r.y), ImVec2(c.x + r.x, c.y + r.y), ImVec2(0, 0), ImVec2(1, 1), col);
}
void vgrad(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 top, ImU32 bot) { dl->AddRectFilledMultiColor(a, b, top, top, bot, bot); }
void hgrad(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 l, ImU32 r) { dl->AddRectFilledMultiColor(a, b, l, r, r, l); }
/* a rounded rectangle filled top-to-bottom from c0 to c1 */
void rgrad(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 c0, ImU32 c1, float round)
{
    int v0 = dl->VtxBuffer.Size;
    dl->AddRectFilled(a, b, IM_COL32_WHITE, round);
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {   /* colour and alpha, both */
        ImDrawVert &v = dl->VtxBuffer[i];
        v.col = mix(c0, c1, std::clamp((v.pos.y - a.y) / std::max(1.0f, b.y - a.y), 0.0f, 1.0f));
    }
}

/* a tappable place; true when tapped */
bool tap(const char *id, ImVec2 a, ImVec2 b, bool *held = nullptr, bool *hover = nullptr)
{
    ImGui::SetCursorScreenPos(a);
    bool r = ImGui::InvisibleButton(id, ImVec2(std::max(1.0f, b.x - a.x), std::max(1.0f, b.y - a.y)));
    if (held) *held = ImGui::IsItemActive();
    if (hover) *hover = ImGui::IsItemHovered();
    return r;
}

/* a round arrow button; dir -1 left, +1 right */
bool arrow(ImDrawList *dl, const char *id, ImVec2 c, float r, int dir, ImU32 accent)
{
    bool held;
    bool hit = tap(id, ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), &held);
    dl->AddCircleFilled(c, r * (held ? 0.92f : 1.0f), held ? alpha(accent, 0.85f) : IM_COL32(10, 14, 28, 170), 40);
    dl->AddCircle(c, r * (held ? 0.92f : 1.0f), IM_COL32(255, 255, 255, 70), 40, std::max(1.0f, U * 0.18f));
    float a = r * 0.34f;
    ImVec2 p0(c.x - dir * a * 0.45f, c.y - a), p1(c.x + dir * a * 0.65f, c.y), p2(c.x - dir * a * 0.45f, c.y + a);
    dl->AddPolyline(std::vector<ImVec2>{ p0, p1, p2 }.data(), 3, IM_COL32_WHITE, 0, std::max(2.0f, U * 0.55f));
    return hit;
}

/* a horizontal swipe over [a,b]: the finger's offset while held; on release past the threshold, -1/+1 */
int swipe(const char *id, ImVec2 a, ImVec2 b, float *drag)
{
    ImGui::SetNextItemAllowOverlap();
    bool held;
    tap(id, a, b, &held);
    *drag = 0;
    float dx = ImGui::GetMouseDragDelta(0, 0).x;
    if (held) *drag = dx;
    if (ImGui::IsItemDeactivated() && fabsf(dx) > U * 6) return dx < 0 ? 1 : -1;
    return 0;
}

/* the big golden button */
bool cta(ImDrawList *dl, const char *id, ImVec2 a, ImVec2 b, const char *label, float tsz, float t, bool play_icon)
{
    bool held;
    bool hit = tap(id, a, b, &held);
    ImVec2 c((a.x + b.x) / 2, (a.y + b.y) / 2);
    float pulse = 0.5f + 0.5f * sinf(t * 3.2f);
    glow(dl, c, ImVec2((b.x - a.x) * 0.75f, (b.y - a.y) * 1.25f), IM_COL32(255, 170, 30, (int)(70 + 70 * pulse)));
    if (held) { float k = U * 0.4f; a.x += k; a.y += k; b.x -= k; b.y -= k; }
    float rd = U * 2.2f;
    dl->AddRectFilled(ImVec2(a.x, a.y + U * 0.6f), ImVec2(b.x, b.y + U * 0.6f), IM_COL32(120, 50, 0, 200), rd);
    rgrad(dl, a, b, held ? IM_COL32(240, 170, 40, 255) : IM_COL32(255, 222, 92, 255), held ? IM_COL32(220, 110, 10, 255) : IM_COL32(255, 140, 22, 255), rd);
    rgrad(dl, ImVec2(a.x + U * 0.5f, a.y + U * 0.35f), ImVec2(b.x - U * 0.5f, (a.y + b.y) / 2), IM_COL32(255, 255, 255, 90), IM_COL32(255, 255, 255, 0), rd * 0.8f);
    dl->AddRect(a, b, IM_COL32(255, 245, 200, 160), rd, 0, std::max(1.0f, U * 0.2f));
    float s = fit(tsz, label, (b.x - a.x) - (play_icon ? tsz * 1.6f : 0) - U * 3);
    ImVec2 ts = tsize(s, label);
    float ic = play_icon ? s * 0.62f : 0, gap = play_icon ? s * 0.45f : 0;
    float x = c.x - (ts.x + ic + gap) / 2, y = c.y - ts.y / 2;
    ImU32 ink = IM_COL32(40, 18, 0, 255);
    if (play_icon) {
        float h = ic * 0.95f;
        dl->AddTriangleFilled(ImVec2(x, c.y - h / 2), ImVec2(x, c.y + h / 2), ImVec2(x + ic, c.y), ink);
    }
    text(dl, s, ImVec2(x + ic + gap, y), ink, label, 0, true);
    return hit;
}

/* the backdrop: a picture filling the screen, darker to the left and at the bottom */
void backdrop(ImDrawList *dl, float W, float H, SDL_Texture *t, SDL_Texture *t_old, float k)
{
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(8, 10, 20, 255));
    if (t_old && k < 1) image_cover(dl, t_old, ImVec2(0, 0), ImVec2(W, H), IM_COL32_WHITE);
    if (t) image_cover(dl, t, ImVec2(0, 0), ImVec2(W, H), alpha(IM_COL32_WHITE, t_old ? k : 1));
}
void shade(ImDrawList *dl, float W, float H)
{
    hgrad(dl, ImVec2(0, 0), ImVec2(W, H), IM_COL32(4, 6, 16, 190), IM_COL32(4, 6, 16, 70));
    vgrad(dl, ImVec2(0, 0), ImVec2(W, U * 16), IM_COL32(0, 0, 0, 190), IM_COL32(0, 0, 0, 0));
    vgrad(dl, ImVec2(0, H * 0.66f), ImVec2(W, H), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 225));
}

/* "X-MEN 2" in gold, then CLONE WARS / HD REMASTER */
void title(ImDrawList *dl, float x, float y)
{
    const char *t = "X-MEN 2";
    float s = U * 8.2f;
    text(dl, s, ImVec2(x + U * 0.35f, y + U * 0.5f), IM_COL32(0, 0, 0, 150), t, 0, true);
    int v0 = dl->VtxBuffer.Size;
    text(dl, s, ImVec2(x, y), IM_COL32_WHITE, t, 0, true);
    ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, ImVec2(x, y + s * 0.2f), ImVec2(x, y + s * 0.95f),
                                                  IM_COL32(255, 238, 150, 255), IM_COL32(255, 150, 20, 255));
    float tx = x + tsize(s, t).x + U * 2.2f;
    dl->AddRectFilled(ImVec2(tx - U * 1.1f, y + s * 0.22f), ImVec2(tx - U * 0.8f, y + s * 0.92f), IM_COL32(255, 196, 40, 200));
    spaced(dl, U * 3.4f, ImVec2(tx, y + s * 0.2f), IM_COL32(240, 244, 255, 255), "CLONE WARS", U * 0.55f);
    spaced(dl, U * 2.3f, ImVec2(tx, y + s * 0.2f + U * 3.9f), IM_COL32(255, 200, 70, 230), "HD REMASTER", U * 0.62f);
}

/* the glass panel */
void panel(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 accent)
{
    float rd = U * 2.4f;
    dl->AddRectFilled(ImVec2(a.x, a.y + U * 0.8f), ImVec2(b.x, b.y + U * 0.8f), IM_COL32(0, 0, 0, 90), rd);
    rgrad(dl, a, b, IM_COL32(14, 18, 36, 215), IM_COL32(6, 8, 18, 230), rd);
    dl->AddRect(a, b, IM_COL32(255, 255, 255, 30), rd, 0, std::max(1.0f, U * 0.14f));
    hgrad(dl, ImVec2(a.x + rd, a.y), ImVec2((a.x + b.x) / 2 + (b.x - a.x) * 0.3f, a.y + std::max(2.0f, U * 0.32f)), accent, alpha(accent, 0));
}

void label(ImDrawList *dl, ImVec2 p, const char *s, ImU32 accent)
{
    dl->AddRectFilled(ImVec2(p.x, p.y + U * 0.35f), ImVec2(p.x + U * 0.45f, p.y + U * 2.35f), accent, U * 0.2f);
    spaced(dl, U * 2.3f, ImVec2(p.x + U * 1.2f, p.y), IM_COL32(205, 212, 235, 255), s, U * 0.35f);
}

/* a pill switch (k: 0 off .. 1 on, animated) */
void pill(ImDrawList *dl, ImVec2 a, ImVec2 b, float k, ImU32 accent)
{
    float r = (b.y - a.y) / 2;
    dl->AddRectFilled(a, b, mix(IM_COL32(60, 66, 86, 255), accent, k), r);
    float kx = a.x + r + (b.x - a.x - 2 * r) * k;
    dl->AddCircleFilled(ImVec2(kx, a.y + r + U * 0.15f), r * 0.78f, IM_COL32(0, 0, 0, 70), 30);
    dl->AddCircleFilled(ImVec2(kx, a.y + r), r * 0.78f, IM_COL32_WHITE, 30);
}

/* a whole card with a title, a line under it and a switch at the right: tapping anywhere flips it */
bool toggle(ImDrawList *dl, const char *id, ImVec2 a, ImVec2 b, const char *name, const char *sub, float k, ImU32 accent)
{
    bool held;
    bool hit = tap(id, a, b, &held);
    float rd = U * 1.8f;
    dl->AddRectFilled(a, b, held ? IM_COL32(255, 255, 255, 40) : IM_COL32(255, 255, 255, 16), rd);
    dl->AddRect(a, b, alpha(mix(IM_COL32(255, 255, 255, 40), accent, k), 0.4f + 0.5f * k), rd, 0, std::max(1.0f, U * 0.16f));
    float pw = U * 7.4f, ph = U * 4.0f, pad = U * 1.6f;
    ImVec2 pa(b.x - pad - pw, (a.y + b.y - ph) / 2);
    pill(dl, pa, ImVec2(pa.x + pw, pa.y + ph), k, accent);
    float tw = pa.x - a.x - pad - U * 1.0f;
    float s1 = fit(U * 3.1f, name, tw), s2 = fit(U * 2.2f, sub, tw);
    float th = s1 + U * 0.5f + s2, y = (a.y + b.y - th) / 2;
    text(dl, s1, ImVec2(a.x + pad, y), IM_COL32_WHITE, name, 0, true);
    text(dl, s2, ImVec2(a.x + pad, y + s1 + U * 0.5f), alpha(mix(IM_COL32(170, 178, 200, 255), accent, k * 0.6f), 1), sub);
    return hit;
}

SDL_Texture *make_glow(SDL_Renderer *r)
{
    const int N = 128;
    std::vector<uint32_t> px(N * N);
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            float dx = (x + 0.5f) / N * 2 - 1, dy = (y + 0.5f) / N * 2 - 1;
            float d = std::min(1.0f, sqrtf(dx * dx + dy * dy)), a = 1 - d;
            a = a * a * (3 - 2 * a);
            a = a * a;
            px[y * N + x] = ((uint32_t)(a * 255 + 0.5f) << 24) | 0x00FFFFFF;
        }
    SDL_Texture *t = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, N, N);
    if (t) {
        SDL_UpdateTexture(t, nullptr, px.data(), N * 4);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear);
    }
    return t;
}

/* ---- the language: a pill at the top right, a list over the screen ---- */
bool g_pick_open;

/* a small flag of each language's country (drawn, no pictures) */
void flag(ImDrawList *dl, int lang, ImVec2 a, ImVec2 b)
{
    const float w = b.x - a.x, h = b.y - a.y;
    auto hband = [&](int i, int n, ImU32 c) { dl->AddRectFilled(ImVec2(a.x, a.y + h * i / n), ImVec2(b.x, a.y + h * (i + 1) / n), c); };
    auto vband = [&](int i, int n, ImU32 c) { dl->AddRectFilled(ImVec2(a.x + w * i / n, a.y), ImVec2(a.x + w * (i + 1) / n, b.y), c); };
    dl->PushClipRect(a, b, true);
    switch (lang) {
    case LANG_PT: {   /* Brazil */
        dl->AddRectFilled(a, b, IM_COL32(0, 156, 59, 255));
        ImVec2 c((a.x + b.x) / 2, (a.y + b.y) / 2);
        dl->AddQuadFilled(ImVec2(a.x + w * 0.09f, c.y), ImVec2(c.x, a.y + h * 0.12f), ImVec2(b.x - w * 0.09f, c.y), ImVec2(c.x, b.y - h * 0.12f), IM_COL32(255, 223, 0, 255));
        dl->AddCircleFilled(c, h * 0.24f, IM_COL32(0, 39, 118, 255), 24);
        break;
    }
    case LANG_EN: {   /* the United Kingdom */
        dl->AddRectFilled(a, b, IM_COL32(1, 33, 105, 255));
        dl->AddLine(a, b, IM_COL32_WHITE, h * 0.2f);
        dl->AddLine(ImVec2(a.x, b.y), ImVec2(b.x, a.y), IM_COL32_WHITE, h * 0.2f);
        dl->AddLine(a, b, IM_COL32(200, 16, 46, 255), h * 0.07f);
        dl->AddLine(ImVec2(a.x, b.y), ImVec2(b.x, a.y), IM_COL32(200, 16, 46, 255), h * 0.07f);
        ImVec2 c((a.x + b.x) / 2, (a.y + b.y) / 2);
        dl->AddRectFilled(ImVec2(c.x - h * 0.17f, a.y), ImVec2(c.x + h * 0.17f, b.y), IM_COL32_WHITE);
        dl->AddRectFilled(ImVec2(a.x, c.y - h * 0.17f), ImVec2(b.x, c.y + h * 0.17f), IM_COL32_WHITE);
        dl->AddRectFilled(ImVec2(c.x - h * 0.1f, a.y), ImVec2(c.x + h * 0.1f, b.y), IM_COL32(200, 16, 46, 255));
        dl->AddRectFilled(ImVec2(a.x, c.y - h * 0.1f), ImVec2(b.x, c.y + h * 0.1f), IM_COL32(200, 16, 46, 255));
        break;
    }
    case LANG_ES:
        hband(0, 4, IM_COL32(170, 21, 27, 255)); hband(1, 4, IM_COL32(241, 191, 0, 255)); hband(2, 4, IM_COL32(241, 191, 0, 255)); hband(3, 4, IM_COL32(170, 21, 27, 255));
        break;
    case LANG_FR: vband(0, 3, IM_COL32(0, 35, 149, 255)); vband(1, 3, IM_COL32_WHITE); vband(2, 3, IM_COL32(237, 41, 57, 255)); break;
    case LANG_DE: hband(0, 3, IM_COL32(20, 20, 20, 255)); hband(1, 3, IM_COL32(221, 0, 0, 255)); hband(2, 3, IM_COL32(255, 206, 0, 255)); break;
    case LANG_IT: vband(0, 3, IM_COL32(0, 146, 70, 255)); vband(1, 3, IM_COL32_WHITE); vband(2, 3, IM_COL32(206, 43, 55, 255)); break;
    }
    dl->PopClipRect();
    dl->AddRect(a, b, IM_COL32(255, 255, 255, 90), 0, 0, std::max(1.0f, U * 0.12f));
}

/* the pill, its right edge at xr: the flag, "PT", a chevron. Tapping opens the list */
void lang_pill(ImDrawList *dl, float xr, float y)
{
    const char *code = tr(T_LANG_CODE);
    const float h = U * 7.2f, fw = U * 5.0f, fh = U * 3.4f, ts = U * 2.8f;
    const float w = U * 1.8f + fw + U * 1.3f + tsize(ts, code).x + U * 1.3f + U * 2.2f + U * 1.8f;
    ImVec2 a(xr - w, y), b(xr, y + h);
    bool held;
    if (tap("##langpill", ImVec2(a.x - U * 1.5f, a.y - U * 1.5f), ImVec2(b.x + U * 0.5f, b.y + U * 1.5f), &held)) g_pick_open = !g_pick_open;
    dl->AddRectFilled(a, b, held || g_pick_open ? IM_COL32(40, 46, 70, 230) : IM_COL32(10, 14, 28, 190), h / 2);
    dl->AddRect(a, b, IM_COL32(255, 255, 255, 60), h / 2, 0, std::max(1.0f, U * 0.15f));
    float x = a.x + U * 1.8f, cy = (a.y + b.y) / 2;
    flag(dl, g_menu_lang, ImVec2(x, cy - fh / 2), ImVec2(x + fw, cy + fh / 2));
    x += fw + U * 1.3f;
    text(dl, ts, ImVec2(x, cy - ts * 0.6f), IM_COL32_WHITE, code, 0, true);
    x += tsize(ts, code).x + U * 1.3f;
    float c = U * 0.9f, d = g_pick_open ? -1.0f : 1.0f;
    ImVec2 p[3] = { ImVec2(x, cy - c * 0.5f * d), ImVec2(x + c, cy + c * 0.5f * d), ImVec2(x + 2 * c, cy - c * 0.5f * d) };
    dl->AddPolyline(p, 3, IM_COL32(220, 225, 240, 255), 0, std::max(1.5f, U * 0.35f));
}

/* the list of languages, in its own window over everything (taps outside it close it) */
void lang_picker(float W, float H, float m)
{
    if (!g_pick_open) return;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##lang", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 150));
    const float row = U * 10.2f, pad = U * 2.2f, pw = std::min(U * 64, W - 2 * m);
    const float y0 = U * 12.5f, ph = pad + U * 4.6f + LANG_COUNT * row + pad;
    ImVec2 a(W - m - pw, y0), b(W - m, y0 + ph);
    const ImU32 gold = IM_COL32(255, 196, 40, 255);
    dl->AddRectFilled(a, b, IM_COL32(8, 10, 22, 255), U * 2.4f);   /* opaque: the panel under it must not show through */
    panel(dl, a, b, gold);
    label(dl, ImVec2(a.x + pad, a.y + pad), tr(T_LANGUAGE), gold);
    bool chosen = false;
    for (int i = 0; i < LANG_COUNT; i++) {
        ImVec2 ra(a.x + pad * 0.6f, a.y + pad + U * 4.6f + i * row), rb(b.x - pad * 0.6f, ra.y + row - U * 0.6f);
        char id[16];
        snprintf(id, sizeof id, "##lang%d", i);
        bool held;
        if (tap(id, ra, rb, &held)) { g_menu_lang = i; chosen = true; }
        bool on = i == g_menu_lang;
        if (on || held) dl->AddRectFilled(ra, rb, on ? IM_COL32(255, 196, 40, 46) : IM_COL32(255, 255, 255, 26), U * 1.4f);
        if (on) dl->AddRect(ra, rb, IM_COL32(255, 196, 40, 150), U * 1.4f, 0, std::max(1.0f, U * 0.18f));
        float cy = (ra.y + rb.y) / 2, fw = U * 6.4f, fh = U * 4.3f;
        flag(dl, i, ImVec2(ra.x + U * 1.8f, cy - fh / 2), ImVec2(ra.x + U * 1.8f + fw, cy + fh / 2));
        const char *name = k_menu_text[i][T_LANG_NAME];
        float ts = fit(U * 3.3f, name, rb.x - ra.x - fw - U * 10);
        text(dl, ts, ImVec2(ra.x + U * 1.8f + fw + U * 2.2f, cy - ts * 0.6f), on ? IM_COL32_WHITE : IM_COL32(205, 212, 232, 255), name, 0, on);
        if (on) {   /* a check mark */
            float x = rb.x - U * 5, s = U * 1.3f;
            ImVec2 p[3] = { ImVec2(x, cy), ImVec2(x + s * 0.8f, cy + s * 0.8f), ImVec2(x + s * 2.2f, cy - s * 0.9f) };
            dl->AddPolyline(p, 3, gold, 0, std::max(2.0f, U * 0.5f));
        }
    }
    ImGui::SetNextItemAllowOverlap();
    if (tap("##langout", ImVec2(0, 0), ImVec2(W, H))) chosen = true;   /* anywhere else: close */
    if (chosen) g_pick_open = false;
    ImGui::End();
}

bool begin_screen(int ww, int wh)
{
    U = wh / 100.0f;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2((float)ww, (float)wh));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    return true;
}
/* the language pill at the top right, then the list when it is open */
void end_screen(float W, float H, float m)
{
    lang_pill(ImGui::GetWindowDrawList(), W - m, U * 3.2f);
    ImGui::End();
    lang_picker(W, H, m);
}

/* the first two screens: the backdrop, the title and a card in the middle */
ImVec2 g_card_a, g_card_b;
float g_simple_m;
ImDrawList *simple_screen(int ww, int wh, SDL_Texture *bg, float card_h)
{
    begin_screen(ww, wh);
    float W = (float)ww, H = (float)wh;
    ImDrawList *bgl = ImGui::GetBackgroundDrawList();
    backdrop(bgl, W, H, bg, nullptr, 1);
    bgl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(4, 6, 16, 120));
    shade(bgl, W, H);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float m = std::max(U * 3.5f, W * 0.03f);
    title(dl, m, U * 3);
    float cw = std::min(W - 2 * m, U * 100);
    g_card_a = ImVec2((W - cw) / 2, std::max(U * 22, (H - card_h) / 2 + U * 6));
    g_card_b = ImVec2(g_card_a.x + cw, g_card_a.y + card_h);
    panel(dl, g_card_a, g_card_b, IM_COL32(255, 196, 40, 255));
    g_simple_m = m;
    return dl;
}

}  // namespace

int g_menu_lang = LANG_PT;
const char *tr(int id)
{
    int l = (g_menu_lang >= 0 && g_menu_lang < LANG_COUNT) ? g_menu_lang : LANG_PT;
    return (id >= 0 && id < T_COUNT) ? k_menu_text[l][id] : "";
}
static const char *const k_lang_code[LANG_COUNT] = { "pt", "en", "es", "fr", "de", "it" };
const char *menu_lang_code(int lang) { return (lang >= 0 && lang < LANG_COUNT) ? k_lang_code[lang] : "pt"; }
int menu_lang_from_code(const char *code)
{
    if (!code || strlen(code) < 2) return -1;
    for (int i = 0; i < LANG_COUNT; i++)
        if (SDL_tolower((unsigned char)code[0]) == k_lang_code[i][0] && SDL_tolower((unsigned char)code[1]) == k_lang_code[i][1]
            && (code[2] == 0 || code[2] == '-' || code[2] == '_' || code[2] == '\n' || code[2] == '\r' || code[2] == ' '))
            return i;
    return -1;
}
int menu_lang_default(void)
{
    int found = -1;
    if (SDL_Locale *loc = SDL_GetPreferredLocales()) {   /* the phone's languages, most wanted first */
        for (SDL_Locale *l = loc; l->language && found < 0; l++) found = menu_lang_from_code(l->language);
        SDL_free(loc);
    }
    return found >= 0 ? found : LANG_PT;
}
void menu_ui_lang_picker(bool open) { g_pick_open = open; }

void menu_ui_init(SDL_Renderer *r, int wh)
{
    U = wh / 100.0f;
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImFontConfig fc;
    fc.FontDataOwnedByAtlas = false;
    g_font = io.Fonts->AddFontFromMemoryTTF((void *)k_font_roboto, sizeof k_font_roboto, U * 3, &fc);
    ImGui::StyleColorsDark();
    ImGuiStyle &st = ImGui::GetStyle();
    st.WindowBorderSize = 0;
    st.WindowPadding = ImVec2(0, 0);
    io.ConfigInputTrickleEventQueue = false;
    g_glow = make_glow(r);
}

void menu_ui_shutdown(void)
{
    if (g_glow) SDL_DestroyTexture(g_glow);
    g_glow = nullptr;
}

void menu_ui_copying(int ww, int wh, SDL_Texture *bg, float progress)
{
    U = wh / 100.0f;
    ImDrawList *dl = simple_screen(ww, wh, bg, U * 30);
    ImVec2 a = g_card_a, b = g_card_b;
    float pad = U * 4.5f, x0 = a.x + pad, x1 = b.x - pad;
    label(dl, ImVec2(x0, a.y + pad - U * 0.5f), tr(T_FIRST_RUN), IM_COL32(255, 196, 40, 255));
    text(dl, U * 4.4f, ImVec2(x0, a.y + pad + U * 3.6f), IM_COL32_WHITE, tr(T_PREPARING), 0, true);
    text(dl, fit(U * 2.6f, tr(T_ONLY_ONCE), x1 - x0), ImVec2(x0, a.y + pad + U * 9.6f), IM_COL32(170, 178, 200, 255), tr(T_ONLY_ONCE));
    float by = b.y - pad - U * 2.4f, bh = U * 2.4f;
    progress = std::clamp(progress, 0.0f, 1.0f);
    dl->AddRectFilled(ImVec2(x0, by), ImVec2(x1, by + bh), IM_COL32(255, 255, 255, 22), bh / 2);
    float px = x0 + (x1 - x0) * progress;
    if (px > x0 + bh) {
        hgrad(dl, ImVec2(x0 + bh / 2, by), ImVec2(px - bh / 2, by + bh), IM_COL32(255, 150, 20, 255), IM_COL32(255, 222, 92, 255));
        dl->AddCircleFilled(ImVec2(x0 + bh / 2, by + bh / 2), bh / 2, IM_COL32(255, 150, 20, 255), 24);
        dl->AddCircleFilled(ImVec2(px - bh / 2, by + bh / 2), bh / 2, IM_COL32(255, 222, 92, 255), 24);
        glow(dl, ImVec2(px - bh / 2, by + bh / 2), ImVec2(bh * 2.5f, bh * 2.5f), IM_COL32(255, 200, 80, 120));
    }
    char pc[16];
    snprintf(pc, sizeof pc, "%d%%", (int)(progress * 100 + 0.5f));
    text(dl, U * 3.2f, ImVec2(x1, by - U * 4.6f), IM_COL32(255, 210, 90, 255), pc, 1, true);
    end_screen((float)ww, (float)wh, g_simple_m);
}

bool menu_ui_need_rom(int ww, int wh, SDL_Texture *bg, const char *status)
{
    U = wh / 100.0f;
    const char *msg = tr(T_ROM_MSG);
    float cw = std::min((float)ww - 2 * std::max(U * 3.5f, ww * 0.03f), U * 100), pad = U * 4.5f;
    float wrap = cw - 2 * pad, ms = U * 2.9f;
    float mh = tsize(ms, msg, wrap).y;
    std::string st = status ? status : "";
    const char *line = nullptr;
    ImU32 lc = IM_COL32(255, 120, 100, 255);
    if (st == "busy") { line = tr(T_ROM_BUSY); lc = IM_COL32(150, 200, 255, 255); }
    else if (st == "wrong") line = tr(T_ROM_WRONG);
    else if (st.rfind("error", 0) == 0) line = tr(T_ROM_ERROR);
    float card_h = pad + U * 9.5f + mh + (line ? U * 5.2f : U * 1.5f) + U * 13 + pad;
    ImDrawList *dl = simple_screen(ww, wh, bg, card_h);
    ImVec2 a = g_card_a, b = g_card_b;
    float x0 = a.x + pad, x1 = b.x - pad, y = a.y + pad - U * 0.5f;
    label(dl, ImVec2(x0, y), tr(T_SETUP), IM_COL32(255, 196, 40, 255));
    text(dl, U * 4.4f, ImVec2(x0, y + U * 3.8f), IM_COL32_WHITE, tr(T_SELECT_GAME), 0, true);
    y += U * 10;
    text(dl, ms, ImVec2(x0, y), IM_COL32(190, 198, 220, 255), msg, 0, false, false, wrap);
    y += mh + U * 1.5f;
    if (line) {
        dl->AddCircleFilled(ImVec2(x0 + U * 0.9f, y + U * 1.6f), U * 0.8f, lc, 16);
        text(dl, U * 2.8f, ImVec2(x0 + U * 2.6f, y), lc, line, 0, true);
        y += U * 3.7f;
    }
    float t = (float)ImGui::GetTime();
    bool hit = cta(dl, "##rom", ImVec2(x0, b.y - pad - U * 12), ImVec2(x1, b.y - pad), tr(T_ROM_BUTTON), U * 4.6f, t, false);
    end_screen((float)ww, (float)wh, g_simple_m);
    return hit;
}

/* a plain button (the second choice of a screen) */
static bool ghost(ImDrawList *dl, const char *id, ImVec2 a, ImVec2 b, const char *s, float tsz)
{
    bool held;
    bool hit = tap(id, a, b, &held);
    float rd = U * 2.2f;
    dl->AddRectFilled(a, b, held ? IM_COL32(255, 255, 255, 40) : IM_COL32(255, 255, 255, 16), rd);
    dl->AddRect(a, b, IM_COL32(200, 210, 235, 140), rd, 0, std::max(1.0f, U * 0.2f));
    float z = fit(tsz, s, (b.x - a.x) - U * 3);
    ImVec2 ts = tsize(z, s);
    text(dl, z, ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), IM_COL32(225, 230, 245, 255), s, 0, true);
    return hit;
}

int menu_ui_pack(int ww, int wh, SDL_Texture *bg, int mode, long long bytes, bool update, float progress)
{
    U = wh / 100.0f;
    const char *msg = mode == 1 ? tr(T_PACK_RESUME) : mode == 2 ? tr(T_PACK_FAILED) : tr(T_PACK_MSG);
    float cw = std::min((float)ww - 2 * std::max(U * 3.5f, ww * 0.03f), U * 100), pad = U * 4.5f;
    float wrap = cw - 2 * pad, ms = U * 2.9f, mh = tsize(ms, msg, wrap).y;
    float card_h = pad + U * 10 + mh + U * 6 + U * 12 + pad;
    ImDrawList *dl = simple_screen(ww, wh, bg, card_h);
    ImVec2 a = g_card_a, b = g_card_b;
    float x0 = a.x + pad, x1 = b.x - pad, y = a.y + pad - U * 0.5f;
    label(dl, ImVec2(x0, y), tr(T_PACK_LABEL), IM_COL32(255, 196, 40, 255));
    const char *title = mode == 1 ? tr(T_PACK_LOADING) : update ? tr(T_PACK_UPDATE) : tr(T_PACK_TITLE);
    text(dl, fit(U * 4.4f, title, x1 - x0), ImVec2(x0, y + U * 3.8f), IM_COL32_WHITE, title, 0, true);
    y += U * 10;
    text(dl, ms, ImVec2(x0, y), mode == 2 ? IM_COL32(255, 140, 120, 255) : IM_COL32(190, 198, 220, 255), msg, 0, false, false, wrap);
    y += mh + U * 2;
    char sz[48];
    snprintf(sz, sizeof sz, bytes >= (1LL << 30) ? "%.1f GB" : "%.0f MB", bytes >= (1LL << 30) ? bytes / 1073741824.0 : bytes / 1048576.0);
    int r = 0;
    float t = (float)ImGui::GetTime(), by = b.y - pad - U * 12;
    if (mode == 1) {   /* downloading: the bar, the size, cancel */
        float bh = U * 2.4f, py = y + U * 1.5f;
        progress = std::clamp(progress, 0.0f, 1.0f);
        dl->AddRectFilled(ImVec2(x0, py), ImVec2(x1, py + bh), IM_COL32(255, 255, 255, 22), bh / 2);
        float px = x0 + (x1 - x0) * progress;
        if (px > x0 + bh) {
            hgrad(dl, ImVec2(x0 + bh / 2, py), ImVec2(px - bh / 2, py + bh), IM_COL32(255, 150, 20, 255), IM_COL32(255, 222, 92, 255));
            dl->AddCircleFilled(ImVec2(x0 + bh / 2, py + bh / 2), bh / 2, IM_COL32(255, 150, 20, 255), 24);
            dl->AddCircleFilled(ImVec2(px - bh / 2, py + bh / 2), bh / 2, IM_COL32(255, 222, 92, 255), 24);
        }
        char pc[64];
        snprintf(pc, sizeof pc, "%d%%  -  %s", (int)(progress * 100 + 0.5f), sz);
        text(dl, U * 2.8f, ImVec2(x1, py - U * 4), IM_COL32(255, 210, 90, 255), pc, 1, true);
        if (ghost(dl, "##pack_cancel", ImVec2(x0 + (x1 - x0) * 0.3f, by + U * 2), ImVec2(x1 - (x1 - x0) * 0.3f, b.y - pad), tr(T_PACK_CANCEL), U * 3.6f)) r = 3;
    } else {           /* the offer (or a failure): download / play without */
        float mid = x0 + (x1 - x0) * 0.6f;
        char get[96];
        snprintf(get, sizeof get, "%s  (%s)", tr(T_PACK_GET), sz);
        if (cta(dl, "##pack_get", ImVec2(x0, by), ImVec2(mid - U * 1.5f, b.y - pad), get, U * 4.2f, t, false)) r = 1;
        if (ghost(dl, "##pack_skip", ImVec2(mid + U * 1.5f, by), ImVec2(x1, b.y - pad), update ? tr(T_PACK_LATER) : tr(T_PACK_SKIP), U * 3.6f)) r = 2;
    }
    end_screen((float)ww, (float)wh, g_simple_m);
    return r;
}

int menu_ui_update(int ww, int wh, SDL_Texture *bg, const char *tag)
{
    U = wh / 100.0f;
    const char *msg = tr(T_UPD_MSG);
    float cw = std::min((float)ww - 2 * std::max(U * 3.5f, ww * 0.03f), U * 100), pad = U * 4.5f;
    float wrap = cw - 2 * pad, ms = U * 2.9f, mh = tsize(ms, msg, wrap).y;
    ImDrawList *dl = simple_screen(ww, wh, bg, pad + U * 10 + mh + U * 6 + U * 12 + pad);
    ImVec2 a = g_card_a, b = g_card_b;
    float x0 = a.x + pad, x1 = b.x - pad, y = a.y + pad - U * 0.5f;
    char lab[64];
    snprintf(lab, sizeof lab, "%s  %s", tr(T_UPD_LABEL), tag ? tag : "");
    label(dl, ImVec2(x0, y), lab, IM_COL32(255, 196, 40, 255));
    text(dl, fit(U * 4.4f, tr(T_UPD_TITLE), x1 - x0), ImVec2(x0, y + U * 3.8f), IM_COL32_WHITE, tr(T_UPD_TITLE), 0, true);
    text(dl, ms, ImVec2(x0, y + U * 10), IM_COL32(190, 198, 220, 255), msg, 0, false, false, wrap);
    int r = 0;
    float by = b.y - pad - U * 12, mid = x0 + (x1 - x0) * 0.6f;
    if (cta(dl, "##upd_get", ImVec2(x0, by), ImVec2(mid - U * 1.5f, b.y - pad), tr(T_UPD_GET), U * 4.2f, (float)ImGui::GetTime(), false)) r = 1;
    if (ghost(dl, "##upd_later", ImVec2(mid + U * 1.5f, by), ImVec2(x1, b.y - pad), tr(T_PACK_LATER), U * 3.6f)) r = 2;
    end_screen((float)ww, (float)wh, g_simple_m);
    return r;
}

bool menu_ui_main(int ww, int wh, MenuUi *s, MenuTexFn tex, const MenuChoice *chars, int nch,
                  const MenuChoice *stages, int nst, const MenuChoice *lives, int nl)
{
    U = wh / 100.0f;
    const float W = (float)ww, H = (float)wh, dt = std::min(0.1f, ImGui::GetIO().DeltaTime);
    s->time += dt;
    if (s->prev_ch < 0) { s->prev_ch = s->ch; s->prev_stg = s->stg; }
    s->hero_t = std::min(1.0f, s->hero_t + dt / 0.32f);
    s->stage_t = std::min(1.0f, s->stage_t + dt / 0.35f);
    s->hd_k += ((s->hd ? 1.0f : 0.0f) - s->hd_k) * std::min(1.0f, dt * 14);
    s->wide_k += ((s->wide ? 1.0f : 0.0f) - s->wide_k) * std::min(1.0f, dt * 14);
    int new_ch = s->ch, new_stg = s->stg;

    const Hero &hero = hero_of(chars[s->ch].value);
    const ImU32 acc = hero.accent;
    begin_screen(ww, wh);

    /* ---- the backdrop: the stage, blurred, cross-faded on a change ---- */
    ImDrawList *bgl = ImGui::GetBackgroundDrawList();
    char nm[96];
    snprintf(nm, sizeof nm, "menu_blur_%s.png", stages[s->stg].value);
    SDL_Texture *bg = tex(nm, nullptr, nullptr);
    SDL_Texture *bg_old = nullptr;
    if (s->stage_t < 1 && s->prev_stg >= 0) { snprintf(nm, sizeof nm, "menu_blur_%s.png", stages[s->prev_stg].value); bg_old = tex(nm, nullptr, nullptr); }
    backdrop(bgl, W, H, bg, bg_old, ease(s->stage_t));
    shade(bgl, W, H);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->ChannelsSplit(2);   /* 1: the arrows, over the pictures they are drawn before */
    const float m = std::max(U * 3.2f, W * 0.022f), gap = U * 2.5f;
    /* the columns: the panel at the right, the hero in the rest */
    const float pw = std::clamp(W * 0.47f, U * 58, U * 86);
    const float top = U * 13.5f, bot = U * 81;
    const float px0 = W - m - pw, px1 = W - m, hx0 = m, hx1 = px0 - gap;

    /* light streaks behind the hero, in his colour */
    {
        float cx = (hx0 + hx1) / 2;
        for (int i = 0; i < 4; i++) {
            float x = cx - U * 30 + i * U * 17, w = U * (2.5f + (i % 2) * 4.5f);
            ImU32 c = alpha(acc, 0.05f + 0.025f * (i % 3));
            bgl->AddQuadFilled(ImVec2(x + U * 22, U * 8), ImVec2(x + U * 22 + w, U * 8), ImVec2(x - U * 8 + w, bot + U * 4), ImVec2(x - U * 8, bot + U * 4), c);
        }
    }
    title(dl, m, U * 2.6f);

    /* ---- the hero ---- */
    {
        bool hd_hero;
        std::string hname = upper(plain(chars[s->ch].label, &hd_hero));
        snprintf(nm, sizeof nm, "char_%s.png", chars[s->ch].value);
        int iw = 1, ih = 1;
        SDL_Texture *ht = tex(nm, &iw, &ih);
        const float aw = hx1 - hx0;
        /* wide screens: the name in a column at the left, the hero between it and the right arrow. Narrower ones:
           the name on top, both arrows at its right, the hero under it the column's whole width */
        const float text_w = U * 52, ar = U * 5.2f, asp = (float)iw / std::max(1, ih);
        const float room = hx1 - 2 * ar - U * 1.0f - (hx0 + text_w);   /* the hero's width in the wide layout */
        const bool wide_layout = room >= U * 46;
        float rh, rw, cx;
        if (wide_layout) {
            rh = bot - top - U * 1.5f; rw = rh * asp;
            if (rw > room) { rw = room; rh = rw / asp; }
            cx = hx0 + text_w + room / 2;
        } else {
            rh = bot - U * 31; rw = rh * asp;
            if (rw > aw * 0.94f) { rw = aw * 0.94f; rh = rw / asp; }
            cx = hx0 + aw / 2;
        }
        /* arrows, then the swipe over the whole column (arrows first: they win the touch) */
        ImVec2 al = wide_layout ? ImVec2(hx0 + ar, (top + bot) / 2 + U * 2) : ImVec2(hx1 - 3 * ar - U * 1.2f, top + ar + U * 0.6f);
        ImVec2 arr = wide_layout ? ImVec2(hx1 - ar, al.y) : ImVec2(hx1 - ar, al.y);
        dl->ChannelsSetCurrent(1);
        if (arrow(dl, "##hl", al, ar, -1, acc)) new_ch = (s->ch + nch - 1) % nch;
        if (arrow(dl, "##hr", arr, ar, 1, acc)) new_ch = (s->ch + 1) % nch;
        dl->ChannelsSetCurrent(0);
        float drag;
        int sw = swipe("##hswipe", ImVec2(hx0, top), ImVec2(hx1, bot), &drag);
        if (sw) new_ch = (s->ch + nch + sw) % nch;

        float k = ease(s->hero_t);
        float ox = (1 - k) * s->hero_dir * U * 14 + drag * 0.5f;
        ImVec2 feet(cx + ox, bot - U * 1.2f);
        ImDrawList *hl = dl;
        glow(hl, ImVec2(cx, feet.y - rh * 0.5f), ImVec2(rh * 0.62f, rh * 0.6f), alpha(acc, 0.55f));
        glow(hl, ImVec2(cx, feet.y - rh * 0.55f), ImVec2(rh * 0.3f, rh * 0.36f), IM_COL32(255, 255, 255, 40));
        glow(hl, feet, ImVec2(rw * 0.55f, U * 2.6f), IM_COL32(0, 0, 0, 220));
        if (ht) hl->AddImage(tid(ht), ImVec2(feet.x - rw / 2, feet.y - rh), ImVec2(feet.x + rw / 2, feet.y), ImVec2(0, 0), ImVec2(1, 1), alpha(IM_COL32_WHITE, 0.25f + 0.75f * k));

        /* the name, the line, the moves */
        float tx = hx0 + (wide_layout ? U * 12 : U * 0.5f), ty = wide_layout ? (top + bot) / 2 - U * 13 : top + U * 0.5f;
        float tw = wide_layout ? text_w - U * 6 : aw - U * 1;
        float name_w = wide_layout ? tw : al.x - ar - U * 1.5f - tx;   /* narrow: up to the arrows */
        float ta = 0.35f + 0.65f * k;
        char idx[64];
        snprintf(idx, sizeof idx, "%s  %d / %d", tr(T_HERO), s->ch + 1, nch);
        label(dl, ImVec2(tx, ty), idx, acc);
        float ns = fit(U * (wide_layout ? 9.5f : 8.0f), hname.c_str(), name_w);
        text(dl, ns, ImVec2(tx - (1 - k) * s->hero_dir * U * 3, ty + U * 3.2f), alpha(IM_COL32_WHITE, ta), hname.c_str(), 0, true, true);
        float ly = ty + U * 3.2f + ns * 1.08f;
        if (hd_hero) {
            float bw = tsize(U * 2.1f, "HD").x + U * 1.6f;
            dl->AddRectFilled(ImVec2(tx, ly), ImVec2(tx + bw, ly + U * 3), acc, U * 0.8f);
            text(dl, U * 2.1f, ImVec2(tx + U * 0.8f, ly + U * 0.42f), IM_COL32(20, 14, 0, 255), "HD", 0, true);
            text(dl, U * 2.3f, ImVec2(tx + bw + U * 1.2f, ly + U * 0.3f), IM_COL32(220, 225, 240, 230), tr(T_HD_SPRITES));
            ly += U * 4.4f;
        }
        text(dl, U * 2.9f, ImVec2(tx, ly), alpha(IM_COL32(200, 206, 226, 255), ta), tr(hero.line), 0, false, true, tw);
        ly += tsize(U * 2.9f, tr(hero.line), tw).y + U * 2.2f;
        if (wide_layout) {   /* his two moves, as on the touch pad */
            const char *kind[2] = { "attack", "power" }, *name[2] = { tr(T_ATTACK), tr(T_POWER) };
            float x = tx, r = U * 3.4f;
            for (int i = 0; i < 2; i++) {
                snprintf(nm, sizeof nm, "icon_%s_%s.png", chars[s->ch].value, kind[i]);
                SDL_Texture *it = tex(nm, nullptr, nullptr);
                ImVec2 c(x + r, ly + r);
                dl->AddCircleFilled(c, r + U * 0.35f, alpha(acc, 0.5f * ta), 40);
                if (it) dl->AddImageRounded(tid(it), ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ImVec2(0, 0), ImVec2(1, 1), alpha(IM_COL32_WHITE, ta), r);
                text(dl, U * 2.4f, ImVec2(c.x + r + U * 1.2f, c.y - U * 1.4f), alpha(IM_COL32(230, 234, 245, 255), ta), name[i], 0, true);
                x += r * 2 + U * 1.2f + tsize(U * 2.4f, name[i]).x + U * 3.2f;
            }
        }
    }

    /* ---- the panel: stage, lives, HD, wide view ---- */
    {
        panel(dl, ImVec2(px0, top), ImVec2(px1, bot), acc);
        const float pad = U * 2.4f, x0 = px0 + pad, x1 = px1 - pad, iw = x1 - x0;
        const float tg_h = U * 10.5f, seg_h = U * 10;
        const float tg_y = bot - pad - tg_h, seg_y = tg_y - U * 1.8f - seg_h, seg_l = seg_y - U * 3.6f;
        const float img_y0 = top + pad + U * 3.6f, dots_y = seg_l - U * 2.6f, img_y1 = dots_y - U * 2.0f;
        char hdr[32];
        snprintf(hdr, sizeof hdr, "%d / %d", s->stg + 1, nst);
        label(dl, ImVec2(x0, top + pad), tr(T_STAGE), acc);
        text(dl, U * 2.3f, ImVec2(x1, top + pad), IM_COL32(170, 178, 200, 255), hdr, 1);
        /* the stage's picture, the arrows, the swipe */
        ImVec2 ia(x0, img_y0), ib(x1, img_y1);
        float ar = U * 5.0f, rd = U * 1.6f;
        bool hd_stage;
        std::string sname = stage_name(stages[s->stg], &hd_stage);
        dl->ChannelsSetCurrent(1);
        bool l = arrow(dl, "##sl", ImVec2(ia.x + ar + U * 0.8f, (ia.y + ib.y) / 2), ar, -1, acc);
        bool r = arrow(dl, "##sr", ImVec2(ib.x - ar - U * 0.8f, (ia.y + ib.y) / 2), ar, 1, acc);
        dl->ChannelsSetCurrent(0);
        float drag;
        int sw = swipe("##sswipe", ia, ib, &drag);
        if (l) new_stg = (s->stg + nst - 1) % nst;
        if (r) new_stg = (s->stg + 1) % nst;
        if (sw) new_stg = (s->stg + nst + sw) % nst;
        ImDrawList *il = dl;
        il->AddRectFilled(ia, ib, IM_COL32(0, 0, 0, 255), rd);
        snprintf(nm, sizeof nm, "stage_%s.png", stages[s->stg].value);
        SDL_Texture *st = tex(nm, nullptr, nullptr);
        float k = ease(s->stage_t);
        if (s->stage_t < 1 && s->prev_stg >= 0) {
            snprintf(nm, sizeof nm, "stage_%s.png", stages[s->prev_stg].value);
            image_cover(il, tex(nm, nullptr, nullptr), ia, ib, IM_COL32_WHITE, rd);
        }
        image_cover(il, st, ia, ib, alpha(IM_COL32_WHITE, s->stage_t < 1 ? k : 1), rd);
        float gy = ib.y - (ib.y - ia.y) * 0.45f;
        il->AddRectFilledMultiColor(ImVec2(ia.x, gy), ImVec2(ib.x, ib.y - rd), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 200), IM_COL32(0, 0, 0, 200));
        il->AddRectFilled(ImVec2(ia.x, ib.y - rd), ib, IM_COL32(0, 0, 0, 200), rd, ImDrawFlags_RoundCornersBottom);
        il->AddRect(ia, ib, alpha(acc, 0.55f), rd, 0, std::max(1.0f, U * 0.2f));
        float ns = fit(U * 4.6f, sname.c_str(), iw - U * 14);
        text(dl, ns, ImVec2(ia.x + U * 2 + drag * 0.2f, ib.y - U * 1.6f - ns), IM_COL32_WHITE, sname.c_str(), 0, true, true);
        if (hd_stage) {
            float bx = ia.x + U * 2 + tsize(ns, sname.c_str()).x + U * 1.8f, bw = tsize(U * 2.1f, "HD").x + U * 1.6f, by = ib.y - U * 1.6f - ns * 0.82f;
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + U * 3), acc, U * 0.8f);
            text(dl, U * 2.1f, ImVec2(bx + U * 0.8f, by + U * 0.42f), IM_COL32(20, 14, 0, 255), "HD", 0, true);
        }
        /* the dots */
        {
            float d = U * 1.1f, sp = U * 2.4f, wsel = U * 4.2f, tot = (nst - 1) * sp + wsel;
            float x = (x0 + x1) / 2 - tot / 2, y = dots_y;
            for (int i = 0; i < nst; i++) {
                if (i == s->stg) { dl->AddRectFilled(ImVec2(x, y - d / 2), ImVec2(x + wsel, y + d / 2), acc, d / 2); x += wsel + sp - d; }
                else { dl->AddCircleFilled(ImVec2(x + d / 2, y), d / 2, IM_COL32(255, 255, 255, 70), 12); x += sp; }
            }
        }
        /* lives: segments */
        label(dl, ImVec2(x0, seg_l), tr(T_LIVES), acc);
        {
            float rr = U * 1.8f;
            dl->AddRectFilled(ImVec2(x0, seg_y), ImVec2(x1, seg_y + seg_h), IM_COL32(255, 255, 255, 16), rr);
            dl->AddRect(ImVec2(x0, seg_y), ImVec2(x1, seg_y + seg_h), IM_COL32(255, 255, 255, 30), rr, 0, std::max(1.0f, U * 0.14f));
            float sw2 = iw / nl;
            for (int i = 0; i < nl; i++) {
                ImVec2 a(x0 + i * sw2, seg_y), b(x0 + (i + 1) * sw2, seg_y + seg_h);
                char id[16];
                snprintf(id, sizeof id, "##lv%d", i);
                bool held;
                if (tap(id, a, b, &held)) s->lives = i;
                bool on = i == s->lives;
                ImVec2 ia2(a.x + U * 0.6f, a.y + U * 0.6f), ib2(b.x - U * 0.6f, b.y - U * 0.6f);
                if (on) {
                    glow(dl, ImVec2((a.x + b.x) / 2, (a.y + b.y) / 2), ImVec2(sw2 * 0.6f, seg_h * 0.8f), alpha(acc, 0.35f));
                    rgrad(dl, ia2, ib2, mix(acc, IM_COL32_WHITE, 0.25f), acc, rr * 0.75f);
                } else if (held) dl->AddRectFilled(ia2, ib2, IM_COL32(255, 255, 255, 30), rr * 0.75f);
                else if (i > 0 && i - 1 != s->lives)
                    dl->AddLine(ImVec2(a.x, a.y + U * 2.5f), ImVec2(a.x, b.y - U * 2.5f), IM_COL32(255, 255, 255, 30), std::max(1.0f, U * 0.12f));
                const char *t = lives_name(lives[i]);
                float ts = fit(U * 3.0f, t, sw2 - U * 2.2f);
                ImVec2 tz = tsize(ts, t);
                text(dl, ts, ImVec2((a.x + b.x) / 2 - tz.x / 2, (a.y + b.y) / 2 - tz.y / 2), on ? IM_COL32(20, 14, 0, 255) : IM_COL32(220, 226, 240, 255), t, 0, on);
            }
        }
        /* HD and the wide view */
        float tw = (iw - U * 1.6f) / 2;
        if (toggle(dl, "##hd", ImVec2(x0, tg_y), ImVec2(x0 + tw, tg_y + tg_h), tr(T_GFX_HD), tr(s->hd ? T_GFX_HD_ON : T_GFX_HD_OFF), s->hd_k, acc)) s->hd = !s->hd;
        if (toggle(dl, "##wide", ImVec2(x1 - tw, tg_y), ImVec2(x1, tg_y + tg_h), tr(T_WIDE), tr(s->wide ? T_WIDE_ON : T_WIDE_OFF), s->wide_k, acc)) s->wide = !s->wide;
    }

    /* ---- the bottom: the heroes as cards, then JOGAR ---- */
    bool play = false;
    {
        const float ch_h = U * 14.5f, ch_w = ch_h * 0.8f, cg = U * 1.3f, y0 = U * 84;
        const float strip = nch * ch_w + (nch - 1) * cg;
        const float jw = std::min(pw, W - 2 * m - strip - gap), jx1 = W - m, jx0 = jx1 - jw;
        float x = m + std::max(0.0f, (jx0 - gap - m - strip) / 2);
        for (int i = 0; i < nch; i++, x += ch_w + cg) {
            const Hero &h = hero_of(chars[i].value);
            bool on = i == s->ch;
            char id[16];
            snprintf(id, sizeof id, "##c%d", i);
            bool held;
            if (tap(id, ImVec2(x, y0 - U * 1.2f), ImVec2(x + ch_w, y0 + ch_h), &held)) new_ch = i;
            float lift = on ? U * 1.2f : 0, rd = U * 1.5f;
            ImVec2 a(x, y0 - lift), b(x + ch_w, y0 + ch_h - lift);
            if (on) glow(dl, ImVec2((a.x + b.x) / 2, (a.y + b.y) / 2), ImVec2(ch_w * 0.95f, ch_h * 0.8f), alpha(h.accent, 0.6f));
            rgrad(dl, a, b, IM_COL32(24, 28, 48, 255), mix(IM_COL32(16, 18, 32, 255), h.accent, on ? 0.55f : 0.25f), rd);
            snprintf(nm, sizeof nm, "portrait_%s.png", chars[i].value);
            if (SDL_Texture *pt = tex(nm, nullptr, nullptr)) image_cover(dl, pt, a, b, on ? IM_COL32_WHITE : IM_COL32(150, 150, 165, 255), rd);
            dl->AddRectFilledMultiColor(ImVec2(a.x, b.y - ch_h * 0.4f), ImVec2(b.x, b.y - rd), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 210), IM_COL32(0, 0, 0, 210));
            dl->AddRectFilled(ImVec2(a.x, b.y - rd), b, IM_COL32(0, 0, 0, 210), rd, ImDrawFlags_RoundCornersBottom);
            std::string n = upper(plain(chars[i].label, nullptr));
            float ns = fit(U * 1.9f, n.c_str(), ch_w - U * 1.0f);
            text(dl, ns, ImVec2((a.x + b.x) / 2, b.y - U * 0.9f - ns), on ? IM_COL32_WHITE : IM_COL32(190, 195, 210, 255), n.c_str(), 0.5f, on);
            if (on) dl->AddRect(a, b, h.accent, rd, 0, std::max(2.0f, U * 0.42f));
            else dl->AddRect(a, b, held ? IM_COL32(255, 255, 255, 120) : IM_COL32(255, 255, 255, 36), rd, 0, std::max(1.0f, U * 0.14f));
        }
        play = cta(dl, "##play", ImVec2(jx0, y0 - U * 0.4f), ImVec2(jx1, y0 + ch_h - U * 0.6f), tr(T_PLAY), U * 6.4f, s->time, true);
    }
    dl->ChannelsMerge();
    end_screen(W, H, m);

    if (new_ch != s->ch) { s->hero_dir = (new_ch > s->ch) ? 1 : -1; if (abs(new_ch - s->ch) > nch / 2) s->hero_dir = -s->hero_dir; s->prev_ch = s->ch; s->ch = new_ch; s->hero_t = 0; }
    if (new_stg != s->stg) { s->stage_dir = (new_stg > s->stg) ? 1 : -1; s->prev_stg = s->stg; s->stg = new_stg; s->stage_t = 0; }
    return play;
}

/* ---- the pause menu (android.cpp android_ingame_menu): over the frozen game picture ----------------------------
   left: the hero in play (portrait, name, line), CONTINUAR and "Sair do jogo" (a second tap within 3 s quits);
   right: a glass panel with the graphics' switches (cards) and the sound and controls' sliders. */
namespace {
/* a slider card: the name at the left, the value at the right, the track under them; dragging anywhere on it */
bool slider(ImDrawList *dl, const char *id, ImVec2 a, ImVec2 b, const char *name, float *v, float lo, float hi, ImU32 accent)
{
    bool held;
    tap(id, a, b, &held);
    const float rd = U * 1.8f, pad = U * 1.6f;
    dl->AddRectFilled(a, b, held ? IM_COL32(255, 255, 255, 34) : IM_COL32(255, 255, 255, 16), rd);
    dl->AddRect(a, b, held ? alpha(accent, 0.8f) : IM_COL32(255, 255, 255, 40), rd, 0, std::max(1.0f, U * 0.16f));
    const float tx0 = a.x + pad + U * 0.6f, tx1 = b.x - pad - U * 0.6f;
    float old = *v;
    if (held) *v = std::clamp(lo + (ImGui::GetIO().MousePos.x - tx0) / std::max(1.0f, tx1 - tx0) * (hi - lo), lo, hi);
    const float k = (*v - lo) / std::max(0.001f, hi - lo);
    char val[16];
    snprintf(val, sizeof val, "%d%%", (int)(*v + 0.5f));
    const float ts = U * 2.6f, h = b.y - a.y;
    float vs = tsize(ts, val).x;
    float ns = fit(ts, name, (b.x - a.x) - 2 * pad - vs - U * 2);
    const float ty = a.y + h * 0.18f;
    text(dl, ns, ImVec2(a.x + pad, ty), IM_COL32(230, 234, 248, 255), name, 0, true);
    text(dl, ts, ImVec2(b.x - pad, ty), accent, val, 1, true);
    const float ty1 = a.y + h * 0.72f, th = U * 1.0f, knob = U * 1.9f;
    dl->AddRectFilled(ImVec2(tx0, ty1 - th / 2), ImVec2(tx1, ty1 + th / 2), IM_COL32(60, 66, 86, 255), th);
    float kx = tx0 + (tx1 - tx0) * k;
    hgrad(dl, ImVec2(tx0, ty1 - th / 2), ImVec2(std::max(tx0 + 1, kx), ty1 + th / 2), alpha(accent, 0.6f), accent);
    if (held) glow(dl, ImVec2(kx, ty1), ImVec2(knob * 2.6f, knob * 2.6f), alpha(accent, 0.55f));
    dl->AddCircleFilled(ImVec2(kx, ty1 + U * 0.25f), knob, IM_COL32(0, 0, 0, 80), 30);
    dl->AddCircleFilled(ImVec2(kx, ty1), knob * (held ? 1.12f : 1.0f), IM_COL32_WHITE, 30);
    return *v != old;
}
/* a plain card button with a title, a line and a chip at the right (the sound output) */
bool chip_card(ImDrawList *dl, const char *id, ImVec2 a, ImVec2 b, const char *name, const char *sub, const char *chip, ImU32 accent)
{
    bool held;
    bool hit = tap(id, a, b, &held);
    const float rd = U * 1.8f, pad = U * 1.6f;
    dl->AddRectFilled(a, b, held ? IM_COL32(255, 255, 255, 40) : IM_COL32(255, 255, 255, 16), rd);
    dl->AddRect(a, b, IM_COL32(255, 255, 255, 40), rd, 0, std::max(1.0f, U * 0.16f));
    const float cs = U * 2.4f, cw = tsize(cs, chip).x + U * 3.2f, ch = U * 4.6f;
    ImVec2 ca(b.x - pad - cw, (a.y + b.y - ch) / 2), cb(b.x - pad, ca.y + ch);
    dl->AddRectFilled(ca, cb, alpha(accent, held ? 0.9f : 0.75f), ch / 2);
    text(dl, cs, ImVec2((ca.x + cb.x) / 2, ca.y + (ch - cs) / 2 - U * 0.1f), IM_COL32(20, 12, 0, 255), chip, 0.5f, true);
    float tw = ca.x - a.x - pad - U * 1.0f;
    float s1 = fit(U * 3.1f, name, tw), s2 = fit(U * 2.2f, sub, tw);
    const bool wrap = s2 < U * 1.9f;   /* too small on one line: two lines at a readable size */
    if (wrap) s2 = U * 2.0f;
    float sh = wrap ? tsize(s2, sub, tw).y : s2;
    float th = s1 + U * 0.5f + sh, y = (a.y + b.y - th) / 2;
    text(dl, s1, ImVec2(a.x + pad, y), IM_COL32_WHITE, name, 0, true);
    text(dl, s2, ImVec2(a.x + pad, y + s1 + U * 0.5f), IM_COL32(170, 178, 200, 255), sub, 0, false, false, wrap ? tw : 0);
    return hit;
}
const char *const k_hero_names[7] = { "BEAST", "CYCLOPS", "GAMBIT", "NIGHTCRAWLER", "PSYLOCKE", "WOLVERINE", "MAGNETO" };
const char *const k_hero_values[7] = { "beast", "cyclops", "gambit", "nightcrawler", "psylocke", "wolverine", "magneto" };
}  // namespace

int menu_ui_pause(int ww, int wh, PauseUi *s, MenuTexFn tex)
{
    begin_screen(ww, wh);
    const float W = (float)ww, H = (float)wh, dt = ImGui::GetIO().DeltaTime;
    s->time += dt;
    s->open_t = std::min(1.0f, s->open_t + dt * 4.5f);
    const float in = ease(s->open_t);
    for (int i = 0; i < 5; i++) {   /* the switches' animation */
        const bool on = i == 0 ? s->hd : i == 1 ? s->wide : i == 2 ? s->snow : i == 3 ? s->haze : s->fx;
        s->k[i] += ((on ? 1.0f : 0.0f) - s->k[i]) * std::min(1.0f, dt * 14);
    }
    if (s->quit_armed > 0) s->quit_armed = std::max(0.0f, s->quit_armed - dt);
    const int hero = (s->hero >= 0 && s->hero < 7) ? s->hero : 5;
    const Hero &hh = hero_of(k_hero_values[hero]);
    const ImU32 acc = hh.accent, gold = IM_COL32(255, 196, 40, 255);

    /* the frozen game, darker; the hero's colour at the left */
    ImDrawList *bgl = ImGui::GetBackgroundDrawList();
    bgl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(4, 6, 16, (int)(150 * in)));
    hgrad(bgl, ImVec2(0, 0), ImVec2(W * 0.55f, H), alpha(IM_COL32(4, 6, 16, 200), in), IM_COL32(4, 6, 16, 0));
    vgrad(bgl, ImVec2(0, H * 0.6f), ImVec2(W, H), IM_COL32(0, 0, 0, 0), alpha(IM_COL32(0, 0, 0, 200), in));
    glow(bgl, ImVec2(W * 0.16f, H * 0.5f), ImVec2(W * 0.3f, H * 0.6f), alpha(acc, 0.16f * in));

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const float m = std::max(U * 3.5f, W * 0.025f), gap = U * 2.6f, slide = (1 - in) * U * 6;
    const float lw = std::clamp(W * 0.33f, U * 52, U * 74);   /* the left column */
    const float rx0 = m + lw + gap * 1.4f, rx1 = W - m;
    int action = PAUSE_NONE;

    /* ---- left: PAUSA, the hero, the buttons ---- */
    {
        float x = m - slide, y = U * 4.5f;
        spaced(dl, U * 7.2f, ImVec2(x + U * 0.3f, y + U * 0.4f), IM_COL32(0, 0, 0, 150), tr(T_P_PAUSE), U * 1.1f);
        int v0 = dl->VtxBuffer.Size;
        spaced(dl, U * 7.2f, ImVec2(x, y), IM_COL32_WHITE, tr(T_P_PAUSE), U * 1.1f);
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, v0, dl->VtxBuffer.Size, ImVec2(x, y + U * 1.5f), ImVec2(x, y + U * 7),
                                                      IM_COL32(255, 238, 150, 255), IM_COL32(255, 150, 20, 255));
        spaced(dl, U * 2.1f, ImVec2(x + U * 0.2f, y + U * 8.6f), IM_COL32(205, 212, 235, 200), "X-MEN 2  CLONE WARS", U * 0.5f);

        /* the hero's card: his portrait, IN PLAY, his name and line */
        const float cy0 = U * 20, cy1 = H - m - U * 30;
        ImVec2 ca(x, cy0), cb(x + lw, std::max(cy0 + U * 20, cy1));
        panel(dl, ca, cb, acc);
        char nm[64];
        snprintf(nm, sizeof nm, "portrait_%s.png", k_hero_values[hero]);
        SDL_Texture *pt = tex(nm, nullptr, nullptr);
        const float pad = U * 2.0f, ph = cb.y - ca.y - 2 * pad, pw = std::min(ph * 0.82f, lw * 0.46f);
        ImVec2 pa(ca.x + pad, ca.y + pad), pb(pa.x + pw, pa.y + ph);
        if (pt) {
            dl->AddRectFilled(pa, pb, IM_COL32(0, 0, 0, 120), U * 1.6f);
            image_cover(dl, pt, pa, pb, IM_COL32_WHITE, U * 1.6f);
            vgrad(dl, ImVec2(pa.x, pb.y - ph * 0.3f), pb, IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 120));
            dl->AddRect(pa, pb, alpha(acc, 0.7f), U * 1.6f, 0, std::max(1.0f, U * 0.25f));
        }
        const float tx = (pt ? pb.x : pa.x) + U * 2.2f, tw = cb.x - pad - tx;
        float ty = pa.y + U * 1.0f;
        dl->AddRectFilled(ImVec2(tx, ty + U * 0.5f), ImVec2(tx + U * 1.2f, ty + U * 1.7f), acc, U * 0.6f);
        float s0 = fit(U * 2.2f, tr(T_P_IN_PLAY), tw - U * 2);
        text(dl, s0, ImVec2(tx + U * 2.0f, ty), alpha(acc, 0.95f), tr(T_P_IN_PLAY), 0, true);
        ty += U * 4.0f;
        float s1 = fit(U * 5.4f, k_hero_names[hero], tw);
        text(dl, s1, ImVec2(tx, ty), IM_COL32_WHITE, k_hero_names[hero], 0, true, true);
        ty += s1 + U * 1.4f;
        text(dl, U * 2.3f, ImVec2(tx, ty), IM_COL32(190, 198, 222, 255), tr(hh.line), 0, false, false, tw);

        /* CONTINUAR and Sair do jogo */
        const float by0 = cb.y + U * 3.0f, bh = U * 13.5f;
        if (cta(dl, "##continue", ImVec2(x, by0), ImVec2(x + lw, by0 + bh), tr(T_P_CONTINUE), U * 5.2f, s->time, true)) action = PAUSE_CONTINUE;
        ImVec2 qa(x, by0 + bh + U * 2.4f), qb(x + lw, std::min(H - m, by0 + bh + U * 2.4f + U * 9.5f));
        bool qheld;
        if (tap("##quit", qa, qb, &qheld)) {
            if (s->quit_armed > 0) action = PAUSE_QUIT;
            else s->quit_armed = 3.0f;
        }
        const bool armed = s->quit_armed > 0;
        const ImU32 red = IM_COL32(235, 70, 70, 255);
        dl->AddRectFilled(qa, qb, armed ? IM_COL32(150, 24, 24, 230) : (qheld ? IM_COL32(255, 255, 255, 30) : IM_COL32(10, 14, 28, 170)), U * 2.0f);
        dl->AddRect(qa, qb, armed ? IM_COL32(255, 140, 140, 220) : alpha(red, 0.75f), U * 2.0f, 0, std::max(1.0f, U * 0.2f));
        const char *ql = armed ? tr(T_P_QUIT_AGAIN) : tr(T_P_QUIT);
        float qs = fit(U * 3.4f, ql, qb.x - qa.x - U * 6);
        text(dl, qs, ImVec2((qa.x + qb.x) / 2, (qa.y + qb.y) / 2 - qs * 0.58f), armed ? IM_COL32_WHITE : IM_COL32(255, 200, 200, 255), ql, 0.5f, true);
        if (armed) {   /* the time left to confirm: a bar under the label */
            float k = s->quit_armed / 3.0f;
            dl->AddRectFilled(ImVec2(qa.x + U * 2, qb.y - U * 1.4f), ImVec2(qa.x + U * 2 + (qb.x - qa.x - U * 4) * k, qb.y - U * 0.9f), IM_COL32(255, 200, 200, 200), U * 0.3f);
        }
    }

    /* ---- right: the panel ---- */
    {
        ImVec2 a(rx0 + slide, m), b(rx1 + slide, H - m);
        panel(dl, a, b, gold);
        const float pad = U * 2.6f, cg = U * 1.6f;
        const float x0 = a.x + pad, x1 = b.x - pad, cw = (x1 - x0 - cg) / 2;
        float y = a.y + pad;
        /* the rows' heights from the room there is: 3 rows of switches, then the sound and the controls */
        const float avail = b.y - pad - y;
        const float lab = U * 5.2f;
        const float row = std::clamp((avail - 3 * lab - 2 * cg - U * 4.8f) / 5.0f, U * 9.0f, U * 14.0f);
        label(dl, ImVec2(x0, y), upper(tr(T_P_GRAPHICS)).c_str(), gold);
        y += lab;
        struct Sw { int name, sub; bool *v; ImU32 c; };
        Sw sw[5] = { { T_P_HD, T_P_HD_SUB, &s->hd, gold }, { T_P_WIDE, T_P_WIDE_SUB, &s->wide, IM_COL32(80, 170, 255, 255) },
                     { T_P_SNOW, T_P_SNOW_SUB, &s->snow, IM_COL32(170, 220, 255, 255) }, { T_P_HAZE, T_P_HAZE_SUB, &s->haze, IM_COL32(150, 160, 230, 255) },
                     { T_P_FX, T_P_FX_SUB, &s->fx, IM_COL32(255, 130, 50, 255) } };
        for (int i = 0; i < 5; i++) {
            const int c = i % 2, r = i / 2;
            ImVec2 ta(x0 + c * (cw + cg), y + r * (row + cg)), tb(ta.x + cw, ta.y + row);
            if (i == 4) tb.x = x1;   /* the last one: the whole width */
            char id[16];
            snprintf(id, sizeof id, "##sw%d", i);
            if (toggle(dl, id, ta, tb, tr(sw[i].name), tr(sw[i].sub), s->k[i], sw[i].c)) {
                *sw[i].v = !*sw[i].v;
                if (i == 1) action = PAUSE_WIDE;
            }
        }
        y += 3 * row + 2 * cg + U * 2.4f;
        label(dl, ImVec2(x0, y), upper(tr(T_P_SOUND)).c_str(), IM_COL32(90, 220, 140, 255));
        y += lab;
        slider(dl, "##vol", ImVec2(x0, y), ImVec2(x0 + cw, y + row), tr(T_P_VOL), &s->volume, 0, 100, IM_COL32(90, 220, 140, 255));
        if (chip_card(dl, "##out", ImVec2(x0 + cw + cg, y), ImVec2(x1, y + row), tr(T_P_AUDIO_OUT), tr(T_P_OUT_SUB), s->audio_name ? s->audio_name : "-",
                      IM_COL32(90, 220, 140, 255)))
            action = PAUSE_AUDIO;
        y += row + U * 2.4f;
        label(dl, ImVec2(x0, y), upper(tr(T_P_CONTROLS)).c_str(), IM_COL32(186, 96, 255, 255));
        y += lab;
        slider(dl, "##size", ImVec2(x0, y), ImVec2(x0 + cw, y + row), tr(T_P_SIZE), &s->size, 70, 140, IM_COL32(186, 96, 255, 255));
        slider(dl, "##alpha", ImVec2(x0 + cw + cg, y), ImVec2(x1, y + row), tr(T_P_ALPHA), &s->opacity, 20, 100, IM_COL32(186, 96, 255, 255));
    }
    ImGui::End();   /* no language pill here: it is chosen on the start menu */
    return action;
}
