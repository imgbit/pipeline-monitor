/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_SINK_CHECK_H__
#define __PM_SINK_CHECK_H__

#include <gst/gst.h>

G_BEGIN_DECLS

/* What reaches a sink, looked at cheaply on every buffer: a raw video
 * picture (a 16x9 grid of brightness: black, the same as before, how much
 * changed) or raw audio (per channel: sound, digital zero, clipping). The
 * streaming thread feeds it; the server reads the state under its lock.
 * Times are monotonic µs, passed in (tests give their own). */
typedef struct _PmSinkCheck PmSinkCheck;

/* Channels looked at: every one, up to this many (as PM_AUDIO_MAX_CHANNELS). */
#define PM_SINK_CHECK_CHANNELS 256

typedef enum
{
  PM_SINK_CHECK_NONE,
  PM_SINK_CHECK_VIDEO,
  PM_SINK_CHECK_AUDIO,
} PmSinkCheckKind;

typedef struct
{
  PmSinkCheckKind kind;
  /* When the last buffer was looked at (µs; 0: none yet). */
  gint64 last_us;
  /* Video: frames looked at, of them black, and the same as the one
   * before. */
  guint64 frames, black_frames, repeated_frames;
  /* A frozen picture (frames keep coming, the picture stopped changing as
   * it did before), black: since when (µs), else 0. */
  gint64 frozen_since, black_since;
  /* Audio: whether any channel ever had sound; all channels quiet since
   * (0: not), and whether every sample since was exactly 0. */
  gboolean had_sound;
  gint64 silent_since;
  gboolean silent_zero;
  /* Per channel: quiet since (0: not), only zeros since; its pair's
   * other channel (-1: none), its name ("FL", "7"), and whether it clips
   * (flat tops in 2 of the last 3 s). */
  guint channels;
  gint64 channel_silent_since[PM_SINK_CHECK_CHANNELS];
  gboolean channel_zero[PM_SINK_CHECK_CHANNELS];
  gint16 channel_partner[PM_SINK_CHECK_CHANNELS];
  gchar channel_label[PM_SINK_CHECK_CHANNELS][8];
  gboolean channel_clipping[PM_SINK_CHECK_CHANNELS];
  /* The seconds, of the last three whole ones, with clipped samples. */
  guint clipping_seconds;
  /* Dropouts in the last 10 s: missing (or doubled) samples between
   * buffers, and short runs of exact zeros inside sound; the longest (µs).
   * Counted since the start too. */
  guint dropouts;
  gint64 dropout_longest;
  guint64 dropouts_total;
  /* The timestamps run this much faster (positive) or slower than the
   * samples, over the last 10 s (0.01: 1 %; 0: not known). */
  gdouble drift;
} PmSinkCheckState;

PmSinkCheck *pm_sink_check_new (void);
void pm_sink_check_free (PmSinkCheck * check);
/* The caps of what comes next (NULL: nothing to look at). */
void pm_sink_check_caps (PmSinkCheck * check, GstCaps * caps);
void pm_sink_check_buffer (PmSinkCheck * check, GstBuffer * buffer,
    gint64 now_us);
/* sync-test on: every frame read (also from GPU memory), and the A/V sync
 * signal looked for. */
void pm_sink_check_set_sync (PmSinkCheck * check, gboolean sync);
/* Right after pm_sink_check_buffer with the same buffer, of this running
 * time: the flash or beeps starting in it (their running times into
 * EVENTS, at most MAX); how many. */
guint pm_sink_check_sync (PmSinkCheck * check, GstBuffer * buffer,
    GstClockTime running, GstClockTime * events, guint max);
/* A new segment (a seek, a flush): the flash and beep looked for anew. */
void pm_sink_check_sync_reset (PmSinkCheck * check);
/* What it looks at now. */
PmSinkCheckKind pm_sink_check_kind (PmSinkCheck * check);
void pm_sink_check_state (PmSinkCheck * check, gint64 now_us,
    PmSinkCheckState * state);

G_END_DECLS

#endif
