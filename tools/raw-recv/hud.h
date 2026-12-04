/* hud.h - v0.7.2: the stats overlay over the picture. O or F3 cycles
 *
 *   Off -> FPS (a counter in the corner) -> Graphs (fps, bitrate, latency,
 *   frame time and latency graphs) -> Full (every number the viewer keeps,
 *   and six graphs) -> Off
 *
 * and the choice is remembered in viewer.ini. The display loop feeds it one
 * sample per frame shown (hud_frame) and one summary a second (hud_second);
 * hud_draw paints it in the picture's own coordinates (the renderer's logical
 * size is the stream size), scaled so 720p and 1080p look the same. Needs
 * menu.h's text_draw and fill. */

enum { HUD_OFF = 0, HUD_FPS, HUD_GRAPHS, HUD_FULL, HUD_MODES };
static const char *const hud_mode_name[HUD_MODES] = { "off", "FPS", "graphs", "full" };
static int g_hud = HUD_OFF;
static Uint64 g_hud_toast = 0;          /* when the "Stats overlay: ..." note was set */
static char g_hud_toast_text[112] = "";  /* v0.7.11: another note instead (vsync, decoder) */
static int g_vsync = 1;                  /* on by default: smooth, no tear (V toggles; off = lower latency) */
static int g_pacing = 0;                 /* v0.7.24: frames at the game's rhythm (Settings, off by default) */
static const char *g_dec_mode = "";      /* v0.7.11: "1 thread" / "2 threads (slow PC)" */

/* per-frame history: the last HUD_N frames shown, oldest first when read */
#define HUD_N 240
typedef struct { float v[HUD_N]; unsigned char key[HUD_N]; int n, at; } hud_ring;
static hud_ring h_gap, h_pc, h_con, h_kb, h_dec;
/* per-second history: the last 60 seconds */
#define HUD_S 60
typedef struct { float v[HUD_S]; int n, at; } hud_sring;
static hud_sring h_fps_s, h_mbps_s;

/* the last second, as the console log prints it */
typedef struct {
    double fps, dec_fps, mbps, pc, con, dec_ms, dec_max, draw_ms, gap_max, a_kbs, a_q;
    long skipped, lost, keyframes, underruns, resyncs, sessions, packets;
    int qmax, w, h, have;
} hud_sec;
static hud_sec g_hs;

static void hud_push(hud_ring *r, float x, int key)
{
    r->v[r->at] = x; r->key[r->at] = (unsigned char)key;
    r->at = (r->at + 1) % HUD_N;
    if (r->n < HUD_N) r->n++;
}

static float hud_at(const hud_ring *r, int i)            /* i = 0 the oldest */
{
    return r->v[(r->at - r->n + i + HUD_N) % HUD_N];
}

static void hud_spush(hud_sring *r, float x)
{
    r->v[r->at] = x;
    r->at = (r->at + 1) % HUD_S;
    if (r->n < HUD_S) r->n++;
}

static float hud_sat(const hud_sring *r, int i)
{
    return r->v[(r->at - r->n + i + HUD_S) % HUD_S];
}

/* one frame on screen: the gap since the last, both latencies, its size,
 * whether it was a keyframe, and how long it took to decode */
static void hud_frame(float gap_ms, float pc_ms, float con_ms, float kb, int key, float dec_ms)
{
    hud_push(&h_gap, gap_ms, 0);
    hud_push(&h_pc, pc_ms, 0);
    hud_push(&h_con, con_ms < 0 ? 0 : con_ms, 0);
    hud_push(&h_kb, kb, key);
    hud_push(&h_dec, dec_ms, 0);
}

static void hud_second(const hud_sec *s)
{
    g_hs = *s;
    g_hs.have = 1;
    hud_spush(&h_fps_s, (float)s->fps);
    hud_spush(&h_mbps_s, (float)s->mbps);
}

static void hud_cycle(void)
{
    g_hud = (g_hud + 1) % HUD_MODES;
    g_hud_toast_text[0] = 0;
    g_hud_toast = SDL_GetPerformanceCounter();
}

static void hud_toast_mode(void)            /* v0.7.12: the "Stats overlay: ..." note */
{
    g_hud_toast_text[0] = 0;
    g_hud_toast = SDL_GetPerformanceCounter();
}

static void hud_toast(const char *text)
{
    snprintf(g_hud_toast_text, sizeof(g_hud_toast_text), "%s", text);
    g_hud_toast = SDL_GetPerformanceCounter();
}

/* ---- drawing --------------------------------------------------------- */

/* v0.7.26: the viewer's look - a charcoal panel, grey cards, one cyan
 * for the data (a lighter cyan for the PC part of the delay), green /
 * amber / red only for how it is going */
static const SDL_Color hud_ink   = { 255, 255, 255, 255 };
static const SDL_Color hud_dim   = { 168, 168, 168, 255 };
static const SDL_Color hud_good  = { 74, 222, 128, 255 };
static const SDL_Color hud_warn  = { 255, 194, 61, 255 };
static const SDL_Color hud_bad   = { 229, 72, 61, 255 };
static const SDL_Color hud_blue  = { 58, 210, 230, 255 };
static const SDL_Color hud_blue2 = { 155, 235, 245, 255 };
static const SDL_Color hud_panel = { 45, 45, 45, 165 };
static const SDL_Color hud_card  = { 70, 70, 70, 120 };

static void hud_text(SDL_Renderer *ren, const char *s, int x, int y, int px, int bold, SDL_Color c, int align)
{
    const SDL_Color sh = { 0, 0, 0, 200 };
    text_draw(ren, s, x + 1, y + 1, px, bold, sh, align);
    text_draw(ren, s, x, y, px, bold, c, align);
}

/* the frame time's colour: steady at the stream's own rate, or not */
static SDL_Color hud_fps_colour(void)
{
    if (!g_hs.have) return hud_ink;
    if (g_hs.gap_max > 100.0) return hud_bad;
    if (g_hs.skipped > 0 || g_hs.gap_max > 50.0) return hud_warn;
    return hud_good;
}

/* a bar graph of a per-frame series; `stack` (may be NULL) is drawn on top
 * of `r` in another colour. Fixed guide lines at the values in `guides`. */
static void hud_graph(SDL_Renderer *ren, int x, int y, int w, int h, const char *label, const char *unit,
                      const hud_ring *r, SDL_Color c, const hud_ring *stack, SDL_Color c2,
                      float floor_max, const float *guides, int nguides, int key_red,
                      const char *leg1, SDL_Color lc1, const char *leg2, SDL_Color lc2)
{
    ui_rrect(ren, x, y, w, h, 10, hud_card);
    const int gx = x + 8, gw = w - 16, gy = y + 24, gh = h - 30;
    /* the scale: the largest sample (or the floor), rounded up */
    float mx = floor_max;
    for (int i = 0; i < r->n; i++) {
        const float v = hud_at(r, i) + (stack ? hud_at(stack, i) : 0.0f);
        if (v > mx) mx = v;
    }
    mx *= 1.1f;
    const SDL_Color guide = { 255, 255, 255, 40 };
    for (int k = 0; k < nguides; k++) {
        if (guides[k] >= mx) continue;
        const int gyl = gy + gh - (int)(guides[k] / mx * gh);
        fill(ren, gx, gyl, gw, 1, guide);
    }
    const int n = r->n;
    for (int i = 0; i < n; i++) {
        const int bx0 = gx + gw * (HUD_N - n + i) / HUD_N;
        const int bx1 = gx + gw * (HUD_N - n + i + 1) / HUD_N;
        const float a = hud_at(r, i);
        int ha = (int)(a / mx * gh); if (ha < 1 && a > 0) ha = 1;
        const int key = key_red && r->key[(r->at - r->n + i + HUD_N) % HUD_N];
        fill(ren, bx0, gy + gh - ha, bx1 - bx0 > 1 ? bx1 - bx0 - (gw >= 2 * HUD_N) : 1, ha, key ? hud_bad : c);
        if (stack) {
            const float b = hud_at(stack, i);
            int hb = (int)(b / mx * gh);
            fill(ren, bx0, gy + gh - ha - hb, bx1 - bx0 > 1 ? bx1 - bx0 - (gw >= 2 * HUD_N) : 1, hb, c2);
        }
    }
    char t[96];
    const float last = n ? hud_at(r, n - 1) + (stack ? hud_at(stack, n - 1) : 0.0f) : 0.0f;
    /* the label, then its legend in the bars' own colours */
    int lx = x + 10;
    text_draw(ren, label, lx, y + 5, 13, 1, (SDL_Color){ 207, 207, 207, 255 }, 0);
    lx += text_width(label, 13, 1) + 8;
    if (leg1) { ui_rrect(ren, lx, y + 10, 8, 8, 4, lc1); text_draw(ren, leg1, lx + 11, y + 5, 13, 0, hud_dim, 0); lx += text_width(leg1, 13, 0) + 20; }
    if (leg2) { ui_rrect(ren, lx, y + 10, 8, 8, 4, lc2); text_draw(ren, leg2, lx + 11, y + 5, 13, 0, hud_dim, 0); }
    snprintf(t, sizeof(t), "%.1f %s", last, unit);
    text_draw(ren, t, x + w - 10, y + 5, 13, 1, hud_ink, 2);
}

/* a line graph of a per-second series (the last minute) */
static void hud_sgraph(SDL_Renderer *ren, int x, int y, int w, int h, const char *label, const char *unit,
                       const hud_sring *r, SDL_Color c, float floor_max)
{
    ui_rrect(ren, x, y, w, h, 10, hud_card);
    const int gx = x + 8, gw = w - 16, gy = y + 24, gh = h - 30;
    float mx = floor_max;
    for (int i = 0; i < r->n; i++) if (hud_sat(r, i) > mx) mx = hud_sat(r, i);
    mx *= 1.1f;
    SDL_Point pts[HUD_S];
    for (int i = 0; i < r->n; i++) {
        pts[i].x = gx + gw * (HUD_S - r->n + i) / (HUD_S - 1);
        pts[i].y = gy + gh - (int)(hud_sat(r, i) / mx * gh);
    }
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, 255);
    if (r->n > 1) {
        SDL_RenderDrawLines(ren, pts, r->n);
        for (int i = 0; i < r->n; i++) pts[i].y -= 1;      /* 2 px thick */
        SDL_RenderDrawLines(ren, pts, r->n);
    }
    char t[96];
    text_draw(ren, label, x + 10, y + 5, 13, 1, (SDL_Color){ 207, 207, 207, 255 }, 0);
    snprintf(t, sizeof(t), "%.1f %s", r->n ? hud_sat(r, r->n - 1) : 0.0f, unit);
    text_draw(ren, t, x + w - 10, y + 5, 13, 1, hud_ink, 2);
}

static float ui_left_inset720(SDL_Renderer *ren, int W, int H);    /* ui.h: the top-left Controller button */

/* v0.7.26: a notice - a card at the top: what changed, its new value, the
 * key that changes it, and a bar for a value that has a range. "Name: value
 * (Key)" is split that way; a failure gets an amber mark */
static void hud_note(SDL_Renderer *ren, int w720)
{
    char t[128], name[128], value[128] = "", key[16] = "";
    if (g_hud_toast_text[0]) snprintf(t, sizeof(t), "%s", g_hud_toast_text);
    else snprintf(t, sizeof(t), "Stats overlay: %s (O)", hud_mode_name[g_hud]);
    snprintf(name, sizeof(name), "%s", t);
    char *colon = strstr(name, ": ");
    if (colon) { *colon = 0; snprintf(value, sizeof(value), "%s", colon + 2); }
    char *src = value[0] ? value : name;
    char *paren = strrchr(src, '(');
    if (paren && strchr(paren, ')') && strlen(paren) <= 8 && paren > src) {
        snprintf(key, sizeof(key), "%.*s", (int)(strchr(paren, ')') - paren - 1), paren + 1);
        *paren = 0;
        size_t n = strlen(src);
        while (n && src[n - 1] == ' ') src[--n] = 0;
    }
    char *tail = strstr(value, " - ");     /* a second sentence goes under the value */
    char sub[128] = "";
    if (tail) { snprintf(sub, sizeof(sub), "%s", tail + 3); *tail = 0; }
    if (!colon) { tail = strstr(name, " - "); if (tail) { snprintf(sub, sizeof(sub), "%s", tail + 3); *tail = 0; } }
    if (sub[0] >= 'a' && sub[0] <= 'z') sub[0] = (char)(sub[0] - 32);
    const int bad = strstr(t, "failed") || strstr(t, "too slow") || strstr(t, "Could not") || strstr(t, "first");
    int pct = -1;
    if (value[0] >= '0' && value[0] <= '9' && strchr(value, '%')) pct = atoi(value);
    const int w = 470, h = 64 + (sub[0] ? 18 : 0) + (pct >= 0 ? 10 : 0), x = (w720 - w) / 2, y = 16;
    ui_rrect(ren, x, y, w, h, 16, (SDL_Color){ 45, 45, 45, 245 });
    ui_rrect(ren, x + 14, y + 12, 40, 40, 20, bad ? hud_warn : (SDL_Color){ 68, 68, 68, 255 });
    if (bad) { ui_rrect(ren, x + 32, y + 20, 4, 15, 2, (SDL_Color){ 45, 45, 45, 255 }); ui_rrect(ren, x + 32, y + 39, 4, 4, 2, (SDL_Color){ 45, 45, 45, 255 }); }
    else ui_rrect(ren, x + 28, y + 26, 12, 12, 6, hud_blue);
    int tx = x + 68;
    const int kw = key[0] ? text_width(key, 13, 1) + 16 : 0;
    const int room = w - 68 - 14 - (kw ? kw + 10 : 0);
    char nm[128];
    snprintf(nm, sizeof(nm), "%s", name);
    while (strlen(nm) > 3 && text_width(nm, 16, 1) > room) nm[strlen(nm) - 1] = 0;
    text_draw(ren, nm, tx, y + 13, 16, 1, (SDL_Color){ 207, 207, 207, 255 }, 0);
    if (value[0]) {
        const int nw = text_width(nm, 16, 1) + 10;
        char vv[128];
        snprintf(vv, sizeof(vv), "%s", value);
        while (strlen(vv) > 3 && nw + text_width(vv, 18, 1) > room) vv[strlen(vv) - 1] = 0;
        text_draw(ren, vv, tx + nw, y + 11, 18, 1, hud_ink, 0);
    }
    int ny = y + 38;
    if (pct >= 0) {
        if (pct > 100) pct = 100;
        ui_rrect(ren, tx, ny + 2, room, 6, 3, (SDL_Color){ 74, 74, 74, 255 });
        if (pct > 0) ui_rrect(ren, tx, ny + 2, room * pct / 100, 6, 3, hud_blue);
        ny += 14;
    }
    if (sub[0]) {
        while (strlen(sub) > 3 && text_width(sub, 14, 0) > room) sub[strlen(sub) - 1] = 0;
        text_draw(ren, sub, tx, ny, 14, 0, hud_dim, 0);
    }
    if (key[0]) {
        ui_rrect(ren, x + w - 14 - kw, y + 19, kw, 26, 6, (SDL_Color){ 68, 68, 68, 255 });
        text_draw(ren, key, x + w - 14 - kw / 2, y + 23, 13, 1, hud_ink, 1);
    }
}

/* W x H: the picture (the renderer's logical size); conn: "USB" / "Network ..." */
static void hud_draw(SDL_Renderer *ren, int W, int H, const char *conn, const char *rec)
{
    if (H <= 0 || text_init(ren) != 0) return;    /* the font, if the menu has not loaded it yet */
    SDL_BlendMode old;
    SDL_GetRenderDrawBlendMode(ren, &old);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    /* draw in 720p units: everything scales with the picture */
    float sx = 1, sy = 1;
    SDL_RenderGetScale(ren, &sx, &sy);
    const float k = (float)H / 720.0f;
    SDL_RenderSetScale(ren, sx * k, sy * k);
    const int w720 = (int)(W / k);
    const int ix = 8 + (int)(ui_left_inset720(ren, W, H) + 0.5f);        /* v0.7.26: in the corner (no button there now) */

    const Uint64 now = SDL_GetPerformanceCounter();
    const double since_toast = (double)(now - g_hud_toast) / (double)SDL_GetPerformanceFrequency();
    if (g_hud_toast && since_toast >= 1.5) g_hud_toast = 0;
    if (g_hud_toast) hud_note(ren, w720);

    char t[256];
    const SDL_Color fc = hud_fps_colour();
    if (g_hud == HUD_FPS) {
        snprintf(t, sizeof(t), "%.1f", g_hs.have ? g_hs.fps : 0.0);
        const int tw = text_width(t, 20, 1), uw = text_width("fps", 14, 1);
        ui_rrect(ren, ix, 8, tw + uw + 48, 40, 20, hud_panel);
        ui_rrect(ren, ix + 14, 23, 10, 10, 5, fc);
        text_draw(ren, t, ix + 32, 16, 20, 1, hud_ink, 0);
        text_draw(ren, "fps", ix + 36 + tw, 21, 14, 1, (SDL_Color){ 207, 207, 207, 255 }, 0);
    } else if (g_hud == HUD_GRAPHS || g_hud == HUD_FULL) {
        const int full = g_hud == HUD_FULL;
        const int px = ix, py = 8, pw = full ? 452 : 392;
        const int ph = full ? 600 : 314;
        ui_rrect(ren, px, py, pw, ph, 14, hud_panel);
        /* three numbers: frames, delay, bitrate */
        const int hw = (pw - 28 - 16) / 3;
        struct { const char *label, *unit; double v; int dec; char sub[48]; } hero[3];
        hero[0].label = "FRAMES"; hero[0].unit = "fps"; hero[0].v = g_hs.fps; hero[0].dec = 1;
        snprintf(hero[0].sub, sizeof(hero[0].sub), "decoded %.1f", g_hs.dec_fps);
        hero[1].label = "DELAY"; hero[1].unit = "ms"; hero[1].v = g_hs.pc + g_hs.con; hero[1].dec = 0;
        snprintf(hero[1].sub, sizeof(hero[1].sub), "Switch %.0f + PC %.0f", g_hs.con, g_hs.pc);
        hero[2].label = "BITRATE"; hero[2].unit = "Mbps"; hero[2].v = g_hs.mbps; hero[2].dec = 1;
        snprintf(hero[2].sub, sizeof(hero[2].sub), "%ld keyframes", g_hs.keyframes);
        for (int i = 0; i < 3; i++) {
            const int hx = px + 14 + i * (hw + 8);
            ui_rrect(ren, hx, py + 14, hw, 72, 10, hud_card);
            text_draw(ren, hero[i].label, hx + 10, py + 20, 11, 1, hud_dim, 0);
            snprintf(t, sizeof(t), hero[i].dec ? "%.1f" : "%.0f", hero[i].v);
            text_draw(ren, t, hx + 10, py + 34, 22, 1, i == 0 ? fc : hud_ink, 0);
            text_draw(ren, hero[i].unit, hx + 14 + text_width(t, 22, 1), py + 42, 12, 1, (SDL_Color){ 207, 207, 207, 255 }, 0);
            text_draw(ren, hero[i].sub, hx + 10, py + 64, 11, 0, hud_dim, 0);
        }
        const float ft[] = { 16.7f, 33.3f };
        const float lt[] = { 50.0f, 100.0f };
        if (!full) {
            const int gw = pw - 28;
            hud_graph(ren, px + 14, py + 96, gw, 98, "Time between frames", "ms", &h_gap, hud_blue, NULL, hud_blue, 20.0f, ft, 2, 0, NULL, hud_ink, NULL, hud_ink);
            hud_graph(ren, px + 14, py + 202, gw, 98, "Delay", "ms", &h_con, hud_blue, &h_pc, hud_blue2, 40.0f, lt, 2, 0, "Switch", hud_blue, "PC", hud_blue2);
        } else {
            const int gw = (pw - 28 - 8) / 2, gh = 86, c1 = px + 14, c2 = px + 14 + gw + 8;
            int gy = py + 96;
            hud_graph(ren, c1, gy, gw, gh, "Frame gap", "ms", &h_gap, hud_blue, NULL, hud_blue, 20.0f, ft, 2, 0, NULL, hud_ink, NULL, hud_ink);
            hud_graph(ren, c2, gy, gw, gh, "Delay", "ms", &h_con, hud_blue, &h_pc, hud_blue2, 40.0f, lt, 2, 0, NULL, hud_ink, NULL, hud_ink);
            gy += gh + 8;
            hud_sgraph(ren, c1, gy, gw, gh, "Frames a second", "fps", &h_fps_s, hud_blue, 30.0f);
            hud_sgraph(ren, c2, gy, gw, gh, "Bitrate", "Mbps", &h_mbps_s, hud_blue, 5.0f);
            gy += gh + 8;
            const float dt[] = { 8.0f, 16.7f };
            hud_graph(ren, c1, gy, gw, gh, "Decode", "ms", &h_dec, hud_blue, NULL, hud_blue, 4.0f, dt, 2, 0, NULL, hud_ink, NULL, hud_ink);
            hud_graph(ren, c2, gy, gw, gh, "Frame size", "KB", &h_kb, hud_blue, NULL, hud_blue, 20.0f, NULL, 0, 1, NULL, hud_ink, NULL, hud_ink);
            gy += gh + 12;
            if (g_hs.have && (g_hs.gap_max > 50.0 || g_hs.skipped > 0)) {
                snprintf(t, sizeof(t), "Frames late: worst gap %.0f ms, %ld skipped this second", g_hs.gap_max, g_hs.skipped);
                ui_rrect(ren, c1 + 2, gy + 3, 10, 10, 5, g_hs.gap_max > 100.0 ? hud_bad : hud_warn);
                text_draw(ren, t, c1 + 18, gy, 12, 1, g_hs.gap_max > 100.0 ? hud_bad : hud_warn, 0);
                gy += 22;
            }
            fill(ren, c1, gy, pw - 28, 1, (SDL_Color){ 74, 74, 74, 255 });
            gy += 8;
            char ut[64];
            up_hud_text(ut, sizeof(ut));
            char v[18][48];
            const char *k[18] = { "Picture", "Connection", "Decoder", "Draw", "Upscaling", "Worst gap", "Skipped", "Packets lost",
                                  "Keyframes", "Queue max", "Sound", "Sound buffer", "Underruns", "Recording" };
            snprintf(v[0], 48, "%dx%d H.264", g_hs.w, g_hs.h);
            snprintf(v[1], 48, "%s", conn);
            snprintf(v[2], 48, "%.2f ms %s", g_hs.dec_ms, g_dec_mode);
            snprintf(v[3], 48, "%.1f ms%s", g_hs.draw_ms, g_vsync ? " vsync" : "");
            snprintf(v[4], 48, "%s", ut);
            snprintf(v[5], 48, "%.1f ms", g_hs.gap_max);
            snprintf(v[6], 48, "%ld", g_hs.skipped);
            snprintf(v[7], 48, "%ld", g_hs.lost);
            snprintf(v[8], 48, "%ld", g_hs.keyframes);
            snprintf(v[9], 48, "%d", g_hs.qmax);
            snprintf(v[10], 48, "%.0f KB/s", g_hs.a_kbs);
            snprintf(v[11], 48, "%.0f ms", g_hs.a_q);
            snprintf(v[12], 48, "%ld (%ld)", g_hs.underruns, g_hs.resyncs);
            snprintf(v[13], 48, "%s", rec[0] ? rec : "off");
            for (int i = 0; i < 14; i++) {
                const int cx = (i & 1) ? c2 : c1, ry = gy + (i / 2) * 21;
                text_draw(ren, k[i], cx + 2, ry, 12, 0, hud_dim, 0);
                char vv[48];
                snprintf(vv, sizeof(vv), "%s", v[i]);
                while (strlen(vv) > 3 && text_width(vv, 12, 1) > gw - 8 - text_width(k[i], 12, 0) - 8) vv[strlen(vv) - 1] = 0;
                text_draw(ren, vv, cx + gw - 2, ry, 12, 1, hud_ink, 2);
            }
        }
    }

    SDL_RenderSetScale(ren, sx, sy);
    SDL_SetRenderDrawBlendMode(ren, old);
}
