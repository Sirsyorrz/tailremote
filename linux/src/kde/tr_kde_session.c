#include "tr_input.h"
#include "tr_kde.h"
#include "tr_proc.h"
#include "tr_wayland_dnd.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <systemd/sd-bus.h>

typedef struct {
    const char *service;
    const char *path;
    const char *iface;
} inhibitor_t;

static const inhibitor_t k_inhibitors[] = {
    {"org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver"},
    {"org.freedesktop.PowerManagement.Inhibit", "/org/freedesktop/PowerManagement/Inhibit",
     "org.freedesktop.PowerManagement.Inhibit"},
};
#define TR_N_INHIBITORS (sizeof(k_inhibitors) / sizeof(k_inhibitors[0]))

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
/* KDE drops an inhibition when its D-Bus connection goes away, so the bus stays open while active. */
static sd_bus *g_bus;
static uint32_t g_cookies[TR_N_INHIBITORS];
static bool g_have[TR_N_INHIBITORS];

void tr_kde_set_inhibit(bool active) {
    pthread_mutex_lock(&g_mu);
    if (active && !g_bus) {
        if (sd_bus_open_user(&g_bus) < 0) {
            fprintf(stderr, "[kde] cannot open the session bus for idle inhibit\n");
            g_bus = NULL;
        }
        for (size_t i = 0; g_bus && i < TR_N_INHIBITORS; i++) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            const inhibitor_t *h = &k_inhibitors[i];
            int r = sd_bus_call_method(g_bus, h->service, h->path, h->iface, "Inhibit", &err,
                                       &reply, "ss", "TailRemote", "Remote desktop session");
            if (r >= 0 && sd_bus_message_read(reply, "u", &g_cookies[i]) >= 0) {
                g_have[i] = true;
            } else {
                fprintf(stderr, "[kde] %s.Inhibit failed: %s\n", h->iface,
                        err.message ? err.message : strerror(-r));
            }
            sd_bus_message_unref(reply);
            sd_bus_error_free(&err);
        }
    } else if (!active && g_bus) {
        for (size_t i = 0; i < TR_N_INHIBITORS; i++) {
            if (!g_have[i]) continue;
            const inhibitor_t *h = &k_inhibitors[i];
            sd_bus_call_method(g_bus, h->service, h->path, h->iface, "UnInhibit", NULL, NULL,
                               "u", g_cookies[i]);
            g_have[i] = false;
        }
        sd_bus_flush_close_unref(g_bus);
        g_bus = NULL;
    }
    pthread_mutex_unlock(&g_mu);
}

void tr_capture_wake_dpms(void) {
    const char *argv[] = {"kscreen-doctor", "--dpms", "on", NULL};
    int code = 0;
    if (tr_proc_find_in_path(argv[0])) {
        (void)tr_proc_capture(argv, 2000, 64 * 1024, true, NULL, NULL, &code);
    }
}

/* KWin has no window-geometry or DnD-injection API for clients, so drops fall
 * back to Downloads plus the clipboard. */
int tr_drop_target_probe(double norm_x, double norm_y, const char *display_id,
                         tr_drop_target_t *out) {
    (void)norm_x; (void)norm_y; (void)display_id; (void)out;
    return -1;
}

int tr_drop_target_resolve_tracked_window(const char *window_id, int rel_x, int rel_y,
                                          int orig_w, int orig_h, double *out_nx,
                                          double *out_ny, char *out_display,
                                          size_t out_display_cap) {
    (void)window_id; (void)rel_x; (void)rel_y; (void)orig_w; (void)orig_h;
    (void)out_nx; (void)out_ny; (void)out_display; (void)out_display_cap;
    return -1;
}

tr_wl_dnd_result_t tr_wayland_dnd_drop(double norm_x, double norm_y, const char *display_id,
                                       const char *uri_list, size_t uri_len) {
    (void)norm_x; (void)norm_y; (void)display_id; (void)uri_list; (void)uri_len;
    return TR_WL_DND_UNAVAILABLE;
}
