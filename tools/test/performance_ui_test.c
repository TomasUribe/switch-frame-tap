/* Run from a disposable directory. Exercise the actual drawer without
 * a console, a network connection, or the user's preferences. */
#define libusb_bulk_transfer perf_usb_transfer
#define main viewer_main
#define SDL_GetPrefPath perf_test_path
#define SDL_GetMouseState perf_mouse
#include "../raw-recv/raw-view.c"
#undef SDL_GetMouseState
#undef SDL_GetPrefPath
#undef main
#undef libusb_bulk_transfer
#include <assert.h>

static int mx, my, request_size;
int LIBUSB_CALL perf_usb_transfer(libusb_device_handle *dev, unsigned char ep,
                                  unsigned char *data, int size, int *done, unsigned timeout)
{
    (void)timeout;
    assert(dev == g_usb && ep == SFT_EP_OUT && size >= 12 && size <= 20);
    assert(!memcmp(data, "SFTKSFTCSFTUSFTBSFTE", size));
    request_size = *done = size;
    return 0;
}

static void check_request(int expected)
{
    request_size = 0;
    g_usb = (libusb_device_handle *)&request_size; /* opaque sentinel for the stub */
    key_send_pending();
    g_usb = NULL;
    assert(request_size == expected);
}

char *SDLCALL perf_test_path(const char *org, const char *app)
{
    (void)org; (void)app;
    return SDL_strdup("./test-");
}

Uint32 SDLCALL perf_mouse(int *x, int *y)
{
    if (x) *x = mx;
    if (y) *y = my;
    return 0;
}

static SDL_Window *win;
static SDL_Renderer *ren;
static void paint(void)
{
    SDL_SetRenderDrawColor(ren, 32, 32, 32, 255);
    SDL_RenderClear(ren);
    g_ui_nhits = 0;
    assert(text_init(ren) == 0);
    ui_settings_popout(ren);
    SDL_RenderPresent(ren);
}

static void click(int id, int arg)
{
    paint();
    for (int i = 0; i < g_ui_nhits; ++i) {
        ui_hit_t h = g_ui_hits[i];
        if (h.id != id || h.arg != arg) continue;
        assert(h.window_space && h.r.w > 0 && h.r.h > 0);
        mx = (int)(h.r.x + h.r.w / 2);
        my = (int)(h.r.y + h.r.h / 2);
        SDL_Event e = {0};
        e.type = SDL_MOUSEBUTTONDOWN;
        e.button.button = SDL_BUTTON_LEFT;
        assert(ui_event(win, ren, &e));
        return;
    }
    assert(0 && "missing settings control");
}

static void press(SDL_Keycode key)
{
    paint();
    SDL_Event e = {0};
    e.type = SDL_KEYDOWN;
    e.key.keysym.sym = key;
    assert(ui_event(win, ren, &e));
}

int main(void)
{
    SDL_SetMainReady();
    assert(SDL_Init(SDL_INIT_VIDEO) == 0);
    win = SDL_CreateWindow("performance test", 0, 0, 1280, 720, SDL_WINDOW_HIDDEN);
    assert(win);
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    assert(ren);
    g_menu = g_app = 1;
    FILE *f = fopen("test-viewer.ini", "w");
    assert(f);
    fputs("volume=37\nusb_mode=2oops\ngpu_upload=7\n", f);
    fclose(f);
    prefs_load();
    assert(performance_profile() == 0 && SDL_AtomicGet(&g_volume) == 37);
    g_tx_m = SDL_CreateMutex();
    assert(g_tx_m);
    ui_open(1);
    click(H_SETCAT, CAT_PERFORMANCE);
    assert(g_set_cat == CAT_PERFORMANCE);
    click(H_PROFILE, 1);
    assert(performance_profile() == 1 && usb_mode() == USB_BATCH && !g_pacing);
    assert(hwdec_enabled() && fast_requested() == SFT_FAST_UPLOAD);
    assert(SDL_AtomicGet(&g_usb_mode) == USB_BATCH && SDL_AtomicGet(&g_want_key));
    check_request(16);
    click(H_EVENTS, 1);
    check_request(20);
    assert(usb_mode() == USB_EVENTS);
    g_usb_pref = g_fast_pref = g_hwdec = 0;
    prefs_load();
    assert(usb_mode() == USB_EVENTS && performance_profile() == 1);
    click(H_BATCH, 0);
    check_request(12);
    assert(usb_mode() == USB_STANDARD && performance_profile() == (SFT_FAST_UPLOAD ? -1 : 0));
    click(H_EVENTS, 1);
    click(H_EVENTS, 0);
    assert(usb_mode() == USB_BATCH);
    click(H_HWDEC, 0);
    assert(!hwdec_enabled() && !fast_requested());
#if SFT_FAST_UPLOAD
    click(H_FAST, 1);
    assert(hwdec_enabled() && fast_requested());
#endif
    click(H_PACING, 1);
    assert(g_pacing && performance_profile() == -1);
    click(H_PROFILE, 0);
    assert(performance_profile() == 0 && !g_pacing);
    g_usb_cli = USB_EVENTS;
    g_fast_cli = g_hwdec_cli = 1;
    prefs_save();
    g_usb_cli = g_fast_cli = g_hwdec_cli = -1;
    prefs_load();
    assert(performance_profile() == 0);
    SDL_AtomicSet(&g_want_key, 0);
    g_conn = CONN_NET;
    press(SDLK_TAB);
    press(SDLK_RIGHT);
    press(SDLK_RIGHT);
    assert(performance_profile() == 1 && !SDL_AtomicGet(&g_want_key));
    press(SDLK_LEFT);
    assert(performance_profile() == 0 && g_conn == CONN_NET);
    assert(SDL_AtomicGet(&g_volume) == 37);
    SDL_DestroyMutex(g_tx_m);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    puts("Performance presets, live USB requests, preferences and keyboard OK");
    return 0;
}
