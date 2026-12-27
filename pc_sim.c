/*
 * pc_sim: the Goggles N3 as the PC's screen, to fly in a simulator.
 *
 * Listens on the TCP port of Visor's PC Sim and speaks its protocol, which the VTX of Goggles Utils sends. The PC connects
 * and sends 16 bytes: "VMS2" or "VMS3", the width, the height and the frames per second. The goggles answer "R". From then
 * on each frame is its size in 4 bytes and one H.264 access unit, and a size of 0 is only a sign of life. With "VMS3" the
 * goggles send one VHUD line of statistics per second.
 *
 * It hides DJI's UI with core.display's lease and shows the video on the plane below (video.c). The Back button leaves.
 * If this program dies, the kernel drops the lease and DJI's UI comes back by itself.
 *
 * One thread reads the network and the button, and never waits without watching the button. Whatever goes wrong becomes a
 * sentence on the mod's page, which stays there after the program leaves, and the details go to pc_sim.log.
 *
 * The lease and the order of things come from bridge/pcdisplay_bridge.c of PC Display (AGPL-3.0-or-later, commit 51423e0),
 * and the new connection that takes over from the old one, from OpenN3Display (GPL-3.0-or-later, commit a5dc3e0).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "tg_status.h"
#include "video.h"
#include "waiting_h264.h"

#define PORT 9153
#define MAX_FRAME (16u << 20)        /* above this it is not a frame: the stream is lost */
#define SILENCE_MS 5000                /* the PC gives a sign of life every second */
#define LOG_MAX (1L << 20)
#ifndef KEYS_DEV                          /* the tests use another one */
#define KEYS_DEV TG_PATH_INPUT_DIR "/" TG_KEY_BACK_DEV
#endif
#ifndef PLANE_WAIT_MS
#define PLANE_WAIT_MS 25000          /* as Analog FPV, which shares the plane with DJI on the N3 */
#endif

static volatile sig_atomic_t g_quit;
static int g_keys = -1, g_listen = -1, g_lease = -1;
static int g_log = -1;
static uint64_t g_start;

uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/* ---- what gets written: the log and the mod's page ---- */

static const char *run_path(char *p, size_t n, const char *name) {
    const char *d = getenv("TG_RUN_DIR");
    snprintf(p, n, "%s/%s", d && *d ? d : TG_PATH_RUN "/serafim_pc_sim", name);
    return p;
}

void log_line(const char *fmt, ...) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static long written;
    char l[400];
    int n = snprintf(l, sizeof l, "%.3f ", (double)(now_us() - g_start) / 1e6);
    va_list a;
    va_start(a, fmt);
    n += vsnprintf(l + n, sizeof l - (size_t)n - 1, fmt, a);
    va_end(a);
    if (n > (int)sizeof l - 2) n = (int)sizeof l - 2;
    l[n++] = '\n';
    pthread_mutex_lock(&mu);
    if (g_log >= 0 && written < LOG_MAX) { (void)!write(g_log, l, (size_t)n); written += n; }
    pthread_mutex_unlock(&mu);
}

/* `live`: the sentence only holds while this program runs. Otherwise it stays until the next time. */
__attribute__((format(printf, 4, 5)))
static void say(int live, const char *tone, const char *value, const char *fmt, ...) {
    char p[300], t[512], d[TG_STATUS_TEXT];
    va_list a;
    va_start(a, fmt);
    vsnprintf(d, sizeof d, fmt, a);
    va_end(a);
    int n = live ? tg_status_self(t, sizeof t) : 0;
    if (n < 0 || n >= (int)sizeof t) return;
    snprintf(t + n, sizeof t - (size_t)n, "tone=%s\nvalue=%s\ndetail=%s\n", tone, value, d);
    if (tg_status_store(run_path(p, sizeof p, TG_HOME_STATUS), t) < 0) log_line("cannot write the status: %s", strerror(errno));
}

/* ---- DJI's UI ---- */

static const char *display_path(char *p, size_t n, const char *file) {
    const char *d = getenv("TG_RUN_ROOT");
    snprintf(p, n, "%s/%s", d && *d ? d : TG_PATH_RUN, file);
    return p;
}

static int ui_hidden(void) {
    char p[300], b[16] = "";
    int fd = open(display_path(p, sizeof p, TG_FILE_GUI_HIDDEN), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    (void)!read(fd, b, sizeof b - 1);
    close(fd);
    return !strcmp(b, "alpha=0\n");
}

static void ui_restore(void) {
    char p[300];
    if (g_lease < 0) return;
    unlink(display_path(p, sizeof p, TG_FILE_GUI_HIDE));
    close(g_lease);
    g_lease = -1;
    for (int i = 0; i < 25 && ui_hidden(); i++) usleep(20000);
}

/* core.display's lease. The mod's page, which has just opened us, may still hold it. core.display deletes the file of
 * whoever left, and that can fall between our open and our flock: the lease only counts on the file that is there. */
static const char *ui_hide(void) {
    char p[300], line[64];
    display_path(p, sizeof p, TG_FILE_GUI_HIDE);
    for (int i = 0; i < 100 && g_lease < 0 && !g_quit; i++) {
        struct stat mine, there;
        int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        if (fd < 0) return "no tinkerglass display service";
        if (!flock(fd, LOCK_EX | LOCK_NB) && !fstat(fd, &mine) && !stat(p, &there) && mine.st_dev == there.st_dev && mine.st_ino == there.st_ino) g_lease = fd;
        else { close(fd); usleep(50000); }
    }
    if (g_lease < 0) return "another app has the screen";
    int n = snprintf(line, sizeof line, "%d alpha=0", (int)getpid());
    memset(line + n, ' ', sizeof line - (size_t)n);
    line[sizeof line - 1] = '\n';
    if (ftruncate(g_lease, 0) || pwrite(g_lease, line, sizeof line, 0) != (ssize_t)sizeof line) return "cannot ask for the screen";
    for (int i = 0; i < 100; i++) {     /* core.display looks every 20 ms */
        if (ui_hidden()) return NULL;
        usleep(20000);
    }
    return "the goggles' UI did not hide";
}

/* ---- leaving ---- */

static void finish(int code) __attribute__((noreturn));
static void finish(int code) {
    if (g_listen >= 0) close(g_listen);
    ui_restore();
    log_line("bye (%d)", code);
    _exit(code);                      /* without DJI's destructors, which hang */
}

__attribute__((format(printf, 1, 2), noreturn)) static void give_up(const char *fmt, ...) {
    char m[TG_STATUS_TEXT];
    va_list a;
    va_start(a, fmt);
    vsnprintf(m, sizeof m, fmt, a);
    va_end(a);
    log_line("giving up: %s", m);
    say(0, "red", "Did not start", "%s", m);
    finish(1);
}

static void on_signal(int s) { (void)s; g_quit = 1; }

static void on_crash(int s) {
    char m[] = "crashed: signal 00\n";
    m[sizeof m - 4] = (char)('0' + s / 10 % 10);
    m[sizeof m - 3] = (char)('0' + s % 10);
    if (g_log >= 0) (void)!write(g_log, m, sizeof m - 1);
    signal(s, SIG_DFL);
    raise(s);
}

/* ---- waiting, always with an eye on the button ---- */

enum { ARRIVED, NOTHING, QUIT, NEW_PC, END };

/* Leaves when Back is released, and only if it was pressed here: released with DJI's UI already back, it would act there. */
static void read_keys(void) {
    static int pressed;
    struct input_event e;
    ssize_t n;
    while ((n = read(g_keys, &e, sizeof e)) == (ssize_t)sizeof e) {
        if (e.type != EV_KEY || e.code != TG_KEY_BACK_CODE) continue;
        if (e.value == 1) pressed = 1;
        else if (!e.value && pressed) { log_line("Back"); g_quit = 1; }
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    log_line("the buttons are gone");   /* without them there would be no way out */
    g_quit = 1;
}

/* Up to `ms` for something on `fd`, which can be -1. When `fd` is a PC, someone new at the port counts too. */
static int wait_for(int fd, int ms) {
    uint64_t deadline = now_us() + (uint64_t)ms * 1000;
    while (!g_quit) {
        uint64_t t = now_us();
        int left = t < deadline ? (int)((deadline - t + 999) / 1000) : 0;
        struct pollfd p[3] = { { g_keys, POLLIN, 0 }, { fd, POLLIN, 0 }, { fd >= 0 && fd != g_listen ? g_listen : -1, POLLIN, 0 } };
        int n = poll(p, 3, left < 200 ? left : 200);
        if (n < 0 && errno != EINTR) { log_line("poll: %s", strerror(errno)); return QUIT; }
        if (n <= 0) { if (!left) return NOTHING; continue; }
        if (p[0].revents) read_keys();
        if (g_quit) break;
        if (p[2].revents) return NEW_PC;
        if (p[1].revents) return ARRIVED;
    }
    return QUIT;
}

static int read_all(int fd, void *to, size_t n, int ms) {
    for (uint8_t *p = to; n;) {
        int r = wait_for(fd, ms);
        if (r != ARRIVED) return r;
        ssize_t k = recv(fd, p, n, MSG_DONTWAIT);
        if (k > 0) { p += k; n -= (size_t)k; }
        else if (!k || (errno != EAGAIN && errno != EINTR)) return END;
    }
    return ARRIVED;
}

/* ---- the PC ---- */

static uint32_t u32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Does the frame start from scratch, without needing an earlier one? */
static int has_idr(const uint8_t *au, size_t n) {
    for (size_t i = 0; i + 3 < n; i++) {
        if (au[i] || au[i + 1] || au[i + 2] != 1) continue;
        int type = au[i + 3] & 0x1f;
        if (type >= 1 && type <= 5) return type == 5;
        i += 3;
    }
    return 0;
}

static void show_waiting(void) { (void)video_send(waiting_h264, waiting_h264_len); }

static uint8_t g_au[MAX_AU];

static const char *serve(int fd) {
    uint8_t c[16];
    int r = read_all(fd, c, sizeof c, 2000);
    if (r != ARRIVED) return "it said nothing";
    uint32_t w = u32(c + 4), h = u32(c + 8), fps = u32(c + 12);
    if (memcmp(c, "VMS2", 4) && memcmp(c, "VMS3", 4)) return "it does not speak PC Sim";
    if (w != WIDTH || h != HEIGHT) { log_line("the PC asked for %ux%u", w, h); return "wrong picture size"; }
    if (send(fd, "R", 1, MSG_NOSIGNAL) != 1) return "it left";
    log_line("%.4s, %ux%u at %u fps", (const char *)c, w, h, fps);
    say(1, "green", "Showing the PC", "%ux%u at %u fps", w, h, fps);

    video_stats v, before;
    video_read_stats(&before);
    uint64_t bytes = 0, start = now_us(), stats_at = start + 1000000, log_at = start + 10000000;
    uint32_t frames = 0, lost = 0;
    int need_idr = 1;                 /* after a loss, whatever comes before the next IDR would be smeared */
    for (;;) {
        uint8_t head[4];
        if ((r = read_all(fd, head, sizeof head, SILENCE_MS)) != ARRIVED) break;
        uint32_t n = u32(head);
        if (n > MAX_FRAME) { log_line("a frame of %u bytes: the stream is lost", n); r = END; break; }
        if (n > MAX_AU) {
            log_line("a frame of %u bytes does not fit", n);
            for (uint32_t k; n && r == ARRIVED; n -= k) { k = n < MAX_AU ? n : MAX_AU; r = read_all(fd, g_au, k, SILENCE_MS); }
            if (r != ARRIVED) break;
            need_idr = 1; lost++;
        } else if (n) {
            if ((r = read_all(fd, g_au, n, SILENCE_MS)) != ARRIVED) break;
            frames++; bytes += n;
            if (need_idr && !has_idr(g_au, n)) lost++;
            else if ((need_idr = video_send(g_au, n) < 0)) lost++;
        }
        uint64_t t = now_us();
        if (t < stats_at) continue;
        stats_at = t + 1000000;
        video_read_stats(&v);
        uint32_t shown = v.shown - before.shown;
        if (c[3] == '3') {              /* the PC shows the rates: received, bytes, shown and lost */
            char line[96];
            int k = snprintf(line, sizeof line, "VHUD %llu %u %llu %u %u !\n", (unsigned long long)((t - start) / 1000), frames,
                             (unsigned long long)bytes, shown, lost + (v.skipped - before.skipped) + (v.dropped - before.dropped));
            (void)!send(fd, line, (size_t)k, MSG_NOSIGNAL | MSG_DONTWAIT);
        }
        if (t < log_at) continue;
        log_at = t + 10000000;
        log_line("%.0f s: received %u, decoded %u, shown %u, skipped %u, dropped %u, lost %u, errors %u, decode %u us (worst %u)",
                 (double)(t - start) / 1e6, frames, v.decoded - before.decoded, shown, v.skipped - before.skipped,
                 v.dropped - before.dropped, lost, v.errors - before.errors, v.us_avg, v.us_worst);
    }
    video_read_stats(&v);
    double s = (double)(now_us() - start) / 1e6;
    log_line("the end: %.1f s, received %u, decoded %u, shown %u, lost %u, errors %u", s, frames, v.decoded - before.decoded,
             v.shown - before.shown, lost, v.errors - before.errors);
    return r == NOTHING ? "it went silent" : r == NEW_PC ? "another connection came" : r == QUIT ? "Back was pressed" : "it left";
}

/* ---- */

static int open_port(void) {
    int one = 1;
    struct sockaddr_in e = { .sin_family = AF_INET, .sin_port = htons(PORT), .sin_addr = { htonl(INADDR_ANY) } };
    g_listen = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (g_listen < 0) return -1;
    setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    return bind(g_listen, (struct sockaddr *)&e, sizeof e) || listen(g_listen, 2) ? -1 : 0;
}

int main(void) {
    char p[300], old[310];
    g_start = now_us();
    run_path(p, sizeof p, "lock");
    int only_one = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (only_one < 0 || flock(only_one, LOCK_EX | LOCK_NB)) { fprintf(stderr, "pc_sim: %s: %s\n", p, strerror(errno)); return 1; }

    run_path(p, sizeof p, "pc_sim.log");
    snprintf(old, sizeof old, "%s.1", p);
    rename(p, old);                   /* the previous run's */
    g_log = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    log_line("PC Sim N3, pid %d", (int)getpid());

    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    static const int crashes[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE };
    for (size_t i = 0; i < sizeof crashes / sizeof *crashes; i++) signal(crashes[i], on_crash);

    /* The button and the port come before the screen: without one there is no way out, without the other nothing to show. */
    say(1, "blue", "Starting", "%s", "");
    if ((g_keys = open(KEYS_DEV, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0) give_up("no Back button: %s", strerror(errno));
    if (open_port() < 0) give_up("port %d: %s", PORT, strerror(errno));
    log_line("listening on port %d", PORT);
    const char *error = ui_hide();
    if (error) give_up("%s", error);
    log_line("the goggles' UI is hidden");

    /* The drone's picture holds the video plane for some seconds after the drone is off. */
    int opened = video_open_display();
    if (opened < 0 && video_busy()) { log_line("%s: waiting for it", video_error()); say(1, "amber", "Waiting for the video plane", "is the drone off?"); }
    for (int i = 0; i < PLANE_WAIT_MS / 250 && opened < 0 && video_busy() && wait_for(-1, 250) != QUIT; i++) opened = video_open_display();
    if (g_quit) { say(0, "grey", "Idle", "closed before it started"); finish(0); }
    if (opened < 0 || video_open_decoder() < 0) give_up("%s", video_error());

    /* The waiting screen goes through the decoder too, which proves the whole path before the PC comes. */
    video_stats v = { 0 };
    for (int i = 0; i < 150 && !v.decoded; i++) {
        if (i % 50 == 0) show_waiting();
        if (wait_for(-1, 20) == QUIT) break;
        video_read_stats(&v);
    }
    if (!v.decoded && !g_quit) give_up("the decoder gave no picture in 3 s (%u errors)", v.errors);

    while (!g_quit) {
        say(1, "blue", "Waiting for the PC", "port %d", PORT);
        int r = wait_for(g_listen, 60000);
        if (r != ARRIVED) continue;
        struct sockaddr_in from;
        socklen_t n = sizeof from;
        int fd = accept4(g_listen, (struct sockaddr *)&from, &n, SOCK_CLOEXEC), one = 1;
        if (fd < 0) { log_line("accept: %s", strerror(errno)); wait_for(-1, 200); continue; }
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        log_line("a connection from %s", ip);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        const char *why = serve(fd);
        close(fd);
        log_line("%s: %s", ip, why);
        if (!g_quit) show_waiting();
    }
    video_read_stats(&v);
    say(0, "grey", "Idle", "last time: %u frames shown, %u errors", v.shown, v.errors);
    finish(0);
}
