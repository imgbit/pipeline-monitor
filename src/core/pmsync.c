/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmsync.h"
#include "pmframes.h"

#include <math.h>

/* All different, so two gaps in a row tell where in the sequence they are;
 * 28 s in all: offsets up to ±14 s cannot be mistaken. */
const guint pm_sync_gaps_ms[PM_SYNC_GAPS] = {
  1100, 1700, 1300, 2300, 1900, 1500, 2100, 1200,
  2400, 1600, 1000, 2200, 1400, 1800, 2500, 2000
};

/* Darker than this between flashes, brighter in one (luma, 0..1). */
#define DARK 0.2
#define BRIGHT 0.5
/* Quieter than this before a beep, at least QUIET_TIME; a beep starts
 * above it (-20 dBFS). */
#define LOUD 0.1
#define QUIET_TIME (100 * GST_MSECOND)
#define GRID 8

static guint64
event_ms (guint64 n)
{
  guint64 cycle = 0, ms;
  guint i;

  for (i = 0; i < PM_SYNC_GAPS; i++)
    cycle += pm_sync_gaps_ms[i];
  ms = n / PM_SYNC_GAPS * cycle;
  for (i = 0; i <= n % PM_SYNC_GAPS; i++)
    ms += pm_sync_gaps_ms[i];
  return ms;
}

guint64
pm_sync_event_frame (guint64 n, gint fps_n, gint fps_d)
{
  /* Rounded to the nearest frame. */
  return (event_ms (n) * fps_n + 500 * (guint64) fps_d) /
      (1000 * (guint64) fps_d);
}

GstClockTime
pm_sync_frame_time (guint64 frame, gint fps_n, gint fps_d)
{
  return gst_util_uint64_scale (frame, (guint64) fps_d * GST_SECOND, fps_n);
}

void
pm_sync_video_init (PmSyncVideo * v)
{
  v->armed = FALSE;
  v->dark = v->last = 0;
  v->last_time = GST_CLOCK_TIME_NONE;
}

gdouble
pm_sync_frame_brightness (const GstVideoFrame * frame)
{
  gint w = GST_VIDEO_FRAME_WIDTH (frame), h = GST_VIDEO_FRAME_HEIGHT (frame);
  guint sum = 0, i, j;

  for (j = 0; j < GRID; j++)
    for (i = 0; i < GRID; i++)
      sum += pm_frame_luma (frame, w * (2 * i + 1) / (2 * GRID),
          h * (2 * j + 1) / (2 * GRID));
  return sum / (255.0 * GRID * GRID);
}

gboolean
pm_sync_video_frame (PmSyncVideo * v, gdouble brightness,
    GstClockTime running, GstClockTime * event)
{
  gboolean found = FALSE;

  if (brightness < DARK) {
    v->armed = TRUE;
    v->dark = brightness;
  } else if (brightness > BRIGHT && v->armed) {
    *event = running;
    /* Smeared by a codec: the frame before already part bright; the flash
     * started that share of a frame earlier. */
    if (GST_CLOCK_TIME_IS_VALID (v->last_time) && running > v->last_time &&
        v->last > v->dark && v->last <= BRIGHT)
      *event = running - (GstClockTime) ((running - v->last_time) *
          (v->last - v->dark) / (brightness - v->dark));
    v->armed = FALSE;
    found = TRUE;
  }
  v->last = brightness;
  v->last_time = running;
  return found;
}

void
pm_sync_audio_init (PmSyncAudio * a)
{
  a->quiet = 0;
  a->armed = FALSE;
}

guint
pm_sync_audio_buffer (PmSyncAudio * a, const GstAudioInfo * info,
    GstBuffer * buffer, GstClockTime running, GstClockTime * events,
    guint max)
{
  GstAudioFormat format = GST_AUDIO_INFO_FORMAT (info);
  guint channels = GST_AUDIO_INFO_CHANNELS (info);
  guint rate = GST_AUDIO_INFO_RATE (info);
  guint64 needed = gst_util_uint64_scale (QUIET_TIME, rate, GST_SECOND);
  GstMapInfo map;
  gsize frames, i;
  guint found = 0, c;

  if ((format != GST_AUDIO_FORMAT_S16 && format != GST_AUDIO_FORMAT_F32) ||
      GST_AUDIO_INFO_LAYOUT (info) != GST_AUDIO_LAYOUT_INTERLEAVED ||
      channels == 0 || rate == 0 || !GST_CLOCK_TIME_IS_VALID (running) ||
      !gst_buffer_map (buffer, &map, GST_MAP_READ))
    return 0;
  frames = map.size / GST_AUDIO_INFO_BPF (info);
  for (i = 0; i < frames; i++) {
    gdouble loudest = 0;

    for (c = 0; c < channels; c++) {
      gdouble v = format == GST_AUDIO_FORMAT_S16 ?
          ((const gint16 *) map.data)[i * channels + c] / 32768.0 :
          ((const gfloat *) map.data)[i * channels + c];

      loudest = MAX (loudest, fabs (v));
    }
    if (loudest < LOUD) {
      if (++a->quiet >= needed)
        a->armed = TRUE;
      continue;
    }
    a->quiet = 0;
    if (a->armed) {
      a->armed = FALSE;
      if (found < max)
        events[found++] = running + gst_util_uint64_scale (i, GST_SECOND,
            rate);
    }
  }
  gst_buffer_unmap (buffer, &map);
  return found;
}
