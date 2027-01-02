/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_SYNC_H__
#define __PM_SYNC_H__

#include <gst/gst.h>
#include <gst/audio/audio.h>
#include <gst/video/video.h>

G_BEGIN_DECLS

/* The A/V sync test signal: a white frame and a beep at the same moment,
 * at irregular gaps from a fixed sequence (so a shift of one gap cannot
 * pass for none), repeating. design/av-sync in the internal notes. */
#define PM_SYNC_GAPS 64
#define PM_SYNC_BEEP_HZ 1000
#define PM_SYNC_BEEP (20 * GST_MSECOND)
/* The flash lasts about this long (at least a frame): through a camera one
 * frame then shows it whole, the one before its start in part. */
#define PM_SYNC_FLASH (100 * GST_MSECOND)
/* The beep's amplitude (-0.9 dBFS: loud through a speaker and a
 * microphone, below full scale for encoders). */
#define PM_SYNC_BEEP_LEVEL 0.9

/* Gap I of the sequence (0 .. PM_SYNC_GAPS - 1), in ms. (A function: the
 * plugin and a program loading it may both have this file.) */
guint pm_sync_gap_ms (guint i);

/* The frame of event N (from 0) at this frame rate: the sequence's time
 * rounded to a frame, so the flash and the beep start at the same time. */
guint64 pm_sync_event_frame (guint64 n, gint fps_n, gint fps_d);
GstClockTime pm_sync_frame_time (guint64 frame, gint fps_n, gint fps_d);

/* Finding the flash: per frame, its brightness. */
typedef struct
{
  gboolean armed;
  gdouble dark, last;
  GstClockTime last_time;
} PmSyncVideo;

void pm_sync_video_init (PmSyncVideo * v);
/* The mean luma of a mapped frame over a coarse grid, 0..1. */
gdouble pm_sync_frame_brightness (const GstVideoFrame * frame);
/* A frame of this brightness at this running time: TRUE with the
 * flash's time when it starts one. */
gboolean pm_sync_video_frame (PmSyncVideo * v, gdouble brightness,
    GstClockTime running, GstClockTime * event);

/* Finding the beep: per buffer, its samples. */
#define PM_SYNC_NOISE_WINDOWS 50
typedef struct
{
  guint64 quiet;
  gboolean armed;
  /* The loudest sample of each 10 ms, the last 500 ms (the room's noise:
   * the quietest of them). */
  gdouble peaks[PM_SYNC_NOISE_WINDOWS];
  guint peaks_n, peak_at;
  gdouble window_peak;
  guint64 window_n;
} PmSyncAudio;

void pm_sync_audio_init (PmSyncAudio * a);
/* The beeps starting in this buffer of running time RUNNING (S16, S32,
 * F32 or F64; interleaved or planar): their times into EVENTS (at most
 * MAX); how many. */
guint pm_sync_audio_buffer (PmSyncAudio * a, const GstAudioInfo * info,
    GstBuffer * buffer, GstClockTime running, GstClockTime * events,
    guint max);

/* One event as seen at a sink: its timestamp's running time; when it was
 * played (running time with the sink's latency and offset; video drawn
 * late: when drawn); how late its video was drawn (0: on time). */
typedef struct
{
  GstClockTime stamped, played, late;
} PmSyncEvent;

/* The last events at one sink, oldest first: about 84 s, enough to pair
 * offsets of up to half a cycle (±56 s). */
#define PM_SYNC_KEEP 48
/* The newest gaps that must fit, each a single gap (no event missing), and
 * fit only one place, to recognise the signal: random gaps (a film's cuts)
 * fit four in a row about once in 13000 tries. */
#define PM_SYNC_RECOGNISED 4
/* The pairs the mean and spread are of. */
#define PM_SYNC_PAIRS 10

typedef struct
{
  PmSyncEvent events[PM_SYNC_KEEP];
  guint n;
} PmSyncTrack;

void pm_sync_track_add (PmSyncTrack * t, const PmSyncEvent * e);

/* Each kept event's place in the sequence (0 .. PM_SYNC_GAPS - 1; -1:
 * unknown) into PLACES (t->n of them), from the gaps between their
 * timestamps (a frame's rounding allowed; before the newest
 * PM_SYNC_RECOGNISED gaps, up to two events missing in a row); TRUE when
 * those newest gaps fit, and fit only one place. */
gboolean pm_sync_track_places (const PmSyncTrack * t, gint * places);

typedef enum
{
  /* Not the test signal (yet) on one side or both. */
  PM_SYNC_NO_SIGNAL,
  /* The signal on both, but no flash and beep of the same event within
   * half a cycle of each other. */
  PM_SYNC_UNPAIRED,
  PM_SYNC_MEASURED,
} PmSyncStatus;

typedef struct
{
  PmSyncStatus status;
  /* Audio minus video (ns; positive: audio late) of the newest pair: as
   * played, and in the timestamps; how late its video was drawn. */
  gint64 offset, stamped, video_late;
  /* Of the last PM_SYNC_PAIRS pairs (as played): the mean, and the spread
   * (the largest minus the smallest); how many pairs. */
  gint64 mean, spread;
  guint pairs;
} PmSyncResult;

void pm_sync_pair (const PmSyncTrack * video, const PmSyncTrack * audio,
    PmSyncResult * r);

G_END_DECLS

#endif /* __PM_SYNC_H__ */
