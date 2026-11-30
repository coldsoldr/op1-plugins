/* abyss: what the render and the screen share (README "Display words").
 *
 * The render publishes AbyssDisplay at offset 0 of the slot's position buffer (e8), whole aligned words, written once
 * a block after the DSP ran (sdk/coop_plugin.h "Display data"). The screen reads it through view->state, only while
 * view->live, and checks `magic`.
 *
 * Copyright (C) 2026 coldsoldr. GPL-3.0-or-later with the OP-1 firmware permission. */
#ifndef COOP_ABYSS_H
#define COOP_ABYSS_H
#include <stdint.h>

#define ABYSS_BANDS 20                      /* 0.3: log bands, 4 an octave, up to 5,512 Hz (band b: 5512.5 x
                                               2^((b - 20) / 4) .. 5512.5 x 2^((b - 19) / 4); band 0 also takes the
                                               bins under 174 Hz) */
#define ABYSS_MAGIC 0x53594241u             /* "ABYS" */

/* AbyssDisplay.flags */
#define ABYSS_F_PENDING 0x1u                /* a grain change is rebuilding: no new grain output yet */
#define ABYSS_F_FROZEN  0x2u                /* the freeze latch is on */
#define ABYSS_F_IDLE    0x4u                /* the tail is below the floor and the input silent: nothing computed */

typedef struct AbyssDisplay {
    uint32_t magic;                         /* ABYSS_MAGIC once init has run */
    uint32_t seq;                           /* hops published so far (the levels below changed when it moves) */
    uint32_t flags;                         /* ABYSS_F_* */
    uint32_t grain;                         /* the grain running (0..3), or being built while pending */
    uint32_t level[12];                     /* band b's tail level in byte b & 3 of word b >> 2: 0 = 60 dB or more
                                               below a full-scale noise band, 255 = at it or above (log, 0.235 dB a
                                               step) */
} AbyssDisplay;                             /* 64 bytes */

#ifdef __cplusplus
static_assert(sizeof(AbyssDisplay) == 64, "AbyssDisplay layout");
#endif

#endif
