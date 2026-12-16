#pragma once

#include "tr_capture.h"

#include <stdbool.h>
#include <stdint.h>

struct wl_display;
struct wl_registry;
struct wl_output;
struct zxdg_output_manager_v1;
struct kde_output_order_v1;
struct zkde_screencast_unstable_v1;
struct org_kde_kwin_fake_input;

#define TR_KWIN_MAX_OUTPUTS 16

/* KWin names outputs created through zkde_screencast stream_virtual_output "Virtual-<name>". */
#define TR_KWIN_VIRTUAL_NAME "TAILREMOTE"
#define TR_KWIN_VIRTUAL_OUTPUT "Virtual-" TR_KWIN_VIRTUAL_NAME

enum {
    TR_KWIN_WANT_SCREENCAST = 1u << 0,
    TR_KWIN_WANT_FAKE_INPUT = 1u << 1,
};

typedef struct {
    struct wl_output *output;
    struct zxdg_output_v1 *xdg_output;
    uint32_t global_name;
    uint32_t version;
    char name[64];
    char desc[128];
    int32_t lx, ly, lw, lh;
    int32_t mode_w, mode_h, refresh_mhz;
    int32_t transform;
    int32_t scale_int;
    int order;
} tr_kwin_output_t;

typedef struct {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct zxdg_output_manager_v1 *xdg_mgr;
    struct kde_output_order_v1 *order_mgr;
    struct zkde_screencast_unstable_v1 *screencast;
    uint32_t screencast_ver;
    struct org_kde_kwin_fake_input *fake_input;
    uint32_t fake_input_ver;
    unsigned want;
    int order_next;
    tr_kwin_output_t outputs[TR_KWIN_MAX_OUTPUTS];
    int count;
} tr_kwin_conn_t;

bool tr_kwin_conn_open(tr_kwin_conn_t *c, unsigned want);
void tr_kwin_conn_close(tr_kwin_conn_t *c);

/* NULL/"" selects the primary output (first in KDE's output order). */
const tr_kwin_output_t *tr_kwin_conn_find(const tr_kwin_conn_t *c, const char *id);

void tr_kwin_output_to_display(const tr_kwin_output_t *o, tr_display_t *out);

/* Logical rect of an output, in the compositor's global coordinate space. */
bool tr_kwin_output_rect(const char *id, int32_t *x, int32_t *y, int32_t *w, int32_t *h);
