/* video.c: the decoder and the goggles' display. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef PC_SIM_VIDEO_H
#define PC_SIM_VIDEO_H

#include <stddef.h>
#include <stdint.h>

#define WIDTH 1920
#define HEIGHT 1080
#define MAX_AU (1u << 20)             /* the largest compressed frame a decoder buffer holds */

typedef struct {
    uint32_t decoded, shown;
    uint32_t skipped;                   /* decoded, but a newer one took their place before the display */
    uint32_t dropped;               /* the display took them and never showed them */
    uint32_t errors;                     /* from the decoder or the display */
    uint32_t us_avg, us_worst;         /* decode time, since the last read */
} video_stats;

/* Opened once per process and never closed: on DJI's firmware closing the decoder is not safe, and leaving the process
 * gives everything back. 0 or -1, with the reason in video_error(). The display can be busy for some seconds: call
 * again while video_busy(). */
int video_open_display(void);
int video_busy(void);
int video_open_decoder(void);
const char *video_error(void);

int video_send(const uint8_t *au, size_t n);      /* -1: the frame is lost, and only the next IDR mends it */
void video_read_stats(video_stats *c);

/* in pc_sim.c */
uint64_t now_us(void);
void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
