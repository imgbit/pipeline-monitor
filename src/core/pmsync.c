/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmsync.h"
#include "pmframes.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* 16 lengths, each four times, arranged so every two gaps in a row are a
 * pair found nowhere else in the sequence: two gaps tell where they are.
 * 112 s in all: offsets up to ±56 s cannot be mistaken. */
static const guint gaps_ms[PM_SYNC_GAPS] = {
  1100, 1300, 2200, 2400, 2000, 1900, 2400, 1600,
  1800, 1000, 1900, 1700, 1500, 2200, 2300, 2000,
  1100, 1900, 1200, 1400, 1300, 2100, 2000, 1700,
  2000, 2100, 1200, 2400, 1000, 2400, 1700, 1600,
  2100, 1600, 1100, 1500, 1800, 1600, 2300, 1300,
  1100, 2200, 2500, 2100, 1400, 1900, 1500, 1700,
  2500, 1800, 1300, 2500, 2200, 1800, 1400, 2500,
  1200, 2300, 1400, 1500, 1200, 1000, 2300, 1000
};

guint
pm_sync_gap_ms (guint i)
{
  return gaps_ms[i % PM_SYNC_GAPS];
}

/* Darker than this between flashes, brighter in one (luma, 0..1). */
#define DARK 0.2
#define BRIGHT 0.5
/* A beep starts 10 dB above the room's noise (through a microphone), but
 * not below -30 dBFS (a codec's pre-echo) nor above -20 dBFS; quieter
 * than that before it, at least QUIET_TIME. */
#define LOUD 0.1
#define LOUD_MIN 0.0316
#define ABOVE_NOISE 3.16
#define QUIET_TIME (100 * GST_MSECOND)
#define GRID 8

static guint64
event_ms (guint64 n)
{
  guint64 cycle = 0, ms;
  guint i;

  for (i = 0; i < PM_SYNC_GAPS; i++)
    cycle += gaps_ms[i];
  ms = n / PM_SYNC_GAPS * cycle;
  for (i = 0; i <= n % PM_SYNC_GAPS; i++)
    ms += gaps_ms[i];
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
  memset (a, 0, sizeof (*a));
}

/* The level a beep starts at: until 500 ms were heard, -20 dBFS. */
static gdouble
beep_level (const PmSyncAudio * a)
{
  gdouble noise = G_MAXDOUBLE;
  guint i;

  if (a->peaks_n < PM_SYNC_NOISE_WINDOWS)
    return LOUD;
  for (i = 0; i < PM_SYNC_NOISE_WINDOWS; i++)
    noise = MIN (noise, a->peaks[i]);
  return CLAMP (noise * ABOVE_NOISE, LOUD_MIN, LOUD);
}

/* Sample i of channel c, -1..1. */
static gdouble
sample_at (const GstAudioBuffer * ab, GstAudioFormat format, guint c,
    gsize i)
{
  gboolean planar = GST_AUDIO_INFO_LAYOUT (&ab->info) ==
      GST_AUDIO_LAYOUT_NON_INTERLEAVED;
  guint channels = GST_AUDIO_INFO_CHANNELS (&ab->info);
  gconstpointer data = planar ? ab->planes[c] : ab->planes[0];
  gsize at = planar ? i : i * channels + c;

  switch (format) {
    case GST_AUDIO_FORMAT_S16:
      return ((const gint16 *) data)[at] / 32768.0;
    case GST_AUDIO_FORMAT_S32:
      return ((const gint32 *) data)[at] / 2147483648.0;
    case GST_AUDIO_FORMAT_F32:
      return ((const gfloat *) data)[at];
    default:
      return ((const gdouble *) data)[at];
  }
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
  guint64 window = MAX (rate / 100, 1);
  gdouble level = beep_level (a);
  GstAudioBuffer ab;
  gsize i;
  guint found = 0, c;

  /* Native endian, interleaved or planar. */
  if ((format != GST_AUDIO_FORMAT_S16 && format != GST_AUDIO_FORMAT_S32 &&
          format != GST_AUDIO_FORMAT_F32 && format != GST_AUDIO_FORMAT_F64) ||
      channels == 0 || rate == 0 || !GST_CLOCK_TIME_IS_VALID (running) ||
      !gst_audio_buffer_map (&ab, info, buffer, GST_MAP_READ))
    return 0;
  for (i = 0; i < ab.n_samples; i++) {
    gdouble loudest = 0;

    for (c = 0; c < channels; c++)
      loudest = MAX (loudest, fabs (sample_at (&ab, format, c, i)));
    a->window_peak = MAX (a->window_peak, loudest);
    if (++a->window_n == window) {
      a->peaks[a->peak_at] = a->window_peak;
      a->peak_at = (a->peak_at + 1) % PM_SYNC_NOISE_WINDOWS;
      a->peaks_n = MIN (a->peaks_n + 1, PM_SYNC_NOISE_WINDOWS);
      a->window_peak = 0;
      a->window_n = 0;
      level = beep_level (a);
    }
    if (loudest < level) {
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
  gst_audio_buffer_unmap (&ab);
  return found;
}

/* A gap fits the sequence's within this: a frame's rounding at both ends
 * (up to 41.7 ms at 24 fps), under half the 100 ms between lengths. */
#define FIT (45 * GST_MSECOND)
/* Events that may be missing in a row (their gaps added up). */
#define MISSING 2
/* Farther than this from the two newest pairs: from before a change. */
#define JUMP (100 * GST_MSECOND)

void
pm_sync_track_add (PmSyncTrack * t, const PmSyncEvent * e)
{
  if (t->n == PM_SYNC_KEEP) {
    memmove (t->events, t->events + 1, (PM_SYNC_KEEP - 1) * sizeof (*e));
    t->n--;
  }
  t->events[t->n++] = *e;
}

static GstClockTimeDiff
distance (GstClockTime a, GstClockTime b)
{
  return a > b ? (GstClockTimeDiff) (a - b) : (GstClockTimeDiff) (b - a);
}

/* With the newest at place NEWEST, going back: the places of the events
 * into PLACES (-1 from the first gap that does not fit), and how many
 * gaps fit. */
static guint
walk (const PmSyncTrack * t, guint newest, gint * places)
{
  guint fitted = 0, place = newest;
  gint i;

  for (i = 0; i < (gint) t->n; i++)
    places[i] = -1;
  places[t->n - 1] = newest;
  for (i = t->n - 2; i >= 0; i--) {
    GstClockTime gap = t->events[i + 1].stamped - t->events[i].stamped;
    GstClockTime sum = 0;
    guint k, at = place;
    gboolean fits = FALSE;

    if (t->events[i + 1].stamped < t->events[i].stamped)
      break;
    /* The gap before place p is gaps[p]; with events missing (not among
     * the newest gaps), the sum of the ones before. */
    for (k = 0; k <= (fitted < PM_SYNC_RECOGNISED ? 0 : MISSING) && !fits;
        k++) {
      sum += gaps_ms[at] * GST_MSECOND;
      at = (at + PM_SYNC_GAPS - 1) % PM_SYNC_GAPS;
      fits = distance (gap, sum) <= FIT;
    }
    if (!fits)
      break;
    place = at;
    places[i] = place;
    fitted++;
  }
  return fitted;
}

gboolean
pm_sync_track_places (const PmSyncTrack * t, gint * places)
{
  gint trial[PM_SYNC_KEEP];
  guint p, best = 0, best_place = 0, ties = 0, i;

  if (t->n == 0)
    return FALSE;
  for (p = 0; p < PM_SYNC_GAPS; p++) {
    guint fitted = walk (t, p, trial);

    if (fitted > best) {
      best = fitted;
      best_place = p;
      ties = 0;
    } else if (fitted == best) {
      ties++;
    }
  }
  if (best < PM_SYNC_RECOGNISED || ties > 0) {
    for (i = 0; i < t->n; i++)
      places[i] = -1;
    return FALSE;
  }
  walk (t, best_place, places);
  return TRUE;
}

static gint
compare_diffs (gconstpointer a, gconstpointer b)
{
  gint64 x = *(const gint64 *) a, y = *(const gint64 *) b;

  return (x > y) - (x < y);
}

void
pm_sync_pair (const PmSyncTrack * video, const PmSyncTrack * audio,
    PmSyncResult * r)
{
  gint vp[PM_SYNC_KEEP], ap[PM_SYNC_KEEP];
  gint64 offsets[PM_SYNC_PAIRS], sum = 0;
  GstClockTimeDiff half = 0;
  gint i, j;

  memset (r, 0, sizeof (*r));
  r->status = PM_SYNC_NO_SIGNAL;
  if (!pm_sync_track_places (video, vp) || !pm_sync_track_places (audio, ap))
    return;
  /* Half a cycle (112 s / 2). */
  for (i = 0; i < PM_SYNC_GAPS; i++)
    half += gaps_ms[i];
  half = half * GST_MSECOND / 2;
  r->status = PM_SYNC_UNPAIRED;
  /* Newest flashes first: each with the beep of its place nearest to it. */
  for (i = video->n - 1; i >= 0 && r->pairs < PM_SYNC_PAIRS; i--) {
    const PmSyncEvent *v = &video->events[i], *best = NULL;

    if (vp[i] < 0)
      continue;
    for (j = 0; j < (gint) audio->n; j++)
      if (ap[j] == vp[i] && distance (audio->events[j].played, v->played) <
          half && (best == NULL || distance (audio->events[j].played,
                  v->played) < distance (best->played, v->played)))
        best = &audio->events[j];
    if (best == NULL)
      continue;
    if (r->pairs == 0) {
      r->offset = GST_CLOCK_DIFF (v->played, best->played);
      r->stamped = GST_CLOCK_DIFF (v->stamped, best->stamped);
      r->video_late = v->late;
    }
    offsets[r->pairs++] = GST_CLOCK_DIFF (v->played, best->played);
  }
  if (r->pairs == 0)
    return;
  r->status = PM_SYNC_MEASURED;
  /* A change (an offset set somewhere): the two newest agree, an older one
   * is far from them; the average starts again from the newest. */
  if (r->pairs >= 2 && ABS (offsets[0] - offsets[1]) <= JUMP) {
    gint64 now = (offsets[0] + offsets[1]) / 2;

    for (i = 2; i < (gint) r->pairs; i++)
      if (ABS (offsets[i] - now) > JUMP) {
        r->pairs = i;
        break;
      }
  }
  for (i = 0; i < (gint) r->pairs; i++)
    sum += offsets[i];
  r->mean = sum / (gint64) r->pairs;
  qsort (offsets, r->pairs, sizeof (gint64), compare_diffs);
  r->spread = offsets[r->pairs - 1] - offsets[0];
}
