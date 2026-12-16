#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* KDE Plasma capture: KWin's zkde_screencast hands out a PipeWire node per output
 * without the portal dialog, so the host works unattended. KWin only sends a
 * frame when the output changes, so the last frame is kept and re-emitted as
 * settle frames the way the wlr-screencopy backend does. */

#include "tr_capture.h"
#include "tr_kde.h"
#include "tr_kwin_outputs.h"
#include "tr_proc.h"

#include "zkde-screencast-unstable-v1-client-protocol.h"

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>

#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

#define TR_SLOTS 3
#define TR_SETTLE_STEPS 6
static const int k_settle_intervals_ms[TR_SETTLE_STEPS] = {35, 50, 70, 95, 120, 150};

enum {
    TR_ZKDE_POINTER_HIDDEN = 1,
    TR_ZKDE_POINTER_EMBEDDED = 2,
};

typedef struct {
    uint8_t *data;
    size_t cap;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t drm_format;
    int64_t pts_us;
} slot_t;

typedef struct {
    bool created;
    bool failed;
    bool closed;
    bool have_serial;
    uint32_t node;
    uint64_t serial;
    char error[256];
} zstream_state_t;

struct tr_capture {
    char display_id[64];
    int target_fps;
    tr_frame_cb on_frame;
    tr_cursor_cb on_cursor;
    void *userdata;

    pthread_t thread;
    bool started;
    atomic_bool active;
    atomic_bool stop_req;
    atomic_bool settle_req;
    atomic_bool restart_req;
    atomic_bool show_cursor;
    int wake_fd;

    pthread_mutex_t mu;
    slot_t slots[TR_SLOTS];
    int ready;
    int shown;

    struct pw_thread_loop *loop;
    struct pw_context *ctx;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_video_info_raw fmt;
    uint32_t drm_format;

    uint32_t want_w;
    uint32_t want_h;

    tr_kwin_conn_t conn;
    struct zkde_screencast_stream_unstable_v1 *zstream;
    zstream_state_t zs;
};

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static void wake(int fd) {
    uint64_t one = 1;
    ssize_t ign = write(fd, &one, sizeof(one));
    (void)ign;
}

static void zs_closed(void *data, struct zkde_screencast_stream_unstable_v1 *s) {
    (void)s;
    ((zstream_state_t *)data)->closed = true;
}

static void zs_created(void *data, struct zkde_screencast_stream_unstable_v1 *s, uint32_t node) {
    (void)s;
    zstream_state_t *st = data;
    st->node = node;
    st->created = true;
}

static void zs_failed(void *data, struct zkde_screencast_stream_unstable_v1 *s, const char *err) {
    (void)s;
    zstream_state_t *st = data;
    st->failed = true;
    snprintf(st->error, sizeof(st->error), "%s", err ? err : "unknown");
}

static void zs_serial(void *data, struct zkde_screencast_stream_unstable_v1 *s,
                      uint32_t hi, uint32_t lo) {
    (void)s;
    zstream_state_t *st = data;
    st->serial = ((uint64_t)hi << 32) | lo;
    st->have_serial = true;
}

static const struct zkde_screencast_stream_unstable_v1_listener k_zstream_listener = {
    .closed = zs_closed,
    .created = zs_created,
    .failed = zs_failed,
    .serial = zs_serial,
};

static bool wait_zstream(struct wl_display *dpy, zstream_state_t *st, int timeout_ms) {
    int64_t deadline = mono_us() + (int64_t)timeout_ms * 1000LL;
    wl_display_flush(dpy);
    while (!st->created && !st->failed && !st->closed) {
        int64_t left = deadline - mono_us();
        if (left <= 0) return false;
        while (wl_display_prepare_read(dpy) != 0) {
            if (wl_display_dispatch_pending(dpy) < 0) return false;
        }
        wl_display_flush(dpy);
        struct pollfd pfd = {.fd = wl_display_get_fd(dpy), .events = POLLIN};
        int rc = poll(&pfd, 1, (int)(left / 1000LL) + 1);
        if (rc > 0) {
            if (wl_display_read_events(dpy) < 0) return false;
        } else {
            wl_display_cancel_read(dpy);
            if (rc < 0 && errno != EINTR) return false;
        }
        if (wl_display_dispatch_pending(dpy) < 0) return false;
    }
    return st->created;
}

static uint32_t spa_to_drm(uint32_t f) {
    switch (f) {
    case SPA_VIDEO_FORMAT_BGRx: return TR_DRM_FORMAT_XRGB8888;
    case SPA_VIDEO_FORMAT_BGRA: return TR_DRM_FORMAT_ARGB8888;
    case SPA_VIDEO_FORMAT_RGBx: return TR_DRM_FORMAT_XBGR8888;
    case SPA_VIDEO_FORMAT_RGBA: return TR_DRM_FORMAT_ABGR8888;
    default: return 0;
    }
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param) {
    tr_capture_t *cap = data;
    if (id != SPA_PARAM_Format || !param) return;

    struct spa_video_info_raw raw;
    memset(&raw, 0, sizeof(raw));
    if (spa_format_video_raw_parse(param, &raw) < 0) return;
    cap->fmt = raw;
    cap->drm_format = spa_to_drm(raw.format);
    fprintf(stderr, "[capture] kwin stream %ux%u format=%u\n",
            raw.size.width, raw.size.height, (unsigned)raw.format);

    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    const struct spa_pod *params[2];
    params[0] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
    params[1] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));
    pw_stream_update_params(cap->stream, params, 2);
}

static int pick_write_slot_locked(const tr_capture_t *cap) {
    for (int i = 0; i < TR_SLOTS; i++) {
        if (i != cap->ready && i != cap->shown) return i;
    }
    return -1;
}

static void on_process(void *data) {
    tr_capture_t *cap = data;
    struct pw_buffer *newest = NULL;
    struct pw_buffer *b;
    /* Drop stale buffers so a slow encoder never sees old frames. */
    while ((b = pw_stream_dequeue_buffer(cap->stream)) != NULL) {
        if (newest) pw_stream_queue_buffer(cap->stream, newest);
        newest = b;
    }
    if (!newest) return;

    struct spa_buffer *sb = newest->buffer;
    struct spa_meta_header *h = spa_buffer_find_meta_data(sb, SPA_META_Header, sizeof(*h));
    bool usable = sb->n_datas > 0 && cap->drm_format != 0 && atomic_load(&cap->active) &&
                  !(h && (h->flags & SPA_META_HEADER_FLAG_CORRUPTED));
    struct spa_data *d = usable ? &sb->datas[0] : NULL;
    if (d && (!d->data || !d->chunk || d->chunk->size == 0 ||
              (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED))) {
        usable = false;
    }

    if (usable) {
        uint32_t w = cap->fmt.size.width;
        uint32_t hgt = cap->fmt.size.height;
        uint32_t src_stride = d->chunk->stride > 0 ? (uint32_t)d->chunk->stride : w * 4u;
        uint32_t off = d->chunk->offset % (d->maxsize ? d->maxsize : 1u);
        size_t row = (size_t)w * 4u;
        size_t need = row * hgt;
        if (w > 0 && hgt > 0 && src_stride >= row &&
            (size_t)off + (size_t)src_stride * (hgt - 1u) + row <= d->maxsize) {
            pthread_mutex_lock(&cap->mu);
            int idx = pick_write_slot_locked(cap);
            pthread_mutex_unlock(&cap->mu);

            slot_t *s = idx >= 0 ? &cap->slots[idx] : NULL;
            if (s && s->cap < need) {
                uint8_t *nd = realloc(s->data, need);
                if (nd) {
                    s->data = nd;
                    s->cap = need;
                }
            }
            if (s && s->cap >= need) {
                const uint8_t *src = (const uint8_t *)d->data + off;
                if (src_stride == row) {
                    memcpy(s->data, src, need);
                } else {
                    for (uint32_t y = 0; y < hgt; y++) {
                        memcpy(s->data + row * y, src + (size_t)src_stride * y, row);
                    }
                }
                s->width = w;
                s->height = hgt;
                s->stride = (uint32_t)row;
                s->drm_format = cap->drm_format;
                s->pts_us = mono_us();
                pthread_mutex_lock(&cap->mu);
                cap->ready = idx;
                pthread_mutex_unlock(&cap->mu);
                wake(cap->wake_fd);
            }
        }
    }
    pw_stream_queue_buffer(cap->stream, newest);
}

static void on_state_changed(void *data, enum pw_stream_state old,
                             enum pw_stream_state state, const char *error) {
    (void)old;
    tr_capture_t *cap = data;
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
        if (state == PW_STREAM_STATE_ERROR) {
            fprintf(stderr, "[capture] pipewire stream error: %s\n", error ? error : "unknown");
        }
        atomic_store(&cap->restart_req, true);
        wake(cap->wake_fd);
    }
}

static const struct pw_stream_events k_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .param_changed = on_param_changed,
    .process = on_process,
    .state_changed = on_state_changed,
};

static void pw_teardown(tr_capture_t *cap) {
    if (cap->loop) pw_thread_loop_stop(cap->loop);
    if (cap->stream) {
        pw_stream_disconnect(cap->stream);
        pw_stream_destroy(cap->stream);
        cap->stream = NULL;
    }
    if (cap->core) {
        pw_core_disconnect(cap->core);
        cap->core = NULL;
    }
    if (cap->ctx) {
        pw_context_destroy(cap->ctx);
        cap->ctx = NULL;
    }
    if (cap->loop) {
        pw_thread_loop_destroy(cap->loop);
        cap->loop = NULL;
    }
    cap->drm_format = 0;
}

static bool pw_setup(tr_capture_t *cap) {
    cap->loop = pw_thread_loop_new("tr-kwin-capture", NULL);
    if (!cap->loop) return false;
    cap->ctx = pw_context_new(pw_thread_loop_get_loop(cap->loop), NULL, 0);
    if (!cap->ctx) return false;
    if (pw_thread_loop_start(cap->loop) < 0) return false;

    pw_thread_loop_lock(cap->loop);
    cap->core = pw_context_connect(cap->ctx, NULL, 0);
    if (!cap->core) {
        pw_thread_loop_unlock(cap->loop);
        fprintf(stderr, "[capture] cannot connect to pipewire\n");
        return false;
    }

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Screen",
        NULL);
    uint32_t target = cap->zs.node;
    if (cap->zs.have_serial) {
        pw_properties_setf(props, PW_KEY_TARGET_OBJECT, "%" PRIu64, cap->zs.serial);
        target = PW_ID_ANY;
    }
    cap->stream = pw_stream_new(cap->core, "tailremote-capture", props);
    if (!cap->stream) {
        pw_thread_loop_unlock(cap->loop);
        return false;
    }
    pw_stream_add_listener(cap->stream, &cap->stream_listener, &k_stream_events, cap);

    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    uint8_t buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
    /* Virtual outputs offer a size range and would otherwise fixate to any default. */
    struct spa_rectangle rdef = SPA_RECTANGLE(cap->want_w ? cap->want_w : 1920,
                                              cap->want_h ? cap->want_h : 1080);
    struct spa_rectangle rmin = SPA_RECTANGLE(1, 1);
    struct spa_rectangle rmax = SPA_RECTANGLE(16384, 16384);
    struct spa_fraction f0 = SPA_FRACTION(0, 1);
    struct spa_fraction fdef = SPA_FRACTION((uint32_t)fps, 1);
    struct spa_fraction fmax = SPA_FRACTION(1000, 1);
    const struct spa_pod *params[1];
    params[0] = spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
                               SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx,
                               SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&rdef, &rmin, &rmax),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&f0),
        SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&fdef, &f0, &fmax));

    int rc = pw_stream_connect(cap->stream, PW_DIRECTION_INPUT, target,
                               PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS,
                               params, 1);
    pw_thread_loop_unlock(cap->loop);
    if (rc < 0) {
        fprintf(stderr, "[capture] pw_stream_connect failed: %d\n", rc);
        return false;
    }
    return true;
}

static void session_close(tr_capture_t *cap) {
    pw_teardown(cap);
    if (cap->zstream) {
        zkde_screencast_stream_unstable_v1_close(cap->zstream);
        cap->zstream = NULL;
    }
    tr_kwin_conn_close(&cap->conn);
    pthread_mutex_lock(&cap->mu);
    cap->ready = -1;
    cap->shown = -1;
    pthread_mutex_unlock(&cap->mu);
}

static bool session_open(tr_capture_t *cap) {
    if (!tr_kwin_conn_open(&cap->conn, TR_KWIN_WANT_SCREENCAST)) {
        fprintf(stderr, "[capture] cannot connect to the Wayland compositor\n");
        return false;
    }
    if (!cap->conn.screencast) {
        fprintf(stderr, "[capture] KWin does not offer zkde_screencast_unstable_v1\n");
        return false;
    }
    const tr_kwin_output_t *out = tr_kwin_conn_find(&cap->conn, cap->display_id);
    if (!out) {
        fprintf(stderr, "[capture] output '%s' not found\n", cap->display_id);
        return false;
    }

    tr_display_t disp;
    tr_kwin_output_to_display(out, &disp);
    cap->want_w = disp.width > 0 ? (uint32_t)disp.width : 0;
    cap->want_h = disp.height > 0 ? (uint32_t)disp.height : 0;

    memset(&cap->zs, 0, sizeof(cap->zs));
    uint32_t pointer = atomic_load(&cap->show_cursor) ? TR_ZKDE_POINTER_EMBEDDED
                                                      : TR_ZKDE_POINTER_HIDDEN;
    cap->zstream = zkde_screencast_unstable_v1_stream_output(cap->conn.screencast,
                                                            out->output, pointer);
    zkde_screencast_stream_unstable_v1_add_listener(cap->zstream, &k_zstream_listener, &cap->zs);
    if (!wait_zstream(cap->conn.dpy, &cap->zs, 5000)) {
        fprintf(stderr, "[capture] kwin screencast for %s failed: %s\n", out->name,
                cap->zs.error[0] ? cap->zs.error : "timeout");
        return false;
    }
    fprintf(stderr, "[capture] kwin screencast %s node=%u serial=%" PRIu64 " cursor=%s\n",
            out->name, cap->zs.node, cap->zs.serial,
            pointer == TR_ZKDE_POINTER_EMBEDDED ? "embedded" : "hidden");
    return pw_setup(cap);
}

static void emit(tr_capture_t *cap, int idx, bool settle) {
    const slot_t *s = &cap->slots[idx];
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width = s->width;
    f.height = s->height;
    f.stride = s->stride;
    f.drm_format = s->drm_format;
    f.dmabuf_fd = -1;
    f.shm_data = s->data;
    f.shm_size = (size_t)s->stride * s->height;
    f.pts_us = settle ? mono_us() : s->pts_us;
    f.is_settle = settle;
    cap->on_frame(&f, cap->userdata);
}

static void run_session(tr_capture_t *cap) {
    int fps = cap->target_fps > 0 ? cap->target_fps : 60;
    int64_t interval_us = 1000000LL / fps;
    int64_t last_real_us = 0;
    int64_t last_emit_us = 0;
    int settle_left = 0;

    while (!atomic_load(&cap->stop_req) && !atomic_load(&cap->restart_req)) {
        struct wl_display *dpy = cap->conn.dpy;
        while (wl_display_prepare_read(dpy) != 0) {
            if (wl_display_dispatch_pending(dpy) < 0) return;
        }
        wl_display_flush(dpy);

        int64_t now = mono_us();
        int64_t due = now + 250000LL;
        pthread_mutex_lock(&cap->mu);
        bool have_ready = cap->ready >= 0;
        bool have_shown = cap->shown >= 0;
        pthread_mutex_unlock(&cap->mu);
        if (have_ready) {
            int64_t t = last_real_us + interval_us - 2000LL;
            if (t < due) due = t;
        }
        if (settle_left > 0 && have_shown) {
            int64_t t = last_emit_us + k_settle_intervals_ms[TR_SETTLE_STEPS - settle_left] * 1000LL;
            if (t < due) due = t;
        }
        int timeout = due > now ? (int)((due - now + 999) / 1000) : 0;

        struct pollfd pfds[2] = {
            {.fd = wl_display_get_fd(dpy), .events = POLLIN},
            {.fd = cap->wake_fd, .events = POLLIN},
        };
        int rc = poll(pfds, 2, timeout);
        if (rc > 0 && (pfds[0].revents & POLLIN)) {
            if (wl_display_read_events(dpy) < 0) return;
        } else {
            wl_display_cancel_read(dpy);
        }
        if (wl_display_dispatch_pending(dpy) < 0) return;
        if (pfds[0].revents & (POLLERR | POLLHUP)) return;
        if (rc > 0 && (pfds[1].revents & POLLIN)) {
            uint64_t v;
            ssize_t ign = read(cap->wake_fd, &v, sizeof(v));
            (void)ign;
        }
        if (cap->zs.closed) {
            fprintf(stderr, "[capture] kwin closed the screencast stream\n");
            return;
        }

        if (atomic_exchange(&cap->settle_req, false)) {
            settle_left = TR_SETTLE_STEPS;
            last_emit_us = mono_us() - k_settle_intervals_ms[0] * 1000LL;
        }

        now = mono_us();
        int idx = -1;
        bool settle = false;
        pthread_mutex_lock(&cap->mu);
        if (cap->ready >= 0 && now >= last_real_us + interval_us - 2000LL) {
            cap->shown = cap->ready;
            cap->ready = -1;
            idx = cap->shown;
        } else if (cap->ready < 0 && cap->shown >= 0 && settle_left > 0 &&
                   now >= last_emit_us + k_settle_intervals_ms[TR_SETTLE_STEPS - settle_left] * 1000LL) {
            idx = cap->shown;
            settle = true;
        }
        pthread_mutex_unlock(&cap->mu);

        if (idx >= 0) {
            emit(cap, idx, settle);
            last_emit_us = mono_us();
            if (settle) {
                settle_left--;
            } else {
                last_real_us = last_emit_us;
                settle_left = TR_SETTLE_STEPS;
            }
        }
    }
}

static void *capture_thread_main(void *arg) {
    tr_capture_t *cap = arg;
    pw_init(NULL, NULL);
    int backoff_ms = 250;
    while (!atomic_load(&cap->stop_req)) {
        atomic_store(&cap->restart_req, false);
        if (session_open(cap)) {
            backoff_ms = 250;
            run_session(cap);
        }
        session_close(cap);
        if (atomic_load(&cap->stop_req)) break;
        if (!atomic_load(&cap->restart_req)) {
            struct pollfd pfd = {.fd = cap->wake_fd, .events = POLLIN};
            poll(&pfd, 1, backoff_ms);
            if (backoff_ms < 4000) backoff_ms *= 2;
        }
    }
    pw_deinit();
    atomic_store(&cap->active, false);
    return NULL;
}

tr_capture_t *tr_capture_create(const char *display_id, int target_fps,
                                tr_frame_cb on_frame, tr_cursor_cb on_cursor,
                                void *userdata) {
    if (!on_frame) return NULL;
    tr_capture_t *cap = calloc(1, sizeof(*cap));
    if (!cap) return NULL;
    cap->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (cap->wake_fd < 0) {
        free(cap);
        return NULL;
    }
    if (display_id) snprintf(cap->display_id, sizeof(cap->display_id), "%s", display_id);
    cap->target_fps = target_fps > 0 ? target_fps : 60;
    cap->on_frame = on_frame;
    cap->on_cursor = on_cursor;
    cap->userdata = userdata;
    cap->ready = -1;
    cap->shown = -1;
    pthread_mutex_init(&cap->mu, NULL);
    atomic_init(&cap->active, false);
    atomic_init(&cap->stop_req, false);
    atomic_init(&cap->settle_req, false);
    atomic_init(&cap->restart_req, false);
    atomic_init(&cap->show_cursor, false);
    return cap;
}

int tr_capture_start(tr_capture_t *cap) {
    if (!cap || cap->started) return -1;
    tr_capture_wake_dpms();
    atomic_store(&cap->stop_req, false);
    atomic_store(&cap->active, true);
    if (pthread_create(&cap->thread, NULL, capture_thread_main, cap) != 0) {
        atomic_store(&cap->active, false);
        return -1;
    }
    cap->started = true;
    return 0;
}

void tr_capture_stop(tr_capture_t *cap) {
    if (!cap || !cap->started) return;
    atomic_store(&cap->stop_req, true);
    atomic_store(&cap->active, false);
    wake(cap->wake_fd);
    pthread_join(cap->thread, NULL);
    cap->started = false;
}

void tr_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    if (!cap) return;
    if (atomic_exchange(&cap->show_cursor, show) != show && cap->started) {
        /* KWin fixes the pointer mode per stream, so switching needs a new one. */
        atomic_store(&cap->restart_req, true);
        wake(cap->wake_fd);
    }
}

void tr_capture_disable_dmabuf(tr_capture_t *cap) {
    (void)cap;
}

void tr_capture_request_settle(tr_capture_t *cap) {
    if (!cap) return;
    atomic_store(&cap->settle_req, true);
    wake(cap->wake_fd);
}

void tr_capture_destroy(tr_capture_t *cap) {
    if (!cap) return;
    tr_capture_stop(cap);
    for (int i = 0; i < TR_SLOTS; i++) free(cap->slots[i].data);
    close(cap->wake_fd);
    pthread_mutex_destroy(&cap->mu);
    free(cap);
}

/* A virtual output only lives as long as the zkde stream that created it, so a
 * keeper thread holds that stream open while the host uses the display. */
typedef struct {
    pthread_mutex_t mu;
    pthread_t thread;
    bool running;
    atomic_bool stop;
    atomic_int state; /* 0 pending, 1 created, -1 failed */
    int wake_fd;
    int width;
    int height;
    float scale;
} virtual_keeper_t;

static virtual_keeper_t g_virtual = {.mu = PTHREAD_MUTEX_INITIALIZER, .wake_fd = -1};

static void *virtual_keeper_main(void *arg) {
    virtual_keeper_t *k = arg;
    tr_kwin_conn_t conn;
    zstream_state_t zs;
    memset(&zs, 0, sizeof(zs));
    struct zkde_screencast_stream_unstable_v1 *stream = NULL;

    if (!tr_kwin_conn_open(&conn, TR_KWIN_WANT_SCREENCAST) || !conn.screencast ||
        conn.screencast_ver < 2u) {
        fprintf(stderr, "[capture] kwin virtual outputs unavailable\n");
        atomic_store(&k->state, -1);
        tr_kwin_conn_close(&conn);
        return NULL;
    }

    /* KWin takes the virtual output size in device pixels and applies scale on top. */
    double scale = k->scale > 0.1f ? (double)k->scale : 1.0;
    int lw = k->width;
    int lh = k->height;
    if (conn.screencast_ver >= 4u) {
        stream = zkde_screencast_unstable_v1_stream_virtual_output_with_description(
            conn.screencast, TR_KWIN_VIRTUAL_NAME, "TailRemote virtual display", lw, lh,
            wl_fixed_from_double(scale), TR_ZKDE_POINTER_EMBEDDED);
    } else {
        stream = zkde_screencast_unstable_v1_stream_virtual_output(
            conn.screencast, TR_KWIN_VIRTUAL_NAME, lw, lh, wl_fixed_from_double(scale),
            TR_ZKDE_POINTER_EMBEDDED);
    }
    zkde_screencast_stream_unstable_v1_add_listener(stream, &k_zstream_listener, &zs);
    if (!wait_zstream(conn.dpy, &zs, 5000)) {
        fprintf(stderr, "[capture] kwin virtual output failed: %s\n",
                zs.error[0] ? zs.error : "timeout");
        atomic_store(&k->state, -1);
    } else {
        fprintf(stderr, "[capture] kwin virtual output %dx%d@%.2f created\n",
                k->width, k->height, scale);
        atomic_store(&k->state, 1);
        while (!atomic_load(&k->stop) && !zs.closed) {
            while (wl_display_prepare_read(conn.dpy) != 0) {
                if (wl_display_dispatch_pending(conn.dpy) < 0) goto out;
            }
            wl_display_flush(conn.dpy);
            struct pollfd pfds[2] = {
                {.fd = wl_display_get_fd(conn.dpy), .events = POLLIN},
                {.fd = k->wake_fd, .events = POLLIN},
            };
            int rc = poll(pfds, 2, 1000);
            if (rc > 0 && (pfds[0].revents & POLLIN)) {
                if (wl_display_read_events(conn.dpy) < 0) goto out;
            } else {
                wl_display_cancel_read(conn.dpy);
            }
            if (wl_display_dispatch_pending(conn.dpy) < 0) break;
            if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        }
    }
out:
    if (stream) zkde_screencast_stream_unstable_v1_close(stream);
    tr_kwin_conn_close(&conn);
    if (atomic_load(&k->state) == 1) atomic_store(&k->state, -1);
    return NULL;
}

static void virtual_keeper_stop_locked(virtual_keeper_t *k) {
    if (!k->running) return;
    atomic_store(&k->stop, true);
    wake(k->wake_fd);
    pthread_join(k->thread, NULL);
    close(k->wake_fd);
    k->wake_fd = -1;
    k->running = false;
}

static bool find_virtual_output(char *out_name, size_t out_cap, float *out_scale) {
    tr_display_t list[TR_KWIN_MAX_OUTPUTS];
    int n = tr_capture_list_displays(list, TR_KWIN_MAX_OUTPUTS);
    for (int i = 0; i < n; i++) {
        if (list[i].headless) {
            snprintf(out_name, out_cap, "%s", list[i].id);
            *out_scale = list[i].scale;
            return true;
        }
    }
    return false;
}

/* KWin creates virtual outputs at scale 1 regardless of the requested scale. */
static void apply_output_scale(const char *name, float scale) {
    char arg[160];
    snprintf(arg, sizeof(arg), "output.%s.scale.%.2f", name, (double)scale);
    const char *argv[] = {"kscreen-doctor", arg, NULL};
    int code = 0;
    if (tr_proc_find_in_path(argv[0])) {
        (void)tr_proc_capture(argv, 3000, 64 * 1024, true, NULL, NULL, &code);
    }
}

int tr_capture_ensure_headless(int width, int height, int fps, float scale,
                               char *out_name, size_t out_cap) {
    (void)fps;
    if (width <= 0) width = 1920;
    if (height <= 0) height = 1080;
    if (scale <= 0.0f) scale = 1.0f;

    virtual_keeper_t *k = &g_virtual;
    pthread_mutex_lock(&k->mu);
    float ds = k->scale - scale;
    bool same = k->running && atomic_load(&k->state) == 1 && k->width == width &&
                k->height == height && ds > -0.01f && ds < 0.01f;
    if (!same) {
        virtual_keeper_stop_locked(k);
        k->width = width;
        k->height = height;
        k->scale = scale;
        k->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        atomic_store(&k->stop, false);
        atomic_store(&k->state, 0);
        if (k->wake_fd < 0 || pthread_create(&k->thread, NULL, virtual_keeper_main, k) != 0) {
            if (k->wake_fd >= 0) close(k->wake_fd);
            k->wake_fd = -1;
            pthread_mutex_unlock(&k->mu);
            return -1;
        }
        k->running = true;
    }

    int rc = -1;
    char name[64] = {0};
    float cur_scale = 1.0f;
    for (int i = 0; i < 100 && atomic_load(&k->state) == 0; i++) usleep(50000);
    if (atomic_load(&k->state) == 1) {
        for (int i = 0; i < 40; i++) {
            if (find_virtual_output(name, sizeof(name), &cur_scale)) {
                rc = 0;
                break;
            }
            usleep(50000);
        }
    }
    if (rc == 0) {
        float d = cur_scale - scale;
        if (d < -0.01f || d > 0.01f) apply_output_scale(name, scale);
        if (out_name && out_cap) snprintf(out_name, out_cap, "%s", name);
    }
    if (rc != 0) virtual_keeper_stop_locked(k);
    pthread_mutex_unlock(&k->mu);
    return rc;
}

int tr_capture_remove_headless(const char *name) {
    (void)name;
    pthread_mutex_lock(&g_virtual.mu);
    virtual_keeper_stop_locked(&g_virtual);
    pthread_mutex_unlock(&g_virtual.mu);
    return 0;
}
