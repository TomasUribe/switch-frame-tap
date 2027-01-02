/* ui.h - v0.7.12: the viewer's look. One home screen while there is no
 * picture, and one settings drawer (Esc, or the Settings button) with every
 * option in it, over the home screen or over the game - mouse or keys. The
 * old shortcuts (R, M, F11, Tab, I, O, V, A, B, U, T, Y) still work; P opens the drawer at
 * the picture controls; T cycles display orientation, Y the render scale.
 *
 * Immediate mode: every draw lays the controls out again and remembers where
 * the clickable ones are; the next mouse event is matched against that.
 * Everything is in 720p units ("the height is 720"): the home screen is
 * 1280x720 logical, over the game it is scaled with the picture.
 */
#pragma once

/* ---- the theme -------------------------------------------------------- */
/* v0.7.26: charcoal, light grey cards and thin lines, one cyan for focus,
 * green / amber / red only for state */
static const SDL_Color UI_BG = { 45, 45, 45, 255 }, UI_SURF = { 56, 56, 56, 255 }, UI_SURF2 = { 60, 60, 60, 255 },
                       UI_SURF3 = { 74, 74, 74, 255 }, UI_LINE = { 255, 255, 255, 26 },
                       UI_INK = { 255, 255, 255, 255 }, UI_DIM = { 168, 168, 168, 255 }, UI_FAINT = { 143, 143, 143, 255 },
                       UI_ACC = { 58, 210, 230, 255 }, UI_GOOD = { 74, 222, 128, 255 }, UI_WARN = { 255, 194, 61, 255 },
                       UI_BAD = { 229, 72, 61, 255 };

static int g_ui_open = 0;                  /* the settings drawer */
static int g_ui_page = 0;                  /* ...which page: 0 Settings, 1 Controller (padui.h) */
static int g_pad_tab = 0;                  /* the Controller page's tab: 0 keyboard, 1 mouse, 2 controller */
static int g_ui_focus = 0, g_ui_kbd = 0;   /* the row the keys are on; shown after a key */
static float g_ui_scroll = 0, g_ui_content_h = 0;
static float g_home_scroll = 0, g_home_content_h = 0;
static float g_ui_mx = -1, g_ui_my = -1;   /* the mouse, in UI units (logical / g_ui_k) */
static float g_ui_wx = -1, g_ui_wy = -1;   /* the mouse, in window pixels (for fixed chrome) */
static Uint64 g_ui_mouse_t = 0;            /* last pointer activity inside the window */
static int g_ui_cursor_hidden = 0;         /* v0.7.20: hidden over a still fullscreen picture */
static int g_ui_ptr_inside = 0;            /* mouse is over the window: show hover chrome */
static int g_ui_drag = 0, g_ui_drag_arg = 0;
static float g_ui_k = 1, g_ui_w = 1280;    /* units -> logical, and the width in units, at the last draw */
static int g_ui_scroll_to = -1;            /* bring this row into view at the next draw */
/* Active scrollbar geometry (for thumb dragging without a mouse wheel). */
static float g_sb_top = 0, g_sb_h = 0, g_sb_content = 0, g_sb_view = 0;
static float *g_sb_scroll_ptr = NULL;
static SDL_Window *g_ui_win = NULL;        /* for the fullscreen switch's state (app_events sets it) */
static int g_ui_hit_window = 0;            /* next ui_hit() is in window pixels (fixed chrome) */
static int g_ui_popout_map = 0;            /* ui_in: map window mouse → design-space card */
static float g_ui_popout_x0 = 0, g_ui_popout_y0 = 0, g_ui_popout_scale = 1;
/* Settings density: desktop 1.0 / tablet 0.85 / mobile 0.70. Applied by redrawing
 * at native pixels (smaller font px + control sizes) - stays sharp, never blit-scaled. */
static float g_ui_d = 1.f;

static float ui_d(float v) { return v * g_ui_d; }
static int ui_px(int px)
{
    int v = (int)((float)px * g_ui_d + 0.5f);
    return v < 11 ? 11 : v; /* floor: still readable on mobile */
}
static void ui_open(int open);
static void ui_page(int page);

enum { H_NONE, H_SETTINGS, H_CLOSE, H_BACKDROP, H_CONN, H_IP, H_FULL, H_VSYNC, H_PACING, H_ASPECT, H_ORIENT, H_ORIENTBTN,
       H_ORIENTCYCLE, H_FOLLOWSWU, H_CHROMELESS, H_UPS, H_HUD, H_HWDEC,
       H_PIC, H_PIC_RESET, H_SOUND, H_VOLUME, H_REC, H_PANEL, H_FSR_SHARP, H_SUPPORT, H_SCROLL,
       H_WIN_MIN, H_WIN_MAX, H_WIN_CLOSE, H_UPD, H_UPD_BETA, H_UPD_AUTO, H_PIN, H_REC1, H_PAD, H_PADKB,
       H_PADMENU, H_PADBACK, H_PADMOUSE, H_PADTAB, H_PADBIND, H_PADMBTN, H_PADMODE, H_PADINV, H_PADSL, H_PADCHANGE,
       H_PADSWAP, H_PADRESET, H_DOCK, H_DRIVER, H_REPORT, H_HELP, H_RECDIR, H_SETCAT };

typedef struct { SDL_FRect r; int id, arg, window_space; } ui_hit_t;
static ui_hit_t g_ui_hits[256];
static int g_ui_nhits;
/* the drawer's rows in order, for the keys: (id, arg) */
static struct { int id, arg; float y, h; } g_ui_rows[128];
static int g_ui_nrows;

static void ui_hit(float x, float y, float w, float h, int id, int arg)
{
    if (g_ui_nhits < (int)(sizeof(g_ui_hits) / sizeof(g_ui_hits[0])))
        g_ui_hits[g_ui_nhits++] = (ui_hit_t){ { x, y, w, h }, id, arg, g_ui_hit_window };
}

static int ui_in(float x, float y, float w, float h)
{
    float mx = g_ui_mx, my = g_ui_my;
    if (g_ui_hit_window) {
        if (g_ui_popout_map && g_ui_popout_scale > 0.f) {
            mx = (g_ui_wx - g_ui_popout_x0) / g_ui_popout_scale;
            my = (g_ui_wy - g_ui_popout_y0) / g_ui_popout_scale;
        } else {
            mx = g_ui_wx;
            my = g_ui_wy;
        }
    }
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

static void ui_row(int id, int arg, float y, float h)
{
    if (g_ui_nrows < (int)(sizeof(g_ui_rows) / sizeof(g_ui_rows[0]))) {
        g_ui_rows[g_ui_nrows].id = id; g_ui_rows[g_ui_nrows].arg = arg;
        g_ui_rows[g_ui_nrows].y = y; g_ui_rows[g_ui_nrows].h = h;
        g_ui_nrows++;
    }
}

static int g_set_side;                     /* v0.7.26: defined with the Settings categories */
static int ui_focused(int id, int arg)
{
    if (g_set_side && g_ui_open && g_ui_page != 1) return 0;   /* the keys are on the category list */
    return g_ui_kbd && g_ui_focus < g_ui_nrows && g_ui_rows[g_ui_focus].id == id && g_ui_rows[g_ui_focus].arg == arg;
}

static SDL_Color ui_alpha(SDL_Color c, int a) { c.a = (Uint8)a; return c; }

/* text that does not fit: cut with "..." */
static void ui_text_fit(SDL_Renderer *ren, const char *s, int x, int y, int px, int bold, SDL_Color c, int align, int maxw)
{
    char b[256];
    snprintf(b, sizeof(b), "%s", s);
    if (text_width(b, px, bold) > maxw) {
        size_t n = strlen(b);
        while (n > 3 && text_width(b, px, bold) > maxw) { b[--n] = 0; b[n - 1] = '.'; b[n - 2] = '.'; b[n - 3] = '.'; }
    }
    text_draw(ren, b, x, y, px, bold, c, align);
}

/* lines broken at spaces to fit maxw; returns the height used. align as text_draw: 0 = x is the left edge, 1 = x is the centre */
static int ui_wrap_a(SDL_Renderer *ren, const char *s, int x, int y, int px, int bold, SDL_Color c, int maxw, int lh, int align)
{
    char line[256];
    int used = 0;
    while (*s) {
        size_t n = 0, last_space = 0;
        while (s[n] && n < sizeof(line) - 1) {
            memcpy(line, s, n + 1); line[n + 1] = 0;
            if (text_width(line, px, bold) > maxw && last_space) break;
            if (s[n] == ' ') last_space = n;
            n++;
        }
        size_t take = s[n] ? (last_space ? last_space : n) : n;
        memcpy(line, s, take); line[take] = 0;
        text_draw(ren, line, x, y + used, px, bold, c, align);
        used += lh;
        s += take;
        while (*s == ' ') s++;
    }
    return used;
}

static int ui_wrap(SDL_Renderer *ren, const char *s, int cx, int y, int px, int bold, SDL_Color c, int maxw, int lh)
{
    return ui_wrap_a(ren, s, cx, y, px, bold, c, maxw, lh, 1);
}

/* ---- the controls ------------------------------------------------------ */

/* a toggle switch, its right edge at xr */
static void ui_toggle(SDL_Renderer *ren, float xr, float y, int on, int id, int enabled)
{
    const float w = ui_d(44), h = ui_d(24), x = xr - w;
    const float knob = ui_d(18), inset = ui_d(3);
    SDL_Color track = on ? UI_ACC : UI_SURF3;
    if (!enabled) track = ui_alpha(track, 90);
    ui_rrect(ren, x, y, w, h, h / 2, track);
    ui_rrect(ren, on ? x + w - knob - inset : x + inset, y + inset, knob, knob, knob / 2, enabled ? UI_INK : UI_DIM);
    if (enabled) ui_hit(x - 4, y - 6, w + 8, h + 12, id, !on);
}

/* segmented buttons, right edge at xr (or centred at cx when xr < 0).
 * maxw > 0 clamps the control so it never overlaps neighbouring content. */
static float ui_seg(SDL_Renderer *ren, float xr, float cx, float y, const char *const *opt, int n, int sel, int id, int px, float maxw)
{
    px = ui_px(px);
    float h = ui_d(32), pad = ui_d(16);
    float wsum = 0, wi[8];
    for (int i = 0; i < n && i < 8; i++) { wi[i] = text_width(opt[i], px, 1) + 2 * pad; wsum += wi[i]; }
    while (maxw > 0 && wsum + 6 > maxw && pad > 6.f) {
        pad -= 2.f;
        wsum = 0;
        for (int i = 0; i < n && i < 8; i++) { wi[i] = text_width(opt[i], px, 1) + 2 * pad; wsum += wi[i]; }
    }
    while (maxw > 0 && wsum + 6 > maxw && px > 11) {
        px -= 1;
        wsum = 0;
        for (int i = 0; i < n && i < 8; i++) { wi[i] = text_width(opt[i], px, 1) + 2 * pad; wsum += wi[i]; }
    }
    float x = xr >= 0 ? xr - wsum - 6 : cx - (wsum + 6) / 2;
    ui_rrect(ren, x, y, wsum + 6, h, ui_d(9), UI_SURF2);
    float sx = x + 3;
    for (int i = 0; i < n && i < 8; i++) {
        const int hov = ui_in(sx, y, wi[i], h);
        if (i == sel) ui_rrect(ren, sx, y + 3, wi[i], h - 6, ui_d(7), UI_ACC);
        else if (hov) ui_rrect(ren, sx, y + 3, wi[i], h - 6, ui_d(7), UI_SURF3);
        text_draw(ren, opt[i], (int)(sx + wi[i] / 2), (int)(y + (h - px * 1.18f) / 2), px, 1, i == sel ? (SDL_Color){ 8, 20, 30, 255 } : UI_INK, 1);
        ui_hit(sx, y, wi[i], h, id, i);
        sx += wi[i];
    }
    return wsum + 6;
}

/* Vertical scrollbar when content overflows the view (mouse-wheel optional). */
static void ui_scrollbar(SDL_Renderer *ren, float track_x, float top, float view_h, float content_h, float *scroll)
{
    if (!scroll || content_h <= view_h + 1.f) { g_sb_scroll_ptr = NULL; return; }
    float maxs = content_h - view_h;
    if (*scroll < 0) *scroll = 0;
    if (*scroll > maxs) *scroll = maxs;
    const float tw = 8.f;
    float thumb_h = view_h * view_h / content_h;
    if (thumb_h < 28.f) thumb_h = 28.f;
    if (thumb_h > view_h) thumb_h = view_h;
    float thumb_y = top + (maxs > 0.f ? (*scroll / maxs) * (view_h - thumb_h) : 0.f);
    ui_rrect(ren, track_x, top, tw, view_h, 4.f, UI_SURF3);
    /* Wide hit pad so chromeless panel-drag does not steal the grab. */
    const int hov = ui_in(track_x - 10, top, tw + 20, view_h);
    ui_rrect(ren, track_x, thumb_y, tw, thumb_h, 4.f, hov || g_ui_drag == H_SCROLL ? UI_INK : UI_DIM);
    g_sb_top = top;
    g_sb_h = view_h;
    g_sb_content = content_h;
    g_sb_view = view_h;
    g_sb_scroll_ptr = scroll;
    ui_hit(track_x - 10, top, tw + 20, view_h, H_SCROLL, 0);
}

static void ui_scroll_drag(float my)
{
    if (!g_sb_scroll_ptr || g_sb_content <= g_sb_view + 1.f) return;
    float maxs = g_sb_content - g_sb_view;
    float thumb_h = g_sb_view * g_sb_view / g_sb_content;
    if (thumb_h < 28.f) thumb_h = 28.f;
    if (thumb_h > g_sb_h) thumb_h = g_sb_h;
    float span = g_sb_h - thumb_h;
    float t = span > 1.f ? (my - g_sb_top - thumb_h * 0.5f) / span : 0.f;
    if (t < 0.f) t = 0.f;
    if (t > 1.f) t = 1.f;
    *g_sb_scroll_ptr = t * maxs;
}

/* a pill button, right edge at xr (or centred at cx when xr < 0); returns its width */
static float ui_button(SDL_Renderer *ren, float xr, float cx, float y, const char *label, SDL_Color fill, SDL_Color ink, int id, int arg, int enabled)
{
    const int px = ui_px(15);
    const float w = text_width(label, px, 1) + ui_d(32), h = ui_d(32);
    const float x = xr >= 0 ? xr - w : cx - w / 2;
    SDL_Color f = fill;
    if (enabled && ui_in(x, y, w, h)) { f.r = (Uint8)(f.r + (255 - f.r) / 8); f.g = (Uint8)(f.g + (255 - f.g) / 8); f.b = (Uint8)(f.b + (255 - f.b) / 8); }
    ui_rrect(ren, x, y, w, h, h / 2, enabled ? f : ui_alpha(f, 80));
    text_draw(ren, label, (int)(x + w / 2), (int)(y + ui_d(7)), px, 1, enabled ? ink : UI_FAINT, 1);
    if (enabled) ui_hit(x, y, w, h, id, arg);
    return w;
}

/* Chrome density from window width - same tiers as settings (sharp native redraw). */
static float ui_chrome_dens(int ow)
{
    if (ow >= 1100) return 1.00f;
    if (ow >= 800) return 0.85f;
    return 0.70f;
}

/* Expanded = desktop-fullscreen (F11 / middle / double-click) or maximized. */
static int ui_win_expanded(void)
{
    if (!g_ui_win) return 0;
    const Uint32 fl = SDL_GetWindowFlags(g_ui_win);
    return (fl & (SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_MAXIMIZED)) != 0;
}

/* Chrome hit pad: visual button is d×d; hits are a few px larger so clicks land. */
static void ui_chrome_hit(float x, float y, float d, int id)
{
    const float pad = d * 0.14f;
    ui_hit(x - pad, y - pad, d + pad * 2, d + pad * 2, id, 0);
}

/* Hover tip centered under a chrome button; clamped so it stays on-screen. */
static void ui_chrome_tip_below(SDL_Renderer *ren, float x, float y, float d, const char *tip)
{
    if (!tip || !tip[0]) return;
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    const int px = d >= 38.f ? 14 : d >= 32.f ? 13 : 12;
    const float tw = text_width(tip, px, 1) + d * 0.48f;
    const float th = d * 0.62f;
    const float margin = d * 0.12f;
    float tx = x + (d - tw) * 0.5f;
    float ty = y + d + margin;
    if (ow > 0) {
        if (tx < margin) tx = margin;
        if (tx + tw > (float)ow - margin) tx = (float)ow - margin - tw;
        if (tx < margin) tx = margin; /* still too wide: pin left */
    }
    if (oh > 0 && ty + th > (float)oh - margin) {
        /* Prefer under; if that clips the bottom, flip above the button. */
        const float above = y - margin - th;
        if (above >= margin) ty = above;
        else ty = (float)oh - margin - th;
        if (ty < margin) ty = margin;
    }
    ui_rrect(ren, tx, ty, tw, th, th * 0.5f, (SDL_Color){ 21, 24, 30, 230 });
    text_draw(ren, tip, (int)(tx + tw * 0.5f), (int)(ty + th * 0.18f), px, 1, UI_INK, 1);
}

/* the settings button: a gear in a round button, tip under on hover */
static void ui_gear_button(SDL_Renderer *ren, float xr, float y, float d, SDL_Color bg, int id)
{
    const float x = xr - d, inset = d * 0.19f;
    const int hov = ui_in(x, y, d, d);
    SDL_Color b = bg;
    if (hov) { b = UI_SURF3; b.a = bg.a > 230 ? bg.a : 230; }
    ui_rrect(ren, x, y, d, d, d / 2, b);
    ui_gear_init(ren);
    if (g_ui_gear) {
        SDL_SetTextureColorMod(g_ui_gear, UI_INK.r, UI_INK.g, UI_INK.b);
        SDL_SetTextureAlphaMod(g_ui_gear, 255);
        const SDL_FRect g = { x + inset, y + inset, d - inset * 2, d - inset * 2 };
        SDL_RenderCopyF(ren, g_ui_gear, NULL, &g);
    }
    if (hov) ui_chrome_tip_below(ren, x, y, d, "Settings");
    ui_chrome_hit(x, y, d, id);
}

/* Cycle picture orientation (Flip-Grip / TATE). Top-right, between gear and pin. */
static void ui_orient_button(SDL_Renderer *ren, float x, float y, float d, SDL_Color bg, int id)
{
    const int hov = ui_in(x, y, d, d);
    SDL_Color b = bg;
    if (g_orient != 0) b = (SDL_Color){ UI_ACC.r, UI_ACC.g, UI_ACC.b, 220 };
    else if (hov) { b = UI_SURF3; b.a = bg.a > 230 ? bg.a : 230; }
    ui_rrect(ren, x, y, d, d, d / 2, b);
    char lab[8];
    if (g_orient == 0) snprintf(lab, sizeof(lab), "0");
    else snprintf(lab, sizeof(lab), "%d", g_orient);
    const int px = d >= 38.f ? 14 : d >= 32.f ? 13 : 12;
    SDL_Color ink = g_orient != 0 ? (SDL_Color){ 12, 14, 18, 255 } : UI_INK;
    text_draw(ren, lab, (int)(x + d * 0.5f), (int)(y + d * 0.28f), px, 1, ink, 1);
    if (hov) ui_chrome_tip_below(ren, x, y, d, "Orientation");
    ui_chrome_hit(x, y, d, id);
}

/* the controller button: a gamepad in a round button at the top left */
static void ui_pad_button(SDL_Renderer *ren, float x, float y, float d, SDL_Color bg, int id)
{
    const float inset = d * 0.17f;
    const int hov = ui_in(x, y, d, d);
    SDL_Color b = bg;
    if (hov) { b = UI_SURF3; b.a = bg.a > 230 ? bg.a : 230; }
    ui_rrect(ren, x, y, d, d, d / 2, b);
    ui_pad_init(ren);
    if (g_ui_pad) {
        SDL_SetTextureColorMod(g_ui_pad, UI_INK.r, UI_INK.g, UI_INK.b);
        SDL_SetTextureAlphaMod(g_ui_pad, 255);
        const SDL_FRect g = { x + inset, y + inset, d - inset * 2, d - inset * 2 };
        SDL_RenderCopyF(ren, g_ui_pad, NULL, &g);
    }
    if (hov) ui_chrome_tip_below(ren, x, y, d, "Controller");
    ui_chrome_hit(x, y, d, id);
}

/* Borderless window controls (min / max / close), drawn left of the gear. */
static void ui_win_btn(SDL_Renderer *ren, float x, float y, float d, int id, int danger)
{
    const int hov = ui_in(x, y, d, d);
    SDL_Color b = (SDL_Color){ 21, 24, 30, 200 };
    if (hov) b = danger ? (SDL_Color){ 185, 28, 28, 230 } : UI_SURF3;
    ui_rrect(ren, x, y, d, d, d / 2, b);
    SDL_SetRenderDrawColor(ren, UI_INK.r, UI_INK.g, UI_INK.b, 255);
    const float cx = x + d * 0.5f, cy = y + d * 0.5f;
    const float arm = d * 0.17f, box = d * 0.33f;
    if (id == H_WIN_MIN) {
        SDL_RenderDrawLineF(ren, cx - arm, cy, cx + arm, cy);
        SDL_RenderDrawLineF(ren, cx - arm, cy + 1, cx + arm, cy + 1);
    } else if (id == H_WIN_MAX) {
        /* Restore glyph when fullscreen (F11/middle/double) or maximized. */
        if (ui_win_expanded()) {
            const float s = box * 0.78f, gap = box * 0.22f;
            SDL_FRect back = { cx - s * 0.35f, cy - s * 0.65f, s, s };
            SDL_FRect front = { cx - s * 0.65f, cy - s * 0.35f, s, s };
            (void)gap;
            SDL_RenderDrawRectF(ren, &back);
            SDL_SetRenderDrawColor(ren, b.r, b.g, b.b, b.a);
            SDL_RenderFillRectF(ren, &front);
            SDL_SetRenderDrawColor(ren, UI_INK.r, UI_INK.g, UI_INK.b, 255);
            SDL_RenderDrawRectF(ren, &front);
        } else {
            SDL_FRect r = { cx - box * 0.5f, cy - box * 0.5f, box, box };
            SDL_RenderDrawRectF(ren, &r);
        }
    } else { /* close */
        SDL_RenderDrawLineF(ren, cx - arm, cy - arm, cx + arm, cy + arm);
        SDL_RenderDrawLineF(ren, cx - arm, cy - arm + 1, cx + arm - 1, cy + arm);
        SDL_RenderDrawLineF(ren, cx + arm, cy - arm, cx - arm, cy + arm);
        SDL_RenderDrawLineF(ren, cx + arm - 1, cy - arm, cx - arm, cy + arm - 1);
    }
    ui_chrome_hit(x, y, d, id);
}

/* Pin / always-on-top: right of orient (or gear), left of min/max/close when borderless. */
static void ui_pin_button(SDL_Renderer *ren, float x, float y, float d)
{
    const int hov = ui_in(x, y, d, d);
    const int on = g_always_on_top;
    SDL_Color b = (SDL_Color){ 21, 24, 30, 200 };
    if (on) b = (SDL_Color){ UI_ACC.r, UI_ACC.g, UI_ACC.b, 220 };
    else if (hov) { b = UI_SURF3; b.a = 230; }
    ui_rrect(ren, x, y, d, d, d / 2, b);
    ui_pin_init(ren);
    if (g_ui_pin) {
        if (on) SDL_SetTextureColorMod(g_ui_pin, 12, 14, 18);
        else SDL_SetTextureColorMod(g_ui_pin, UI_INK.r, UI_INK.g, UI_INK.b);
        SDL_SetTextureAlphaMod(g_ui_pin, 255);
        const float inset = d * 0.18f;
        const SDL_FRect g = { x + inset, y + inset, d - inset * 2, d - inset * 2 };
        SDL_RenderCopyF(ren, g_ui_pin, NULL, &g);
    }
    if (hov) ui_chrome_tip_below(ren, x, y, d, on ? "Unpin from top" : "Pin to top");
    ui_chrome_hit(x, y, d, H_PIN);
}

/* Layout of top chrome in window/output pixels. Returns button count.
 * Right→left: [close max min] pin [orient] gear; left: pad. */
static int ui_chrome_layout(int ow, float *xs, int *ids, float *out_d, float *out_y)
{
    const float dens = ui_chrome_dens(ow);
    const float d = 42.f * dens, gap = 8.f * dens, y = 10.f * dens, margin = 10.f * dens;
    float right = (float)ow - margin;
    int n = 0;
    /* Keep min/max/close in fullscreen too - max shows restore and matches F11. */
    if (g_chromeless) {
        ids[n] = H_WIN_CLOSE; xs[n] = right - d; n++; right -= d + gap;
        ids[n] = H_WIN_MAX;   xs[n] = right - d; n++; right -= d + gap;
        ids[n] = H_WIN_MIN;   xs[n] = right - d; n++; right -= d + gap;
    }
    ids[n] = H_PIN;      xs[n] = right - d; n++; right -= d + gap;
    if (g_orient_btn) {
        ids[n] = H_ORIENT; xs[n] = right - d; n++; right -= d + gap;
    }
    /* v0.7.26: no settings or controller buttons here - the home screen and
     * the dock over the game have them */
    (void)right;
    *out_d = d; *out_y = y;
    return n;
}

/* how far from the left edge the top-left chrome reaches (output pixels, with a gap):
 * the stats overlay, the REC badge and the brand sit right of it */
static float ui_chrome_left_extent_px(SDL_Renderer *ren)
{
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    (void)ow; (void)oh;
    return 0.f;   /* v0.7.26: no button in the top-left corner any more - overlays start there */
}

/* the same, in 720p units over the picture (the picture may not reach the window's edge) */
static float ui_left_inset720(SDL_Renderer *ren, int W, int H)
{
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    if (ow < 80 || oh < 40 || W <= 0 || H <= 0) return 0;
    const float s = fminf((float)ow / (float)W, (float)oh / (float)H);
    const float need = ui_chrome_left_extent_px(ren) - ((float)ow - (float)W * s) * 0.5f;
    return need > 0 ? need / s / ((float)H / 720.f) : 0;
}

/* Hit-test chrome from geometry alone (does not depend on the last paint). */
static int ui_chrome_at(SDL_Renderer *ren, float wx, float wy, int *out_id)
{
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    if (ow < 80 || oh < 40) return 0;
    float xs[8], d = 42.f, y = 10.f;
    int ids[8];
    const int n = ui_chrome_layout(ow, xs, ids, &d, &y);
    const float pad = d * 0.14f;
    for (int i = 0; i < n; i++) {
        if (wx >= xs[i] - pad && wx < xs[i] + d + pad &&
            wy >= y - pad && wy < y + d + pad) {
            *out_id = ids[i];
            return 1;
        }
    }
    return 0;
}

static void ui_chrome_activate(SDL_Window *win, int id)
{
    switch (id) {
    case H_SETTINGS: ui_open(1); ui_page(0); break;
    case H_PADMENU: ui_open(1); ui_page(1); break;
    case H_ORIENT: act_orient_cycle(); break;
    case H_PIN: act_always_on_top(win, !g_always_on_top); break;
    case H_WIN_MIN: if (win) SDL_MinimizeWindow(win); break;
    case H_WIN_MAX:
        /* Same expand/restore path as F11, double-click, and middle-click. */
        if (win) {
            const Uint32 fl = SDL_GetWindowFlags(win);
            if (fl & SDL_WINDOW_FULLSCREEN_DESKTOP) act_fullscreen(win);
            else if (fl & SDL_WINDOW_MAXIMIZED) SDL_RestoreWindow(win);
            else act_fullscreen(win);
        }
        break;
    case H_WIN_CLOSE: if (!dock_close_to_tray(win)) g_quit = 1; break;
    default: break;
    }
}

static void ui_top_chrome(SDL_Renderer *ren, float xr, float y, SDL_Color gear_bg, int paint)
{
    (void)xr; (void)y;
    int ow = 0, oh = 0;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    float xs[8], d = 42.f, cy = 10.f;
    int ids[8];
    const int n = ui_chrome_layout(ow, xs, ids, &d, &cy);
    for (int i = 0; i < n; i++) {
        if (ids[i] == H_SETTINGS) {
            if (paint) ui_gear_button(ren, xs[i] + d, cy, d, gear_bg, H_SETTINGS);
            else ui_chrome_hit(xs[i], cy, d, H_SETTINGS);
        } else if (ids[i] == H_PADMENU) {
            if (paint) ui_pad_button(ren, xs[i], cy, d, gear_bg, H_PADMENU);
            else ui_chrome_hit(xs[i], cy, d, H_PADMENU);
        } else if (ids[i] == H_ORIENT) {
            if (paint) ui_orient_button(ren, xs[i], cy, d, gear_bg, H_ORIENT);
            else ui_chrome_hit(xs[i], cy, d, H_ORIENT);
        } else if (ids[i] == H_PIN) {
            if (paint) ui_pin_button(ren, xs[i], cy, d);
            else ui_chrome_hit(xs[i], cy, d, H_PIN);
        } else {
            if (paint) ui_win_btn(ren, xs[i], cy, d, ids[i], ids[i] == H_WIN_CLOSE);
            else ui_chrome_hit(xs[i], cy, d, ids[i]);
        }
    }
}

/* Settings / window controls in real window pixels so they don't grow with resize.
 * paint=0 still registers hit targets so clicks stay reliable between hover frames. */
static void ui_top_chrome_fixed(SDL_Renderer *ren, SDL_Color gear_bg, int paint)
{
    int ow = 0, oh = 0, lw = 0, lh = 0;
    float sx = 1, sy = 1;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    if (ow < 80 || oh < 40) return;
    SDL_RenderGetLogicalSize(ren, &lw, &lh);
    SDL_RenderGetScale(ren, &sx, &sy);
    SDL_RenderSetLogicalSize(ren, 0, 0);
    SDL_RenderSetScale(ren, 1, 1);
    g_ui_hit_window = 1;
    ui_top_chrome(ren, (float)ow - 12.0f, 12.0f, gear_bg, paint);
    g_ui_hit_window = 0;
    if (lw > 0 && lh > 0) SDL_RenderSetLogicalSize(ren, lw, lh);
    SDL_RenderSetScale(ren, sx, sy);
}

/* a small key hint, like a key cap */
static float ui_key(SDL_Renderer *ren, float x, float y, const char *k)
{
    const int px = ui_px(13);
    const float w = text_width(k, px, 1) + ui_d(14);
    ui_rrect(ren, x, y, w, ui_d(22), ui_d(6), UI_SURF3);
    text_draw(ren, k, (int)(x + w / 2), (int)(y + ui_d(3)), px, 1, UI_INK, 1);
    return w;
}

/* ---- the settings drawer ---------------------------------------------- */

static void ui_section(SDL_Renderer *ren, float x, float *y, const char *name)
{
    *y += ui_d(14);
    text_draw(ren, name, (int)x, (int)*y, ui_px(13), 1, UI_FAINT, 0);
    *y += ui_d(26);
}

/* a row's label (and a smaller line under it); the control goes on the right.
 * Titles are width-clipped so a narrow column cannot bleed into its neighbour. */
static void ui_label(SDL_Renderer *ren, float x, float y, float h, const char *label, const char *sub, int focus, float w)
{
    if (focus) ui_rrect(ren, x - ui_d(12), y - 2, w + ui_d(24), h + 4, ui_d(10), UI_SURF2);
    const int tw = (int)(w - ui_d(56)); /* leave room for the toggle / button on the right */
    if (tw < 40) return;
    if (sub && sub[0]) {
        ui_text_fit(ren, label, (int)x, (int)(y + h / 2 - ui_d(20)), ui_px(17), 0, UI_INK, 0, tw);
        ui_text_fit(ren, sub, (int)x, (int)(y + h / 2 + ui_d(2)), ui_px(13), 0, UI_DIM, 0, tw);
    } else {
        ui_text_fit(ren, label, (int)x, (int)(y + h / 2 - ui_d(11)), ui_px(17), 0, UI_INK, 0, tw);
    }
}

static const char *const ui_hud_names[HUD_MODES] = { "Off", "FPS", "Graphs", "Full" };

#include "padui.h"

/* Settings card at a fixed pixel size (x0,y0,pw,ph). Caller draws the veil.
 * Two columns only when the card is wide enough; narrower cards stay one column
 * so controls never collide. Header/footer shrink on short cards so the scroll
 * viewport never goes invalid (that was the "mush together" failure mode).
 * Layout/fonts use g_ui_d (desktop/tablet/mobile) so smaller tiers stay sharp. */
/* v0.7.26: Settings in categories - a list on the left, one category's
 * rows on the right (PgUp / PgDn move between them) */
static int g_set_cat = 0;
static int g_set_side = 1;                 /* the keys are on the category list (not the rows) */
static int g_set_top_rail = 0;             /* portrait: categories across the top (SwitchU-style) */
static const char *const g_set_cats[] = { "Connection", "Display", "Picture", "Sound", "Controller", "Dock and recording", "Help and updates" };
/* Compact names when the selected portrait tab expands to show a label. */
static const char *const g_set_cats_chip[] = { "Connection", "Display", "Picture", "Sound", "Controller", "Dock", "Help" };
#define SET_NCATS 7
static int ui_cat_on(int c) { return g_set_cat == c; }

/* Compact category glyphs for the portrait top rail (page title is in the content header).
 * hole matches the chip fill so “cutouts” stay clean. */
static void ui_setcat_icon(SDL_Renderer *ren, float cx, float cy, float s, int cat, SDL_Color ink, SDL_Color hole)
{
    const float u = s / 24.f;
    switch (cat) {
    case 0: { /* Connection: plug */
        ui_rrect(ren, cx - 2.6f * u, cy - 8.f * u, 2.0f * u, 5.5f * u, 0.7f * u, ink);
        ui_rrect(ren, cx + 0.6f * u, cy - 8.f * u, 2.0f * u, 5.5f * u, 0.7f * u, ink);
        ui_rrect(ren, cx - 5.5f * u, cy - 3.f * u, 11.f * u, 10.f * u, 2.2f * u, ink);
        ui_rrect(ren, cx - 3.5f * u, cy - 1.2f * u, 7.f * u, 6.5f * u, 1.4f * u, hole);
        break;
    }
    case 1: { /* Display: monitor */
        ui_rrect(ren, cx - 9.5f * u, cy - 7.5f * u, 19.f * u, 13.f * u, 2.2f * u, ink);
        ui_rrect(ren, cx - 7.5f * u, cy - 5.5f * u, 15.f * u, 9.f * u, 1.4f * u, hole);
        ui_rrect(ren, cx - 1.4f * u, cy + 5.5f * u, 2.8f * u, 3.2f * u, 0.8f * u, ink);
        ui_rrect(ren, cx - 5.5f * u, cy + 8.2f * u, 11.f * u, 2.2f * u, 1.0f * u, ink);
        break;
    }
    case 2: { /* Picture: framed landscape */
        ui_rrect(ren, cx - 9.f * u, cy - 7.5f * u, 18.f * u, 15.f * u, 2.0f * u, ink);
        ui_rrect(ren, cx - 7.2f * u, cy - 5.7f * u, 14.4f * u, 11.4f * u, 1.2f * u, hole);
        ui_rrect(ren, cx + 2.5f * u, cy - 3.8f * u, 3.6f * u, 3.6f * u, 1.8f * u, ink);
        ui_rrect(ren, cx - 6.5f * u, cy + 1.5f * u, 7.5f * u, 4.5f * u, 1.0f * u, ink);
        ui_rrect(ren, cx - 1.5f * u, cy - 0.5f * u, 8.5f * u, 6.5f * u, 1.0f * u, ink);
        break;
    }
    case 3: { /* Sound: speaker + waves */
        ui_rrect(ren, cx - 8.5f * u, cy - 3.2f * u, 5.5f * u, 6.4f * u, 1.2f * u, ink);
        ui_rrect(ren, cx - 3.5f * u, cy - 5.5f * u, 5.0f * u, 11.f * u, 1.4f * u, ink);
        ui_rrect(ren, cx + 3.0f * u, cy - 4.5f * u, 2.0f * u, 9.0f * u, 1.0f * u, ink);
        ui_rrect(ren, cx + 6.2f * u, cy - 6.5f * u, 2.0f * u, 13.f * u, 1.0f * u, ink);
        break;
    }
    case 4: { /* Controller: reuse pad glyph */
        ui_pad_init(ren);
        if (g_ui_pad) {
            const float d = s * 0.92f;
            SDL_SetTextureColorMod(g_ui_pad, ink.r, ink.g, ink.b);
            SDL_SetTextureAlphaMod(g_ui_pad, ink.a);
            SDL_FRect g = { cx - d * 0.5f, cy - d * 0.5f, d, d };
            SDL_RenderCopyF(ren, g_ui_pad, NULL, &g);
        } else {
            ui_rrect(ren, cx - 9.f * u, cy - 4.5f * u, 18.f * u, 9.f * u, 3.5f * u, ink);
        }
        break;
    }
    case 5: { /* Dock + recording */
        ui_rrect(ren, cx - 4.5f * u, cy - 8.f * u, 9.f * u, 12.f * u, 2.0f * u, ink);
        ui_rrect(ren, cx - 3.0f * u, cy - 6.5f * u, 6.f * u, 8.5f * u, 1.2f * u, hole);
        ui_rrect(ren, cx - 9.5f * u, cy + 4.5f * u, 19.f * u, 4.5f * u, 1.8f * u, ink);
        ui_rrect(ren, cx + 4.5f * u, cy - 8.5f * u, 4.2f * u, 4.2f * u, 2.1f * u, UI_BAD);
        break;
    }
    case 6: { /* Help */
        ui_rrect(ren, cx - 9.f * u, cy - 9.f * u, 18.f * u, 18.f * u, 9.f * u, ink);
        ui_rrect(ren, cx - 7.f * u, cy - 7.f * u, 14.f * u, 14.f * u, 7.f * u, hole);
        text_draw(ren, "?", (int)cx, (int)(cy - ui_px(14) * 0.55f), ui_px(14), 1, ink, 1);
        break;
    }
    default: break;
    }
}

/* Keyboard legend that wraps to as many rows as needed. draw=0 measures only. */
static float ui_hints_layout(SDL_Renderer *ren, float x0, float y0, float max_w,
                             const char *const *keys, const char *const *labs, int n, int draw)
{
    const float row_h = ui_d(28), gap = ui_d(14), key_gap = ui_d(6);
    float kx = x0, ky = y0;
    int rows = 1;
    for (int i = 0; i < n; i++) {
        const float kw = (float)text_width(keys[i], ui_px(13), 1) + ui_d(14);
        const float lw = (float)text_width(labs[i], ui_px(13), 0);
        const float need = kw + key_gap + lw + gap;
        if (kx > x0 + 0.5f && kx + need - gap > x0 + max_w) {
            kx = x0;
            ky += row_h;
            rows++;
        }
        if (draw) {
            ui_key(ren, kx, ky, keys[i]);
            text_draw(ren, labs[i], (int)(kx + kw + key_gap), (int)(ky + ui_d(3)), ui_px(13), 0, UI_DIM, 0);
        }
        kx += need;
    }
    (void)rows;
    return ky + row_h - y0;
}

static void ui_drawer(SDL_Renderer *ren, float x0, float y0, float pw, float ph)
{
    /* Landscape + wide enough: category list on the left. Portrait / tall card:
     * icon category rail across the top so the content column keeps full width
     * (same idea as SwitchU Settings top tabs). */
    g_set_top_rail = 0;
    const int tall_card = ph > pw * 1.05f;
    if (g_ui_page != 1 && tall_card) {
        g_set_top_rail = 1;
        ui_hit(x0, y0, pw, ph, H_PANEL, 0);
        ui_rrect(ren, x0, y0, pw, ph, ui_d(14), (SDL_Color){ UI_BG.r, UI_BG.g, UI_BG.b, 252 });
        text_draw(ren, "Settings", (int)(x0 + ui_d(16)), (int)(y0 + ui_d(14)), ui_px(20), 1, UI_INK, 0);
        ui_button(ren, x0 + pw - ui_d(12), 0, y0 + ui_d(10), "Close", UI_SURF2, UI_INK, H_CLOSE, 0, 1);

        const float inset = ui_d(10), gap = ui_d(5);
        const float avail = pw - 2.f * inset;
        float chip = (avail - gap * (SET_NCATS - 1)) / (float)SET_NCATS;
        if (chip > ui_d(46)) chip = ui_d(46);
        if (chip < ui_d(32)) chip = ui_d(32);
        /* If leftover width remains after equal icon chips, widen the selected
         * tab and show its name beside the icon. */
        float icons_w = chip * SET_NCATS + gap * (SET_NCATS - 1);
        float spare = avail - icons_w;
        const char *sel_lab = g_set_cats_chip[g_set_cat];
        const int lab_px = ui_px(13);
        float lab_w = (float)text_width(sel_lab, lab_px, 1);
        float sel_extra = 0.f;
        int show_sel_lab = 0;
        const float lab_pad = ui_d(10);
        if (spare >= lab_w + lab_pad) {
            show_sel_lab = 1;
            sel_extra = lab_w + lab_pad;
        }
        const float row_w = icons_w + sel_extra;
        float cx = x0 + (pw - row_w) * 0.5f;
        const float cy = y0 + ui_d(46);
        for (int c = 0; c < SET_NCATS; c++) {
            const int sel = c == g_set_cat;
            const float cw = sel ? chip + sel_extra : chip;
            const int hov = ui_in(cx, cy, cw, chip);
            SDL_Color chip_bg = sel ? UI_SURF : (hov ? (SDL_Color){ 52, 52, 52, 255 }
                                                    : (SDL_Color){ 50, 50, 50, 255 });
            if (sel && g_set_side && g_ui_kbd) {
                ui_rrect(ren, cx - ui_d(2), cy - ui_d(2), cw + ui_d(4), chip + ui_d(4),
                         ui_d(11), UI_ACC);
            }
            ui_rrect(ren, cx, cy, cw, chip, ui_d(10), chip_bg);
            if (sel)
                ui_rrect(ren, cx + ui_d(8), cy + chip - ui_d(5), cw - ui_d(16), ui_d(3),
                         ui_d(1.5f), UI_ACC);
            const float icon_cx = (sel && show_sel_lab) ? cx + chip * 0.5f : cx + cw * 0.5f;
            ui_setcat_icon(ren, icon_cx, cy + chip * 0.48f, chip * 0.55f, c,
                           sel ? UI_ACC : UI_INK, chip_bg);
            if (sel && show_sel_lab) {
                text_draw(ren, sel_lab, (int)(cx + chip + ui_d(2)),
                          (int)(cy + (chip - lab_px * 1.25f) * 0.5f),
                          lab_px, 1, UI_ACC, 0);
            }
            ui_hit(cx, cy, cw, chip, H_SETCAT, c);
            cx += cw + gap;
        }
        const float rail_h = (cy + chip + ui_d(12)) - y0;
        fill(ren, (int)(x0 + ui_d(16)), (int)(y0 + rail_h - ui_d(2)),
             (int)(pw - ui_d(32)), 1, (SDL_Color){ 74, 74, 74, 255 });
        y0 += rail_h;
        ph -= rail_h;
    } else if (g_ui_page != 1 && pw >= ui_d(560)) {
        const float sbw = ui_d(260);
        ui_hit(x0, y0, pw, ph, H_PANEL, 0);
        ui_rrect(ren, x0, y0, pw, ph, ui_d(14), (SDL_Color){ UI_BG.r, UI_BG.g, UI_BG.b, 252 });
        text_draw(ren, "Settings", (int)(x0 + ui_d(26)), (int)(y0 + ui_d(22)), ui_px(26), 1, UI_INK, 0);
        float cy = y0 + ui_d(76);
        for (int c = 0; c < SET_NCATS; c++) {
            const float h = ui_d(48);
            const int sel = c == g_set_cat, hov = ui_in(x0 + ui_d(12), cy, sbw - ui_d(24), h);
            if (sel || hov) ui_rrect(ren, x0 + ui_d(12), cy, sbw - ui_d(24), h, ui_d(6), sel ? UI_SURF : (SDL_Color){ 52, 52, 52, 255 });
            if (sel && g_set_side && g_ui_kbd) {   /* the keys are here */
                ui_rrect(ren, x0 + ui_d(8), cy - ui_d(4), sbw - ui_d(16), h + ui_d(8), ui_d(9), UI_ACC);
                ui_rrect(ren, x0 + ui_d(11), cy - ui_d(1), sbw - ui_d(22), h + ui_d(2), ui_d(7), UI_BG);
                ui_rrect(ren, x0 + ui_d(12), cy, sbw - ui_d(24), h, ui_d(6), UI_SURF);
            }
            if (sel) ui_rrect(ren, x0 + ui_d(16), cy + ui_d(10), ui_d(5), h - ui_d(20), ui_d(2.5f), UI_ACC);
            text_draw(ren, g_set_cats[c], (int)(x0 + ui_d(32)), (int)(cy + (h - ui_px(17) * 1.25f) / 2), ui_px(17), 1, sel ? UI_ACC : UI_INK, 0);
            ui_hit(x0 + ui_d(12), cy, sbw - ui_d(24), h, H_SETCAT, c);
            cy += h + ui_d(4);
        }
        fill(ren, (int)(x0 + sbw), (int)(y0 + ui_d(16)), 1, (int)(ph - ui_d(32)), (SDL_Color){ 74, 74, 74, 255 });
        x0 += sbw;
        pw -= sbw;
    }
    const float min_col = ui_d(280), two_col_w = ui_d(720);
    const int cols = (g_ui_page != 1) ? 1 : pw >= two_col_w ? 2 : 1;   /* v0.7.26: one category, one column */
    const float pad = pw >= ui_d(500) ? ui_d(26) : ui_d(16), gap = ui_d(22);
    float col_w = cols == 2 ? (pw - pad * 2 - gap) * 0.5f : pw - 2 * pad;
    if (col_w < ui_d(120)) col_w = pw - 2 * pad;
    const int use_cols = (cols == 2 && col_w >= min_col) ? 2 : 1;
    if (use_cols == 1) col_w = pw - 2 * pad;
    const float cx_l = x0 + pad, xr_l = cx_l + col_w;
    const float cx_r = use_cols == 2 ? cx_l + col_w + gap : cx_l;
    const float xr_r = cx_r + col_w;
    const float cx = cx_l, xr = x0 + pw - pad;

    ui_hit(x0, y0, pw - 22.f, ph, H_PANEL, 0); /* leave scrollbar strip out of panel-drag */
    ui_rrect(ren, x0, y0, pw, ph, ui_d(16), (SDL_Color){ UI_SURF.r, UI_SURF.g, UI_SURF.b, 250 });
    SDL_SetRenderDrawColor(ren, UI_LINE.r, UI_LINE.g, UI_LINE.b, UI_LINE.a);
    SDL_FRect edge = { x0, y0, 1, ph };
    SDL_RenderFillRectF(ren, &edge);

    /* Chrome sizes: reclaim vertical space before the scroll clip breaks.
     * Portrait footer wraps the key legend onto as many rows as needed. */
    const int show_footer = ph >= ui_d(360);
    float head_h = g_set_top_rail ? ui_d(56) : (ph >= ui_d(280) ? ui_d(76) : ui_d(52));
    float foot_h = show_footer ? ui_d(44) : ui_d(6);
    if (show_footer) {
        const float hint_w = pw - 2.f * pad;
        if (g_ui_page == 1) {
            if (g_pcap_dev) {
                const char *keys[] = { "Esc", "Delete" };
                const char *labs[] = { "cancel", "clear" };
                float need = ui_d(12) + ui_d(26) + ui_hints_layout(ren, 0, 0, hint_w, keys, labs, 2, 0) + ui_d(8);
                if (need > foot_h) foot_h = need;
            } else {
                const char *keys[] = { "Esc", "Up/Down", "Enter", "Delete" };
                const char *labs[] = { "close", "move", "change", "clear" };
                float need = ui_d(12) + ui_hints_layout(ren, 0, 0, hint_w, keys, labs, 4, 0) + ui_d(8);
                if (need > foot_h) foot_h = need;
            }
        } else if (g_set_top_rail) {
            const char *keys[] = { "Esc", "Left/Right", "Up/Down", "Enter" };
            const char *labs[] = { "close", "category", "move", "change" };
            float need = ui_d(12) + ui_hints_layout(ren, 0, 0, hint_w, keys, labs, 4, 0) + ui_d(8);
            if (need > foot_h) foot_h = need;
        } else {
            const char *keys[] = { "Esc", "Up/Down", "Left/Right", "PgUp/PgDn" };
            const char *labs[] = { "close", "move", "change", "category" };
            float need = ui_d(12) + ui_hints_layout(ren, 0, 0, hint_w, keys, labs, 4, 0) + ui_d(8);
            if (need > foot_h) foot_h = need;
        }
    }
    float top = y0 + head_h, bottom = y0 + ph - foot_h;
    if (bottom < top + ui_d(120)) { head_h = ui_d(48); foot_h = ui_d(4); top = y0 + head_h; bottom = y0 + ph - foot_h; }
    if (bottom <= top + ui_d(48)) {
        text_draw(ren, g_ui_page == 1 ? "Controller" : "Settings", (int)cx, (int)(y0 + ui_d(16)), ui_px(20), 1, UI_INK, 0);
        if (!g_set_top_rail) ui_button(ren, xr, 0, y0 + ui_d(14), "Close", UI_SURF2, UI_INK, H_CLOSE, 0, 1);
        text_draw(ren, "Resize the window larger to use this", (int)(x0 + pw * 0.5f), (int)(y0 + ph * 0.5f), ui_px(15), 0, UI_DIM, 1);
        return;
    }

    if (g_ui_scroll_to >= 0 && g_ui_scroll_to < g_ui_nrows) {
        const float ry = g_ui_rows[g_ui_scroll_to].y + g_ui_scroll, rh = g_ui_rows[g_ui_scroll_to].h;
        if (ry - 40 < top) g_ui_scroll -= top - (ry - 40);
        if (ry + rh + 10 > bottom) g_ui_scroll += ry + rh + 10 - bottom;
    }
    g_ui_scroll_to = -1;
    const float view_h = bottom - top;
    const float maxs = g_ui_content_h - view_h;
    if (g_ui_scroll > maxs) g_ui_scroll = maxs;
    if (g_ui_scroll < 0) g_ui_scroll = 0;
    SDL_Rect clip_units = { (int)x0, (int)top, (int)pw + 1, (int)view_h };
    SDL_RenderSetClipRect(ren, &clip_units);
    const int first_hit = g_ui_nhits;
    g_ui_nrows = 0;
    float y_l = top - g_ui_scroll, y_r = top - g_ui_scroll;
    const float y_start = y_l;

    if (g_ui_page == 1) ui_pad_page(ren, cx_l, xr_l, cx_r, xr_r, col_w, use_cols == 2, &y_l, &y_r);

    /* ---- left column (or full width): connection + display ---- */
    if (g_ui_page != 1) {
        float y = y_l, cxi = cx_l, cwi = col_w, xri = xr_l;
        if (ui_cat_on(0)) {   /* v0.7.26: connection */
        ui_section(ren, cxi, &y, "CONNECTION");
        {
            static const char *const conn[] = { "USB", "Network" };
            const float h = ui_d(44), gap_y = ui_d(6);
            ui_row(H_CONN, 0, y, h);
            ui_label(ren, cxi, y, h, "Connection", NULL, ui_focused(H_CONN, 0), cwi);
            ui_seg(ren, xri, 0, y + gap_y, conn, 2, g_conn == CONN_NET, H_CONN, 14, cwi * 0.55f);
            y += h + gap_y;
            if (g_conn == CONN_NET) {
                char sub[96];
                if (g_sock != SOCK_BAD && net_peer_for_menu()[0]) snprintf(sub, sizeof(sub), "Connected to %s", net_peer_for_menu());
                else snprintf(sub, sizeof(sub), "%s", g_last_ip[0] ? g_last_ip : "Found by itself on the network");
                ui_row(H_IP, 0, y, h);
                ui_label(ren, cxi, y, h, "Switch address", sub, ui_focused(H_IP, 0), cwi);
                ui_button(ren, xri, 0, y + gap_y, "Type IP", UI_SURF3, UI_INK, H_IP, 0, act_ip_possible());
                y += h + gap_y;
            }
        }

        }
        if (ui_cat_on(1)) {   /* v0.7.26: display */
        ui_section(ren, cxi, &y, "DISPLAY");
        {
            const float h = ui_d(48), gap_y = ui_d(4), tog_y = ui_d(12);
            ui_row(H_FULL, 0, y, h);
            ui_label(ren, cxi, y, h, "Fullscreen", "F11 / double / middle. FS: Alt-pan, Ctrl-wheel zoom, Ctrl-click reset", ui_focused(H_FULL, 0), cwi);
            ui_toggle(ren, xri, y + tog_y, g_ui_win && (SDL_GetWindowFlags(g_ui_win) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0, H_FULL, 1);
            y += h + gap_y;
            ui_row(H_VSYNC, 0, y, h);
            ui_label(ren, cxi, y, h, "Vsync", g_vsync ? "Smooth, no tearing (adds input lag)" : "Off: snappier UI + lower latency (may tear)", ui_focused(H_VSYNC, 0), cwi);
            ui_toggle(ren, xri, y + tog_y, g_vsync, H_VSYNC, 1);
            y += h + gap_y;
            ui_row(H_PACING, 0, y, h);
            ui_label(ren, cxi, y, h, "Smooth pacing", g_pacing ? "Frames at the game's rhythm (a little later)" : "Off: each frame as soon as it arrives", ui_focused(H_PACING, 0), cwi);
            ui_toggle(ren, xri, y + tog_y, g_pacing, H_PACING, 1);
            y += h + gap_y;
            ui_row(H_ASPECT, 0, y, h);
            ui_label(ren, cxi, y, h, "Lock aspect ratio",
                     g_lock_aspect
                         ? (aspect_portrait() ? "Window stays 9:16 while resizing (A)" : "Window stays 16:9 while resizing (A)")
                         : "Free resize; picture letterboxed (A)",
                     ui_focused(H_ASPECT, 0), cwi);
            ui_toggle(ren, xri, y + tog_y, g_lock_aspect, H_ASPECT, 1);
            y += h + gap_y;
            {
                static const char *const orients[] = { "0°", "90°", "180°", "270°" };
                static const int orient_deg[] = { 0, 90, 180, 270 };
                int oi = 0;
                for (int k = 0; k < 4; k++) if (orient_deg[k] == g_orient) oi = k;
                const float h_or = ui_d(88);
                ui_row(H_ORIENT, 0, y, h_or);
                if (ui_focused(H_ORIENT, 0)) ui_rrect(ren, cxi - ui_d(12), y - 2, cwi + ui_d(24), h_or + 4, ui_d(10), UI_SURF2);
                text_draw(ren, "Display orientation", (int)cxi, (int)(y + ui_d(2)), ui_px(17), 0, UI_INK, 0);
                ui_text_fit(ren, "Rotates the live stream picture (T). No effect until a stream is showing.",
                            (int)cxi, (int)(y + ui_d(24)), ui_px(13), 0, UI_DIM, 0, (int)cwi);
                ui_seg(ren, xri, 0, y + ui_d(48), orients, 4, oi, H_ORIENT, 13, cwi);
                y += h_or + gap_y;
            }
            if (switchu_hint_fresh()) {
                ui_row(H_FOLLOWSWU, 0, y, h);
                ui_label(ren, cxi, y, h, "Follow SwitchU orientation",
                         g_follow_swu ? "Viewer matches SwitchU HOME (and games held the same way)"
                                      : "Off; use Display orientation or T",
                         ui_focused(H_FOLLOWSWU, 0), cwi);
                ui_toggle(ren, xri, y + tog_y, g_follow_swu, H_FOLLOWSWU, 1);
                y += h + gap_y;
            }
            ui_row(H_ORIENTBTN, 0, y, h);
            ui_label(ren, cxi, y, h, "Orientation button", g_orient_btn ? "Cycle control in the top chrome" : "Hidden; use Settings or T", ui_focused(H_ORIENTBTN, 0), cwi);
            ui_toggle(ren, xri, y + tog_y, g_orient_btn, H_ORIENTBTN, 1);
            y += h + gap_y;
            if (g_orient_btn) {
                static const char *const cycle_labs[] = {
                    "Cycle 0° (landscape)", "Cycle 90°", "Cycle 180°", "Cycle 270°"
                };
                const int cmask = orient_sanitize_cycle(g_orient_cycle);
                for (int bi = 0; bi < 4; bi++) {
                    const int on = (cmask & (1 << bi)) != 0;
                    ui_row(H_ORIENTCYCLE, bi, y, h);
                    ui_label(ren, cxi + ui_d(16), y, h, cycle_labs[bi],
                             on ? "Included when cycling (button / T)" : "Skipped when cycling",
                             ui_focused(H_ORIENTCYCLE, bi), cwi - ui_d(16));
                    ui_toggle(ren, xri, y + tog_y, on, H_ORIENTCYCLE, 1);
                    /* ui_toggle stores !on; rewrite arg to the bit index. */
                    if (g_ui_nhits > 0 && g_ui_hits[g_ui_nhits - 1].id == H_ORIENTCYCLE)
                        g_ui_hits[g_ui_nhits - 1].arg = bi;
                    y += h + gap_y;
                }
            }
            ui_row(H_CHROMELESS, 0, y, h);
            ui_label(ren, cxi, y, h, "Borderless window", g_chromeless ? "No title bar; drag the picture to move (B)" : "Normal window frame (B)", ui_focused(H_CHROMELESS, 0), cwi);
            ui_toggle(ren, xri, y + tog_y, g_chromeless, H_CHROMELESS, 1);
            y += h + gap_y;
            ui_row(H_HWDEC, 0, y, h);
            char dec[64];
            snprintf(dec, sizeof(dec), "Now: %s", g_dec_mode && g_dec_mode[0] ? g_dec_mode : (g_hwdec ? "the graphics card" : "the CPU"));
#if defined(__APPLE__)
            ui_label(ren, cxi, y, h, "Hardware decoding (beta)", dec, ui_focused(H_HWDEC, 0), cwi);
#else
            ui_label(ren, cxi, y, h, "Hardware decoding", dec, ui_focused(H_HWDEC, 0), cwi);
#endif
            ui_toggle(ren, xri, y + tog_y, g_hwdec, H_HWDEC, 1);
            y += h + gap_y;
            /* Dedicated blurb under the title for every mode (not the HUD "-" fallback). */
            char why[120];
            if (g_upscaler == UP_OFF)
                snprintf(why, sizeof(why), "No upscaling (U)");
            else if (g_upscaler == UP_FSR)
                snprintf(why, sizeof(why), "AMD FidelityFX Super Resolution (U)");
            else if (g_upscaler == UP_NIS)
                snprintf(why, sizeof(why), "NVIDIA Image Scaling (U)");
#ifdef _WIN32
            else if (g_upscaler == UP_RTX)
                snprintf(why, sizeof(why), "NVIDIA RTX Video Super Resolution (U)");
#endif
            else
                snprintf(why, sizeof(why), "%s (U)", up_name[g_upscaler]);
            /* When live, prefer the real status (GPU / output size / restart note). */
            if (g_upscaler != UP_OFF) {
                char live[120];
                up_describe(ren, live, sizeof(live));
                if (live[0] && strcmp(live, "-") != 0) snprintf(why, sizeof(why), "%s", live);
            }
            const float h_ups = ui_d(94);
            ui_row(H_UPS, 0, y, h_ups);
            if (ui_focused(H_UPS, 0)) ui_rrect(ren, cxi - ui_d(12), y - 2, cwi + ui_d(24), h_ups + 4, ui_d(10), UI_SURF2);
            text_draw(ren, "Upscaling", (int)cxi, (int)(y + ui_d(2)), ui_px(17), 0, UI_INK, 0);
            ui_text_fit(ren, why, (int)cxi, (int)(y + ui_d(24)), ui_px(13), 0, UI_DIM, 0, (int)cwi);
            static const char *const ups[] = { "Off", "FSR 1", "NIS", "RTX VSR" };
            ui_seg(ren, xri, 0, y + ui_d(48), ups, UP_COUNT, g_upscaler, H_UPS, 13, cwi);
            y += h_ups + gap_y;
#ifdef __APPLE__
            if (g_upscaler == UP_FSR) {
                const float sh = ui_d(52), ty = y + ui_d(34);
                ui_row(H_FSR_SHARP, 0, y, sh);
                if (ui_focused(H_FSR_SHARP, 0)) ui_rrect(ren, cxi - ui_d(12), y - 2, cwi + ui_d(24), sh + 4, ui_d(10), UI_SURF2);
                text_draw(ren, "FSR sharpness", (int)cxi, (int)(y + ui_d(4)), ui_px(16), 0, UI_INK, 0);
                char value[16]; snprintf(value, sizeof(value), "%d%%", g_fsr_sharpness);
                text_draw(ren, value, (int)xri, (int)(y + ui_d(4)), ui_px(15), 1, UI_ACC, 2);
                const float vx = cxi + cwi * g_fsr_sharpness / 100.0f;
                ui_rrect(ren, cxi, ty - 2, cwi, 4, 2, UI_SURF3);
                ui_rrect(ren, cxi, ty - 2, vx - cxi, 4, 2, UI_ACC);
                ui_rrect(ren, vx - ui_d(8), ty - ui_d(8), ui_d(16), ui_d(16), ui_d(8), UI_INK);
                ui_hit(cxi - ui_d(8), ty - ui_d(14), cwi + ui_d(16), ui_d(28), H_FSR_SHARP, 0);
                y += sh + gap_y;
            }
#endif
            const float h_hud = ui_d(74);
            ui_row(H_HUD, 0, y, h_hud);
            if (ui_focused(H_HUD, 0)) ui_rrect(ren, cxi - ui_d(12), y - 2, cwi + ui_d(24), h_hud + 4, ui_d(10), UI_SURF2);
            text_draw(ren, "Stats overlay", (int)cxi, (int)(y + ui_d(4)), ui_px(17), 0, UI_INK, 0);
            text_draw(ren, "O or F3", (int)xri, (int)(y + ui_d(7)), ui_px(13), 0, UI_DIM, 2);
            ui_seg(ren, xri, 0, y + ui_d(32), ui_hud_names, HUD_MODES, g_hud, H_HUD, 13, cwi);
            y += h_hud + gap_y;
        }
        }
        y_l = y;
    }

    /* ---- right column when wide; else continue below left ---- */
    if (g_ui_page != 1) {
        float y = use_cols == 2 ? y_r : y_l;
        float cxi = use_cols == 2 ? cx_r : cx_l, cwi = col_w, xri = use_cols == 2 ? xr_r : xr_l;

        if (ui_cat_on(2)) {   /* v0.7.26: picture */
        ui_section(ren, cxi, &y, "PICTURE");
        if (!pic_neutral()) ui_button(ren, xri, 0, y - ui_d(36), "Reset", UI_SURF3, UI_INK, H_PIC_RESET, 0, 1);
        for (int r = 0; r < PIC_N; r++) {
            const float h = ui_d(52);
            ui_row(H_PIC, r, y, h);
            if (ui_focused(H_PIC, r)) ui_rrect(ren, cxi - ui_d(12), y - 2, cwi + ui_d(24), h + 4, ui_d(10), UI_SURF2);
            text_draw(ren, pic_rows[r].name, (int)cxi, (int)(y + ui_d(4)), ui_px(16), 0, UI_INK, 0);
            char t[16];
            pic_value_text(r, t, sizeof(t));
            const int v = *pic_field(r), lo = pic_rows[r].min, hi = pic_rows[r].max, def = *(&pic_default.bright + r);
            text_draw(ren, t, (int)xri, (int)(y + ui_d(4)), ui_px(15), 1, v == def ? UI_DIM : UI_ACC, 2);
            const float tx = cxi, tw = cwi, ty = y + ui_d(34);
            ui_rrect(ren, tx, ty - 2, tw, 4, 2, UI_SURF3);
            const float fx = tx + (float)(def - lo) / (hi - lo) * tw, vx = tx + (float)(v - lo) / (hi - lo) * tw;
            ui_rrect(ren, vx < fx ? vx : fx, ty - 2, vx < fx ? fx - vx : vx - fx, 4, 2, UI_ACC);
            ui_rrect(ren, fx - 1, ty - ui_d(6), 2, ui_d(12), 1, UI_FAINT);
            const int hov = ui_in(tx - ui_d(8), ty - ui_d(14), tw + ui_d(16), ui_d(28)) || (g_ui_drag == H_PIC && g_ui_drag_arg == r);
            const float ks = hov ? ui_d(18) : ui_d(16);
            ui_rrect(ren, vx - ks * 0.5f, ty - ks * 0.5f, ks, ks, ks * 0.5f, UI_INK);
            ui_hit(tx - ui_d(8), ty - ui_d(14), tw + ui_d(16), ui_d(28), H_PIC, r);
            y += h + ui_d(2);
        }

        }
        if (ui_cat_on(3)) {   /* v0.7.26: sound */
        ui_section(ren, cxi, &y, "SOUND");
        {
            const float h = ui_d(48);
            ui_row(H_SOUND, 0, y, h);
            ui_label(ren, cxi, y, h, "Game sound", g_mute ? "Muted (M)" : "On (M mutes)", ui_focused(H_SOUND, 0), cwi);
            ui_toggle(ren, xri, y + ui_d(12), !g_mute, H_SOUND, 1);
            y += h + ui_d(4);
            const float sh = ui_d(52), ty = y + ui_d(34);
            const int volume = SDL_AtomicGet(&g_volume);
            ui_row(H_VOLUME, 0, y, sh);
            if (ui_focused(H_VOLUME, 0)) ui_rrect(ren, cxi - ui_d(12), y - 2, cwi + ui_d(24), sh + 4, ui_d(10), UI_SURF2);
            text_draw(ren, "Playback volume", (int)cxi, (int)(y + ui_d(4)), ui_px(16), 0, UI_INK, 0);
            char value[16]; snprintf(value, sizeof(value), "%d%%", volume);
            text_draw(ren, value, (int)xri, (int)(y + ui_d(4)), ui_px(15), 1, UI_ACC, 2);
            const float vx = cxi + cwi * volume / 100.0f;
            ui_rrect(ren, cxi, ty - 2, cwi, 4, 2, UI_SURF3);
            ui_rrect(ren, cxi, ty - 2, vx - cxi, 4, 2, UI_ACC);
            ui_rrect(ren, vx - ui_d(8), ty - ui_d(8), ui_d(16), ui_d(16), ui_d(8), UI_INK);
            ui_hit(cxi - ui_d(8), ty - ui_d(14), cwi + ui_d(16), ui_d(28), H_VOLUME, 0);
            y += sh + ui_d(4);
        }

        /* v0.7.20: the controller, keyboard and mouse have their own page */
        }
        if (ui_cat_on(4)) {   /* v0.7.26: controller */
        ui_section(ren, cxi, &y, "CONTROLLER");
        {
            const float h = ui_d(48);
            char sub[160];
            ui_row(H_PADMENU, 0, y, h);
            if (ui_focused(H_PADMENU, 0)) ui_rrect(ren, cxi - ui_d(12), y - 2, cwi + ui_d(24), h + 4, ui_d(10), UI_SURF2);
            ui_text_fit(ren, "Play the Switch from here", (int)cxi, (int)(y + h / 2 - ui_d(20)), ui_px(17), 0, UI_INK, 0, (int)(cwi - ui_d(96)));
            ui_text_fit(ren, ui_pad_summary(sub, sizeof(sub)), (int)cxi, (int)(y + h / 2 + ui_d(2)), ui_px(13), 0, UI_DIM, 0, (int)(cwi - ui_d(96)));
            ui_button(ren, xri, 0, y + ui_d(8), "Open", UI_SURF3, UI_INK, H_PADMENU, 0, 1);
            y += h + ui_d(4);
        }

#ifdef _WIN32
        /* dock mode: hidden until the Switch is plugged in, then fullscreen */
        }
        if (ui_cat_on(5)) {   /* v0.7.26: dock */
        ui_section(ren, cxi, &y, "DOCK");
        {
            const float h = ui_d(48);
            ui_row(H_DOCK, 0, y, h);
            ui_label(ren, cxi, y, h, "Dock mode",
                     g_dock ? "Starts with Windows; plugging the Switch in opens it fullscreen"
                            : "Open fullscreen by itself when the Switch is plugged in (USB)",
                     ui_focused(H_DOCK, 0), cwi);
            ui_toggle(ren, xri, y + ui_d(12), g_dock, H_DOCK, 1);
            y += h + ui_d(4);
        }
#endif
        }
        if (ui_cat_on(5)) {   /* v0.7.26: recording */
        ui_section(ren, cxi, &y, "RECORDING");
        {
            const float h = ui_d(48);
            char rs[200], sub[200];
            rec_status(rs, sizeof(rs));
            snprintf(sub, sizeof(sub), "%s", rec_active() ? rs + 5 : "MP4 with sound (R)");
            ui_row(H_REC, 0, y, h);
            ui_label(ren, cxi, y, h, "Record", sub, ui_focused(H_REC, 0), cwi);
            if (rec_active()) ui_button(ren, xri, 0, y + ui_d(8), "Stop", UI_BAD, (SDL_Color){ 30, 8, 8, 255 }, H_REC, 0, 1);
            else ui_button(ren, xri, 0, y + ui_d(8), "Start", UI_SURF3, UI_INK, H_REC, 0, 1);
            y += h + ui_d(2);
            /* v0.7.19: the v0.7.18 size lock, now a choice (off by default) */
            ui_row(H_REC1, 0, y, h);
            ui_label(ren, cxi, y, h, "One file per recording",
                     g_rec_one_file ? "Keeps the size it started at; other sizes are scaled" : "A new file when the picture size changes; never scaled",
                     ui_focused(H_REC1, 0), cwi);
            ui_toggle(ren, xri, y + ui_d(12), g_rec_one_file, H_REC1, 1);
            y += h + ui_d(2);
            const char *dir = rec_dir_for_menu();
            if (dir[0]) {
                char line[1100];
                snprintf(line, sizeof(line), "Saved in %s", dir);
                ui_text_fit(ren, line, (int)cxi, (int)y, ui_px(13), 0, UI_FAINT, 0, (int)cwi);
                y += ui_d(24);
            }
        }
        /* v0.7.14: updates from GitHub (update.h) */
        }
        if (ui_cat_on(6)) {   /* v0.7.26: updates */
        ui_section(ren, cxi, &y, "UPDATES");
        {
            const float h = ui_d(48);
            char sb[220];
            const int us = upd_state();
            const char *btn = us == UPD_FOUND ? "Update" : us == UPD_READY ? "Restart" : (us == UPD_ERROR && g_upd.failed_update) ? "Try again" : "Check";
            const int can = us != UPD_CHECKING && us != UPD_GETTING && us != UPD_UNSUPPORTED;
            ui_row(H_UPD, 0, y, h);
            ui_label(ren, cxi, y, h, "Switch Frame Tap " SFT_VERSION, upd_status(sb, sizeof(sb)), ui_focused(H_UPD, 0), cwi);
            ui_button(ren, xri, 0, y + ui_d(8), btn, us == UPD_FOUND || us == UPD_READY ? UI_ACC : UI_SURF3,
                      us == UPD_FOUND || us == UPD_READY ? (SDL_Color){ 8, 20, 30, 255 } : UI_INK, H_UPD, 0, can);
            y += h + ui_d(4);
            ui_row(H_UPD_BETA, 0, y, h);
            ui_label(ren, cxi, y, h, "Include betas", g_upd_betas ? "Offers test versions too" : "Only full releases", ui_focused(H_UPD_BETA, 0), cwi);
            ui_toggle(ren, xri, y + ui_d(12), g_upd_betas, H_UPD_BETA, us != UPD_UNSUPPORTED);
            y += h + ui_d(4);
            ui_row(H_UPD_AUTO, 0, y, h);
            ui_label(ren, cxi, y, h, "Check at start-up", "Looks for a new version when the viewer opens", ui_focused(H_UPD_AUTO, 0), cwi);
            ui_toggle(ren, xri, y + ui_d(12), g_upd_check, H_UPD_AUTO, us != UPD_UNSUPPORTED);
            y += h + ui_d(4);
        }
        /* v0.7.24: the console's log and this viewer's in one file (report.h) */
        }
        if (ui_cat_on(6)) {   /* v0.7.26: help */
        ui_section(ren, cxi, &y, "HELP");
        {
            const float h = ui_d(48);
            ui_row(H_REPORT, 0, y, h);
            ui_label(ren, cxi, y, h, "Report a problem", "Both logs in one file", ui_focused(H_REPORT, 0), cwi);
            ui_button(ren, xri, 0, y + ui_d(8), report_state() == REP_ASKING ? "Saving..." : "Save report", UI_SURF3, UI_INK, H_REPORT, 0, report_state() != REP_ASKING);
            y += h + ui_d(2);
            const char *rs = report_status();
            if (rs[0]) {
                ui_text_fit(ren, rs, (int)cxi, (int)y, ui_px(13), 0, report_state() == REP_FAILED ? UI_WARN : UI_FAINT, 0, (int)cwi);
                y += ui_d(20);
                if (report_state() == REP_SAVED) {
                    ui_text_fit(ren, "Attach it to a GitHub issue or a forum post.", (int)cxi, (int)y, ui_px(13), 0, UI_FAINT, 0, (int)cwi);
                    y += ui_d(20);
                }
                y += ui_d(4);
            }
        }

        /* faint support line at the end of this column */
        {
            y += ui_d(18);
            const char *pre = "Free and open source  -  ", *link = "support the project";
            const int tw = text_width(pre, ui_px(13), 0), lw = text_width(link, ui_px(13), 0);
            text_draw(ren, pre, (int)cxi, (int)y, ui_px(13), 0, UI_FAINT, 0);
            const int hov = ui_in(cxi + tw, y - 2, lw, ui_d(20));
            text_draw(ren, link, (int)cxi + tw, (int)y, ui_px(13), 0, hov ? UI_DIM : UI_FAINT, 0);
            if (hov) ui_rrect(ren, cxi + tw, y + ui_d(17), lw, 1, 0, UI_DIM);
            ui_hit(cxi + tw, y - 2, lw, ui_d(20), H_SUPPORT, 0);
            y += ui_d(22);
        }
        y += ui_d(16);
        }
        if (use_cols == 2) y_r = y; else y_l = y;
    }

    g_ui_content_h = (use_cols == 2 ? (y_l > y_r ? y_l : y_r) : y_l) - y_start;
    SDL_RenderSetClipRect(ren, NULL);
    /* hits under the header or the footer do not count */
    for (int i = first_hit; i < g_ui_nhits; i++) {
        SDL_FRect *r = &g_ui_hits[i].r;
        if (g_ui_hits[i].id == H_PANEL) continue;
        if (r->y + r->h < top || r->y > bottom) { r->w = 0; r->h = 0; continue; }
        if (r->y < top) { r->h -= top - r->y; r->y = top; }
        if (r->y + r->h > bottom) r->h = bottom - r->y;
    }

    /* the header and the footer over the scrolled rows */
    SDL_SetRenderDrawColor(ren, UI_SURF.r, UI_SURF.g, UI_SURF.b, 255);
    SDL_FRect hb = { x0 + 1, y0, pw - 1, top - y0 }, fb = { x0 + 1, bottom, pw - 1, y0 + ph - bottom };
    SDL_RenderFillRectF(ren, &hb);
    SDL_RenderFillRectF(ren, &fb);
    text_draw(ren, g_ui_page == 1 ? "Controller" : g_set_cats[g_set_cat], (int)cx, (int)(y0 + (head_h >= ui_d(70) ? ui_d(24) : ui_d(14))),
              head_h >= ui_d(70) ? ui_px(24) : ui_px(20), 1, UI_INK, 0);
    {
        const float by = y0 + (head_h >= ui_d(70) ? ui_d(22) : ui_d(12));
        if (g_ui_page == 1) {
            const float cw = ui_button(ren, xr, 0, by, "Close", UI_SURF2, UI_INK, H_CLOSE, 0, 1);
            ui_button(ren, xr - cw - ui_d(8), 0, by, "Settings", UI_SURF2, UI_INK, H_PADBACK, 0, 1);
        } else if (!g_set_top_rail) {
            ui_button(ren, xr, 0, by, "Close", UI_SURF2, UI_INK, H_CLOSE, 0, 1);
        }
    }
    SDL_SetRenderDrawColor(ren, UI_LINE.r, UI_LINE.g, UI_LINE.b, UI_LINE.a);
    SDL_FRect l1 = { x0 + 1, top - 1, pw - 1, 1 }, l2 = { x0 + 1, bottom, pw - 1, 1 };
    SDL_RenderFillRectF(ren, &l1);
    SDL_RenderFillRectF(ren, &l2);
    if (show_footer && g_ui_page == 1) {
        const float hint_w = pw - 2.f * pad;
        float ky = bottom + ui_d(12);
        if (g_pcap_dev) {
            text_draw(ren, g_pcap_dev == 1 ? "Press the key you want" : "Press the button you want",
                      (int)cx, (int)ky, ui_px(13), 1, UI_ACC, 0);
            ky += ui_d(26);
            const char *keys[] = { "Esc", "Delete" };
            const char *labs[] = { "cancel", "clear" };
            ui_hints_layout(ren, cx, ky, hint_w, keys, labs, 2, 1);
        } else {
            const char *keys[] = { "Esc", "Up/Down", "Enter", "Delete" };
            const char *labs[] = { "close", "move", "change", "clear" };
            ui_hints_layout(ren, cx, ky, hint_w, keys, labs, 4, 1);
        }
    } else if (show_footer) {
        const float hint_w = pw - 2.f * pad;
        float ky = bottom + ui_d(12);
        if (g_set_top_rail) {
            const char *keys[] = { "Esc", "Left/Right", "Up/Down", "Enter" };
            const char *labs[] = { "close", "category", "move", "change" };
            ui_hints_layout(ren, cx, ky, hint_w, keys, labs, 4, 1);
        } else {
            const char *keys[] = { "Esc", "Up/Down", "Left/Right", "PgUp/PgDn" };
            const char *labs[] = { "close", "move", "change", "category" };
            ui_hints_layout(ren, cx, ky, hint_w, keys, labs, 4, 1);
        }
    }
    /* Scrollbar on the right of the content view (works without a mouse wheel). */
    ui_scrollbar(ren, x0 + pw - ui_d(14), top, view_h, g_ui_content_h, &g_ui_scroll);
}

/* Settings popout: native pixels + 3 sharp density tiers (desktop / tablet / mobile).
 * Density shrinks fonts and controls by redrawing them smaller - not by scaling a bitmap. */
static void ui_settings_popout(SDL_Renderer *ren)
{
    int ow = 0, oh = 0, lw = 0, lh = 0;
    float sx = 1, sy = 1;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    if (ow < 40 || oh < 40) return;
    SDL_RenderGetLogicalSize(ren, &lw, &lh);
    SDL_RenderGetScale(ren, &sx, &sy);
    SDL_RenderSetLogicalSize(ren, 0, 0);
    SDL_RenderSetScale(ren, 1, 1);

    const float margin = 12.f;
    float avail_w = (float)ow - 2.f * margin;
    float avail_h = (float)oh - 2.f * margin;
    if (avail_w < 280.f) avail_w = (float)ow > 8 ? (float)ow - 8 : (float)ow;
    if (avail_h < 200.f) avail_h = (float)oh > 8 ? (float)oh - 8 : (float)oh;

    /* Portrait window: fill the tall area (top category rail needs height).
     * Landscape: density from how the desktop card (1100×640) fits. */
    const int portrait_win = oh > ow;
    const float fit_w = avail_w / (portrait_win ? 720.f : 1100.f);
    const float fit_h = avail_h / (portrait_win ? 1100.f : 640.f);
    const float fit = fit_w < fit_h ? fit_w : fit_h;
    if (fit >= 1.0f) g_ui_d = 1.0f;        /* desktop */
    else if (fit >= 0.78f) g_ui_d = 0.85f; /* tablet */
    else g_ui_d = 0.70f;                   /* mobile */

    float design_w = (portrait_win ? 720.f : 1100.f) * g_ui_d;
    float design_h = (portrait_win ? 1100.f : 640.f) * g_ui_d;
    float pw = design_w < avail_w ? design_w : avail_w;
    float ph = design_h < avail_h ? design_h : avail_h;
    if (portrait_win) {
        pw = avail_w;
        ph = avail_h;
    }
    if (pw < 360.f * g_ui_d) pw = avail_w;
    if (ph < 240.f * g_ui_d) ph = avail_h;

    float x0 = ((float)ow - pw) * 0.5f;
    float y0 = ((float)oh - ph) * 0.5f;
    if (x0 < margin) x0 = margin;
    if (y0 < margin) y0 = margin;
    if (x0 + pw > (float)ow) x0 = (float)ow - pw;
    if (y0 + ph > (float)oh) y0 = (float)oh - ph;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;

    g_ui_k = 1;
    g_ui_w = (float)ow;
    g_ui_popout_x0 = x0;
    g_ui_popout_y0 = y0;
    g_ui_popout_scale = 1.f; /* 1:1 window pixels - density is in the draw sizes */
    g_ui_popout_map = 0;

    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 140);
    SDL_FRect veil = { 0, 0, (float)ow, (float)oh };
    SDL_RenderFillRectF(ren, &veil);
    g_ui_hit_window = 1;
    /* Backdrop is registered but does not close the panel (Esc / Close only).
     * Clicks on it fall through so chromeless drag can still move the window. */
    ui_hit(0, 0, (float)ow, (float)oh, H_BACKDROP, 0);
    ui_drawer(ren, x0, y0, pw, ph);

    g_ui_hit_window = 0;
    if (lw > 0 && lh > 0) SDL_RenderSetLogicalSize(ren, lw, lh);
    SDL_RenderSetScale(ren, sx, sy);
}

/* ---- over the game ------------------------------------------------------ */

/* v0.7.12: while recording, a "REC 1:23" pill at the top left of the picture
 * (drawn on the screen only - the recording keeps the console's frames) */
static void ui_rec_badge(SDL_Renderer *ren, int W, int H)
{
    if (!rec_active() || H <= 0 || text_init(ren) != 0) return;
    SDL_BlendMode old;
    SDL_GetRenderDrawBlendMode(ren, &old);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    float sx = 1, sy = 1;
    SDL_RenderGetScale(ren, &sx, &sy);
    const float k = (float)H / 720.0f, w720 = W / k;
    SDL_RenderSetScale(ren, sx * k, sy * k);
    const int s = (int)rec_seconds();
    char t[32];
    if (s >= 3600) snprintf(t, sizeof(t), "REC %d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else snprintf(t, sizeof(t), "REC %d:%02d", s / 60, s % 60);
    /* top left, under the stats overlay when it is on */
    const float tw = text_width(t, 15, 1), w = tw + 46, x = 12 + ui_left_inset720(ren, W, H);
    const float y = g_hud == HUD_FPS ? 58 : g_hud == HUD_GRAPHS ? 258 : g_hud == HUD_FULL ? 512 : 12;
    (void)w720;
    ui_rrect(ren, x, y, w, 32, 16, (SDL_Color){ 18, 20, 25, 215 });
    /* the dot breathes, once a second */
    const double ph = (double)(SDL_GetTicks() % 1000) / 1000.0;
    const int a = (int)(150 + 105 * (0.5 + 0.5 * cos(ph * 2 * 3.14159265)));
    ui_rrect(ren, x + 14, y + 11, 10, 10, 5, (SDL_Color){ UI_BAD.r, UI_BAD.g, UI_BAD.b, (Uint8)a });
    text_draw(ren, t, (int)(x + 32), (int)y + 7, 15, 1, UI_INK, 0);
    SDL_RenderSetScale(ren, sx, sy);
    SDL_SetRenderDrawBlendMode(ren, old);
}

/* v0.7.20 (#54): the buttons over the picture go 3 s after the mouse last
 * moved, as a video player's do, so they don't cover the game; in fullscreen
 * the cursor goes with them. Their click targets stay. */
static int ui_pointer_idle(void)
{
    return g_ui_mouse_t != 0 && SDL_GetPerformanceCounter() - g_ui_mouse_t > 3 * SDL_GetPerformanceFrequency();
}

static void ui_pointer_active(void)
{
    g_ui_mouse_t = SDL_GetPerformanceCounter();
    if (g_ui_cursor_hidden) { SDL_ShowCursor(SDL_ENABLE); g_ui_cursor_hidden = 0; }
}

/* Hover chrome (Settings + borderless window buttons) and the drawer, over the picture */
static void ui_cog(SDL_Renderer *ren, float cx, float cy, float r, SDL_Color c, SDL_Color hole);   /* v0.7.26, below */

/* v0.7.26: the dock over the game - round buttons on a charcoal capsule at
 * the bottom, shown with the corner buttons while the pointer moves: Record,
 * Sound, Controller, Fullscreen, Settings; the one under the pointer gets the
 * focus ring and its name above it */
static void ui_dock(SDL_Renderer *ren)
{
    int ow = 0, oh = 0, lw = 0, lh = 0;
    float sx = 1, sy = 1;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    if (ow < 200 || oh < 200) return;
    SDL_RenderGetLogicalSize(ren, &lw, &lh);
    SDL_RenderGetScale(ren, &sx, &sy);
    SDL_RenderSetLogicalSize(ren, 0, 0);
    SDL_RenderSetScale(ren, 1, 1);
    float k = (float)oh / 720.f;
    if (k > 1.4f) k = 1.4f;
    if (k < 0.7f) k = 0.7f;
    const int n = 5;
    const float b = 56 * k, gap = 14 * k, padx = 16 * k, pady = 12 * k;
    const float w = n * b + (n - 1) * gap + 2 * padx, h = b + 2 * pady;
    const float x0 = ((float)ow - w) * 0.5f, y0 = (float)oh - h - 24 * k;
    ui_rrect(ren, x0, y0, w, h, h / 2, (SDL_Color){ 45, 45, 45, 170 });
    const int rec = rec_active();
    struct { int id, arg; const char *name; } it[5] = {
        { H_REC, 0, rec ? "Stop recording" : "Record" },
        { H_SOUND, g_mute, g_mute ? "Sound on" : "Mute" },
        { H_PADMENU, 0, "Controller" },
        { H_FULL, 0, "Fullscreen" },
        { H_SETTINGS, 0, "Settings" },
    };
    const SDL_Color ink = UI_INK, btn = { 70, 70, 70, 200 }, cut = { 70, 70, 70, 255 };
    g_ui_hit_window = 1;
    for (int i = 0; i < n; i++) {
        const float bx = x0 + padx + i * (b + gap), by = y0 + pady, cx = bx + b / 2, cy = by + b / 2, u = b / 56;
        const int hov = g_ui_wx >= bx && g_ui_wx < bx + b && g_ui_wy >= by && g_ui_wy < by + b;
        if (hov) ui_rrect(ren, bx - 7 * u, by - 7 * u, b + 14 * u, b + 14 * u, (b + 14 * u) / 2, UI_ACC);
        if (hov) ui_rrect(ren, bx - 3 * u, by - 3 * u, b + 6 * u, b + 6 * u, (b + 6 * u) / 2, (SDL_Color){ 45, 45, 45, 255 });
        ui_rrect(ren, bx, by, b, b, b / 2, btn);
        switch (it[i].id) {
        case H_REC:                                    /* a dot, red while recording */
            ui_rrect(ren, cx - 9 * u, cy - 9 * u, 18 * u, 18 * u, 9 * u, rec ? UI_BAD : ink);
            if (!rec) ui_rrect(ren, cx - 6 * u, cy - 6 * u, 12 * u, 12 * u, 6 * u, btn);
            break;
        case H_SOUND:                                  /* a speaker; a bar across when muted */
            ui_rrect(ren, cx - 11 * u, cy - 5 * u, 7 * u, 10 * u, 2 * u, ink);
            ui_rrect(ren, cx - 6 * u, cy - 10 * u, 8 * u, 20 * u, 3 * u, ink);
            if (g_mute) ui_rrect(ren, cx + 5 * u, cy - 1.5f * u, 10 * u, 3 * u, 1.5f * u, UI_BAD);
            else { ui_rrect(ren, cx + 5 * u, cy - 5 * u, 3 * u, 10 * u, 1.5f * u, ink); ui_rrect(ren, cx + 10 * u, cy - 8 * u, 3 * u, 16 * u, 1.5f * u, ink); }
            break;
        case H_PADMENU:                                /* a controller */
            ui_rrect(ren, cx - 14 * u, cy - 8 * u, 28 * u, 16 * u, 8 * u, ink);
            ui_rrect(ren, cx - 9 * u, cy - 1.25f * u, 7 * u, 2.5f * u, 1 * u, cut);
            ui_rrect(ren, cx - 6.75f * u, cy - 3.5f * u, 2.5f * u, 7 * u, 1 * u, cut);
            ui_rrect(ren, cx + 3 * u, cy - 4 * u, 4 * u, 4 * u, 2 * u, cut);
            ui_rrect(ren, cx + 7 * u, cy, 4 * u, 4 * u, 2 * u, cut);
            break;
        case H_FULL: {                                 /* four corners */
            const float e = 11 * u, t = 3 * u, l = 8 * u;
            const float px[4] = { -e, e - l, -e, e - l }, py[4] = { -e, -e, e - t, e - t };
            for (int c = 0; c < 4; c++) ui_rrect(ren, cx + px[c], cy + py[c], l, t, t / 2, ink);
            const float qx[4] = { -e, e - t, -e, e - t }, qy[4] = { -e, -e, e - l, e - l };
            for (int c = 0; c < 4; c++) ui_rrect(ren, cx + qx[c], cy + qy[c], t, l, t / 2, ink);
            break;
        }
        default:                                       /* a cog */
            ui_cog(ren, cx, cy, 13 * u, ink, btn);
            break;
        }
        ui_hit(bx, by, b, b, it[i].id, it[i].arg);
        if (hov) {
            const int tp = (int)(15 * k + 0.5f);
            const float tw = text_width(it[i].name, tp, 1) + 24 * k, th = 30 * k;
            ui_rrect(ren, cx - tw / 2, y0 - th - 10 * k, tw, th, 6 * k, (SDL_Color){ 45, 45, 45, 245 });
            text_draw(ren, it[i].name, (int)cx, (int)(y0 - th - 10 * k + (th - tp * 1.25f) / 2), tp, 1, UI_INK, 1);
        }
    }
    g_ui_hit_window = 0;
    if (lw > 0 && lh > 0) SDL_RenderSetLogicalSize(ren, lw, lh);
    SDL_RenderSetScale(ren, sx, sy);
}

static void ui_overlay(SDL_Renderer *ren, int W, int H)
{
    g_ui_nhits = 0;
    if (H <= 0) return;
    {
        SDL_Window *w = g_paint_win;
        const int fs = w && (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN);
        const int hide = fs && !g_ui_open && g_ui_ptr_inside && ui_pointer_idle();
        if (hide != g_ui_cursor_hidden) { SDL_ShowCursor(hide ? SDL_DISABLE : SDL_ENABLE); g_ui_cursor_hidden = hide; }
    }
    if (g_ui_open) {
        if (text_init(ren) != 0) return;
        SDL_BlendMode old;
        SDL_GetRenderDrawBlendMode(ren, &old);
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        (void)W;
        ui_settings_popout(ren);
        SDL_SetRenderDrawBlendMode(ren, old);
        return;
    }
    /* Hits always - paint only when the pointer is over the window. Hits do not
     * need fonts, so chrome stays clickable even if text_init is late/fails. */
    ui_top_chrome_fixed(ren, (SDL_Color){ 21, 24, 30, 200 }, 0);
    if (!g_ui_ptr_inside || ui_pointer_idle() || text_init(ren) != 0) return;
    SDL_BlendMode old;
    SDL_GetRenderDrawBlendMode(ren, &old);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    /* Re-register while painting so hit pads match the drawn buttons. */
    g_ui_nhits = 0;
    ui_top_chrome_fixed(ren, (SDL_Color){ 45, 45, 45, 220 }, 1);
    ui_dock(ren);
    SDL_SetRenderDrawBlendMode(ren, old);
}

/* ---- the home screen ---------------------------------------------------- */

/* Floating status panel (card + key legend), centered like settings - always
 * kept on-screen with desktop / tablet / mobile density. Brand + recordings
 * stay as light chrome in the corners; the black field is just backdrop. */
/* v0.7.26: the home screen, redesigned - a desktop window in the viewer's
 * own look: the console and what it is doing in a large card, the USB or
 * network details under it (the network shows the Switch's address and this
 * PC's), quick actions on the right, keyboard hints in the footer. Laid out
 * on a 1280x720 design, scaled to the window. */
static int g_home_help = 0;                /* "How to connect" unfolded */

/* v0.7.26: a cog - eight teeth around a ring, a hole in the middle - as one
 * filled outline (r: the teeth's outer radius) */
static void ui_cog(SDL_Renderer *ren, float cx, float cy, float r, SDL_Color c, SDL_Color hole)
{
    SDL_Vertex v[1 + 32];
    int idx[32 * 3];
    const float ri = r * 0.74f, pi = 3.14159265f;
    v[0].position.x = cx; v[0].position.y = cy;
    for (int t = 0; t < 8; t++) {
        const float a = 2 * pi * t / 8, half = 0.20f, halfi = 0.30f;
        const float ang[4] = { a - halfi, a - half, a + half, a + halfi };
        const float rad[4] = { ri, r, r, ri };
        for (int j = 0; j < 4; j++) {
            SDL_Vertex *p = &v[1 + t * 4 + j];
            p->position.x = cx + rad[j] * sinf(ang[j]);
            p->position.y = cy - rad[j] * cosf(ang[j]);
        }
    }
    for (int i = 0; i < 33; i++) { v[i].color = c; v[i].tex_coord.x = v[i].tex_coord.y = 0; }
    for (int i = 0; i < 32; i++) { idx[i * 3] = 0; idx[i * 3 + 1] = 1 + i; idx[i * 3 + 2] = 1 + (i + 1) % 32; }
    SDL_RenderGeometry(ren, NULL, v, 33, idx, 32 * 3);
    ui_rrect(ren, cx - r * 0.36f, cy - r * 0.36f, r * 0.72f, r * 0.72f, r * 0.36f, hole);
}

/* a handheld console with two side controllers, drawn from rounded shapes
 * (no artwork): w wide, w * 0.44 tall */
static void ui_console(SDL_Renderer *ren, float x, float y, float w, SDL_Color pad_l, SDL_Color pad_r, SDL_Color screen)
{
    const float k = w / 320.f;
    const SDL_Color dark = { 30, 30, 30, 255 }, ring = { 58, 58, 58, 255 }, body = { 36, 36, 36, 255 };
#define CX(v) (x + (v) * k)
#define CY(v) (y + (v) * k)
#define CK(v) ((v) * k)
    ui_rrect(ren, CX(4), CY(6), CK(58), CK(128), CK(29), pad_l);
    ui_rrect(ren, CX(40), CY(6), CK(22), CK(128), 0, pad_l);
    ui_rrect(ren, CX(258), CY(6), CK(58), CK(128), CK(29), pad_r);
    ui_rrect(ren, CX(258), CY(6), CK(22), CK(128), 0, pad_r);
    ui_rrect(ren, CX(66), CY(6), CK(188), CK(128), CK(10), body);
    ui_rrect(ren, CX(80), CY(18), CK(160), CK(104), CK(4), screen);
    /* left: stick, four buttons, minus, capture */
    ui_rrect(ren, CX(21), CY(25), CK(26), CK(26), CK(13), dark);
    ui_rrect(ren, CX(25), CY(29), CK(18), CK(18), CK(9), ring);
    const float lb[4][2] = { { 34, 76 }, { 34, 100 }, { 22, 88 }, { 46, 88 } };
    for (int i = 0; i < 4; i++) ui_rrect(ren, CX(lb[i][0] - 5), CY(lb[i][1] - 5), CK(10), CK(10), CK(5), dark);
    ui_rrect(ren, CX(47), CY(17), CK(9), CK(3), CK(1.5f), dark);
    ui_rrect(ren, CX(40), CY(114), CK(10), CK(10), CK(2.5f), dark);
    /* right: four buttons, stick, plus, home */
    const float rb[4][2] = { { 286, 40 }, { 286, 64 }, { 274, 52 }, { 298, 52 } };
    for (int i = 0; i < 4; i++) ui_rrect(ren, CX(rb[i][0] - 5), CY(rb[i][1] - 5), CK(10), CK(10), CK(5), dark);
    ui_rrect(ren, CX(273), CY(85), CK(26), CK(26), CK(13), dark);
    ui_rrect(ren, CX(277), CY(89), CK(18), CK(18), CK(9), ring);
    ui_rrect(ren, CX(264), CY(17), CK(9), CK(3), CK(1.5f), dark);
    ui_rrect(ren, CX(267), CY(14), CK(3), CK(9), CK(1.5f), dark);
    ui_rrect(ren, CX(265), CY(115), CK(10), CK(10), CK(5), dark);
#undef CX
#undef CY
#undef CK
}

/* a key cap and its meaning, left to right; returns the width used */
static float ui_hint(SDL_Renderer *ren, float x, float y, float s, const char *key, const char *what)
{
    const int kp = (int)(12 * s + 0.5f), wp = (int)(14 * s + 0.5f);
    const float kw = text_width(key, kp, 1) + 14 * s, kh = 24 * s;
    ui_rrect(ren, x, y, kw, kh, 6 * s, (SDL_Color){ 68, 68, 68, 255 });
    text_draw(ren, key, (int)(x + kw / 2), (int)(y + (kh - kp * 1.2f) / 2), kp, 1, UI_INK, 1);
    text_draw(ren, what, (int)(x + kw + 8 * s), (int)(y + (kh - wp * 1.2f) / 2), wp, 0, (SDL_Color){ 207, 207, 207, 255 }, 0);
    return kw + 8 * s + text_width(what, wp, 0);
}

static void menu_draw(SDL_Renderer *ren)
{
    text_init(ren);
    int ow = 1280, oh = 720;
    SDL_GetRendererOutputSize(ren, &ow, &oh);
    if (ow < 40 || oh < 40) { ow = 1280; oh = 720; }
    SDL_RenderSetLogicalSize(ren, 0, 0);
    SDL_RenderSetScale(ren, 1, 1);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, UI_BG.r, UI_BG.g, UI_BG.b, 255);
    SDL_RenderClear(ren);

    g_ui_k = 1;
    g_ui_w = (float)ow;
    g_ui_nhits = 0;
    g_ui_hit_window = 1;
    g_ui_d = 1.f;

    /* the design is 1280x720; scaled to fit, centred */
    float s = (float)ow / 1280.f;
    if ((float)oh / 720.f < s) s = (float)oh / 720.f;
    if (s > 1.6f) s = 1.6f;
    if (s < 0.5f) s = 0.5f;
    const float ox = ((float)ow - 1280.f * s) * 0.5f, oy = ((float)oh - 720.f * s) * 0.5f;
#define X(v) (ox + (v) * s)
#define Y(v) (oy + (v) * s)
#define L(v) ((v) * s)
#define PX(v) ((int)((v) * s + 0.5f))
    const SDL_Color card = UI_SURF, card_in = { 47, 47, 47, 255 }, hint_ink = { 207, 207, 207, 255 };
    const SDL_Color pad_l = { 59, 167, 201, 255 }, pad_r = { 232, 102, 79, 255 };

    /* what the Switch is doing */
    const int net = conn_for_menu();
    const char *pill = "", *head = "", *next = "";
    SDL_Color sc = { 138, 138, 138, 255 };
    char nextbuf[220];
    switch (g_menu_state) {
    case MENU_WAITING:
        if (net) { pill = g_found_ip[0] ? "SWITCH FOUND" : "SEARCHING"; head = g_found_ip[0] ? "Your Switch is on the network" : "Looking for your Switch";
                   next = g_found_ip[0] ? "Connecting..." : "Same network as this PC, with Connection set to Network on the Switch."; if (g_found_ip[0]) sc = UI_WARN; }
        else { pill = "NO SWITCH ON USB"; head = "Plug in your Switch"; next = "Set Connection to USB in the Switch Frame Tap app, then plug it into this PC."; }
        break;
    case MENU_NODRIVER:
        sc = UI_WARN;
#ifdef _WIN32
        pill = "NEEDS ITS USB DRIVER"; head = "Install the USB driver";
        next = "Windows needs it once. Install it here (Windows asks for permission), or with Zadig.";
        if (drv_state_for_menu() == DRV_FAILED) { snprintf(nextbuf, sizeof(nextbuf), "%s Try again, or use Zadig.", drv_msg_for_menu()); next = nextbuf; }
        else if (drv_state_for_menu() != DRV_IDLE) next = drv_msg_for_menu();
#elif defined(__APPLE__)
        pill = "CANNOT OPEN IT"; head = "The Switch cannot be opened"; next = "Is another program using it (another viewer, OBS)? Close it, or plug the cable in again.";
#else
        pill = "CANNOT OPEN IT"; head = "The Switch cannot be opened"; next = "Install the USB rule (70-switch-frame-tap.rules) - see the README.";
#endif
        break;
    case MENU_WRONG_DEVICE:
        sc = UI_WARN; pill = "ANOTHER USB PROGRAM";
        head = "Another USB program has the Switch";
        snprintf(nextbuf, sizeof(nextbuf), "The PC sees \"%s\". Remove it from the SD card and reboot, or use Network.", g_menu_other[0] ? g_menu_other : "SysDVR");
        next = nextbuf;
        break;
    case MENU_PAUSED:
        sc = UI_WARN; pill = "GAME NOT ON SCREEN"; head = "Connected"; next = "Go back to the game, or start one, and the picture returns here.";
        break;
    default:
        sc = UI_WARN; pill = "WAITING FOR A GAME"; head = "Ready. Open a game";
        next = "The picture opens here as soon as a game is on screen.";
        break;
    }
    char st_head[64], st_detail[120];
    uint32_t st_reason = 0;
    if ((g_menu_state == MENU_CONNECTED || g_menu_state == MENU_PAUSED) &&
        status_for_menu(st_head, sizeof(st_head), st_detail, sizeof(st_detail), &st_reason)) {
        head = st_head;
        next = st_detail;
        if (st_reason == 1 || st_reason == 2 || st_reason == 10) sc = UI_WARN;
    }

    /* title row */
    {
        const float bx = ui_chrome_left_extent_px(ren) > X(24) ? ui_chrome_left_extent_px(ren) + L(8) : X(24);
        ui_rrect(ren, bx, Y(14), L(38), L(38), L(10), (SDL_Color){ 60, 60, 60, 255 });
        ui_console(ren, bx + L(5), Y(26), L(28), pad_l, pad_r, (SDL_Color){ 189, 189, 189, 255 });
        text_draw(ren, "Switch Frame Tap", (int)(bx + L(50)), (int)(Y(20)), PX(19), 1, UI_INK, 0);
        fill(ren, (int)X(24), (int)Y(64), (int)L(1232), 1 > (int)L(1) ? 1 : (int)L(1), (SDL_Color){ 68, 68, 68, 255 });
    }

    /* the main card */
    const float cx0 = 32, cy0 = 88, cw = 872, ch = 556;
    ui_hit(X(cx0), Y(cy0), L(cw), L(ch), H_PANEL, 0);
    ui_rrect(ren, X(cx0), Y(cy0), L(cw), L(ch), L(12), card);
    /* USB / Network, top right of the card */
    {
        static const char *const conn[] = { "USB", "Network" };
        const float segw[2] = { 72, 112 }, sh = 44;
        float sx = cx0 + cw - 24 - (segw[0] + segw[1] + 6);
        const float sy = cy0 + 24;
        ui_rrect(ren, X(sx), Y(sy), L(segw[0] + segw[1] + 6), L(sh + 6), L((sh + 6) / 2), (SDL_Color){ 60, 60, 60, 255 });
        sx += 3;
        for (int i = 0; i < 2; i++) {
            const int on = (net ? 1 : 0) == i;
            if (on) ui_rrect(ren, X(sx), Y(sy + 3), L(segw[i]), L(sh), L(sh / 2), UI_INK);
            text_draw(ren, conn[i], (int)X(sx + segw[i] / 2), (int)Y(sy + 3 + (sh - 18) / 2), PX(15), 1, on ? UI_BG : hint_ink, 1);
            ui_hit(X(sx), Y(sy + 3), L(segw[i]), L(sh), H_CONN, i);
            sx += segw[i];
        }
    }
    /* the console and its state */
    float next_h = 22;
    ui_rrect(ren, X(cx0 + 32), Y(cy0 + 32), L(220), L(150), L(10), sc);
    ui_rrect(ren, X(cx0 + 32) + L(2), Y(cy0 + 32) + L(2), L(216), L(146), L(9), UI_BG);
    ui_console(ren, X(cx0 + 47), Y(cy0 + 66), L(190), pad_l, pad_r, (SDL_Color){ 20, 20, 20, 255 });
    {
        const float tx = cx0 + 280, tw = cw - 280 - 32;
        const int pp = PX(13);
        const float pw = text_width(pill, pp, 1) + L(44);
        ui_rrect(ren, X(tx), Y(cy0 + 84), pw, L(30), L(15), UI_BG);
        ui_rrect(ren, X(tx) + L(14), Y(cy0 + 84) + L(10.5f), L(9), L(9), L(4.5f), sc);
        text_draw(ren, pill, (int)(X(tx) + L(30)), (int)(Y(cy0 + 84) + L(7)), pp, 1, UI_INK, 0);
        ui_text_fit(ren, head, (int)X(tx), (int)Y(cy0 + 122), PX(30), 1, UI_INK, 0, (int)L(tw));
        next_h = (float)ui_wrap_a(ren, next, (int)X(tx), (int)Y(cy0 + 166), PX(16), 0, UI_DIM, (int)L(tw), (int)L(22), 0) / s;
    }

    float y = cy0 + 166 + next_h + 24;
    if (y < cy0 + 210) y = cy0 + 210;
    const float lx = cx0 + 32, lw = cw - 64;
#ifdef _WIN32
    if (g_menu_state == MENU_NODRIVER) {
        const int ds = drv_state_for_menu();
        const char *lb = ds == DRV_FAILED ? "Install the USB driver again" : ds == DRV_RUNNING ? "Installing..." : "Install the USB driver";
        const float bw = text_width(lb, PX(16), 1) + L(44);
        ui_rrect(ren, X(lx), Y(y), bw, L(44), L(22), ds == DRV_RUNNING ? UI_SURF3 : UI_INK);
        text_draw(ren, lb, (int)(X(lx) + bw / 2), (int)(Y(y) + L(12)), PX(16), 1, ds == DRV_RUNNING ? UI_INK : UI_BG, 1);
        if (ds != DRV_RUNNING) ui_hit(X(lx), Y(y), bw, L(44), H_DRIVER, 0);
        y += 64;
    }
#endif
    if (net) {
        text_draw(ren, "SWITCHES ON THIS NETWORK", (int)X(lx), (int)Y(y), PX(14), 1, UI_DIM, 0);
        text_draw(ren, g_found_ip[0] || net_peer_for_menu()[0] ? "Found automatically" : "Searching...", (int)X(lx + lw), (int)Y(y), PX(14), 0, UI_DIM, 2);
        y += 28;
        const char *ip = net_peer_for_menu()[0] ? net_peer_for_menu() : g_found_ip[0] ? g_found_ip : "";
        if (ip[0]) {
            ui_rrect(ren, X(lx), Y(y), L(lw), L(64), L(10), card_in);
            ui_console(ren, X(lx + 16), Y(y + 22), L(44), (SDL_Color){ 207, 207, 207, 255 }, (SDL_Color){ 207, 207, 207, 255 }, UI_BG);
            text_draw(ren, "Switch", (int)X(lx + 76), (int)Y(y + 10), PX(18), 1, UI_INK, 0);
            char l2[120];
            snprintf(l2, sizeof(l2), "%s  -  %s", ip, net_peer_for_menu()[0] ? "connected, open a game" : "connecting...");
            text_draw(ren, l2, (int)X(lx + 76), (int)Y(y + 34), PX(15), 0, hint_ink, 0);
            y += 76;
        } else {
            ui_rrect(ren, X(lx), Y(y), L(lw), L(64), L(10), (SDL_Color){ 85, 85, 85, 255 });
            ui_rrect(ren, X(lx) + L(2), Y(y) + L(2), L(lw - 4), L(60), L(9), card);
            char sline[200];
            snprintf(sline, sizeof(sline), "%s", net_status_for_menu()[0] ? net_status_for_menu() : "Searching... make sure the Switch is set to Network and has restarted once");
            ui_text_fit(ren, sline, (int)X(lx + lw / 2), (int)Y(y + 21), PX(15), 0, UI_DIM, 1, (int)L(lw - 32));
            y += 76;
        }
        /* or typed */
        text_draw(ren, "Or type the Switch's IP address", (int)X(lx), (int)Y(y), PX(14), 1, UI_DIM, 0);
        y += 24;
        {
            const float fw = lw - 140;
            const int editing = ip_edit_for_menu() != NULL;
            ui_rrect(ren, X(lx), Y(y), L(fw), L(44), L(8), editing ? UI_ACC : (SDL_Color){ 85, 85, 85, 255 });
            ui_rrect(ren, X(lx) + L(2), Y(y) + L(2), L(fw - 4), L(40), L(7), UI_BG);
            char ipl[80];
            if (editing) snprintf(ipl, sizeof(ipl), "%s%s", ip_edit_for_menu(), ((SDL_GetTicks() / 500) & 1) ? "_" : " ");
            else snprintf(ipl, sizeof(ipl), "%s", g_last_ip[0] ? g_last_ip : "e.g. 192.168.1.42");
            text_draw(ren, ipl, (int)X(lx + 14), (int)Y(y + 11), PX(17), 0, editing || g_last_ip[0] ? UI_INK : UI_FAINT, 0);
            if (act_ip_possible()) ui_hit(X(lx), Y(y), L(fw), L(44), H_IP, 0);
            const char *bl = editing ? "Enter" : "Type";
            ui_rrect(ren, X(lx + fw + 12), Y(y), L(128), L(44), L(22), UI_SURF3);
            text_draw(ren, bl, (int)X(lx + fw + 76), (int)Y(y + 12), PX(16), 1, UI_INK, 1);
            if (act_ip_possible()) ui_hit(X(lx + fw + 12), Y(y), L(128), L(44), H_IP, 0);
            y += 56;
        }
        {
            const uint32_t me = local_ip();
            char pcl[120];
            if (me) {
                const unsigned char *b = (const unsigned char *)&me;
                snprintf(pcl, sizeof(pcl), "This PC: %u.%u.%u.%u  -  the Switch shows its own address in the Switch Frame Tap app", b[0], b[1], b[2], b[3]);
            } else snprintf(pcl, sizeof(pcl), "This PC is not on a network");
            ui_text_fit(ren, pcl, (int)X(lx), (int)Y(y), PX(14), 0, UI_DIM, 0, (int)L(lw));
        }
    } else {
        ui_rrect(ren, X(lx), Y(y), L(lw), L(64), L(10), card_in);
        const int have = g_menu_state == MENU_CONNECTED || g_menu_state == MENU_PAUSED;
        text_draw(ren, have ? "Switch connected over USB" : g_menu_state == MENU_WAITING ? "No Switch on USB yet" : "The Switch is plugged in", (int)X(lx + 20), (int)Y(y + 10), PX(18), 1, UI_INK, 0);
        text_draw(ren, have ? "Open a game on the Switch" : "A USB-C to USB-A cable, into a USB-A port on this PC", (int)X(lx + 20), (int)Y(y + 34), PX(15), 0, hint_ink, 0);
        y += 80;
        const char *hl = g_home_help ? "Hide how to connect" : "How to connect";
        text_draw(ren, hl, (int)X(lx + 4), (int)Y(y + 12), PX(16), 1, UI_ACC, 0);
        ui_hit(X(lx), Y(y), text_width(hl, PX(16), 1) + L(8), L(44), H_HELP, 0);
        y += 52;
        if (g_home_help) {
            static const char *const steps[] = {
                "1.  A USB-C to USB-A cable, into a USB-A port on this PC",
                "2.  On the Switch, set Connection to USB in the Switch Frame Tap app, then restart it once",
                "3.  Open a game - the picture opens here by itself"
            };
            for (int i = 0; i < 3; i++) { ui_text_fit(ren, steps[i], (int)X(lx + 4), (int)Y(y), PX(15), 0, hint_ink, 0, (int)L(lw - 8)); y += 26; }
        }
    }

    /* quick actions */
    {
        const float qx = 928, qw = 320;
        text_draw(ren, "QUICK ACTIONS", (int)X(qx + 4), (int)Y(92), PX(14), 1, UI_DIM, 0);
        ui_rrect(ren, X(qx), Y(118), L(qw), L(4 * 60 + 12), L(12), card);
        struct { const char *label, *key; int id; SDL_Color tint; } qa[] = {
            { "Recordings", "", H_RECDIR, { 229, 72, 61, 255 } },
            { "Controller setup", "", H_PADMENU, { 59, 130, 196, 255 } },
            { "Settings", "Esc", H_SETTINGS, { 90, 90, 90, 255 } },
            { "Save a report", "", H_REPORT, { 90, 90, 90, 255 } },
        };
        for (int i = 0; i < 4; i++) {
            const float ry = 124 + i * 60;
            const int hov = ui_in(X(qx + 6), Y(ry), L(qw - 12), L(60));
            if (hov) ui_rrect(ren, X(qx + 6), Y(ry), L(qw - 12), L(60), L(8), card_in);
            ui_rrect(ren, X(qx + 18), Y(ry + 10), L(40), L(40), L(10), qa[i].tint);
            /* a small glyph in the tile, from rounded shapes */
            {
                const float gx = qx + 18, gy = ry + 10;   /* the 40x40 tile */
                const SDL_Color t = qa[i].tint;
                if (qa[i].id == H_RECDIR) {               /* a film frame */
                    ui_rrect(ren, X(gx + 9), Y(gy + 12), L(16), L(16), L(4), UI_INK);
                    ui_rrect(ren, X(gx + 24), Y(gy + 15), L(8), L(10), L(2), UI_INK);
                } else if (qa[i].id == H_PADMENU) {        /* a controller */
                    ui_rrect(ren, X(gx + 7), Y(gy + 13), L(26), L(15), L(7.5f), UI_INK);
                    ui_rrect(ren, X(gx + 12), Y(gy + 19), L(6), L(2.5f), L(1), t);
                    ui_rrect(ren, X(gx + 13.75f), Y(gy + 17.25f), L(2.5f), L(6), L(1), t);
                    ui_rrect(ren, X(gx + 24), Y(gy + 17), L(3.5f), L(3.5f), L(1.75f), t);
                    ui_rrect(ren, X(gx + 27), Y(gy + 20.5f), L(3.5f), L(3.5f), L(1.75f), t);
                } else if (qa[i].id == H_SETTINGS) {       /* a cog */
                    ui_cog(ren, X(gx + 20), Y(gy + 20), L(12), UI_INK, t);
                } else {                                   /* a page with lines */
                    ui_rrect(ren, X(gx + 11), Y(gy + 8), L(18), L(24), L(3), UI_INK);
                    for (int b = 0; b < 3; b++) ui_rrect(ren, X(gx + 14), Y(gy + 14 + b * 5), L(b == 2 ? 8 : 12), L(2), L(1), t);
                }
            }
            text_draw(ren, qa[i].label, (int)X(qx + 72), (int)Y(ry + 19), PX(17), 1, UI_INK, 0);
            if (qa[i].key[0]) {
                const float kw = text_width(qa[i].key, PX(13), 1) + L(16);
                ui_rrect(ren, X(qx + qw - 18) - kw, Y(ry + 17), kw, L(26), L(6), UI_BG);
                text_draw(ren, qa[i].key, (int)(X(qx + qw - 18) - kw / 2), (int)Y(ry + 22), PX(13), 1, hint_ink, 1);
            }
            ui_hit(X(qx + 6), Y(ry), L(qw - 12), L(60), qa[i].id, 0);
        }
        /* updates */
        const float uy = 118 + 4 * 60 + 12 + 16;
        ui_rrect(ren, X(qx), Y(uy), L(qw), L(100), L(12), card);
        const int us = upd_state();
        char ut[96], usub[200];
        int act = 0;
        if (us == UPD_FOUND) { snprintf(ut, sizeof(ut), "%s is out", g_upd.tag); snprintf(usub, sizeof(usub), "Click to update"); act = 1; }
        else if (us == UPD_GETTING) { snprintf(ut, sizeof(ut), "Downloading %s...", g_upd.tag); usub[0] = 0; }
        else if (us == UPD_READY) { snprintf(ut, sizeof(ut), "Restart to use %s", g_upd.tag); snprintf(usub, sizeof(usub), "Click to restart"); act = 1; }
        else if (us == UPD_ERROR && g_upd.failed_update) { snprintf(ut, sizeof(ut), "Update failed"); snprintf(usub, sizeof(usub), "%s", g_upd.msg); act = 1; }
        else { snprintf(ut, sizeof(ut), "Version %s", SFT_VERSION); snprintf(usub, sizeof(usub), "Settings > Help and updates"); }
        text_draw(ren, ut, (int)X(qx + 18), (int)Y(uy + 22), PX(16), 1, act ? UI_ACC : UI_INK, 0);
        ui_text_fit(ren, usub, (int)X(qx + 18), (int)Y(uy + 52), PX(14), 0, UI_DIM, 0, (int)L(qw - 36));
        if (act) ui_hit(X(qx), Y(uy), L(qw), L(100), H_UPD, 0);
    }

    /* footer */
    fill(ren, (int)X(24), (int)Y(668), (int)L(1232), 1, (SDL_Color){ 68, 68, 68, 255 });
    {
        const char *dir = rec_dir_for_menu();
        char line[1100];
        if (g_mute) snprintf(line, sizeof(line), "Sound muted (M)");
        else if (dir[0]) snprintf(line, sizeof(line), "Recordings: %s", dir);
        else line[0] = 0;
        ui_text_fit(ren, line, (int)X(32), (int)Y(686), PX(14), 0, g_mute ? UI_WARN : UI_DIM, 0, (int)L(560));
        float hx = X(1248);
        struct { const char *k, *w; } hints[] = { { "Tab", "USB / Network" }, { "R", "Record" }, { "F11", "Fullscreen" }, { "Esc", "Settings" } };
        for (int i = 0; i < 4; i++) {
            const float wdt = text_width(hints[i].k, PX(12), 1) + L(14) + L(8) + text_width(hints[i].w, PX(14), 0);
            hx -= wdt;
            ui_hint(ren, hx, Y(682), s, hints[i].k, hints[i].w);
            hx -= L(22);
        }
    }
    if (rec_active()) {
        char rs[200];
        rec_status(rs, sizeof(rs));
        const char *r = rs + 5;
        const float w = text_width(r, PX(13), 1) + L(36);
        ui_rrect(ren, ((float)ow - w) * 0.5f, Y(20), w, L(26), L(13), UI_BAD);
        ui_rrect(ren, ((float)ow - w) * 0.5f + L(10), Y(28), L(8), L(8), L(4), UI_INK);
        text_draw(ren, r, (int)(((float)ow - w) * 0.5f + L(24)), (int)Y(24), PX(13), 1, UI_INK, 0);
    }
#undef X
#undef Y
#undef L
#undef PX

    /* Home: always paint + hit-test chrome (connection screen needs it visible). */
    if (!g_ui_open) ui_top_chrome_fixed(ren, UI_SURF2, 1);

    g_ui_hit_window = 0;
    if (g_ui_open) ui_settings_popout(ren);
    else g_ui_d = 1.f;
    /* tests: --shot with --seconds also saves the home screen (no picture came) */
    {
        static Uint32 t0 = 0;
        if (!t0) t0 = SDL_GetTicks();
        if (g_shot && g_run_secs > 0 && SDL_GetTicks() - t0 >= (Uint32)(g_run_secs * 1000.0)) {
            SDL_Surface *sf = SDL_CreateRGBSurfaceWithFormat(0, ow, oh, 32, SDL_PIXELFORMAT_ARGB8888);
            if (sf && SDL_RenderReadPixels(ren, NULL, SDL_PIXELFORMAT_ARGB8888, sf->pixels, sf->pitch) == 0) {
                SDL_SaveBMP(sf, g_shot);
                fprintf(stderr, "\nsaved the home screen %dx%d to %s\n", ow, oh, g_shot);
            }
            if (sf) SDL_FreeSurface(sf);
            exit(0);
        }
    }
    SDL_RenderPresent(ren);
}

/* ---- input -------------------------------------------------------------- */

static void ui_page(int page)
{
    g_ui_page = page;
    g_ui_scroll = 0;
    g_ui_focus = 0;
    g_ui_kbd = 0;
    g_pcap_dev = 0;
    g_pad_pv_on = page == 1;
    g_ui_scroll_to = -1;
}

static void ui_open(int open)
{
    if (open && !g_ui_open) g_set_side = 1;   /* v0.7.26: Settings opens on its category list */
    g_ui_open = open;
    g_ui_drag = 0;
    g_pcap_dev = 0;
    if (open) { g_ui_kbd = 0; pad_mouse_grab(0, NULL); }
    else { g_ui_d = 1.f; g_ui_page = 0; g_pad_pv_on = 0; }
}

/* change the row's value: d = -1 / +1 (Left / Right), 0 = Enter */
static void ui_change(SDL_Window *win, SDL_Renderer *ren, int id, int arg, int d)
{
    switch (id) {
    case H_CONN: act_conn(d == 0 ? g_conn != CONN_NET : d > 0); break;
    case H_IP: if (d == 0) { act_ip(); ui_open(0); } break;
    case H_FULL: act_fullscreen(win); break;
    case H_VSYNC: act_vsync(ren, !g_vsync); break;
    case H_PACING: act_pacing(!g_pacing); break;
    case H_ASPECT: act_lock_aspect(win, !g_lock_aspect); break;
    case H_ORIENT: {
        static const int deg[] = { 0, 90, 180, 270 };
        int oi = 0;
        for (int k = 0; k < 4; k++) if (deg[k] == g_orient) oi = k;
        if (d == 0) act_orient_cycle();
        else act_orient_set(deg[(oi + (d > 0 ? 1 : 3)) % 4]);
        break;
    }
    case H_ORIENTBTN:
        g_orient_btn = !g_orient_btn;
        g_orient_cycle = orient_sanitize_cycle(g_orient_cycle);
        prefs_save();
        break;
    case H_FOLLOWSWU:
        act_follow_swu(!g_follow_swu);
        break;
    case H_ORIENTCYCLE:
        act_orient_cycle_set(arg, !(orient_sanitize_cycle(g_orient_cycle) & (1 << (arg & 3))));
        break;
    case H_CHROMELESS: act_chromeless(win, !g_chromeless); break;
    case H_HWDEC: act_hwdec(!g_hwdec); break;
    case H_REC1: act_rec_one_file(!g_rec_one_file); break;
    case H_DOCK: act_dock(win, !g_dock); break;
    case H_PAD: act_pad_send(!g_pad_send); break;
    case H_PADKB: act_pad_kbd(!g_pad_kbd); break;
    case H_PADMOUSE: act_pad_mouse(!g_pad_mouse); break;
    case H_PADMENU: if (d == 0) ui_page(1); break;
    case H_PADTAB: g_pad_tab = d < 0 ? (g_pad_tab + 2) % 3 : (g_pad_tab + 1) % 3; break;
    case H_PADBIND: if (d == 0) pui_capture(arg); break;
    case H_PADMBTN: pui_mouse_cycle(arg / 2, d ? d : 1); break;
    case H_PADMODE: g_pad_mstick = !g_pad_mstick; prefs_save(); break;
    case H_PADINV: g_pad_minvert = !g_pad_minvert; prefs_save(); break;
    case H_PADSL: {
        int *v = pad_sliders[arg].v;
        *v = d == 0 ? pad_sliders[arg].def : SDL_clamp(*v + d * pad_sliders[arg].step, pad_sliders[arg].lo, pad_sliders[arg].hi);
        prefs_save();
        break;
    }
    case H_PADCHANGE: if (d == 0) pad_cycle(); break;
    case H_PADSWAP: if (d == 0) pui_swap(); break;
    case H_PADRESET: if (d == 0) act_pad_defaults(arg); break;
    case H_UPS: act_upscaler(ren, d < 0 ? (g_upscaler + UP_COUNT - 1) % UP_COUNT : (g_upscaler + 1) % UP_COUNT); break;
    case H_HUD: act_hud(d < 0 ? (g_hud + HUD_MODES - 1) % HUD_MODES : (g_hud + 1) % HUD_MODES); break;
    case H_FSR_SHARP:
        g_fsr_sharpness = d == 0 ? 70 : SDL_clamp(g_fsr_sharpness + d * 5, 0, 100);
        prefs_save();
        break;
    case H_PIC: {
        int *f = pic_field(arg);
        if (d < 0 && *f > pic_rows[arg].min) *f -= pic_rows[arg].step;
        if (d > 0 && *f < pic_rows[arg].max) *f += pic_rows[arg].step;
        if (d == 0) *f = *(&pic_default.bright + arg);
        prefs_save();
        break;
    }
    case H_VOLUME:
        act_volume(d == 0 ? 100 : SDL_AtomicGet(&g_volume) + d * 5);
        prefs_save();
        break;
    case H_SOUND: act_mute(!g_mute); break;
    case H_REC: if (d == 0) act_record(win); break;
    case H_UPD: if (d == 0) act_update(); break;
    case H_REPORT: if (d == 0) report_start(); break;
    case H_UPD_BETA: g_upd_betas = !g_upd_betas; prefs_save(); if (upd_state() == UPD_LATEST || upd_state() == UPD_FOUND) upd_check(); break;
    case H_UPD_AUTO: g_upd_check = !g_upd_check; prefs_save(); break;
    default: break;
    }
}

/* a slider follows the mouse */
static void ui_slide(float mx)
{
    for (int i = 0; i < g_ui_nhits; i++) {
        if (g_ui_hits[i].id != g_ui_drag || g_ui_hits[i].arg != g_ui_drag_arg) continue;
        const SDL_FRect r = g_ui_hits[i].r;
        if (g_ui_hits[i].window_space) mx = g_ui_wx;
        const float tx = r.x + ui_d(8), tw = r.w - ui_d(16);
        const int a = g_ui_drag_arg;
        const int fsr = g_ui_drag == H_FSR_SHARP, pd = g_ui_drag == H_PADSL, vol = g_ui_drag == H_VOLUME;
        const int lo = fsr || vol ? 0 : pd ? pad_sliders[a].lo : pic_rows[a].min, hi = fsr || vol ? 100 : pd ? pad_sliders[a].hi : pic_rows[a].max;
        const int st = fsr || vol ? 1 : pd ? pad_sliders[a].step : pic_rows[a].step;
        float f = tw > 1.f ? (mx - tx) / tw : 0.f;
        f = f < 0 ? 0 : f > 1 ? 1 : f;
        int v = lo + (int)lrintf(f * (hi - lo) / st) * st;
        if (vol) act_volume(v);
        else if (fsr) g_fsr_sharpness = v;
        else if (pd) *pad_sliders[a].v = v;
        else *pic_field(a) = v;
        return;
    }
}

/* 1 = the event was the UI's */
static int ui_event(SDL_Window *win, SDL_Renderer *ren, const SDL_Event *e)
{
    if (e->type == SDL_MOUSEMOTION || e->type == SDL_MOUSEBUTTONDOWN || e->type == SDL_MOUSEBUTTONUP || e->type == SDL_MOUSEWHEEL) {
        int wx, wy, ww = 1, wh = 1, ow = 1, oh = 1;
        SDL_GetMouseState(&wx, &wy);
        /* Map window coords → renderer output pixels (HiDPI). Hits are in output space. */
        if (win) SDL_GetWindowSize(win, &ww, &wh);
        SDL_GetRendererOutputSize(ren, &ow, &oh);
        if (ww < 1) ww = 1;
        if (wh < 1) wh = 1;
        g_ui_wx = (float)wx * (float)ow / (float)ww;
        g_ui_wy = (float)wy * (float)oh / (float)wh;
        float lx = g_ui_wx, ly = g_ui_wy;
        SDL_RenderWindowToLogical(ren, wx, wy, &lx, &ly);
        g_ui_mx = lx / g_ui_k; g_ui_my = ly / g_ui_k;
    }
    if (e->type == SDL_MOUSEMOTION) {
        g_ui_ptr_inside = 1;
        g_ui_mouse_t = SDL_GetPerformanceCounter();
        g_ui_kbd = 0;
        if (g_ui_drag == H_PIC || g_ui_drag == H_FSR_SHARP || g_ui_drag == H_PADSL || g_ui_drag == H_VOLUME) { ui_slide(g_ui_mx); prefs_mark_dirty(); }
        else if (g_ui_drag == H_SCROLL) ui_scroll_drag(g_ui_wy);
        return 1;                           /* redraw so hover chrome tracks the pointer */
    }
    if (e->type == SDL_MOUSEBUTTONUP) {
        if (g_ui_drag) {
            const int was_slide = (g_ui_drag == H_PIC || g_ui_drag == H_FSR_SHARP || g_ui_drag == H_PADSL || g_ui_drag == H_VOLUME);
            g_ui_drag = 0;
            if (was_slide) prefs_save();    /* flush slider prefs on release */
            return 1;
        }
        return 0;
    }
    if (e->type == SDL_MOUSEWHEEL) {
        if (g_ui_open) { g_ui_scroll -= e->wheel.y * (40.f * g_ui_d); return 1; }
        if (g_menu) { g_home_scroll -= e->wheel.y * (40.f * g_ui_d); return 1; }
    }
    if (e->type == SDL_MOUSEBUTTONDOWN && e->button.button == SDL_BUTTON_LEFT) {
        /* Chrome first, from live geometry - not the last paint's hit list. */
        if (!g_ui_open) {
            int cid = 0;
            if (ui_chrome_at(ren, g_ui_wx, g_ui_wy, &cid)) {
                ui_chrome_activate(win, cid);
                return 1;
            }
        }
        for (int i = g_ui_nhits - 1; i >= 0; i--) {
            const ui_hit_t *h = &g_ui_hits[i];
            const float hx = h->window_space ? g_ui_wx : g_ui_mx;
            const float hy = h->window_space ? g_ui_wy : g_ui_my;
            if (!(hx >= h->r.x && hx < h->r.x + h->r.w && hy >= h->r.y && hy < h->r.y + h->r.h)) continue;
            switch (h->id) {
            case H_SETTINGS: ui_open(1); if (g_ui_page) ui_page(0); break;
            case H_PADMENU: ui_open(1); ui_page(1); break;
            case H_PADBACK: ui_page(0); break;
            case H_PADMOUSE: act_pad_mouse(!g_pad_mouse); break;
            case H_PADTAB: g_pad_tab = h->arg; break;
            case H_PADBIND: pui_capture(h->arg); break;
            case H_PADMBTN: pui_mouse_cycle(h->arg / 2, h->arg & 1 ? 1 : -1); break;
            case H_PADMODE: g_pad_mstick = h->arg; prefs_save(); break;
            case H_PADINV: g_pad_minvert = !g_pad_minvert; prefs_save(); break;
            case H_PADSL: g_ui_drag = H_PADSL; g_ui_drag_arg = h->arg; ui_slide(g_ui_mx); prefs_mark_dirty(); break;
            case H_PADCHANGE: pad_cycle(); break;
            case H_PADSWAP: pui_swap(); break;
            case H_PADRESET: act_pad_defaults(h->arg); break;
            case H_CLOSE: ui_open(0); break;
            case H_BACKDROP: return 0; /* don't close; allow window drag underneath */
            case H_PIN:
            case H_WIN_MIN:
            case H_WIN_MAX:
            case H_WIN_CLOSE:
                ui_chrome_activate(win, h->id);
                break;
            case H_PANEL: return 0; /* empty panel chrome: allow chromeless window drag */
            case H_SCROLL:
                g_ui_drag = H_SCROLL;
                ui_scroll_drag(g_ui_wy); /* thumb follows pointer Y */
                break;
            case H_CONN: act_conn(h->arg); break;
            case H_IP: act_ip(); ui_open(0); break;
            case H_FULL: act_fullscreen(win); break;
            case H_VSYNC: act_vsync(ren, h->arg); break;
            case H_PACING: act_pacing(h->arg); break;
            case H_ASPECT: act_lock_aspect(win, h->arg); break;
            case H_ORIENT: {
                static const int deg[] = { 0, 90, 180, 270 };
                if (h->arg >= 0 && h->arg < 4) act_orient_set(deg[h->arg]);
                else act_orient_cycle();
                break;
            }
            case H_ORIENTBTN:
                g_orient_btn = h->arg != 0;
                g_orient_cycle = orient_sanitize_cycle(g_orient_cycle);
                prefs_save();
                break;
            case H_FOLLOWSWU:
                act_follow_swu(h->arg);
                break;
            case H_ORIENTCYCLE:
                act_orient_cycle_set(h->arg, !(orient_sanitize_cycle(g_orient_cycle) & (1 << (h->arg & 3))));
                break;
            case H_REC1: act_rec_one_file(!g_rec_one_file); break;
            case H_DOCK: act_dock(win, !g_dock); break;
            case H_PAD: act_pad_send(!g_pad_send); break;
            case H_PADKB: act_pad_kbd(!g_pad_kbd); break;
            case H_CHROMELESS: act_chromeless(win, h->arg); break;
            case H_HWDEC: act_hwdec(h->arg); break;
            case H_UPS: act_upscaler(ren, h->arg); break;
            case H_HUD: act_hud(h->arg); break;
            case H_PIC: g_ui_drag = H_PIC; g_ui_drag_arg = h->arg; ui_slide(g_ui_mx); prefs_mark_dirty(); break;
            case H_FSR_SHARP: g_ui_drag = H_FSR_SHARP; g_ui_drag_arg = 0; ui_slide(g_ui_mx); prefs_mark_dirty(); break;
            case H_PIC_RESET: g_pic = pic_default; prefs_save(); break;
            case H_VOLUME: g_ui_drag = H_VOLUME; g_ui_drag_arg = 0; ui_slide(g_ui_mx); prefs_mark_dirty(); break;
            case H_SOUND: act_mute(!h->arg); break;
            case H_REC: act_record(win); break;
            case H_SUPPORT: SDL_OpenURL("https://buymeacoffee.com/papux200"); break;
#ifdef _WIN32
            case H_DRIVER: drv_start(); break;
#endif
            /* v0.7.26 (outside the _WIN32 block above - on Linux they did nothing) */
            case H_HELP: g_home_help = !g_home_help; break;                                  /* the home screen's steps */
            case H_SETCAT: g_set_cat = h->arg; g_ui_scroll = 0; g_ui_focus = 0; g_set_side = 0; break;   /* a Settings category */
            case H_RECDIR: {                                                                  /* the recordings folder */
                char url[1200];
                snprintf(url, sizeof(url), "file://%s", rec_dir_for_menu());
                if (rec_dir_for_menu()[0]) SDL_OpenURL(url);
                break;
            }
            case H_UPD: act_update(); break;
            case H_REPORT: report_start(); break;
            case H_UPD_BETA: g_upd_betas = !g_upd_betas; prefs_save(); if (upd_state() == UPD_LATEST || upd_state() == UPD_FOUND) upd_check(); break;
            case H_UPD_AUTO: g_upd_check = !g_upd_check; prefs_save(); break;
            }
            return 1;
        }
        return g_ui_open;                   /* with the drawer open, nothing else takes clicks */
    }
    if (e->type != SDL_KEYDOWN) return 0;
    const SDL_Keycode k = e->key.keysym.sym;
    if (k == SDLK_ESCAPE) { ui_open(!g_ui_open); return 1; }
    if (k == SDLK_p && !e->key.repeat && !pad_keyboard_playing(win, !g_ui_open && !g_ip_editing)) {    /* the picture controls */
        if (g_ui_open && g_ui_kbd && g_ui_focus < g_ui_nrows && g_ui_rows[g_ui_focus].id == H_PIC) { ui_open(0); return 1; }
        ui_open(1);
        g_ui_kbd = 1;
        for (int i = 0; i < g_ui_nrows; i++) if (g_ui_rows[i].id == H_PIC) { g_ui_focus = i; g_ui_scroll_to = i + PIC_N - 1; break; }
        if (!g_ui_nrows) { g_ui_focus = 0; }
        return 1;
    }
    if (k == SDLK_g && !e->key.repeat && !pad_keyboard_playing(win, !g_ui_open && !g_ip_editing)) {    /* the controller page */
        if (g_ui_open && g_ui_page == 1) ui_open(0);
        else { ui_open(1); ui_page(1); }
        return 1;
    }
    if (!g_ui_open) return 0;
    /* v0.7.26: Settings - the keys start on the category list: Up/Down pick a
     * category, Right / Enter / Tab go to its rows; Tab, or Up past the first
     * row, comes back. Portrait top rail: Left/Right also cycle categories. */
    if (g_ui_page != 1) {
        if (g_set_side) {
            switch (k) {
            case SDLK_LEFT:
                if (g_set_top_rail) {
                    g_set_cat = (g_set_cat + SET_NCATS - 1) % SET_NCATS;
                    g_ui_focus = 0; g_ui_scroll = 0; g_ui_kbd = 1; return 1;
                }
                break;
            case SDLK_RIGHT:
                if (g_set_top_rail) {
                    g_set_cat = (g_set_cat + 1) % SET_NCATS;
                    g_ui_focus = 0; g_ui_scroll = 0; g_ui_kbd = 1; return 1;
                }
                g_set_side = 0; g_ui_focus = 0; g_ui_kbd = 1; g_ui_scroll_to = 0; return 1;
            case SDLK_UP:
                g_set_cat = (g_set_cat + SET_NCATS - 1) % SET_NCATS;
                g_ui_focus = 0; g_ui_scroll = 0; g_ui_kbd = 1; return 1;
            case SDLK_DOWN:
                if (g_set_top_rail) {
                    g_set_side = 0; g_ui_focus = 0; g_ui_kbd = 1; g_ui_scroll_to = 0; return 1;
                }
                g_set_cat = (g_set_cat + 1) % SET_NCATS;
                g_ui_focus = 0; g_ui_scroll = 0; g_ui_kbd = 1; return 1;
            case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_TAB: case SDLK_SPACE:
                g_set_side = 0; g_ui_focus = 0; g_ui_kbd = 1; g_ui_scroll_to = 0; return 1;
            default: break;
            }
        } else if (k == SDLK_TAB || (k == SDLK_UP && g_ui_kbd && g_ui_focus == 0)) {
            g_set_side = 1; g_ui_kbd = 1; return 1;
        }
    }
    if (g_ui_nrows == 0) return 1;
    if (g_ui_focus >= g_ui_nrows) g_ui_focus = g_ui_nrows - 1;
    switch (k) {
    case SDLK_UP: if (g_ui_kbd) g_ui_focus = (g_ui_focus + g_ui_nrows - 1) % g_ui_nrows; g_ui_kbd = 1; g_ui_scroll_to = g_ui_focus; return 1;
    case SDLK_DOWN: if (g_ui_kbd) g_ui_focus = (g_ui_focus + 1) % g_ui_nrows; g_ui_kbd = 1; g_ui_scroll_to = g_ui_focus; return 1;
    /* v0.7.26: the next / previous Settings category */
    case SDLK_PAGEDOWN: if (g_ui_page != 1) { g_set_cat = (g_set_cat + 1) % SET_NCATS; g_ui_focus = 0; g_ui_scroll = 0; } return 1;
    case SDLK_PAGEUP: if (g_ui_page != 1) { g_set_cat = (g_set_cat + SET_NCATS - 1) % SET_NCATS; g_ui_focus = 0; g_ui_scroll = 0; } return 1;
    case SDLK_LEFT: case SDLK_RIGHT: case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE:
        if (!g_ui_kbd) { g_ui_kbd = 1; return 1; }
        ui_change(win, ren, g_ui_rows[g_ui_focus].id, g_ui_rows[g_ui_focus].arg,
                  k == SDLK_LEFT ? -1 : k == SDLK_RIGHT ? 1 : 0);
        return 1;
    case SDLK_BACKSPACE: case SDLK_DELETE:
        if (g_ui_kbd && g_ui_rows[g_ui_focus].id == H_PIC) ui_change(win, ren, H_PIC, g_ui_rows[g_ui_focus].arg, 0);
        if (g_ui_kbd && g_ui_rows[g_ui_focus].id == H_FSR_SHARP) ui_change(win, ren, H_FSR_SHARP, 0, 0);
        if (g_ui_kbd && g_ui_rows[g_ui_focus].id == H_VOLUME) ui_change(win, ren, H_VOLUME, 0, 0);
        if (g_ui_kbd && g_ui_rows[g_ui_focus].id == H_PADSL) ui_change(win, ren, H_PADSL, g_ui_rows[g_ui_focus].arg, 0);
        if (g_ui_kbd && g_ui_rows[g_ui_focus].id == H_PADBIND) pui_clear(g_ui_rows[g_ui_focus].arg);
        if (g_ui_kbd && g_ui_rows[g_ui_focus].id == H_PADMBTN) { g_bind_mouse[g_ui_rows[g_ui_focus].arg / 2] = -1; prefs_save(); }
        return 1;
    case SDLK_0: case SDLK_KP_0: g_pic = pic_default; prefs_save(); return 1;
    default: return 0;                      /* the shortcuts still work with the drawer open */
    }
}
