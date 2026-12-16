#include "tr_kwin_outputs.h"

#include "fake-input-client-protocol.h"
#include "kde-output-order-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"
#include "zkde-screencast-unstable-v1-client-protocol.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <wayland-client.h>

static tr_kwin_output_t *output_by_proxy(tr_kwin_conn_t *c, const void *proxy) {
    for (int i = 0; i < c->count; i++) {
        if ((const void *)c->outputs[i].output == proxy ||
            (const void *)c->outputs[i].xdg_output == proxy) {
            return &c->outputs[i];
        }
    }
    return NULL;
}

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                         int32_t pw, int32_t ph, int32_t subpixel,
                         const char *make, const char *model, int32_t transform) {
    (void)x; (void)y; (void)pw; (void)ph; (void)subpixel; (void)make; (void)model;
    tr_kwin_output_t *e = output_by_proxy(data, o);
    if (e) e->transform = transform;
}

static void out_mode(void *data, struct wl_output *o, uint32_t flags,
                     int32_t w, int32_t h, int32_t refresh) {
    tr_kwin_output_t *e = output_by_proxy(data, o);
    if (e && (flags & WL_OUTPUT_MODE_CURRENT)) {
        e->mode_w = w;
        e->mode_h = h;
        e->refresh_mhz = refresh;
    }
}

static void out_done(void *data, struct wl_output *o) {
    (void)data; (void)o;
}

static void out_scale(void *data, struct wl_output *o, int32_t factor) {
    tr_kwin_output_t *e = output_by_proxy(data, o);
    if (e) e->scale_int = factor;
}

static void out_name(void *data, struct wl_output *o, const char *name) {
    tr_kwin_output_t *e = output_by_proxy(data, o);
    if (e && name) snprintf(e->name, sizeof(e->name), "%s", name);
}

static void out_description(void *data, struct wl_output *o, const char *desc) {
    tr_kwin_output_t *e = output_by_proxy(data, o);
    if (e && desc) snprintf(e->desc, sizeof(e->desc), "%s", desc);
}

static const struct wl_output_listener k_output_listener = {
    .geometry = out_geometry,
    .mode = out_mode,
    .done = out_done,
    .scale = out_scale,
    .name = out_name,
    .description = out_description,
};

static void xdg_logical_position(void *data, struct zxdg_output_v1 *x, int32_t px, int32_t py) {
    tr_kwin_output_t *e = output_by_proxy(data, x);
    if (e) { e->lx = px; e->ly = py; }
}

static void xdg_logical_size(void *data, struct zxdg_output_v1 *x, int32_t w, int32_t h) {
    tr_kwin_output_t *e = output_by_proxy(data, x);
    if (e) { e->lw = w; e->lh = h; }
}

static void xdg_done(void *data, struct zxdg_output_v1 *x) {
    (void)data; (void)x;
}

static void xdg_name(void *data, struct zxdg_output_v1 *x, const char *name) {
    (void)data; (void)x; (void)name;
}

static void xdg_description(void *data, struct zxdg_output_v1 *x, const char *desc) {
    (void)data; (void)x; (void)desc;
}

static const struct zxdg_output_v1_listener k_xdg_output_listener = {
    .logical_position = xdg_logical_position,
    .logical_size = xdg_logical_size,
    .done = xdg_done,
    .name = xdg_name,
    .description = xdg_description,
};

static void order_output(void *data, struct kde_output_order_v1 *o, const char *name) {
    (void)o;
    tr_kwin_conn_t *c = data;
    for (int i = 0; i < c->count; i++) {
        if (name && strcmp(c->outputs[i].name, name) == 0) {
            c->outputs[i].order = c->order_next;
        }
    }
    c->order_next++;
}

static void order_done(void *data, struct kde_output_order_v1 *o) {
    (void)data; (void)o;
}

static const struct kde_output_order_v1_listener k_order_listener = {
    .output = order_output,
    .done = order_done,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version) {
    tr_kwin_conn_t *c = data;
    if (strcmp(iface, wl_output_interface.name) == 0) {
        if (c->count >= TR_KWIN_MAX_OUTPUTS) return;
        tr_kwin_output_t *e = &c->outputs[c->count++];
        memset(e, 0, sizeof(*e));
        e->global_name = name;
        e->version = version < 4u ? version : 4u;
        e->scale_int = 1;
        e->order = -1;
        e->output = wl_registry_bind(reg, name, &wl_output_interface, e->version);
        wl_output_add_listener(e->output, &k_output_listener, c);
    } else if (strcmp(iface, zxdg_output_manager_v1_interface.name) == 0 && !c->xdg_mgr) {
        c->xdg_mgr = wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface,
                                      version < 3u ? version : 3u);
    } else if (strcmp(iface, kde_output_order_v1_interface.name) == 0 && !c->order_mgr) {
        c->order_mgr = wl_registry_bind(reg, name, &kde_output_order_v1_interface, 1u);
        kde_output_order_v1_add_listener(c->order_mgr, &k_order_listener, c);
    } else if ((c->want & TR_KWIN_WANT_SCREENCAST) &&
               strcmp(iface, zkde_screencast_unstable_v1_interface.name) == 0 && !c->screencast) {
        c->screencast_ver = version < 6u ? version : 6u;
        c->screencast = wl_registry_bind(reg, name, &zkde_screencast_unstable_v1_interface,
                                         c->screencast_ver);
    } else if ((c->want & TR_KWIN_WANT_FAKE_INPUT) &&
               strcmp(iface, org_kde_kwin_fake_input_interface.name) == 0 && !c->fake_input) {
        c->fake_input_ver = version < 6u ? version : 6u;
        c->fake_input = wl_registry_bind(reg, name, &org_kde_kwin_fake_input_interface,
                                         c->fake_input_ver);
    }
}

static void reg_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    tr_kwin_conn_t *c = data;
    for (int i = 0; i < c->count; i++) {
        tr_kwin_output_t *e = &c->outputs[i];
        if (e->global_name != name) continue;
        if (e->xdg_output) zxdg_output_v1_destroy(e->xdg_output);
        if (e->version >= 3u) wl_output_release(e->output);
        else wl_output_destroy(e->output);
        c->outputs[i] = c->outputs[--c->count];
        return;
    }
}

static const struct wl_registry_listener k_registry_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

bool tr_kwin_conn_open(tr_kwin_conn_t *c, unsigned want) {
    memset(c, 0, sizeof(*c));
    c->want = want;
    c->dpy = wl_display_connect(NULL);
    if (!c->dpy) return false;
    c->reg = wl_display_get_registry(c->dpy);
    wl_registry_add_listener(c->reg, &k_registry_listener, c);
    if (wl_display_roundtrip(c->dpy) < 0) {
        tr_kwin_conn_close(c);
        return false;
    }
    if (c->xdg_mgr) {
        for (int i = 0; i < c->count; i++) {
            tr_kwin_output_t *e = &c->outputs[i];
            e->xdg_output = zxdg_output_manager_v1_get_xdg_output(c->xdg_mgr, e->output);
            zxdg_output_v1_add_listener(e->xdg_output, &k_xdg_output_listener, c);
        }
    }
    /* Second roundtrip delivers wl_output/xdg_output state; the order event names outputs, so it must come after. */
    wl_display_roundtrip(c->dpy);
    if (c->order_mgr) wl_display_roundtrip(c->dpy);
    return true;
}

void tr_kwin_conn_close(tr_kwin_conn_t *c) {
    if (!c || !c->dpy) return;
    for (int i = 0; i < c->count; i++) {
        tr_kwin_output_t *e = &c->outputs[i];
        if (e->xdg_output) zxdg_output_v1_destroy(e->xdg_output);
        if (e->version >= 3u) wl_output_release(e->output);
        else wl_output_destroy(e->output);
    }
    if (c->xdg_mgr) zxdg_output_manager_v1_destroy(c->xdg_mgr);
    if (c->order_mgr) kde_output_order_v1_destroy(c->order_mgr);
    if (c->screencast) zkde_screencast_unstable_v1_destroy(c->screencast);
    if (c->fake_input) {
        if (c->fake_input_ver >= 5u) org_kde_kwin_fake_input_destroy(c->fake_input);
        else wl_proxy_destroy((struct wl_proxy *)c->fake_input);
    }
    if (c->reg) wl_registry_destroy(c->reg);
    wl_display_flush(c->dpy);
    wl_display_disconnect(c->dpy);
    memset(c, 0, sizeof(*c));
}

const tr_kwin_output_t *tr_kwin_conn_find(const tr_kwin_conn_t *c, const char *id) {
    if (id && id[0]) {
        for (int i = 0; i < c->count; i++) {
            if (strcmp(c->outputs[i].name, id) == 0) return &c->outputs[i];
        }
        return NULL;
    }
    const tr_kwin_output_t *best = NULL;
    for (int i = 0; i < c->count; i++) {
        const tr_kwin_output_t *e = &c->outputs[i];
        if (strstr(e->name, TR_KWIN_VIRTUAL_NAME)) continue;
        if (!best || (e->order >= 0 && (best->order < 0 || e->order < best->order))) best = e;
    }
    return best;
}

void tr_kwin_output_to_display(const tr_kwin_output_t *o, tr_display_t *d) {
    memset(d, 0, sizeof(*d));
    snprintf(d->id, sizeof(d->id), "%s", o->name);
    snprintf(d->name, sizeof(d->name), "%s", o->desc[0] ? o->desc : o->name);

    int32_t pw = o->mode_w, ph = o->mode_h;
    if (o->transform & 1) {
        pw = o->mode_h;
        ph = o->mode_w;
    }
    d->x = o->lx;
    d->y = o->ly;
    d->width = pw;
    d->height = ph;
    d->refresh_hz = (int32_t)lround((double)o->refresh_mhz / 1000.0);
    d->scale = (o->lw > 0 && pw > 0) ? (float)pw / (float)o->lw : (float)o->scale_int;
    d->headless = strstr(o->name, TR_KWIN_VIRTUAL_NAME) != NULL;
}

int tr_capture_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) return -1;
    tr_kwin_conn_t c;
    if (!tr_kwin_conn_open(&c, 0)) return -1;

    const tr_kwin_output_t *primary = tr_kwin_conn_find(&c, NULL);
    int n = 0;
    for (int i = 0; i < c.count && n < max_out; i++) {
        const tr_kwin_output_t *e = &c.outputs[i];
        if (!e->name[0] || e->mode_w <= 0 || e->mode_h <= 0) continue;
        tr_kwin_output_to_display(e, &out[n]);
        out[n].primary = (e == primary);
        n++;
    }
    tr_kwin_conn_close(&c);
    return n;
}

bool tr_kwin_output_rect(const char *id, int32_t *x, int32_t *y, int32_t *w, int32_t *h) {
    tr_kwin_conn_t c;
    if (!tr_kwin_conn_open(&c, 0)) return false;
    const tr_kwin_output_t *e = tr_kwin_conn_find(&c, id);
    if (!e && id && id[0]) e = tr_kwin_conn_find(&c, NULL);
    bool ok = e && e->lw > 0 && e->lh > 0;
    if (ok) {
        *x = e->lx;
        *y = e->ly;
        *w = e->lw;
        *h = e->lh;
    }
    tr_kwin_conn_close(&c);
    return ok;
}
