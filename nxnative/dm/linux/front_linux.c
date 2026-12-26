// Linux port: the host front end (dm/host/front.h's third implementation, beside the Mac's
// front_mac.m and the Android's front_android.c).
//
// Windowed (this file today): an SDL3 Wayland window, the guest on its own thread, the main
// thread pumping events into dm_input_set / dm_pad_set_player (dm/host/dm_input.h) — the same
// plain data the Mac's GameController path and the Android's front core produce. The window's
// Vulkan surface goes to the Vulkan backend's swapchain through dm_front_window (M2/M3).
//
// The window is this thread's (Wayland's display is): everything that touches it stays here, and
// the backend is handed plain values -- the loader's vkGetInstanceProcAddr, the instance
// extensions the video driver needs, the size in pixels, and the surface it asks for (served by
// dm_front_tick from the event loop; dm/android/gfx_vk_present.c has the other end).
//
// The game runs fullscreen: the window is created fullscreen and is never resized, maximized or
// dragged. DM_VK_TESTCARD=<ms> starts the present chain on its own, no guest -- the test card
// (vk_testcard_step), a frame every <ms>. DM_VK_TESTCARD_SCRIPT=1 with it: the window is minimized
// at 6 s, and the script waits for the compositor to bring it back (from outside: its task bar's
// entry), which is how the backgrounded-and-back path is checked without hands.
//
// Nothing is presented while the window is not seen -- minimized, hidden, or suspended by the
// compositor: the backend is handed a 0 x 0 window then, and the swapchain again once it is back.
// The window being closed ends the process through the host's orderly stop (dm_host_shutdown).
//
// Keyboard mapping (v1, no remapper yet): WASD = left stick, arrows = d-pad,
// J=A K=B U=X I=Y, Q=ZL E=ZR, 1=L 2=R, Return=Plus, Backspace=Minus.
// Real controllers: SDL3's gamepad API, standard layout → dm_pad_set_player.
// Touchscreen: SDL's finger events go to the game's touch screen (dm_touch_set) while the pause menu is
// closed, as front_android.c's touches outside the gamepad controls do; the menu takes them while open.
// Real mouse events stay an independent pointer path: the menu uses them while open, and while closed
// the left button is sent as one separate touch point alongside the finger touches.
// The pause menu: F8 / Insert / R3+L2 open it (Esc, B or the shortcut again closes);
// while it is open every key and pad press goes to the menu and nothing reaches the game.
#include "front.h"
#include "dm.h"          // dm_host_shutdown: the orderly stop the window's close goes through
#include "dm_input.h"
#include "hle_haptics.h"   // the game's rumble: the front's sink drives the controller's motors (SDL_RumbleGamepad)
#include <SDL3/SDL.h>
// The Vulkan types the front names (VkInstance, VkSurfaceKHR, PFN_vkGetInstanceProcAddr): the system <vulkan/vulkan.h>, without a platform and
// without prototypes -- the loader's entry points come to the backend by pointer (dm_front_vk_gipa), nothing here calls Vulkan itself
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <SDL3/SDL_vulkan.h>
#include <stdatomic.h>
#include <sys/stat.h>
uint64_t now_ns(void);
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <dlfcn.h>

// gfx_vk_present（DM_LINUX）把窗口当 opaque 的 ANativeWindow 用：同一 opaque 类型对接
typedef struct SDL_Window ANativeWindow;
ANativeWindow *dm_front_window(void);
// The Vulkan backend's work on the window's thread (android/gfx_vk_present.c, DM_LINUX): the surface it asked for, and surfaces to destroy. Weak: the null-device build has none
__attribute__((weak)) void dm_front_tick(void);
__attribute__((weak)) int vk_testcard_step(uint64_t now_ns, int period_ms);
__attribute__((weak)) void dm_front_vk_window_thread(void);   // gfx_vk_present.c, DM_LINUX: this thread, registered before anything else runs
void dm_observe_tick(void);                              // linux/observe.c: the once-a-second counters, under DM_OBSERVE=1
__attribute__((weak)) void dm_overlay_redraw(void);      // gfx_vk_present.c: re-present the last frame with the new menu state; kick for redraw path

// ---- what the backend is handed from this thread -------------------------------------------
static SDL_Window *g_win;
static volatile int g_quit;
static PFN_vkGetInstanceProcAddr g_gipa;                  // SDL_Vulkan_GetVkGetInstanceProcAddr: the one loader, loaded here through SDL
static const char *const *g_sext; static Uint32 g_nsext;   // SDL_Vulkan_GetInstanceExtensions: what the video driver needs for a surface
static _Atomic uint64_t g_px;                              // the window's size in pixels, (width << 32) | height, re-read on every pass of the loop -- 0 x 0 while the user cannot see it (px_publish)
static uint64_t g_resized_logged;                          // the last "window resized" line: a drag floods them
// Not seen by the user: minimized, hidden, or suspended by the compositor (SDL_WINDOW_OCCLUDED: xdg-shell's suspended state, which KWin sets
// for a minimized window and for one on a hidden desk). Nothing is presented then; the backend drops its swapchain and makes it again when a
// size returns. The flags are SDL's, kept from the compositor's configure events: minimized lasts until the compositor brings the window back
// and activates it -- SDL_RestoreWindow does nothing for a window that is only minimized (Wayland has no un-minimize request)
#define UNSEEN (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_OCCLUDED)
static int unseen(void) { return (int)(SDL_GetWindowFlags(g_win) & UNSEEN); }
static void px_publish(void) {
    int pw = 0, ph = 0; SDL_GetWindowSizeInPixels(g_win, &pw, &ph);
    static int was; int why = unseen();
    atomic_store(&g_px, why ? 0 : ((uint64_t)(uint32_t)pw << 32) | (uint32_t)ph);
    if (why != was) { fprintf(stderr, "[front] %s (%d x %d pixels)\n", why ? "the window is not seen (minimized, hidden or occluded): presenting is paused" : "the window is seen again: presenting goes on", pw, ph); was = why; }
}
static const char *wev(unsigned t) {   // a window event's name, for the log
    switch (t) {
    case SDL_EVENT_WINDOW_SHOWN: return "shown"; case SDL_EVENT_WINDOW_HIDDEN: return "hidden"; case SDL_EVENT_WINDOW_EXPOSED: return "exposed";
    case SDL_EVENT_WINDOW_MINIMIZED: return "minimized"; case SDL_EVENT_WINDOW_MAXIMIZED: return "maximized"; case SDL_EVENT_WINDOW_RESTORED: return "restored";
    case SDL_EVENT_WINDOW_OCCLUDED: return "occluded"; case SDL_EVENT_WINDOW_CLOSE_REQUESTED: return "close requested";
    case SDL_EVENT_WINDOW_FOCUS_GAINED: return "focus gained"; case SDL_EVENT_WINDOW_FOCUS_LOST: return "focus lost";
    case SDL_EVENT_WINDOW_RESIZED: return "resized"; case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: return "pixel size changed"; default: return "other";
    }
}
void *dm_front_vk_gipa(void) { return (void *)g_gipa; }
int dm_front_vk_extensions(unsigned *n, const char *const **ext) { if (!g_sext) return 0; *n = g_nsext; *ext = g_sext; return 1; }
uint64_t dm_front_vk_px(void) { return atomic_load(&g_px); }

// ---- 键盘 → 玩家 1（dm_input_set）--------------------------------------------
static uint64_t g_kbd_btn;
static int32_t g_kbd_lx, g_kbd_ly;
static int k_up, k_down, k_left, k_right;
static void stick_recompute(void) {
    g_kbd_lx = (k_right - k_left) * DM_STICK_MAX;
    g_kbd_ly = (k_up - k_down) * DM_STICK_MAX;   // the host reads a positive y as up (hle_hid.c: ly > thresh is LUp)
}

// ---- the pause menu (the overlay menu: overlay_layout.h's rows, gfx_vk_present.c's ov_panel): F8 /
// Insert / R3+L2 (same device) open it; while it is open the game is held and nothing passes through.
// dm_menu_hold does the freezing (clock, audio, movies); the settings ride in the pack's settings.txt
// through menu/dm_menu.c (the app's KEY=VALUE format). The ImGui menu (menu/dmui.c) stays in the tree,
// unused: its Turnip draw bug is unresolved (my-docs 用户问题/02).
static _Atomic int g_menu, g_menu_hi = -1, g_menu_tab, g_menu_scroll, g_fps_ver;
static uint64_t g_padcmd_prev, g_relay_prev;   // the injected channels' last seen state: presses are edges
void dm_audio_suspend(int on);   // hle_audio.c (hle.h): used through dm_menu_hold
int dm_opmode(void);             // hle_oe.c (hle.h): 0 handheld, 1 docked — the Game tab's mode row
void dm_set_opmode(int m);       // hle_oe.c (hle.h): switch it live (pushes the game's notifications when it listens)
static void menu_pad_tick(void);
static int menu_key_event(SDL_Keycode k, int down);   // 1 = consumed by the menu (or its opening shortcut)
static void menu_open(int hi), menu_close(void), menu_key(uint64_t bit);   // the overlay menu's entry points (the injected channels and the pad tick call them)
static int g_guest_on;   // the guest thread is up: there is a game to hold (the test card runs without one)
#include "dm_menu.h"    // menu/dm_menu.h: hold / quit / the persisted setting
#include "overlay_layout.h"   // the menu's rows (OVM_*), the FPSO_* encoding, the panel's geometry
static _Atomic int g_set_rumble = 1;   // the Gamepad tab's rumble switch (the store's rumble=; while off the sink's worker drops the game's rumble)
static _Atomic int g_set_labels;   // a controller's face buttons by their label (1: Xbox A acts as the game's A) or their position (0: the bottom button is the game's B) — seeded from the store at start-up
static int pad_labels(void) { return atomic_load(&g_set_labels); }

static void key_apply(SDL_Keycode k, int down) {
    uint64_t b = g_kbd_btn;
    switch (k) {
    case SDLK_J: case SDLK_SPACE:      b = down ? b | DM_BTN_A : b & ~DM_BTN_A; break;
    case SDLK_K: case SDLK_LSHIFT:     b = down ? b | DM_BTN_B : b & ~DM_BTN_B; break;
    case SDLK_U:                       b = down ? b | DM_BTN_X : b & ~DM_BTN_X; break;
    case SDLK_I:                       b = down ? b | DM_BTN_Y : b & ~DM_BTN_Y; break;
    case SDLK_Q:                       b = down ? b | DM_BTN_ZL : b & ~DM_BTN_ZL; break;
    case SDLK_E:                       b = down ? b | DM_BTN_ZR : b & ~DM_BTN_ZR; break;
    case SDLK_1:                       b = down ? b | DM_BTN_L : b & ~DM_BTN_L; break;
    case SDLK_2:                       b = down ? b | DM_BTN_R : b & ~DM_BTN_R; break;
    case SDLK_RETURN: case SDLK_KP_ENTER: b = down ? b | DM_BTN_PLUS : b & ~DM_BTN_PLUS; break;
    case SDLK_BACKSPACE:               b = down ? b | DM_BTN_MINUS : b & ~DM_BTN_MINUS; break;
    case SDLK_UP:    k_up = down;    break;
    case SDLK_DOWN:  k_down = down;  break;
    case SDLK_LEFT:  k_left = down;  break;
    case SDLK_RIGHT: k_right = down; break;
    case SDLK_W:     k_up = down;    break;
    case SDLK_S:     k_down = down;  break;
    case SDLK_A:     k_left = down;  break;
    case SDLK_D:     k_right = down; break;
    default: return;
    }
    g_kbd_btn = b;
    stick_recompute();
    dm_input_set(g_kbd_btn, g_kbd_lx, g_kbd_ly, 0, 0);
}

// ---- 手柄 → dm_pad_set_player（标准布局）--------------------------------------
#define MAX_PADS 4
static SDL_Gamepad *g_pad[MAX_PADS];
static int g_pad_player[MAX_PADS];   // 0 = player 1
static uint32_t g_pad_mask;

// ---- the pad state: SDL's gamepad, the one source the game and the menu are fed from ----
// pad_raw_state fills it the same way for every caller (DM_BTN bits, sticks in SDL's
// scale, y up-negative), so the publish, the release gate and the menu's combo/nav all
// read the one source.
static int pad_raw_state(int i, uint64_t *b, int32_t ax[4]) {
    SDL_Gamepad *p = g_pad[i];
    if (!p) return 0;
    uint64_t out = 0;
    int lbl = pad_labels();   // by label: Xbox A acts as the game's A; by position: the bottom button (Nintendo B) acts as the game's B — the pause menu follows it too
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_SOUTH))             out |= lbl ? DM_BTN_A : DM_BTN_B;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_EAST))              out |= lbl ? DM_BTN_B : DM_BTN_A;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_WEST))              out |= lbl ? DM_BTN_X : DM_BTN_Y;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_NORTH))             out |= lbl ? DM_BTN_Y : DM_BTN_X;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))     out |= DM_BTN_L;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER))    out |= DM_BTN_R;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_START))             out |= DM_BTN_PLUS;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_BACK))              out |= DM_BTN_MINUS;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_LEFT))         out |= DM_BTN_LEFT;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))        out |= DM_BTN_RIGHT;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_UP))           out |= DM_BTN_UP;
    if (SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_DPAD_DOWN))         out |= DM_BTN_DOWN;
    // SDL3 reports an axis as an integer -32768..32767 already (the host's range is DM_STICK_MAX = 32767: no scaling, only the one
    // endpoint beyond it clamped) and a trigger as 0..32767. A thumbstick's up is negative there; the host reads a positive y as up
    static const SDL_GamepadAxis A[4] = {SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY, SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY};
    for (int k = 0; k < 4; k++) { int32_t v = SDL_GetGamepadAxis(p, A[k]); ax[k] = v < -DM_STICK_MAX ? -DM_STICK_MAX : v; }
    int32_t zl = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER), zr = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
    if (zl > DM_STICK_MAX / 20) out |= DM_BTN_ZL;   // pressed past 5 % of its travel
    if (zr > DM_STICK_MAX / 20) out |= DM_BTN_ZR;
    *b = out;
    return 1;
}

static uint32_t pad_mask(void) { return g_pad_mask; }

static void pad_publish(int i) {
    uint64_t b = 0;
    int32_t ax[4] = {0, 0, 0, 0};
    if (!pad_raw_state(i, &b, ax)) { dm_pad_set_player(g_pad_player[i], 0, 0, 0, 0, 0); dm_pad_players(pad_mask()); return; }
    if (atomic_load(&g_menu)) { b = 0; ax[0] = ax[1] = ax[2] = ax[3] = 0; }   // the menu holds the game: nothing passes through
    dm_pad_set_player(g_pad_player[i], b, ax[0], -ax[1], ax[2], -ax[3]);
    dm_pad_players(pad_mask());
}
static void pad_publish_pub(void) { for (int i = 0; i < MAX_PADS; i++) if (g_pad[i]) pad_publish(i); }

// The game's rumble to the controller's motors (hle_haptics): the sink copies each player's latest snapshot (no hardware on the
// sending thread), and a worker thread applies it to that player's pad with SDL_RumbleGamepad — low and high amplitude from the
// two motors' bands, re-armed every pass so a held rumble keeps going, zero amplitude stops it. The Gamepad tab's rumble switch
// gates it: while off the worker rumbles nothing.
static pthread_mutex_t g_rumble_mu = PTHREAD_MUTEX_INITIALIZER;
static dm_haptic_state g_rumble_state; static int g_rumble_fresh;
static void haptics_sink(dm_haptic_state s) {
    pthread_mutex_lock(&g_rumble_mu);
    g_rumble_state = s; g_rumble_fresh = 1;
    pthread_mutex_unlock(&g_rumble_mu);
}
static void *rumble_worker(void *a) {
    (void)a;
    for (;;) {
        SDL_Delay(16);   // ~60 Hz: SDL takes a duration, so each pass re-arms a held rumble
        dm_haptic_state s; int fresh;
        pthread_mutex_lock(&g_rumble_mu); fresh = g_rumble_fresh; if (fresh) { s = g_rumble_state; g_rumble_fresh = 0; } pthread_mutex_unlock(&g_rumble_mu);
        if (!fresh || !atomic_load(&g_set_rumble)) continue;
        SDL_Gamepad *p = NULL;
        for (int i = 0; i < MAX_PADS; i++) if (g_pad[i] && g_pad_player[i] == s.player) { p = g_pad[i]; break; }
        if (!p) continue;
        float lo = fmaxf(s.motor[0].amplitude_low, s.motor[1].amplitude_low);
        float hi = fmaxf(s.motor[0].amplitude_high, s.motor[1].amplitude_high);
        SDL_RumbleGamepad(p, (Uint16)(fminf(lo, 1) * 65535.f), (Uint16)(fminf(hi, 1) * 65535.f), 30);
    }
    return NULL;
}
static void rumble_start(void) {   // the sink in, the worker out, and the pads already there are routed
    pthread_t w; if (!pthread_create(&w, NULL, rumble_worker, NULL)) pthread_detach(w);
    dm_haptics_init(haptics_sink, 1);
    for (int i = 0; i < MAX_PADS; i++) if (g_pad[i]) dm_haptics_route(g_pad_player[i], 1);
}

// DM_PAD_CMD=<file>: the game's pad input as kernel-style lines appended to a file — "key <code> <v>" with the uinput button codes
// (304 A 305 B 306 X 307 Y 310 L 311 R 312 ZL 313 ZR 314 minus 315 plus, 317 L3 318 R3, 103 up 105 left 106 right 108 down —
// the arrows so the injected file can drive the pause menu too) and "axis <code> <v>" (0 left-x 1 left-y 2 right-x
// 3 right-y, y up-negative like SDL). The host reads the appended lines each frame and drives player 0: no kernel input device,
// no compositor, no focus — the injection path works whatever holds the screen (the same shape as the Android touch injection)
static int padcmd_on = -1; static char padcmd_path[512];
static long long padcmd_mtime;   // the file's mtime in ns (st_mtim): second granularity would merge rapid successive writes
static unsigned padcmd_btn; static unsigned padcmd_logged; static int padcmd_ax[4];
static unsigned padcmd_bit(int code) {
    switch (code) {
    case 304: return DM_BTN_A; case 305: return DM_BTN_B; case 306: return DM_BTN_X; case 307: return DM_BTN_Y;
    case 310: return DM_BTN_L; case 311: return DM_BTN_R; case 312: return DM_BTN_ZL; case 313: return DM_BTN_ZR;
    case 314: return DM_BTN_MINUS; case 315: return DM_BTN_PLUS;
    case 317: return DM_BTN_LS; case 318: return DM_BTN_RS;
    case 103: return DM_BTN_UP; case 105: return DM_BTN_LEFT; case 106: return DM_BTN_RIGHT; case 108: return DM_BTN_DOWN;
    default: return 0;
    }
}
static void padcmd_tick(void) {
    if (padcmd_on < 0) {
        const char *e = getenv("DM_PAD_CMD");
        if (!e || !*e) { padcmd_on = 0; return; }
        padcmd_on = 1;
        snprintf(padcmd_path, sizeof padcmd_path, "%s", e);
        fprintf(stderr, "[front] pad commands: %s (the file IS the current pad state; rewrite it to change the pad)\n", padcmd_path);
    }
    if (!padcmd_on) return;
    struct stat st;
    if (stat(padcmd_path, &st) != 0) return;
    long long m = (long long)st.st_mtim.tv_sec * 1000000000ll + st.st_mtim.tv_nsec;
    if (m == padcmd_mtime) return;   // the state is unchanged
    padcmd_mtime = m;
    // The file is the pad's state snapshot, whole and current: re-read it from the top on every change and make the pad match
    FILE *f = fopen(padcmd_path, "r");
    if (!f) return;
    unsigned btn = 0; int ax[4] = {0};
    char line[128];
    while (fgets(line, sizeof line, f)) {
        char cmd[16] = {0}; int a = 0, v = 0;
        if (sscanf(line, "%15s %d %d", cmd, &a, &v) < 1) continue;
        if (!strcmp(cmd, "key")) {
            unsigned bit = padcmd_bit(a);
            if (bit) { if (v) btn |= bit; else btn &= ~bit; }   // the file replays press(1)/release(0): a 0 must CLEAR the bit
        } else if (!strcmp(cmd, "axis")) {
            if (a >= 0 && a < 4) ax[a] = v;
        }
    }
    fclose(f);
    padcmd_btn = btn;
    memcpy(padcmd_ax, ax, sizeof ax);
    if (padcmd_btn != padcmd_logged || memcmp(padcmd_ax, ax, sizeof ax) != 0) {
        padcmd_logged = padcmd_btn;
        fprintf(stderr, "[front] pad state: buttons %#x sticks %d %d %d %d\n", padcmd_btn, ax[0], -ax[1], ax[2], -ax[3]);
    }
    uint64_t mb = padcmd_btn;
    if ((mb & (DM_BTN_RS | DM_BTN_ZL)) == (DM_BTN_RS | DM_BTN_ZL) && (g_padcmd_prev & (DM_BTN_RS | DM_BTN_ZL)) != (DM_BTN_RS | DM_BTN_ZL)) {
        g_padcmd_prev = mb; if (atomic_load(&g_menu)) menu_close(); else menu_open(-1); return;   // R3 + L2 opens the menu (the pair's edge: it fires once per press)
    }
    uint64_t presses = mb & ~g_padcmd_prev;
    g_padcmd_prev = mb;
    if (atomic_load(&g_menu)) {   // the menu consumes the file's presses; the game's pad stays empty while it is open
        for (; presses; presses &= presses - 1) menu_key(presses & -presses);
        dm_pad_set_player(0, 0, 0, 0, 0, 0); dm_pad_players(1);
        return;
    }
    dm_pad_set_player(0, padcmd_btn, padcmd_ax[0], -padcmd_ax[1], padcmd_ax[2], -padcmd_ax[3]); dm_pad_players(1);
}

// DM_PAD_RELAY=1: player 0 is driven by the pad state the container's pad_relay helper writes (devtools/pad_relay.c). SDL3 with a
// Wayland window loses gamepad button events in this environment (the events stop right after init; a GAMEPAD-only SDL context
// receives every one), so the relay keeps such a context and writes the combined state; the front reads it here each frame.
static int pad_relay_on = -1; static char pad_relay_path[512]; static long long pad_relay_mtime; static int pad_relay_missing;
static void pad_relay_tick(void) {
    if (pad_relay_on < 0) {
        const char *e = getenv("DM_PAD_RELAY");
        pad_relay_on = e && *e ? 1 : 0;
        const char *ps = getenv("DM_PAD_STATE");
        snprintf(pad_relay_path, sizeof pad_relay_path, "%s", ps && *ps ? ps : "/opt/nx2a-data/dev/pad.state");
    }
    if (!pad_relay_on) return;
    struct stat st;
    if (stat(pad_relay_path, &st) != 0) { if (++pad_relay_missing == 60) fprintf(stderr, "[front] pad relay state %s is not there yet\n", pad_relay_path); return; }
    if ((long long)st.st_mtim.tv_sec * 1000000000ll + st.st_mtim.tv_nsec == pad_relay_mtime) return;   // the relay rewrites it at 10 Hz: read on change only (ns mtime: second granularity would swallow nine of ten writes)
    pad_relay_mtime = (long long)st.st_mtim.tv_sec * 1000000000ll + st.st_mtim.tv_nsec;
    FILE *f = fopen(pad_relay_path, "r");
    if (!f) return;
    unsigned mask = 0; int lx = 0, ly = 0, rx = 0, ry = 0;
    int ok = fscanf(f, "buttons=%x lx=%d ly=%d rx=%d ry=%d", &mask, &lx, &ly, &rx, &ry) == 5;
    fclose(f);
    if (!ok) return;
    uint64_t b = 0;
    if (mask & 1u) b |= DM_BTN_A;      if (mask & 2u) b |= DM_BTN_B;
    if (mask & 4u) b |= DM_BTN_X;      if (mask & 8u) b |= DM_BTN_Y;
    if (mask & 16u) b |= DM_BTN_L;     if (mask & 32u) b |= DM_BTN_R;
    if (mask & 64u) b |= DM_BTN_PLUS;  if (mask & 128u) b |= DM_BTN_MINUS;
    if (mask & 4096u) b |= DM_BTN_ZL;  if (mask & 8192u) b |= DM_BTN_ZR;
    if (mask & 256u) b |= DM_BTN_LS;   if (mask & 512u) b |= DM_BTN_RS;   // the thumbs (pad_relay.c): R3 with L2 opens the menu
    if ((b & (DM_BTN_RS | DM_BTN_ZL)) == (DM_BTN_RS | DM_BTN_ZL) && (g_relay_prev & (DM_BTN_RS | DM_BTN_ZL)) != (DM_BTN_RS | DM_BTN_ZL)) {
        g_relay_prev = b; if (atomic_load(&g_menu)) menu_close(); else menu_open(-1); return;   // the pair's edge: once per press
    }
    uint64_t presses = b & ~g_relay_prev;
    g_relay_prev = b;
    if (atomic_load(&g_menu)) {   // the menu takes the relay's presses; the game's pad stays empty
        for (; presses; presses &= presses - 1) menu_key(presses & -presses);
        dm_pad_set_player(0, 0, 0, 0, 0, 0); dm_pad_players(1);
        return;
    }
    dm_pad_set_player(0, b, lx, -ly, rx, -ry);   // the relay's Y is SDL's (up negative); the host reads a positive y as up
    dm_pad_players(1);
}

// ---- the pause menu's glue: the overlay menu (overlay_layout.h's rows, gfx_vk_present.c's ov_panel)
// driven by this front's events. The menu's open state lives here; the hold (clock, audio, movies) and
// the quit run from here, on this thread — the same lifecycle the window's close takes. The settings
// ride in the pack's settings.txt through menu/dm_menu.c, the app's KEY=VALUE format.
int dm_menu_scroll_position(void) { return atomic_load(&g_menu_scroll); }
static _Atomic int g_menu_exit_armed;   // Exit game asked once (the bottom row's left half): the draw shows "Exit game?" and the next press on it ends the game
int dm_menu_exit_armed(void) { return atomic_load(&g_menu_exit_armed); }
int dm_menu_state(void) {   // the panel's cache key (gfx_vk_present.c): the settings and the selection, packed (overlay_layout.h's bit doc)
    if (!atomic_load(&g_menu)) return -1;
    return ov_menu_pack_focus(atomic_load(&g_menu_hi)) | (atomic_load(&g_menu_tab) & 1) << 8 | (atomic_load(&g_menu_tab) >> 1 & 1) << 19 |
           ((atomic_load(&g_menu_tab) >> 2 & 1) << OVM_TAB_BIT2) |   // the tab's third bit: five tabs, or the panel's cache key misses a tab switch
           (atomic_load(&g_fps_ver) & 3) << 29 | dm_menu_setting_get("fps", 0) << 3 | (dm_opmode() != 0) << 2 | dm_menu_setting_get("sr", 0) << 23 |
           (dm_menu_setting_get("sharpness", 0) / 25) << 13 | atomic_load(&g_menu_exit_armed) << 27 |
           dm_menu_setting_get("stretch", 0) << 25 |   // bit 24 is the tab's third bit (OVM_TAB_BIT2, decoded by gfx_vk_present.c)
           (atomic_load(&g_set_rumble) ? 1 : 0) << 1 | (atomic_load(&g_set_labels) & 1) << 28;   // the Gamepad tab's rows (the draw reads the state)
}
int dm_overlay_fps(void) { return dm_menu_setting_get("fps", 0); }   // the counter's switch: the menu's persisted setting (read through the cache)
int dm_overlay_sr(void) { return dm_menu_setting_get("sr", 0); }   // super resolution: the present pass upscales with SGSR 1.0 when the picture grows
int dm_overlay_stretch(void) { return dm_menu_setting_get("stretch", 0); }   // fill screen: the present stretches the picture over the whole window, aspect ignored
int dm_overlay_sharp(void) {   // its Sharpness, percent; the runtime value is a multiple of 25, as the app's
    int v = dm_menu_setting_get("sharpness", 0);
    return (v + 12) / 25 * 25;
}
// the counter's options, packed in the FPSO_* encoding (dm_fps_opts.h) the backend unpacks: the five
// persisted settings, each read through the cache. SOC/BAT stay in fps_rows' default but the backend
// draws neither on Linux (no temperature source), so only FPS / driver / graph show.
int dm_fps_opts(void) {
    return fpso_pack(dm_menu_setting_get("fps_rows", FPSO_ROWS_DEFAULT),
                     dm_menu_setting_get("fps_pos", FPSO_TL),
                     dm_menu_setting_get("fps_colour", FPSO_WHITE),
                     dm_menu_setting_get("fps_outline", FPSO_BOX),
                     dm_menu_setting_get("fps_size", FPSO_NORMAL));
}
// The counter's SOC / BAT rows (gfx_vk_present.c ov_fps): the hottest of the kernel's cpu/gpu thermal
// zones and the battery's temperature, whole degrees C, -1000 when not known (a desktop draws neither
// row). Re-read at most every 2 s — the counter asks on every frame it is drawn, and the present thread
// is the only caller, so the cache needs no lock.
void dm_counter_temps(int *soc, int *bat) {
    static int64_t last; static int s_soc = -1000, s_bat = -1000;
    int64_t now = (int64_t)(now_ns() / 1000000000ull);
    if (now - last >= 2) {
        last = now; s_soc = s_bat = -1000;
        for (int i = 0; i < 200; i++) {   // the chip's zones, picked as the Android front's temp_watch picks them
            char p[96], t[48] = {0}; snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/type", i);
            FILE *f = fopen(p, "r"); if (!f) { if (errno == ENOENT) break; continue; }
            if (!fgets(t, sizeof t, f)) t[0] = 0; fclose(f);
            if (strncmp(t, "cpu", 3) && strncmp(t, "gpu", 3)) continue;
            if (strstr(t, "trip")) continue;   // a trip point's limit, not a sensor
            snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/mode", i); f = fopen(p, "r");
            if (f) { char m[16] = {0}; if (!fgets(m, sizeof m, f)) m[0] = 0; fclose(f); if (!strncmp(m, "disabled", 8)) continue; }   // a zone the kernel does not poll
            snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/temp", i); f = fopen(p, "r"); if (!f) continue;
            long v; if (fscanf(f, "%ld", &v) == 1 && (int)(v / 1000) > s_soc) s_soc = (int)(v / 1000);   // millidegrees
            fclose(f);
        }
        DIR *d = opendir("/sys/class/power_supply");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (e->d_name[0] == '.') continue;
                char p[160], t[32] = {0};
                snprintf(p, sizeof p, "/sys/class/power_supply/%s/type", e->d_name);
                FILE *f = fopen(p, "r"); if (!f) continue;
                if (!fgets(t, sizeof t, f)) t[0] = 0; fclose(f);
                if (strncmp(t, "Battery", 7)) continue;
                snprintf(p, sizeof p, "/sys/class/power_supply/%s/temp", e->d_name);
                f = fopen(p, "r"); if (!f) continue;
                long v; if (fscanf(f, "%ld", &v) == 1) s_bat = (int)(v / 10);   // tenths of a degree (the power_supply ABI)
                fclose(f); break;
            }
            closedir(d);
        }
    }
    *soc = s_soc; *bat = s_bat;
}

static void menu_tab(int t) { t = (t % OVM_TABS + OVM_TABS) % OVM_TABS; if (atomic_exchange(&g_menu_tab, t) != t) atomic_store(&g_menu_scroll, 0); dm_overlay_redraw(); }
static void menu_sharp(int v) {   // the Sharpness slider: whole 25 percent steps, drawn at once
    v = v < 0 ? 0 : v > 100 ? 100 : (v + 12) / 25 * 25;
    if (dm_menu_setting_get("sharpness", 0) != v) { dm_menu_setting_set("sharpness", v); dm_overlay_redraw(); }
}
static int fps_opt_press(int item) {   // a menu item of the Counter or Style tab: 1 when it changed an option
    int o = dm_fps_opts(), n = fpso_step(o, item);
    if (n == o) return 0;
    dm_menu_setting_set("fps_rows", fpso_rows(n)); dm_menu_setting_set("fps_pos", fpso_pos(n));
    dm_menu_setting_set("fps_colour", fpso_colour(n)); dm_menu_setting_set("fps_outline", fpso_outline(n));
    dm_menu_setting_set("fps_size", fpso_size(n));
    atomic_fetch_add(&g_fps_ver, 1); return 1;
}
static void menu_do(int item) {
    if (item != OVM_EXIT) atomic_store(&g_menu_exit_armed, 0);   // any other row's press takes an armed Exit game back to plain
    if (item == OVM_FPS) dm_menu_setting_set("fps", !dm_menu_setting_get("fps", 0));
    else if (item == OVM_MODE) {   // handheld (performance) or docked (resolution): live when the game listens, else the next launch (the store's docked=, applied at start-up)
        int m = !dm_opmode(); dm_set_opmode(m); dm_menu_setting_set("docked", m);
    }
    else if (item == OVM_SR) dm_menu_setting_set("sr", !dm_menu_setting_get("sr", 0));
    else if (item == OVM_STRETCH) dm_menu_setting_set("stretch", !dm_menu_setting_get("stretch", 0));
    else if (item == OVM_SHARP) return;   // (the slider is dragged, or stepped with left and right)
    else if (fps_opt_press(item)) {}   // the counter's rows, corner, colour, outline and size (the store saves)
    else if (item == OVM_OC) {   // the GPU's turbo clock, off -> on (DM_GPU_TURBO, live)
        int on = !dm_menu_setting_get("gpu_turbo", 0);
        dm_menu_setting_set("gpu_turbo", on);
        if (on) setenv("DM_GPU_TURBO", "1", 1); else unsetenv("DM_GPU_TURBO");
        atomic_fetch_add(&g_fps_ver, 1);
    }
    else if (item == OVM_RUMBLE) {   // the game's rumble to the controller's motors, off -> on
        int on = !dm_menu_setting_get("rumble", 1);
        dm_menu_setting_set("rumble", on); atomic_store(&g_set_rumble, on);
    }
    else if (item == OVM_PAD) {   // a controller's face buttons by their label or their position (the pause menu follows it too)
        int l = !pad_labels();
        dm_menu_setting_set("pad_labels", l); atomic_store(&g_set_labels, l);
    }
    else if (item == OVM_TAB) { menu_tab(atomic_load(&g_menu_tab) + 1); return; }
    else if (item == OVM_EXIT) {   // two presses: the first arms ("Exit game?"), the second ends the game — dm_menu_quit, the way the window's close ends it (the launcher's window comes back)
        if (atomic_exchange(&g_menu_exit_armed, 1)) dm_menu_quit();
        dm_overlay_redraw(); return;
    }
    if (item == OVM_RESUME) menu_close(); else dm_overlay_redraw();
}
static void menu_key(uint64_t bit) {   // a controller key pressed while the menu is open: up and down go through the rows, left and right change the tab or the slider
    atomic_store(&g_menu_exit_armed, 0);   // any key takes an armed Exit game back to plain (up/down/L/R never reach menu_do)
    int hi = atomic_load(&g_menu_hi), tab = atomic_load(&g_menu_tab), item = hi >= 0 ? ov_menu_item(tab, hi) : -1;
    if (bit == DM_BTN_UP || bit == DM_BTN_DOWN) {
        for (int k = 0; k < OVM_ROWS; k++) { hi = hi < 0 ? (bit == DM_BTN_UP ? OVM_ROWS - 1 : 1) : (hi + (bit == DM_BTN_UP ? OVM_ROWS - 1 : 1)) % OVM_ROWS; if (ov_menu_item(tab, hi) >= 0) break; }
        atomic_store(&g_menu_hi, hi); atomic_store(&g_menu_scroll, (int)lroundf(ov_menu_scroll_reveal(tab, ov_menu_scroll_rows(atomic_load(&g_menu_scroll)), hi) * OVM_SCROLL_UNITS)); dm_overlay_redraw();
    } else if ((bit == DM_BTN_LEFT || bit == DM_BTN_RIGHT) && item == OVM_SHARP) { menu_sharp(dm_menu_setting_get("sharpness", 0) + (bit == DM_BTN_LEFT ? -25 : 25)); }
    else if ((bit == DM_BTN_LEFT || bit == DM_BTN_RIGHT) && item == OVM_TAB) menu_tab(tab + (bit == DM_BTN_LEFT ? -1 : 1));
    else if (bit == DM_BTN_L || bit == DM_BTN_ZL || bit == DM_BTN_R || bit == DM_BTN_ZR) {
        menu_tab(tab + (bit == DM_BTN_L || bit == DM_BTN_ZL ? -1 : 1));
        int next = atomic_load(&g_menu_tab);
        if (hi > 0 && ov_menu_item(next, hi) < 0) atomic_store(&g_menu_hi, OVM_ROWS - 1);   // (the other tab has fewer rows)
        else atomic_store(&g_menu_scroll, (int)lroundf(ov_menu_scroll_reveal(next, 0, hi) * OVM_SCROLL_UNITS));
    }
    else if (bit == DM_BTN_A) menu_do(hi < 0 ? OVM_RESUME : item);
    else if (bit == DM_BTN_B || bit == DM_BTN_PLUS) menu_close();
}
// The game's touch screen (front.h dm_touch_set): SDL finger events while the pause menu is closed,
// normalized to the picture inside the window (dm_picture_rect, gfx_vk_present.c) as front_android.c
// does. Each finger takes the lowest free slot 0..15, unchanged until it lifts. A real mouse pointer
// while the menu is closed is an independent input and uses one synthetic finger id in the same table;
// touch itself comes only from the system's SDL finger events (a system without touch delivers none).
static struct { SDL_FingerID id; int used; float x, y; } g_finger[16];
__attribute__((weak)) void dm_picture_rect(float r[4]);   // gfx_vk_present.c
static void touch_clear(void) {
    memset(g_finger, 0, sizeof g_finger);
    dm_touch_set(NULL, 0);
}
static void touch_publish(void) {
    dm_touch t[16]; int n = 0;
    float pic[4] = {0, 0, 1, 1}; if (dm_picture_rect) dm_picture_rect(pic); if (pic[2] <= 0 || pic[3] <= 0) pic[2] = pic[3] = 1;
    for (int i = 0; i < 16; i++) if (g_finger[i].used) {
        t[n].id = (uint32_t)i;
        t[n].x = (g_finger[i].x - pic[0]) / pic[2];
        t[n].y = (g_finger[i].y - pic[1]) / pic[3];
        n++;
    }
    dm_touch_set(t, n);
}
static int touch_slot(SDL_FingerID id) {
    for (int i = 0; i < 16; i++) if (g_finger[i].used && g_finger[i].id == id) return i;
    return -1;
}
static void game_touch(Uint32 type, SDL_FingerID id, float x, float y) {
    int i = touch_slot(id);
    if (type == SDL_EVENT_FINGER_DOWN) {
        if (i < 0) for (i = 0; i < 16 && g_finger[i].used; i++) {}
        if (i >= 16) return;
        g_finger[i].id = id; g_finger[i].used = 1; g_finger[i].x = x; g_finger[i].y = y;
        touch_publish();
    } else if (type == SDL_EVENT_FINGER_MOTION) {
        if (i < 0) return;
        g_finger[i].x = x; g_finger[i].y = y; touch_publish();
    } else if (i >= 0) {   // FINGER_UP / FINGER_CANCELED
        g_finger[i].used = 0; touch_publish();
    }
}
#define MOUSE_FINGER_ID ((SDL_FingerID)0xFFFFFFFFFFFFFFFFull)
static int g_mouse_touch_note;
enum { AMOTION_EVENT_ACTION_DOWN, AMOTION_EVENT_ACTION_UP, AMOTION_EVENT_ACTION_MOVE, AMOTION_EVENT_ACTION_CANCEL };   // Android's values (front_android.c's menu_touch uses them)
// X11 touch mode: gamescope's TouchClickMode is read from the STEAM_TOUCH_CLICK_MODE root property.
// The front asks for passthrough (4) once at startup; Steam Input also writes this property per app
// (Steam UI 769 -> 4, the game app -> 1), so the watcher below restores 4 when the game is focused
// and the property is changed away from passthrough. If the way the touch click mode is configured
// or modified changes (a different property, a gamescope convar, or Steam stops writing it), update
// this watcher and x11_touch_passthrough() together.
static int g_x11_touch;   // X11: the gamescope root property was set to passthrough, so SDL finger events deliver the touch screen
static void *g_x11_lib, *g_x11_dpy; static unsigned long g_x11_root, g_x11_atom;
static int (*g_x11_change_prop)(void*, unsigned long, unsigned long, unsigned long, int, int, const unsigned char*, int);
static int (*g_x11_sync)(void*, int);
static unsigned long (*g_x11_root_of)(void*);
static unsigned long (*g_x11_intern)(void*, const char*, int);
static void *(*g_x11_open_display)(const char*);
static const char *(*g_x11_display_string)(void*);
static int (*g_x11_select_input)(void*, unsigned long, long);
static int (*g_x11_pending)(void*);
static int (*g_x11_next_event)(void*, void*);
static int (*g_x11_get_prop)(void*, unsigned long, unsigned long, long, long, int, unsigned long, unsigned long*, int*, unsigned long*, unsigned long*, unsigned char**);
static int (*g_x11_free_prop)(void*);
static struct { void *dpy; unsigned long root, atom; } g_x11_watch[2];
static int g_x11_watch_n, g_x11_watch_touch, g_x11_watch_pending;
static uint64_t g_x11_watch_ns;   // the property watcher polls at most every 100 ms
static void x11_set_click_mode(void *dpy, unsigned long root, unsigned long atom) {
    unsigned long v = 4;   // gamescope TouchClickModes::Passthrough: send wl_touch, no touch-to-pointer emulation
    g_x11_change_prop(dpy, root, atom, 6 /* XA_CARDINAL */, 32, 0, (const unsigned char *)&v, 1);
    g_x11_sync(dpy, 0);
}
static int x11_touch_passthrough(void) {
    if (!g_x11_dpy) {
        if (strcmp(SDL_GetCurrentVideoDriver(), "x11") != 0) return 0;
        const char *desk = getenv("XDG_CURRENT_DESKTOP");
        if (!getenv("GAMESCOPE_WAYLAND_DISPLAY") && (!desk || strcmp(desk, "gamescope") != 0)) return 0;   // plain desktop X11: no gamescope touch mode
        SDL_PropertiesID props = SDL_GetWindowProperties(g_win);
        void *dpy = props ? SDL_GetPointerProperty(props, "SDL.window.x11.display", NULL) : NULL;
        if (!dpy) return 0;
        void *h = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
        if (!h) return 0;
        g_x11_lib = h;
        g_x11_root_of = (void*)dlsym(h, "XDefaultRootWindow");
        g_x11_intern = (void*)dlsym(h, "XInternAtom");
        g_x11_change_prop = (void*)dlsym(h, "XChangeProperty");
        g_x11_sync = (void*)dlsym(h, "XSync");
        if (!g_x11_root_of || !g_x11_intern || !g_x11_change_prop || !g_x11_sync) return 0;
        unsigned long atom = g_x11_intern(dpy, "STEAM_TOUCH_CLICK_MODE", 1);
        if (!atom) return 0;
        g_x11_dpy = dpy; g_x11_root = g_x11_root_of(dpy); g_x11_atom = atom;
    }
    x11_set_click_mode(g_x11_dpy, g_x11_root, g_x11_atom);
    if (!g_x11_touch) { g_x11_touch = 1; fprintf(stderr, "[front] touch: STEAM_TOUCH_CLICK_MODE -> 4 (passthrough)\n"); }
    return 1;
}
static void x11_watch_add(const char *name) {
    if (!g_x11_open_display || g_x11_watch_n >= 2) return;
    void *dpy = g_x11_open_display(name);
    if (!dpy) return;
    unsigned long root = g_x11_root_of(dpy);
    unsigned long atom = g_x11_intern(dpy, "STEAM_TOUCH_CLICK_MODE", 1);
    if (!atom) return;
    g_x11_select_input(dpy, root, 1L << 22 /* PropertyChangeMask */);
    g_x11_sync(dpy, 0);
    g_x11_watch[g_x11_watch_n].dpy = dpy; g_x11_watch[g_x11_watch_n].root = root; g_x11_watch[g_x11_watch_n].atom = atom;
    g_x11_watch_n++;
}
static void x11_watch_init(void) {
    if (!g_x11_touch || g_x11_watch_touch || !g_x11_lib) return;
    g_x11_open_display = (void*)dlsym(g_x11_lib, "XOpenDisplay");
    g_x11_display_string = (void*)dlsym(g_x11_lib, "XDisplayString");
    g_x11_select_input = (void*)dlsym(g_x11_lib, "XSelectInput");
    g_x11_pending = (void*)dlsym(g_x11_lib, "XPending");
    g_x11_next_event = (void*)dlsym(g_x11_lib, "XNextEvent");
    g_x11_get_prop = (void*)dlsym(g_x11_lib, "XGetWindowProperty");
    g_x11_free_prop = (void*)dlsym(g_x11_lib, "XFree");
    if (!g_x11_open_display || !g_x11_display_string || !g_x11_select_input || !g_x11_pending || !g_x11_next_event || !g_x11_get_prop || !g_x11_free_prop) return;
    int nt = 0; SDL_TouchID *devs = SDL_GetTouchDevices(&nt); if (devs) SDL_free(devs);
    if (nt <= 0) return;   // no touch device: nothing to keep on the touch path
    g_x11_watch_touch = 1;
    x11_watch_add(":0");   // Steam's Xwayland root, where Steam Input writes the property
    const char *own = g_x11_dpy ? g_x11_display_string(g_x11_dpy) : NULL;
    if (own && strcmp(own, ":0") != 0) x11_watch_add(own);
    if (g_x11_watch_n) fprintf(stderr, "[front] touch: watching STEAM_TOUCH_CLICK_MODE (%d touch device%s)\n", nt, nt == 1 ? "" : "s");
}
static void x11_watch_poll(void) {
    if (!g_x11_watch_touch || !g_x11_touch) return;
    struct xprop_event { int type; unsigned long serial; int send_event; void *display; unsigned long window; unsigned long atom; unsigned long time; int state; };
    unsigned char evbuf[256] __attribute__((aligned(8)));
    for (int i = 0; i < g_x11_watch_n; i++) {
        void *dpy = g_x11_watch[i].dpy;
        while (g_x11_pending(dpy) > 0) {
            g_x11_next_event(dpy, evbuf);
            struct xprop_event pe; memcpy(&pe, evbuf, sizeof pe);
            if (pe.type != 28 /* PropertyNotify */ || pe.atom != g_x11_watch[i].atom) continue;
            g_x11_watch_pending |= 1 << i;   // apply one main-loop pass later, outside the event loop and coalesced
        }
    }
}
static void x11_watch_apply(void) {
    if (!g_x11_watch_touch || !g_x11_touch || !g_x11_watch_pending) return;
    int mask = g_x11_watch_pending; g_x11_watch_pending = 0;
    if (!(SDL_GetWindowFlags(g_win) & SDL_WINDOW_INPUT_FOCUS) || unseen()) return;
    for (int i = 0; i < g_x11_watch_n; i++) if (mask & (1 << i)) {
        void *dpy = g_x11_watch[i].dpy;
        unsigned long at = 0, n = 0, ba = 0; int af = 0; unsigned char *data = NULL;
        int r = g_x11_get_prop(dpy, g_x11_watch[i].root, g_x11_watch[i].atom, 0, 4, 0, 0, &at, &af, &n, &ba, &data);
        unsigned long v = 0; int have = 0;
        if (r == 0 && data) { if (n > 0) { memcpy(&v, data, sizeof v); have = 1; } g_x11_free_prop(data); }
        if (!have || v == 4) continue;   // our own write or Steam's Steam-UI write: nothing to do
        fprintf(stderr, "[front] touch: STEAM_TOUCH_CLICK_MODE changed to %lu while the game is focused; restoring 4 on that display\n", v);
        x11_set_click_mode(dpy, g_x11_watch[i].root, g_x11_watch[i].atom);   // same root: gamescope sees 1 then 4 in order
    }
}
static void mouse_touch(Uint32 type, SDL_MouseID which, float x, float y, int tw, int th) {
    if (which == SDL_TOUCH_MOUSEID || tw <= 0 || th <= 0) return;   // SDL's synthetic mouse from a finger: the finger event already feeds the game
    if (!g_mouse_touch_note) { g_mouse_touch_note = 1; fprintf(stderr, "[front] touch: pointer events feed the game's touch screen\n"); }
    game_touch(type, MOUSE_FINGER_ID, x / (float)tw, y / (float)th);
}
static void menu_open(int hi) {
    if (!g_guest_on || atomic_exchange(&g_menu, 1)) return;
    atomic_store(&g_menu_hi, hi); atomic_store(&g_menu_scroll, 0);
    g_kbd_btn = 0; k_up = k_down = k_left = k_right = 0; stick_recompute();
    dm_input_set(0, 0, 0, 0, 0);   // nothing stays pressed in the game
    touch_clear();   // nor on the game's touch screen while the menu is open
    for (int i = 0; i < DM_PLAYERS; i++) dm_pad_set_player(i, 0, 0, 0, 0, 0);
    dm_menu_hold(1); dm_haptics_suspend(4, 1);   // reason 4: the menu holds the game (as on Android)
    dm_overlay_redraw();
    fprintf(stderr, "[front] menu opened: the game is held (clock frozen, audio and movies suspended)\n");
}
static void menu_close(void) {
    if (!atomic_exchange(&g_menu, 0)) return;
    atomic_store(&g_menu_exit_armed, 0);   // an armed Exit game goes back to plain when the menu closes any other way (a touch outside, Esc, the shortcut)
    dm_menu_hold(0); dm_haptics_suspend(4, 0);
    dm_overlay_redraw();
    fprintf(stderr, "[front] menu closed: the game goes on\n");
}
// The touch and the mouse (the Droidspaces display's input reaches SDL): a press on a row does it when
// it lifts there; a tap outside the panel or on the menu button closes. The panel's geometry is
// overlay_layout.h's (the same the draw uses), so a hit and its paint agree.
static int g_menu_ptr = -1, g_menu_row = -2;
static float g_menu_down_y; static int g_menu_down_scroll, g_menu_scrolled, g_menu_can_scroll;
static int menu_button_at(float x, float y, float W, float H) {   // the menu button (☰) under (x, y), 1 if on it — the overlay's only control on this platform (no virtual gamepad)
    for (int i = 0; i < OV_N; i++) {
        const ov_ctl *c = &OV_CTLS[i]; if (c->kind != OV_MENU || ov_off(c)) continue;
        float b[4]; ov_box(c, W, H, b);
        if (ov_sdf(c, b, x - b[0], y - b[1]) < ov_reach(c, b, H)) return 1;
    }
    return 0;
}
static void menu_touch(int action, float x, float y, float W, float H) {
    float p[4], vr[4]; ov_menu_rect(W, H, p); ov_menu_rowrect(p, 0, vr);
    int tab = atomic_load(&g_menu_tab); float offset = ov_menu_scroll_rows(atomic_load(&g_menu_scroll));
    int row = menu_button_at(x, y, W, H) ? -3 : ov_menu_scroll_row_at(x, y, W, H, tab, offset);
    float slot = ov_menu_scroll_slot(tab, offset, row);
    int item = row >= 0 ? ov_menu_item(tab, row) : -1;
    if (action == AMOTION_EVENT_ACTION_DOWN) {
        {   // an armed Exit game goes back to plain on a press anywhere but its own half of the bottom row (a tab, a slider, a scroll, another row)
            int on_exit = 0;
            if (item == OVM_RESUME) { float rr[4]; ov_menu_scroll_rowrect(p, tab, offset, row, rr); on_exit = x < rr[0] + rr[2] / 2; }
            if (!on_exit) atomic_store(&g_menu_exit_armed, 0);
        }
        g_menu_ptr = 0; g_menu_row = row;
        g_menu_down_y = y; g_menu_down_scroll = atomic_load(&g_menu_scroll); g_menu_scrolled = 0;
        g_menu_can_scroll = row > 0 && row < OVM_ROWS - 1 && item != OVM_SHARP && ov_menu_scroll_limit(tab) > 0;
        if (item == OVM_TAB) menu_tab(ov_menu_tab_at(x, p));   // a tab opens as the finger touches it
        else if (item == OVM_SHARP) menu_sharp(ov_menu_track_pct(x, p, slot));
        if (row >= 0) { atomic_store(&g_menu_hi, item >= 0 ? row : -1); dm_overlay_redraw(); }
    } else if (action == AMOTION_EVENT_ACTION_MOVE && g_menu_ptr >= 0 && g_menu_row >= 0) {
        int down_item = ov_menu_item(tab, g_menu_row);
        float down_slot = ov_menu_scroll_slot(tab, offset, g_menu_row);
        if (down_item == OVM_SHARP) { menu_sharp(ov_menu_track_pct(x, p, down_slot)); return; }
        if (g_menu_can_scroll && (g_menu_scrolled || fabsf(y - g_menu_down_y) > vr[3] * 0.18f)) {
            if (!g_menu_scrolled) g_menu_down_y -= copysignf(vr[3] * 0.18f, g_menu_down_y - y);
            int value = ov_menu_scroll_drag(tab, g_menu_down_scroll, (g_menu_down_y - y) / vr[3]);
            g_menu_scrolled = 1; int hi = atomic_exchange(&g_menu_hi, -1), was = atomic_exchange(&g_menu_scroll, value);
            if (was != value || hi >= 0) dm_overlay_redraw();
            return;
        }
        int r = ov_menu_scroll_row_at(x, y, W, H, tab, offset), hi = r == g_menu_row && ov_menu_item(tab, r) >= 0 ? r : -1;
        if (atomic_exchange(&g_menu_hi, hi) != hi) dm_overlay_redraw();
    } else if (action == AMOTION_EVENT_ACTION_UP && g_menu_ptr >= 0) {
        int down = g_menu_row; g_menu_ptr = -1; atomic_store(&g_menu_hi, -1);
        if (g_menu_scrolled) { atomic_store(&g_menu_scroll, ov_menu_scroll_drag(tab, g_menu_down_scroll, (g_menu_down_y - y) / vr[3])); dm_overlay_redraw(); return; }
        if (down >= 0 && ov_menu_item(tab, down) == OVM_SHARP) { dm_overlay_redraw(); }
        else if (row == down && item == OVM_RESUME) {   // the bottom row: Exit game on its left half, Resume on its right — split at the same midline the draw centres its labels on
            float rr[4]; ov_menu_scroll_rowrect(p, tab, offset, row, rr);
            menu_do(x < rr[0] + rr[2] / 2 ? OVM_EXIT : OVM_RESUME);
        }
        else if (row == down && item >= 0 && item != OVM_TAB) menu_do(item);
        else if (row == down && (row == -2 || row == -3)) menu_close();
        else dm_overlay_redraw();
    } else if (action == AMOTION_EVENT_ACTION_CANCEL) { g_menu_ptr = -1; atomic_store(&g_menu_hi, -1); dm_overlay_redraw(); }
}

// The keyboard: F8 and Insert open and close (the edge only — SDL's autorepeat is dropped in the event
// loop); Esc closes; the game's own mapping becomes the menu's (arrows = the d-pad, J/Space/Enter = OK,
// K = back). While the menu is open every key is consumed here: nothing reaches the game.
static int menu_key_event(SDL_Keycode k, int down) {   // 1 = consumed
    if (down && (k == SDLK_F8 || k == SDLK_INSERT)) { if (atomic_load(&g_menu)) menu_close(); else menu_open(-1); return 1; }
    if (!atomic_load(&g_menu)) return 0;
    uint64_t bit = 0;
    switch (k) {
    case SDLK_UP: case SDLK_W: bit = DM_BTN_UP; break;
    case SDLK_DOWN: case SDLK_S: bit = DM_BTN_DOWN; break;
    case SDLK_LEFT: case SDLK_A: bit = DM_BTN_LEFT; break;
    case SDLK_RIGHT: case SDLK_D: bit = DM_BTN_RIGHT; break;
    case SDLK_J: case SDLK_SPACE: case SDLK_RETURN: case SDLK_KP_ENTER: bit = DM_BTN_A; break;
    case SDLK_K: case SDLK_LSHIFT: case SDLK_BACKSPACE: bit = DM_BTN_B; break;
    case SDLK_ESCAPE: if (down) menu_close(); return 1;
    default: return 1;   // the rest is swallowed while the menu is open
    }
    if (down) menu_key(bit);
    return 1;
}

// The gamepads, polled (not through the events: SDL3's Wayland gamepad events stop arriving in this
// environment, the same reason the pad relay exists). R3+L2 opens — on one device only: the combo's
// edge is tracked per controller (two pads pressing one button each must not make a shortcut). A
// newly pressed key acts once while the menu is open (edges only: holding never repeats it); the left
// stick past half travel is the d-pad. pad_publish keeps the game's own pad state at zero meanwhile.
static struct { uint32_t id; uint64_t prev; } g_combo[MAX_PADS];
static int combo_slot(uint32_t id) {
    for (int i = 0; i < MAX_PADS; i++) if (g_combo[i].id == id) return i;
    for (int i = 0; i < MAX_PADS; i++) if (!g_combo[i].id) { g_combo[i].id = id; return i; }
    return 0;
}
#define DM_STICK_BITS (1ull << 20 | 1ull << 21 | 1ull << 22 | 1ull << 23)   // the stick's digital directions, above the pad bits
#define COMBO_BITS (DM_BTN_RS | DM_BTN_ZL)

static void menu_pad_tick(void) {
    for (int i = 0; i < MAX_PADS; i++) {
        uint64_t m = 0;
        int32_t ax[4] = {0, 0, 0, 0};
        if (!pad_raw_state(i, &m, ax)) continue;   // the one state source (pad_raw_state)
        if (ax[1] < -DM_STICK_MAX / 2) m |= 1ull << 20;   // up (y is up-negative)
        if (ax[1] > DM_STICK_MAX / 2) m |= 1ull << 21;
        if (ax[0] < -DM_STICK_MAX / 2) m |= 1ull << 22;
        if (ax[0] > DM_STICK_MAX / 2) m |= 1ull << 23;
        int c = combo_slot(SDL_GetGamepadID(g_pad[i]));
        if ((m & COMBO_BITS) == COMBO_BITS && (g_combo[c].prev & COMBO_BITS) != COMBO_BITS) {
            g_combo[c].prev = m; if (atomic_load(&g_menu)) menu_close(); else menu_open(-1); continue;   // the pair's edge: once per press
        }
        uint64_t presses = m & ~g_combo[c].prev;
        g_combo[c].prev = m;
        if (!atomic_load(&g_menu)) continue;
        for (; presses; presses &= presses - 1) {
            uint64_t bit = presses & -presses;
            if (bit & DM_STICK_BITS) { int k = bit >> 20; menu_key(k == 1 ? DM_BTN_UP : k == 2 ? DM_BTN_DOWN : k == 4 ? DM_BTN_LEFT : DM_BTN_RIGHT); }
            else menu_key(bit);
        }
    }
}

// The mouse and the touch (the Droidspaces display's input reaches SDL — the finger ids are counted
// here: two or more distinct ids in a run means the chain carries true multi-touch, one id means the
// compositor folds it to a single pointer and the on-screen pad stays out of reach for now).
static uint32_t g_touch_seen[8]; static int g_touch_n;
static void touch_note(uint32_t id) {
    for (int i = 0; i < g_touch_n; i++) if (g_touch_seen[i] == id) return;
    if (g_touch_n < 8) g_touch_seen[g_touch_n++] = id;
    fprintf(stderr, "[front] touch: finger id %u (%d distinct this run)%s\n", id, g_touch_n, g_touch_n > 1 ? " — multi-touch reaches SDL" : "");
}

// ---- front.h 契约 --------------------------------------------------------------
static void *guest_trampoline(void *guest) { void (**fn)(void) = guest; (*fn)(); return NULL; }

ANativeWindow *dm_front_window(void) { return g_win; }
void *front_metal_layer(void) { return NULL; }   // Vulkan 线不用 Metal 层
int front_screen_max_fps(void) { return 60; }
void front_screen_match(int fps) { (void)fps; }
int front_text_input(const char *title, const char *sub, const char *guide,
                     const char *initial, int max_chars, char *out, int out_cap) {
    (void)title; (void)sub; (void)guide; (void)initial; (void)max_chars; (void)out; (void)out_cap;
    fprintf(stderr, "[front] text input requested (SDL dialog 未接): %s\n", title ? title : "");
    return -1;
}

void front_run(void (*guest)(void)) {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "[front] SDL_Init failed: %s — headless fallback\n", SDL_GetError());
        guest();
        return;
    }
    // The game runs fullscreen: one window over the whole output (Wayland fullscreen; the compositor sizes it). There is no resize and no
    // maximize in this product: the window is not made resizable, and the script below only ever minimizes it and waits for the compositor
    // to bring it back
    g_win = SDL_CreateWindow("nx2android", 1280, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_FULLSCREEN);
    if (!g_win) {
        fprintf(stderr, "[front] window failed: %s — headless fallback\n", SDL_GetError());
        guest();
        return;
    }
    // The loader SDL makes the surface with is the backend's too: its vkGetInstanceProcAddr is handed over (dm_front_vk_gipa), and the
    // instance extensions are the video driver's -- both read here, on the thread that owns the window
    if (!SDL_Vulkan_LoadLibrary(NULL)) fprintf(stderr, "[RED] [front] SDL_Vulkan_LoadLibrary failed: %s\n", SDL_GetError());
    else g_gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    g_sext = g_gipa ? SDL_Vulkan_GetInstanceExtensions(&g_nsext) : NULL;
    if (!g_sext) g_nsext = 0;
    int pw = 0, ph = 0; SDL_GetWindowSizeInPixels(g_win, &pw, &ph); atomic_store(&g_px, ((uint64_t)(uint32_t)pw << 32) | (uint32_t)ph);
    fprintf(stderr, "[front] window up (fullscreen, %s, %d x %d pixels, loader %s)\n", SDL_GetCurrentVideoDriver(), pw, ph,
            g_gipa ? "loaded through SDL" : "NOT LOADED");
    for (Uint32 i = 0; i < g_nsext; i++) fprintf(stderr, "[front]   instance extension %s\n", g_sext[i]);
    x11_touch_passthrough();   // X11: make gamescope deliver the touchscreen as touch events
    x11_watch_init();          // and keep Steam Input from leaving a focused game on pointer emulation
    if (dm_front_vk_window_thread) dm_front_vk_window_thread();   // this thread owns the window: said before the guest starts, whose present
                                                                  // thread -- and the surface handshake with it -- both come out of that
    // DM_VK_TESTCARD=<ms>: the present chain on its own -- no guest, the window shows the test card from this loop
    const char *tc = getenv("DM_VK_TESTCARD"); int tc_ms = tc ? atoi(tc) : 0;
    const char *scr = getenv("DM_VK_TESTCARD_SCRIPT"); int script = tc && scr && atoi(scr) > 0;
    if (tc && (!vk_testcard_step || tc_ms <= 0)) { fprintf(stderr, "[RED] [front] DM_VK_TESTCARD wants this build's Vulkan backend and a frame period in ms\n"); tc = NULL; }
    uint64_t t0 = now_ns();
    // DM_VK_TESTCARD_SCRIPT=1 (with the card): the window is put through what a player does with it, each step once the one before has settled --
    // minimized at 6 s; brought back by the compositor, which only the compositor can do (its task bar's entry, tapped from outside this
    // process), and waited for here; then 3 s on made 800x500, 4 s on maximized, 4 s on taken off maximized. The log names each step
    enum { SC_MINIMIZE, SC_WAIT_RESTORE, SC_DONE } sc = script ? SC_MINIMIZE : SC_DONE;
    uint64_t sc_since = t0;

    pthread_t th;
    // the persisted operation mode (the menu's Handheld/Docked): dm_opmode reads DM_OPMODE once, at the
    // host's first query, so it must be set before the guest thread starts. Unset (-1) leaves the profile's.
    { int d = dm_menu_setting_get("docked", -1); if (d >= 0) setenv("DM_OPMODE", d ? "1" : "0", 1); }
    { int d = dm_menu_setting_get("fps_target", -1);   // the menu's frame-rate limit: the store's over the launcher's env; unset, the env's value seeds the row
      if (d >= 0) { if (d) setenv("DM_FPS_TARGET", d == 60 ? "60" : "30", 1); else unsetenv("DM_FPS_TARGET"); }
      else { const char *e = getenv("DM_FPS_TARGET"); int v = e ? atoi(e) : 0; if (v == 60 || v == 30) dm_menu_setting_set("fps_target", v); } }
    { int d = dm_menu_setting_get("gpu_turbo", -1);   // the menu's GPU turbo, the same way
      if (d >= 0) { if (d) setenv("DM_GPU_TURBO", "1", 1); else unsetenv("DM_GPU_TURBO"); }
      else { const char *e = getenv("DM_GPU_TURBO"); if (e && strcmp(e, "0") != 0) dm_menu_setting_set("gpu_turbo", 1); } }
    atomic_store(&g_set_rumble, dm_menu_setting_get("rumble", 1));   // the Gamepad tab's switches (defaults: rumble on, face buttons by position)
    atomic_store(&g_set_labels, dm_menu_setting_get("pad_labels", 0));
    rumble_start();   // the game's rumble to the controller's motors (hle_haptics)
    if (!tc && pthread_create(&th, NULL, guest_trampoline, &guest)) {
        fprintf(stderr, "[front] guest thread failed — headless fallback\n");
        guest();
        SDL_DestroyWindow(g_win); SDL_Quit();
        return;
    }
    g_guest_on = !tc;   // the menu can hold a running game only (the test card runs without one)
    if (tc) fprintf(stderr, "[front] test card: a frame every %d ms, no guest%s\n", tc_ms,
                    script ? "; the window scripted: minimized at 6 s, brought back by the compositor, waited for" : "");

    for (;;) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            switch (ev.type) {
            case SDL_EVENT_QUIT: g_quit = 1; break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED: g_quit = 1; break;   // the title bar's close button
            case SDL_EVENT_WINDOW_SHOWN: case SDL_EVENT_WINDOW_HIDDEN: case SDL_EVENT_WINDOW_EXPOSED: case SDL_EVENT_WINDOW_MINIMIZED: case SDL_EVENT_WINDOW_MAXIMIZED:
            case SDL_EVENT_WINDOW_RESTORED: case SDL_EVENT_WINDOW_OCCLUDED: case SDL_EVENT_WINDOW_FOCUS_GAINED: case SDL_EVENT_WINDOW_FOCUS_LOST: case SDL_EVENT_WINDOW_RESIZED:
                // a resize floods while the window is dragged: one line in 200 ms is enough then
                if (ev.window.type != SDL_EVENT_WINDOW_RESIZED || now_ns() - g_resized_logged > 200000000ull) {
                    if (ev.window.type == SDL_EVENT_WINDOW_RESIZED) g_resized_logged = now_ns();
                    fprintf(stderr, "[front] window %s: %d x %d%s\n", wev(ev.window.type), (int)ev.window.data1, (int)ev.window.data2, unseen() ? " (not seen)" : "");
                }
                if (ev.window.type == SDL_EVENT_WINDOW_FOCUS_LOST || ev.window.type == SDL_EVENT_WINDOW_HIDDEN || ev.window.type == SDL_EVENT_WINDOW_MINIMIZED || ev.window.type == SDL_EVENT_WINDOW_OCCLUDED) touch_clear();
                break;
            case SDL_EVENT_KEY_DOWN: if (ev.key.repeat) break; if (menu_key_event(ev.key.key, 1)) break;   // the menu (or its opening shortcut) takes it
                fprintf(stderr, "[front] key down %d\n", (int)ev.key.key); key_apply(ev.key.key, 1); break;
            case SDL_EVENT_KEY_UP: if (ev.key.repeat) break; if (menu_key_event(ev.key.key, 0)) break;   // a release while the menu is open: the game never saw the press
                key_apply(ev.key.key, 0); break;
            case SDL_EVENT_MOUSE_MOTION: {
                int tw = 0, th = 0; SDL_GetWindowSize(g_win, &tw, &th);
                if (atomic_load(&g_menu)) menu_touch(AMOTION_EVENT_ACTION_MOVE, ev.motion.x, ev.motion.y, (float)tw, (float)th);
                else if (ev.motion.state & SDL_BUTTON_LMASK) mouse_touch(SDL_EVENT_FINGER_MOTION, ev.motion.which, ev.motion.x, ev.motion.y, tw, th);
                else if (touch_slot(MOUSE_FINGER_ID) >= 0) mouse_touch(SDL_EVENT_FINGER_UP, ev.motion.which, ev.motion.x, ev.motion.y, tw, th);
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
                int tw = 0, th = 0; SDL_GetWindowSize(g_win, &tw, &th);
                if (atomic_load(&g_menu)) menu_touch(ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? AMOTION_EVENT_ACTION_DOWN : AMOTION_EVENT_ACTION_UP, ev.button.x, ev.button.y, (float)tw, (float)th);
                else if (ev.button.button == SDL_BUTTON_LEFT) mouse_touch(ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? SDL_EVENT_FINGER_DOWN : SDL_EVENT_FINGER_UP, ev.button.which, ev.button.x, ev.button.y, tw, th);
                break;
            }
            case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_MOTION: case SDL_EVENT_FINGER_UP: case SDL_EVENT_FINGER_CANCELED: {
                touch_note((uint32_t)ev.tfinger.fingerID);
                if (atomic_load(&g_menu)) {
                    int tw = 0, th = 0; SDL_GetWindowSize(g_win, &tw, &th);
                    float x = ev.tfinger.x * tw, y = ev.tfinger.y * th;   // the finger's coordinates are normalized
                    int action = ev.type == SDL_EVENT_FINGER_DOWN ? AMOTION_EVENT_ACTION_DOWN : ev.type == SDL_EVENT_FINGER_UP ? AMOTION_EVENT_ACTION_UP : ev.type == SDL_EVENT_FINGER_CANCELED ? AMOTION_EVENT_ACTION_CANCEL : AMOTION_EVENT_ACTION_MOVE;
                    menu_touch(action, x, y, (float)tw, (float)th);
                } else game_touch(ev.type, ev.tfinger.fingerID, ev.tfinger.x, ev.tfinger.y);
                break;
            }
            case SDL_EVENT_GAMEPAD_ADDED: {
                for (int i = 0; i < MAX_PADS; i++) if (!g_pad[i]) {
                    g_pad[i] = SDL_OpenGamepad(ev.gdevice.which);
                    g_pad_player[i] = i;
                    if (g_pad[i]) { g_pad_mask |= 1u << i; pad_publish(i); dm_haptics_route(g_pad_player[i], 1);   // the game's rumble has somewhere to go
                        fprintf(stderr, "[front] gamepad %d: %s\n", ev.gdevice.which, SDL_GetGamepadName(g_pad[i])); }
                    break;
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_REMOVED: {
                for (int i = 0; i < MAX_PADS; i++) if (g_pad[i] && SDL_GetGamepadID(g_pad[i]) == ev.gdevice.which) {
                    dm_haptics_route(g_pad_player[i], 0);   // the game hears it at once (its rumble requests stop early)
                    SDL_CloseGamepad(g_pad[i]); g_pad[i] = NULL;
                    g_pad_mask &= ~(1u << i); pad_publish(i);
                    break;
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN: fprintf(stderr, "[front] pad button %d down\n", (int)ev.gbutton.button); pad_publish_pub();
            case SDL_EVENT_GAMEPAD_BUTTON_UP: fprintf(stderr, "[front] pad button %d up\n", (int)ev.gbutton.button); pad_publish_pub();
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
                for (int i = 0; i < MAX_PADS; i++) if (g_pad[i] && SDL_GetGamepadID(g_pad[i]) == ev.gdevice.which) { pad_publish(i); break; }
                break;
            }
            default: break;
            }
            if (g_quit) break;
        }
        if (g_quit) break;
        if (g_x11_watch_touch && g_x11_touch && now_ns() - g_x11_watch_ns >= 100000000ull) {
            g_x11_watch_ns = now_ns();
            x11_watch_apply();   // deferred one pass: write 4 only after the event loop, coalesced
            x11_watch_poll();    // PropertyNotify events become pending for the next pass
        }
        px_publish();   // what the swapchain is sized to, or nothing while the window is not seen
        dm_observe_tick();
        padcmd_tick();   // the pad relay (SDL gamepad context) is unused in this environment: its state never varies here
        menu_pad_tick();   // the gamepads, polled: R3+L2 opens the shared menu, its keys go to it while it is open
        pad_publish_pub();   // and the game hears them every frame: SDL's Wayland gamepad events stop arriving after init in this environment, so the events alone leave the pad dead
        if (dm_front_tick) dm_front_tick();   // the surface the Vulkan backend's present thread asked for, and the ones it is done with
        if (sc != SC_DONE) {
            double el = (double)(now_ns() - t0) / 1e9, here = (double)(now_ns() - sc_since) / 1e9;
            const char *did = NULL;
            if (sc == SC_MINIMIZE && el >= 6) { SDL_MinimizeWindow(g_win); did = "minimized (the bringing back is the compositor's)"; sc = SC_WAIT_RESTORE; }
            else if (sc == SC_WAIT_RESTORE && here >= 60) { fprintf(stderr, "[RED] [front] %.1f s: the window was not brought back in 60 s: the rest of the script is dropped\n", el); sc = SC_DONE; }
            else if (sc == SC_WAIT_RESTORE && !unseen() && here >= 1) { did = "seen again: the compositor brought the window back"; sc = SC_DONE; }
            if (did) { fprintf(stderr, "[front] %.1f s: script %s\n", el, did); sc_since = now_ns(); }
        }
        if (tc) vk_testcard_step(now_ns(), tc_ms);
        SDL_Delay(2);
    }
    // The window was closed (its close button, or SDL's quit): the host's orderly stop, the one SIGTERM gets -- audio suspended, the graphics
    // drained, _exit(0)
    dm_host_shutdown("the window closed");
}
