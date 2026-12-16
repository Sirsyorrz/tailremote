/* KDE Plasma input injection through KWin's org_kde_kwin_fake_input. Events
 * go through KWin's normal input pipeline, so the active keyboard layout and
 * the lock screen behave like a local keyboard and mouse. */

#include "tr_input.h"
#include "tr_input_evdev.h"
#include "tr_kde.h"
#include "tr_kwin_outputs.h"

#include "fake-input-client-protocol.h"

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>

enum {
    TR_BTN_LEFT = 0x110,
    TR_BTN_RIGHT = 0x111,
    TR_BTN_MIDDLE = 0x112,
    TR_BTN_SIDE = 0x113,
    TR_BTN_EXTRA = 0x114,
    TR_KEY_LEFTCTRL = 29,
    TR_KEY_LEFTSHIFT = 42,
    TR_KEY_RIGHTSHIFT = 54,
    TR_KEY_LEFTALT = 56,
    TR_KEY_RIGHTCTRL = 97,
    TR_KEY_RIGHTALT = 100,
    TR_KEY_LEFTMETA = 125,
    TR_KEY_RIGHTMETA = 126,
    TR_RECT_REFRESH_MS = 3000,
};

struct tr_input {
    pthread_mutex_t lock;
    tr_kwin_conn_t conn;
    char target[64];
    int32_t rx, ry, rw, rh;
    bool have_rect;
    int64_t rect_ms;
    uint32_t held_buttons;
    uint64_t pressed_keys[4];
};

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static bool key_get(const uint64_t bits[4], uint32_t code) {
    return code < 256u && (bits[code >> 6] & (1ULL << (code & 63u)));
}

static void key_set(uint64_t bits[4], uint32_t code, bool down) {
    if (code >= 256u) return;
    if (down) bits[code >> 6] |= 1ULL << (code & 63u);
    else bits[code >> 6] &= ~(1ULL << (code & 63u));
}

static uint32_t dom_button_to_evdev(uint32_t idx) {
    switch (idx) {
    case 0: return TR_BTN_LEFT;
    case 1: return TR_BTN_MIDDLE;
    case 2: return TR_BTN_RIGHT;
    case 3: return TR_BTN_SIDE;
    case 4: return TR_BTN_EXTRA;
    default: return 0;
    }
}

static bool ready_locked(struct tr_input *in) {
    return in->conn.dpy && in->conn.fake_input;
}

static void flush_locked(struct tr_input *in) {
    struct wl_display *dpy = in->conn.dpy;
    wl_display_flush(dpy);
    /* Drain output hotplug events so KWin never sees a full socket and drops us. */
    if (wl_display_prepare_read(dpy) == 0) {
        struct pollfd pfd = {.fd = wl_display_get_fd(dpy), .events = POLLIN};
        if (poll(&pfd, 1, 0) > 0) wl_display_read_events(dpy);
        else wl_display_cancel_read(dpy);
    }
    wl_display_dispatch_pending(dpy);
}

static void refresh_rect_locked(struct tr_input *in) {
    in->have_rect = tr_kwin_output_rect(in->target, &in->rx, &in->ry, &in->rw, &in->rh);
    in->rect_ms = now_ms();
}

tr_input_t *tr_input_create_for_display(const char *display_id) {
    struct tr_input *in = calloc(1, sizeof(*in));
    if (!in) return NULL;
    pthread_mutex_init(&in->lock, NULL);
    if (display_id) snprintf(in->target, sizeof(in->target), "%s", display_id);

    if (tr_kwin_conn_open(&in->conn, TR_KWIN_WANT_FAKE_INPUT) && in->conn.fake_input) {
        org_kde_kwin_fake_input_authenticate(in->conn.fake_input, "TailRemote",
                                             "Remote desktop control");
        wl_display_roundtrip(in->conn.dpy);
    } else {
        fprintf(stderr, "[input] KWin does not offer org_kde_kwin_fake_input\n");
    }
    refresh_rect_locked(in);
    return in;
}

tr_input_t *tr_input_create(void) {
    return tr_input_create_for_display(NULL);
}

void tr_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    snprintf(in->target, sizeof(in->target), "%s", display_id ? display_id : "");
    refresh_rect_locked(in);
    pthread_mutex_unlock(&in->lock);
}

void tr_input_destroy(tr_input_t *in) {
    if (!in) return;
    tr_input_release_all(in);
    pthread_mutex_lock(&in->lock);
    tr_kwin_conn_close(&in->conn);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

void tr_input_mouse_move(tr_input_t *in, double nx, double ny) {
    if (!in) return;
    if (!isfinite(nx)) nx = 0.0;
    if (!isfinite(ny)) ny = 0.0;
    nx = nx < 0.0 ? 0.0 : (nx > 1.0 ? 1.0 : nx);
    ny = ny < 0.0 ? 0.0 : (ny > 1.0 ? 1.0 : ny);

    pthread_mutex_lock(&in->lock);
    if (!in->have_rect || now_ms() - in->rect_ms > TR_RECT_REFRESH_MS) refresh_rect_locked(in);
    if (ready_locked(in) && in->have_rect) {
        /* Keep the far edge inside the output; x + w belongs to the neighbour. */
        double x = in->rx + nx * (in->rw - 0.01);
        double y = in->ry + ny * (in->rh - 0.01);
        org_kde_kwin_fake_input_pointer_motion_absolute(in->conn.fake_input,
                                                        wl_fixed_from_double(x),
                                                        wl_fixed_from_double(y));
        flush_locked(in);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_button(tr_input_t *in, uint32_t idx, bool down) {
    uint32_t code = dom_button_to_evdev(idx);
    if (!in || code == 0) return;
    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        if (down) in->held_buttons |= 1u << idx;
        else in->held_buttons &= ~(1u << idx);
        org_kde_kwin_fake_input_button(in->conn.fake_input, code,
                                       down ? WL_POINTER_BUTTON_STATE_PRESSED
                                            : WL_POINTER_BUTTON_STATE_RELEASED);
        flush_locked(in);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in || !isfinite(dx) || !isfinite(dy) || (dx == 0.0 && dy == 0.0)) return;
    if (dx < -10000.0) dx = -10000.0;
    if (dx > 10000.0) dx = 10000.0;
    if (dy < -10000.0) dy = -10000.0;
    if (dy > 10000.0) dy = 10000.0;

    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        if (dy != 0.0) {
            org_kde_kwin_fake_input_axis(in->conn.fake_input, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                         wl_fixed_from_double(dy));
        }
        if (dx != 0.0) {
            org_kde_kwin_fake_input_axis(in->conn.fake_input, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                         wl_fixed_from_double(dx));
        }
        flush_locked(in);
    }
    pthread_mutex_unlock(&in->lock);
}

static void send_key_locked(struct tr_input *in, uint32_t code, bool down) {
    key_set(in->pressed_keys, code, down);
    org_kde_kwin_fake_input_keyboard_key(in->conn.fake_input, code,
                                         down ? WL_KEYBOARD_KEY_STATE_PRESSED
                                              : WL_KEYBOARD_KEY_STATE_RELEASED);
}

static bool is_modifier(uint32_t code) {
    return code == TR_KEY_LEFTSHIFT || code == TR_KEY_RIGHTSHIFT ||
           code == TR_KEY_LEFTCTRL || code == TR_KEY_RIGHTCTRL ||
           code == TR_KEY_LEFTALT || code == TR_KEY_RIGHTALT ||
           code == TR_KEY_LEFTMETA || code == TR_KEY_RIGHTMETA;
}

void tr_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    uint32_t code = tr_input_dom_code_to_evdev(dom_code);
    if (!in || code == 0 || code >= 256u) return;

    static const struct {
        uint8_t flag;
        uint32_t left;
        uint32_t right;
    } k_mods[] = {
        {TR_MOD_SHIFT, TR_KEY_LEFTSHIFT, TR_KEY_RIGHTSHIFT},
        {TR_MOD_CTRL, TR_KEY_LEFTCTRL, TR_KEY_RIGHTCTRL},
        {TR_MOD_ALT, TR_KEY_LEFTALT, TR_KEY_RIGHTALT},
        {TR_MOD_META, TR_KEY_LEFTMETA, TR_KEY_RIGHTMETA},
    };

    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        /* The browser can report a modifier whose own keydown never reached us
         * (focus changes, OS shortcuts); press it around this key only. */
        uint32_t synth[4];
        int nsynth = 0;
        if (down && !is_modifier(code)) {
            for (size_t i = 0; i < sizeof(k_mods) / sizeof(k_mods[0]); i++) {
                if ((mods & k_mods[i].flag) && !key_get(in->pressed_keys, k_mods[i].left) &&
                    !key_get(in->pressed_keys, k_mods[i].right)) {
                    send_key_locked(in, k_mods[i].left, true);
                    synth[nsynth++] = k_mods[i].left;
                }
            }
        }
        send_key_locked(in, code, down);
        for (int i = nsynth - 1; i >= 0; i--) send_key_locked(in, synth[i], false);
        flush_locked(in);
    }
    pthread_mutex_unlock(&in->lock);
}

void tr_input_release_all(tr_input_t *in) {
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    if (ready_locked(in)) {
        for (uint32_t idx = 0; idx <= 4u; idx++) {
            if (in->held_buttons & (1u << idx)) {
                org_kde_kwin_fake_input_button(in->conn.fake_input, dom_button_to_evdev(idx),
                                               WL_POINTER_BUTTON_STATE_RELEASED);
            }
        }
        for (uint32_t code = 0; code < 256u; code++) {
            if (key_get(in->pressed_keys, code)) send_key_locked(in, code, false);
        }
        flush_locked(in);
    }
    in->held_buttons = 0;
    memset(in->pressed_keys, 0, sizeof(in->pressed_keys));
    pthread_mutex_unlock(&in->lock);
}

void tr_input_set_idle_inhibit(tr_input_t *in, bool active) {
    (void)in;
    tr_kde_set_inhibit(active);
}
