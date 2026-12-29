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
#define PM_SYNC_GAPS 16
#define PM_SYNC_BEEP_HZ 1000
#define PM_SYNC_BEEP (20 * GST_MSECOND)
/* The beep's amplitude (-6 dBFS). */
#define PM_SYNC_BEEP_LEVEL 0.5

/* The gaps in ms, in order. */
extern const guint pm_sync_gaps_ms[PM_SYNC_GAPS];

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
typedef struct
{
  guint64 quiet;
  gboolean armed;
} PmSyncAudio;

void pm_sync_audio_init (PmSyncAudio * a);
/* The beeps starting in this buffer (S16 or F32, interleaved) of running
 * time RUNNING: their times into EVENTS (at most MAX); how many. */
guint pm_sync_audio_buffer (PmSyncAudio * a, const GstAudioInfo * info,
    GstBuffer * buffer, GstClockTime running, GstClockTime * events,
    guint max);

G_END_DECLS

#endif /* __PM_SYNC_H__ */
