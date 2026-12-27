/*
 * The fake goggles: DJI's libduml_hal.so and libduml_vcodec.so in one file, with what pc_sim uses. The decoder "decodes" on
 * a thread of its own, and the display changes frames on another, at FAKE_HZ, and only gives a frame back when another
 * takes its place, like the real one. Whatever the goggles would refuse, or would hang them, aborts the program.
 *
 * FAKE_LOG   what was on the display, one line per frame: "show <bytes> <last byte>"
 * FAKE_H264  everything the decoder got
 * FAKE_FAIL  vdec: /dev/vdec0 refused; plane: the plane is always busy; busy: busy the first 3 times; mute: the decoder
 *            gives no picture; lazy: only from the second frame on; stuck: stops taking frames at the 5th;
 *            drop: the display throws away one frame in five without a word; crash: SIGSEGV at the 5th;
 *            newest: a refresh for every two frames decoded, which shows only the newest and says nothing of the other;
 *            untimed: the panel does not tell its rate
 */
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define U64(p, o) (*(uint64_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "goggles.c:%d: %s\n", __LINE__, #c); _exit(99); } } while (0)

typedef struct { uint32_t codec, one; int (*empty)(void *, void *), (*begin)(void *, void *), (*ready)(void *, void *);
                 int (*error)(void *, void *, uint32_t); void *owner[4]; } open_cfg;
typedef struct { void **frames, **streams; uint32_t nframes, nstreams; } pool;
typedef struct { uint64_t z0, z1; pool *r; uint32_t scale_w, scale_h, align, x24; uint8_t no_reorder; } start_cfg;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER, refresh = PTHREAD_COND_INITIALIZER;
static open_cfg A;
static pool *R;
static void *unused_frames[64], *input[64], *queue[64], *on_display;
static int nunused, ninput, nqueue, received, refreshes, blended, ion, display, vdec, started, plane_asks;
static int (*done)(void *, int8_t, void *, void *);
static void *done_owner;
static __thread int in_callback;
static FILE *shown, *h264;

static int fails(const char *which) { const char *f = getenv("FAKE_FAIL"); return f && !strcmp(f, which); }

static void *decode(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&mu);
        while (!ninput || !nunused || (fails("stuck") && received >= 5)) pthread_cond_wait(&cv, &mu);
        void *f = input[0], *q = unused_frames[0];
        memmove(input, input + 1, sizeof *input * (size_t)--ninput);
        int mute = fails("mute") || (fails("lazy") && !received);
        if (!mute) memmove(unused_frames, unused_frames + 1, sizeof *unused_frames * (size_t)--nunused);
        received++;
        pthread_mutex_unlock(&mu);
        if (fails("crash") && received == 5) raise(11);
        uint32_t n = U32(f, 0x40);
        const uint8_t *b = PTR(f, 0x20);
        if (h264) { fwrite(b, 1, n, h264); fflush(h264); }
        uint32_t last = b[n - 1];
        uint64_t stamp = U64(f, 0x1c0);
        in_callback = 1;
        A.empty(A.owner[0], f);
        if (!mute) {
            U32(q, 0x50) = 2048 * 1080; U32(q, 0x6c) = 2048 * 540; U64(q, 0x30) = stamp;
            uint32_t *y = PTR(q, 0x20);
            y[0] = n; y[1] = last;
            A.begin(A.owner[1], q);
            A.ready(A.owner[2], q);
        }
        in_callback = 0;
        pthread_mutex_lock(&mu);
        if (received % 2 == 0) { refreshes++; pthread_cond_signal(&refresh); }
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

static void *scan(void *arg) {
    (void)arg;
    const char *hz = getenv("FAKE_HZ");
    for (;;) {
        int newest = fails("newest");
        if (!newest) usleep((useconds_t)(1000000 / (hz ? atoi(hz) : 500)));
        pthread_mutex_lock(&mu);
        while (newest && !refreshes) pthread_cond_wait(&refresh, &mu);
        if (newest) refreshes--;
        void *old = NULL;
        if (newest && nqueue) { queue[0] = queue[nqueue - 1]; nqueue = 1; }
        if (nqueue) {
            old = on_display;
            on_display = queue[0];
            memmove(queue, queue + 1, sizeof *queue * (size_t)--nqueue);
            const uint32_t *y = PTR(on_display, 0x20);
            if (shown) { fprintf(shown, "show %u %u\n", y[0], y[1]); fflush(shown); }
        }
        pthread_mutex_unlock(&mu);
        if (old) done(&display, 4, old, done_owner);
    }
    return NULL;
}

int duss_hal_attach_vdec(void) { return 0; }
int duss_hal_detach_vdec(void) { return 0; }
int duss_hal_attach_ion_mem(void) { return 0; }
int duss_hal_detach_ion_mem(void) { return 0; }
int duss_hal_attach_disp(void) { return 0; }
int duss_hal_detach_disp(void) { return 0; }

int duss_hal_initialize(void **t) {
    REQUIRE(!started++);
    REQUIRE(!strcmp(t[0], "/dev/vdec0") && t[1] && t[2] && !strcmp(t[4], "/dev/ion0") && !strcmp(t[8], "/dev/dji_display") && !t[12]);
    if (getenv("FAKE_LOG")) shown = fopen(getenv("FAKE_LOG"), "w");
    if (getenv("FAKE_H264")) h264 = fopen(getenv("FAKE_H264"), "w");
    return 0;
}

int duss_hal_device_open(const char *name, void *cfg, void **h) {
    REQUIRE(started);
    if (!strcmp(name, "/dev/vdec0")) {
        if (fails("vdec")) return -1001;
        REQUIRE(!vdec && display);           /* only once, and after the display */
        memcpy(&A, cfg, sizeof A);
        REQUIRE(!A.codec && A.one == 1 && A.empty && A.begin && A.ready && A.error);
        vdec = 1; *h = &vdec;
    } else if (!strcmp(name, "/dev/ion0")) *h = &ion;
    else *h = &display;
    return 0;
}

int duss_hal_device_start(void *h, void *cfg) {
    pthread_t t;
    if (h != &vdec) { ion = 1; return 0; }
    start_cfg *l = cfg;
    REQUIRE(l->align == 256 && l->no_reorder == 1 && !l->scale_w && !l->scale_h && l->r->nframes >= 4 && l->r->nstreams);
    R = l->r;
    for (uint32_t i = 0; i < R->nframes; i++) {
        void *q = R->frames[i];
        REQUIRE(U32(q, 0x28) == 2 && U32(q, 0x38) == 1920 && U32(q, 0x3c) == 1080 && U32(q, 0x40) == 2048 && U32(q, 0x4c) == 1080);
        REQUIRE(U32(q, 0x5c) == 2048 && U32(q, 0x60) == 2048 * 1080 && U32(q, 0x68) == 540 && U32(q, 0xb0) == 2 && PTR(q, 0x20));
    }
    pthread_create(&t, NULL, decode, NULL);
    pthread_create(&t, NULL, scan, NULL);
    return 0;
}

int duss_hal_mem_alloc(void *h, void **mem, uint32_t n, uint32_t align, uint32_t a, uint32_t b) {
    REQUIRE(h == &ion && ion && align == 0x80 && !a && !b && (n == 1u << 20 || n >= 2048 * 1088 * 3 / 2));
    return (*mem = calloc(1, n)) ? 0 : -1;
}
int duss_hal_mem_map(void *mem, void **va) { *va = mem; return 0; }

int duss_hal_display_open(void *h, void **d, uint8_t vop) { REQUIRE(h == &display && !vop); display = 1; *d = &display; return 0; }
int duss_hal_display_aquire_plane(void *d, uint8_t mode, int8_t *plane) {
    REQUIRE(d == &display && mode == 6 && *plane == 4);
    return fails("plane") || (fails("busy") && ++plane_asks <= 3) ? -1005 : 0;
}
int duss_hal_display_plane_blending_set(void *d, int8_t plane, void *cfg) {
    const uint8_t *b = cfg;
    REQUIRE(d == &display && plane == 4 && b[0] == 1 && b[1] == 1 && U32(cfg, 4) == 255 && !b[9]);
    blended = 1;
    return 0;
}
int duss_hal_display_register_frame_cycle_callback(void *d, int8_t plane, void *f, void *owner) {
    REQUIRE(d == &display && plane == 4);
    *(void **)&done = f; done_owner = owner;
    return 0;
}

int duss_hal_display_timing_detail_get(void *d, uint32_t *t) {
    static const uint32_t panel[14] = { 148500, 1920, 2008, 2052, 2200, 0, 1080, 1084, 1089, 1125 };
    REQUIRE(d == &display);
    if (fails("untimed")) return -1;
    memcpy(t, panel, sizeof panel);
    return 0;
}

int duss_hal_display_push_frame(void *d, int8_t plane, void *q) {
    static int n;
    REQUIRE(d == &display && plane == 4 && blended && done);
    pthread_mutex_lock(&mu);
    REQUIRE(q != on_display && nqueue < 6);
    for (int i = 0; i < nqueue; i++) REQUIRE(queue[i] != q);
    for (int i = 0; i < nunused; i++) REQUIRE(unused_frames[i] != q);
    if (!(fails("drop") && ++n % 5 == 0)) queue[nqueue++] = q;
    pthread_mutex_unlock(&mu);
    return 0;
}

int duss_hal_vdec_decstrm(void *h, void *request) {
    void **p = request;
    REQUIRE(h == &vdec && !in_callback);    /* from inside a callback, the real one hangs */
    pthread_mutex_lock(&mu);
    if (p[0]) {
        int ours = 0;
        for (uint32_t i = 0; i < R->nframes; i++) ours |= R->frames[i] == p[0];
        REQUIRE(ours && p[0] != on_display);
        for (int i = 0; i < nunused; i++) REQUIRE(unused_frames[i] != p[0]);
        unused_frames[nunused++] = p[0];
    } else {
        REQUIRE(p[1] && U32(p[1], 0x40) && U32(p[1], 0x40) <= 1u << 20 && ninput < (int)R->nstreams);
        for (int i = 0; i < ninput; i++) REQUIRE(input[i] != p[1]);
        input[ninput++] = p[1];
    }
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    return 0;
}
