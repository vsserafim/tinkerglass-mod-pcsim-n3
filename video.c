/*
 * video.c: H.264 to the goggles' display with no copy. The hardware decoder (VC8000D, /dev/vdec0) writes the picture as
 * NV12 into an ION buffer, and that same buffer goes to the VIDEO0 plane, below DJI's UI. All of it through DJI's HAL,
 * loaded at run time.
 *
 * It is a trimmed version of bridge/hwdec.c and bridge/dispout.c of PC Display (AGPL-3.0-or-later, commit 51423e0), which
 * runs on the Goggles 3, without HEVC, panel or stereo. From OpenN3Display (GPL-3.0-or-later, commit a5dc3e0), proven on
 * the N3, come the order things are opened in, "only the newest frame" before the display and the debug_hub functions.
 *
 * The path of a frame: in the decoder -> ready, waiting for the display -> with the display -> to be returned -> in the
 * decoder. A thread of its own returns them: calling the decoder from inside one of its callbacks deadlocks it.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "video.h"

#define STREAMS 8                        /* buffers for the H.264 */
#define FRAMES 12                      /* and for the pictures */
/* Pictures with the display. One that takes the newest at each refresh, and gives the others back only at the next one,
 * holds 4 places with 120 a second at 60 Hz, and one is to spare. The real N3 seems to give them back sooner: with 3 it
 * took 100 a second and skipped none. */
#define QUEUED 5
#define QUEUED_IN_LINE 2               /* if it shows them all, one by one: the one shown and the next. With one it freezes */
#define STRIDE 2048                      /* bytes per row: the plane only takes multiples of 256 */
#define VIDEO0 4
#define PLANE_MODE 6
#define NV12 2

/* the HAL's descriptors: their size and where each field is */
#define STREAM_SIZE 0x1c8
#define STREAM_MEM 0x20
#define STREAM_WIDTH 0x30
#define STREAM_HEIGHT 0x34
#define STREAM_BYTES 0x40
#define STREAM_TIME 0x1c0
#define FRAME_SIZE 0x330
#define FRAME_MEM 0x20
#define FRAME_FORMAT 0x28
#define FRAME_TIME 0x30
#define FRAME_WIDTH 0x38
#define FRAME_HEIGHT 0x3c
#define FRAME_STRIDE 0x40
#define FRAME_Y_HEIGHT 0x4c
#define FRAME_Y_BYTES 0x50             /* this and UV_BYTES at 0: the buffer comes back empty */
#define FRAME_UV_STRIDE 0x5c
#define FRAME_UV_OFFSET 0x60
#define FRAME_UV_HEIGHT 0x68
#define FRAME_UV_BYTES 0x6c
#define FRAME_PLANES 0xb0
#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define U64(p, o) (*(uint64_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))

typedef struct { const char *name; void *attach, *detach, *reserved; } device;
typedef struct { void **frames, **streams; uint32_t nframes, nstreams; } pool;
typedef struct __attribute__((packed)) {
    uint32_t codec, one;                 /* 0: H.264 */
    void *stream_empty, *frame_begin, *frame_ready, *error;
    void *owner[4];
    uint8_t rest[0x50 - 72];
} vdec_open_cfg;
typedef struct __attribute__((packed)) {
    uint64_t z0, z1;
    pool *r;
    uint32_t scale_w, scale_h, alignment, x24;
    uint8_t no_reorder, z29[3];      /* each picture leaves as soon as it is ready: there are no B frames */
    uint32_t x2c;
} vdec_start_cfg;
typedef struct __attribute__((packed)) {
    uint8_t enabled, global_alpha, pre, z0;
    uint32_t alpha;
    uint8_t count, order, z1[2];
    uint32_t position;
    int32_t x, y;
} blending;                              /* without it the plane is on and throws every frame away */
typedef int (*display_callback)(void *, int8_t, void *, void *);

static struct {
    int (*initialize)(device *);
    int (*device_open)(const char *, void *, void **);
    int (*device_start)(void *, void *);
    int (*mem_alloc)(void *, void **, uint32_t, uint32_t, uint32_t, uint32_t);
    int (*mem_map)(void *, void **);
    int (*display_open)(void *, void **, uint8_t);
    int (*aquire_plane)(void *, uint8_t, int8_t *);
    int (*blending_set)(void *, int8_t, void *);
    int (*frame_cycle)(void *, int8_t, display_callback, void *);
    int (*push_frame)(void *, int8_t, void *);
    int (*timing_get)(void *, uint32_t *);   /* may be missing: it is only for the log */
    int (*decstrm)(void *, void *);
} H;

enum place { IN_DECODER, READY, ON_DISPLAY, TO_RETURN };

static struct {
    void *ion, *display_device, *display, *vdec;
    int8_t plane;
    int busy;
    char error[96];
    pool r;
    void *stream[STREAMS], *stream_va[STREAMS], *frame[FRAMES];
    pthread_mutex_t mu;                 /* guards everything below */
    pthread_cond_t stream_free, work;
    int stream_used[STREAMS];
    enum place place[FRAMES];
    uint64_t turn[FRAMES], turns;       /* the order they went to the display in */
    int display_moved;
    int room, in_line;                  /* how many the display may hold; refreshes in a row that dropped nothing */
    video_stats c;
    uint64_t us_sum;
    uint32_t us_n;
    pthread_mutex_t mu_display;            /* one push at a time, in order; never taken while holding mu */
} V = { .room = QUEUED, .mu = PTHREAD_MUTEX_INITIALIZER, .mu_display = PTHREAD_MUTEX_INITIALIZER,
        .stream_free = PTHREAD_COND_INITIALIZER, .work = PTHREAD_COND_INITIALIZER };

const char *video_error(void) { return V.error; }
int video_busy(void) { return V.busy; }

__attribute__((format(printf, 1, 2))) static int failed(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vsnprintf(V.error, sizeof V.error, fmt, a);
    va_end(a);
    log_line("video: %s", V.error);
    return -1;
}

/* The HAL only gives a number. The system says whether it was a missing permission. */
static int no_device(const char *name, int r) {
    int fd = open(name, O_RDWR | O_CLOEXEC);
    const char *reason = fd < 0 ? strerror(errno) : "opens outside the HAL";
    if (fd >= 0) close(fd);
    return failed("%s refused: %d (%s)", name, r, reason);
}

/* DJI's video library watches a debug folder through these functions and aborts when it cannot reach it. Defined here,
 * with -Wl,--export-dynamic in mod.json, they are the ones it finds. From OpenN3Display. */
#define EXPORTED __attribute__((visibility("default")))
EXPORTED int debug_hub_init(void **out, void *cfg) {
    static char nothing[256];
    (void)cfg;
    if (out) *out = nothing;
    return 0;
}
EXPORTED int debug_hub_deinit(void *h) { (void)h; return 0; }
EXPORTED int debug_hub_dump_stream_buffer(void *h) { (void)h; return 0; }
EXPORTED int debug_hub_dump_frame_buffer(void *h) { (void)h; return 0; }

/* ---- the frames ---- */

static void give_back(int i) {           /* holding mu */
    V.place[i] = TO_RETURN;
    pthread_cond_signal(&V.work);
}

static int index_of(const void *desc) {
    for (int i = 0; i < FRAMES; i++) if (V.frame[i] == desc) return i;
    return -1;
}

/* Gives the display the ready frame, if it has room. `fresh` takes the place of the one waiting: delay does not add up. */
static void present(int fresh) {
    pthread_mutex_lock(&V.mu_display);
    pthread_mutex_lock(&V.mu);
    int on_display = 0, next = fresh;
    for (int i = 0; i < FRAMES; i++) {
        if (V.place[i] == ON_DISPLAY) on_display++;
        if (V.place[i] != READY || i == fresh) continue;
        if (fresh < 0) next = i;
        else { V.c.skipped++; give_back(i); }
    }
    if (next >= 0 && on_display < V.room) { V.place[next] = ON_DISPLAY; V.turn[next] = ++V.turns; }
    else next = -1;
    pthread_mutex_unlock(&V.mu);
    if (next >= 0) {
        int r = H.push_frame(V.display, V.plane, V.frame[next]);      /* the display may call back from in here */
        if (r) {
            pthread_mutex_lock(&V.mu);
            if (V.c.errors++ < 20) log_line("video: the display refused a frame: %d", r);
            give_back(next);
            pthread_mutex_unlock(&V.mu);
        }
    }
    pthread_mutex_unlock(&V.mu_display);
}

/* The display is done with a frame. Older ones it still had were thrown away without a word: unless they are collected,
 * the decoder runs out of buffers. */
static int display_done(void *display, int8_t plane, void *desc, void *owner) {
    (void)display; (void)plane; (void)owner;
    pthread_mutex_lock(&V.mu);
    int this_one = index_of(desc);
    if (this_one >= 0 && V.place[this_one] == ON_DISPLAY) {
        int older = 0, newer = 0;
        for (int i = 0; i < FRAMES; i++) {
            if (V.place[i] != ON_DISPLAY) continue;
            if (V.turn[i] > V.turn[this_one]) { newer++; continue; }
            if (i == this_one) V.c.shown++; else { V.c.dropped++; older++; }
            give_back(i);
        }
        /* three or more waiting, and time after time none dropped: this display keeps a line, and a line is delay */
        V.in_line = newer >= 3 && !older ? V.in_line + 1 : 0;
        if (V.in_line == 4 && V.room != QUEUED_IN_LINE) {
            V.room = QUEUED_IN_LINE;
            log_line("video: the display shows every frame in line: at most %d with it from now on", V.room);
        }
        V.display_moved = 1;
        pthread_cond_signal(&V.work);
    }
    pthread_mutex_unlock(&V.mu);
    return 0;
}

static int give_to_decoder(int i) { void *p[2] = { V.frame[i], NULL }; return H.decstrm(V.vdec, p); }

static void *returner(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&V.mu);
        int i, moved;
        for (;;) {
            for (i = 0; i < FRAMES && V.place[i] != TO_RETURN; i++) { }
            if (i < FRAMES || V.display_moved) break;
            pthread_cond_wait(&V.work, &V.mu);
        }
        if (i < FRAMES) V.place[i] = IN_DECODER;
        moved = V.display_moved;
        V.display_moved = 0;
        pthread_mutex_unlock(&V.mu);
        int r = i < FRAMES ? give_to_decoder(i) : 0;
        if (r) log_line("video: the decoder did not take a buffer back: %d", r);
        if (moved) present(-1);
    }
    return NULL;
}

/* ---- the decoder's callbacks ---- */

static int stream_empty(void *owner, void *desc) {
    (void)owner;
    pthread_mutex_lock(&V.mu);
    for (int i = 0; i < STREAMS; i++) if (V.stream[i] == desc) V.stream_used[i] = 0;
    pthread_cond_signal(&V.stream_free);
    pthread_mutex_unlock(&V.mu);
    return 0;
}

static int frame_begin(void *owner, void *desc) { (void)owner; (void)desc; return 0; }

static int frame_ready(void *owner, void *desc) {
    (void)owner;
    int i = index_of(desc);
    if (i < 0) { log_line("video: unknown frame from the decoder"); return 0; }
    int empty = !U32(desc, FRAME_Y_BYTES) || !U32(desc, FRAME_UV_BYTES);
    uint32_t us = (uint32_t)(now_us() - U64(desc, FRAME_TIME));
    pthread_mutex_lock(&V.mu);
    if (empty) give_back(i);
    else {
        V.place[i] = READY;
        V.us_sum += us; V.us_n++;
        if (us > V.c.us_worst) V.c.us_worst = us;
        if (!V.c.decoded++)
            log_line("video: first picture after %u us: format %u, %ux%u, stride %u, chroma at %u", us, U32(desc, FRAME_FORMAT),
                     U32(desc, FRAME_WIDTH), U32(desc, FRAME_HEIGHT), U32(desc, FRAME_STRIDE), U32(desc, FRAME_UV_OFFSET));
    }
    pthread_mutex_unlock(&V.mu);
    if (!empty) present(i);
    return 0;
}

static int decoder_error(void *owner, void *desc, uint32_t which) {
    (void)owner; (void)desc;
    pthread_mutex_lock(&V.mu);
    if (V.c.errors++ < 20) log_line("video: decoder error %u", which);
    pthread_mutex_unlock(&V.mu);
    return 0;
}

/* ---- opening ---- */

static int load(void) {
    void *hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    void *vc = hal ? dlopen("libduml_vcodec.so", RTLD_NOW | RTLD_GLOBAL) : NULL;
    if (!vc) return failed("DJI's video library: %s", dlerror());
#define GET(lib, field, name) if (!(*(void **)&field = dlsym(lib, name))) return failed("missing %s", name)
    GET(hal, H.initialize, "duss_hal_initialize");
    GET(hal, H.device_open, "duss_hal_device_open");
    GET(hal, H.device_start, "duss_hal_device_start");
    GET(hal, H.mem_alloc, "duss_hal_mem_alloc");
    GET(hal, H.mem_map, "duss_hal_mem_map");
    GET(hal, H.display_open, "duss_hal_display_open");
    GET(hal, H.aquire_plane, "duss_hal_display_aquire_plane");
    GET(hal, H.blending_set, "duss_hal_display_plane_blending_set");
    GET(hal, H.frame_cycle, "duss_hal_display_register_frame_cycle_callback");
    GET(hal, H.push_frame, "duss_hal_display_push_frame");
    GET(vc, H.decstrm, "duss_hal_vdec_decstrm");
    static device t[4] = { { .name = "/dev/vdec0" }, { .name = "/dev/ion0" }, { .name = "/dev/dji_display" } };
    GET(vc, t[0].attach, "duss_hal_attach_vdec");
    GET(vc, t[0].detach, "duss_hal_detach_vdec");
    GET(hal, t[1].attach, "duss_hal_attach_ion_mem");
    GET(hal, t[1].detach, "duss_hal_detach_ion_mem");
    GET(hal, t[2].attach, "duss_hal_attach_disp");
    GET(hal, t[2].detach, "duss_hal_detach_disp");
#undef GET
    *(void **)&H.timing_get = dlsym(hal, "duss_hal_display_timing_detail_get");
    int r = H.initialize(t);
    return r ? failed("DJI's video library did not start: %d", r) : 0;
}

/* The panel's own rate, for the log: kHz, then columns (shown, sync from, to, all, skew) and rows (the same). */
static void log_panel(void) {
    uint32_t t[64] = { 0 };              /* the HAL writes 56 bytes */
    int r = H.timing_get ? H.timing_get(V.display, t) : -1;
    if (r || !t[4] || !t[9]) { log_line("video: the panel does not tell its rate: %d", r); return; }
    log_line("video: the panel runs at %.2f Hz: %u kHz, columns %u %u %u %u, rows %u %u %u %u", t[0] * 1e3 / ((double)t[4] * t[9]),
             t[0], t[1], t[2], t[3], t[4], t[6], t[7], t[8], t[9]);
}

int video_open_display(void) {
    uint32_t zero = 0;
    int r;
    if (!V.display) {
        if (load() < 0) return -1;
        if ((r = H.device_open("/dev/ion0", &zero, &V.ion)) || (r = H.device_start(V.ion, &zero))) return no_device("/dev/ion0", r);
        if ((r = H.device_open("/dev/dji_display", &zero, &V.display_device)) ||
            (r = H.display_open(V.display_device, &V.display, 0))) return no_device("/dev/dji_display", r);
        log_panel();
    }
    V.plane = VIDEO0;
    r = H.aquire_plane(V.display, PLANE_MODE, &V.plane);
    V.busy = r != 0;
    if (r) { snprintf(V.error, sizeof V.error, "the video plane is in use: %d", r); return -1; }
    if (V.plane != VIDEO0) return failed("got plane %d instead of the video plane", V.plane);
    blending m = { .enabled = 1, .global_alpha = 1, .alpha = 255 };
    if ((r = H.blending_set(V.display, V.plane, &m))) return failed("the video plane was not set up: %d", r);
    if ((r = H.frame_cycle(V.display, V.plane, display_done, NULL))) return failed("no news from the display: %d", r);
    log_line("video: the video plane is ours");
    return 0;
}

static void *buffer(size_t desc_size, int where, uint32_t bytes, void **va) {
    void *d = calloc(1, desc_size);
    *va = NULL;
    if (!d || H.mem_alloc(V.ion, (void **)((uint8_t *)d + where), bytes, 0x80, 0, 0) || H.mem_map(PTR(d, where), va) || !*va) return NULL;
    return d;
}

int video_open_decoder(void) {
    int r;
    const uint32_t rows = (HEIGHT + 15) / 16 * 16, bytes = (STRIDE * rows * 3 / 2 + 2 * 4096 - 1) / 4096 * 4096;
    for (int i = 0; i < STREAMS; i++) {
        void *f = V.stream[i] = buffer(STREAM_SIZE, STREAM_MEM, MAX_AU, &V.stream_va[i]);
        if (!f) return failed("no memory for stream buffer %d", i);
        U32(f, STREAM_WIDTH) = WIDTH;
        U32(f, STREAM_HEIGHT) = HEIGHT;
    }
    for (int i = 0; i < FRAMES; i++) {
        void *va, *q = V.frame[i] = buffer(FRAME_SIZE, FRAME_MEM, bytes, &va);
        if (!q) return failed("no memory for frame buffer %d", i);
        U32(q, FRAME_FORMAT) = NV12;
        U32(q, FRAME_WIDTH) = WIDTH;
        U32(q, FRAME_HEIGHT) = U32(q, FRAME_Y_HEIGHT) = HEIGHT;
        U32(q, FRAME_STRIDE) = U32(q, FRAME_UV_STRIDE) = STRIDE;
        U32(q, FRAME_UV_OFFSET) = STRIDE * HEIGHT;
        U32(q, FRAME_UV_HEIGHT) = HEIGHT / 2;
        U32(q, FRAME_PLANES) = 2;
    }
    vdec_open_cfg a = { .one = 1, .stream_empty = (void *)stream_empty, .frame_begin = (void *)frame_begin,
                    .frame_ready = (void *)frame_ready, .error = (void *)decoder_error,
                    .owner = { &V, &V, &V, &V } };
    if ((r = H.device_open("/dev/vdec0", &a, &V.vdec))) return no_device("/dev/vdec0", r);
    V.r = (pool){ V.frame, V.stream, FRAMES, STREAMS };
    vdec_start_cfg l = { .r = &V.r, .alignment = 256, .no_reorder = 1 };
    if ((r = H.device_start(V.vdec, &l))) return failed("the decoder did not start: %d", r);
    for (int i = 0; i < FRAMES; i++)
        if ((r = give_to_decoder(i))) return failed("the decoder refused frame buffer %d: %d", i, r);
    pthread_t t;
    if ((r = pthread_create(&t, NULL, returner, NULL))) return failed("no thread: %s", strerror(r));
    pthread_detach(t);
    log_line("video: the decoder is ready");
    return 0;
}

/* ---- using ---- */

int video_send(const uint8_t *au, size_t n) {
    if (!n || n > MAX_AU) return -1;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 200 * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
    int i, r = 0;
    pthread_mutex_lock(&V.mu);
    for (;;) {
        for (i = 0; i < STREAMS && V.stream_used[i]; i++) { }
        if (i < STREAMS || r) break;
        r = pthread_cond_timedwait(&V.stream_free, &V.mu, &deadline);
    }
    if (i < STREAMS) V.stream_used[i] = 1;
    pthread_mutex_unlock(&V.mu);
    if (i == STREAMS) { log_line("video: the decoder stopped taking frames"); return -1; }
    memcpy(V.stream_va[i], au, n);
    U32(V.stream[i], STREAM_BYTES) = (uint32_t)n;
    U64(V.stream[i], STREAM_TIME) = now_us();
    void *p[2] = { NULL, V.stream[i] };
    if ((r = H.decstrm(V.vdec, p))) {
        log_line("video: the decoder refused a frame: %d", r);
        stream_empty(NULL, V.stream[i]);
        return -1;
    }
    return 0;
}

void video_read_stats(video_stats *c) {
    pthread_mutex_lock(&V.mu);
    *c = V.c;
    c->us_avg = V.us_n ? (uint32_t)(V.us_sum / V.us_n) : 0;
    V.us_sum = 0; V.us_n = 0; V.c.us_worst = 0;
    pthread_mutex_unlock(&V.mu);
}
