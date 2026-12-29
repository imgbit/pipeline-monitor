/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmsinkcheck.h"
#include "pmaudio.h"
#include "pmframes.h"
#include "pmsync.h"

#include <gst/audio/audio.h>
#include <gst/video/video.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* A grid of 16x9 cells, each the average of 4x4 points. */
#define GRID_X 16
#define GRID_Y 9
#define GRID (GRID_X * GRID_Y)
/* The brightest point at most this (of 255): a black picture. */
#define BLACK_MAX 32
/* Frozen: judged on the 10 s before the picture stood still, once there
 * are 5 s; a picture that changed in most frames (80 %) repeating
 * exactly, or one that changed almost everywhere (half of the points, as
 * camera noise does) going almost still (5 % of the points). */
#define HISTORY_US (10 * G_USEC_PER_SEC)
#define HISTORY_MIN_US (5 * G_USEC_PER_SEC)
#define HISTORY_SLOTS 2048
#define CHANGING_SHARE 0.8
#define BUSY_POINTS 0.5
#define QUIET_POINTS 0.05
/* A third way: what still moves has shrunk to a small fixed part (15 %
 * of the cells: a clock, a ticker over a frozen picture) after most
 * frames changed, over a good part of the picture (25 %). */
#define FIXED_PART 0.15
#define MOVED_AREA 0.25
/* Sound: RMS above -60 dBFS (as the meters). */
#define SOUND_RMS 0.001
/* A dropout: samples missing (or doubled) between buffers, more than
 * 2 ms; or exact zeros inside sound, 2 to 60 ms. */
#define GAP_US 2000
/* Clipping: this many samples in a row at full scale (a flat top; single
 * peaks at full scale are normal in mastered music). */
#define FLAT_TOP 3
/* A second clips from this many flat tops: a gain set too high clips on
 * most peaks; a hot master only now and then. */
#define FLAT_TOPS_PER_SECOND 20
/* Drift is measured over this long. */
#define DRIFT_SECONDS 10
#define ZERO_RUN_MIN_US 2000
#define ZERO_RUN_MAX_US 60000
#define DROPOUT_SLOTS 64
#define DROPOUT_WINDOW_US (10 * G_USEC_PER_SEC)

typedef struct
{
  gint64 quiet_since;
  gboolean quiet_zero, had_sound;
  /* Exact zeros so far at the end of the last buffer (samples), and
   * whether the channel had sound before them. */
  guint64 zero_run;
  gboolean sound_before;
  /* Samples at full scale in a row so far, and on which side (1, -1); flat
   * tops per second of arrival (as the pad's clipped[]). */
  guint full_run;
  gint full_side;
  guint clipped[4];
} Channel;

struct _PmSinkCheck
{
  GMutex lock;
  PmSinkCheckKind kind;

  /* The A/V sync test signal looked for (every frame read then): the
   * last frame's brightness, not yet given to the flash detector. */
  gboolean sync;
  gdouble brightness;
  gboolean fresh;
  PmSyncVideo sync_video;
  PmSyncAudio sync_audio;

  /* Video: read at most one frame per every (ns; 0: each), the last at
   * read_us. */
  GstVideoInfo vinfo;
  GstClockTime every;
  gint64 read_us;
  guint8 grid[GRID];
  gboolean has_grid;
  gint64 first_us;
  gint64 times[HISTORY_SLOTS];
  gfloat changed[HISTORY_SLOTS];
  guint head, count;
  gint64 exact_since, quiet_since, black_since;
  gboolean exact_ok, quiet_ok;
  /* When each cell last changed; the cells that changed since part_since
   * (the small fixed part still moving), and whether that counts. */
  gint64 cell_changed[GRID];
  guint8 part[GRID];
  guint part_size;
  gint64 part_since;
  gboolean part_ok;
  guint64 frames, black_frames, repeated_frames;

  /* Audio. */
  GstAudioInfo ainfo;
  guint shown;
  Channel channels[PM_SINK_CHECK_CHANNELS];
  gboolean had_sound;
  gint64 silent_since;
  gboolean silent_zero;
  GstClockTime next_pts;
  /* Drift: the timestamps against the samples (ns, gaps left out), and
   * the samples' duration so far; per second of arrival, for the last
   * DRIFT_SECONDS. */
  GstClockTime drift_next;
  gint64 drift, drift_duration;
  gint64 drift_second;
  gint64 drift_at[DRIFT_SECONDS + 1], drift_duration_at[DRIFT_SECONDS + 1];
  gint64 clip_second;
  guint64 clipped[4];
  gint64 dropout_at[DROPOUT_SLOTS], dropout_len[DROPOUT_SLOTS];
  guint dropout_head;
  guint64 dropouts_total;
  gint64 last_us;
};

PmSinkCheck *
pm_sink_check_new (void)
{
  PmSinkCheck *check = g_new0 (PmSinkCheck, 1);

  g_mutex_init (&check->lock);
  check->next_pts = GST_CLOCK_TIME_NONE;
  check->drift_next = GST_CLOCK_TIME_NONE;
  return check;
}

void
pm_sink_check_free (PmSinkCheck * check)
{
  g_mutex_clear (&check->lock);
  g_free (check);
}

/* Raw video in a format whose components are whole bytes or 16-bit
 * words, not tiled: its picture can be read (in memory a frame reader
 * reads, see pmframes.h). */
static gboolean
video_readable (const GstVideoInfo * info)
{
  const GstVideoFormatInfo *f = info->finfo;
  guint c, n = GST_VIDEO_FORMAT_INFO_IS_YUV (f) ||
      GST_VIDEO_FORMAT_INFO_IS_GRAY (f) ? 1 : 3;

  if (f == NULL || GST_VIDEO_FORMAT_INFO_IS_TILED (f) ||
      GST_VIDEO_FORMAT_INFO_HAS_PALETTE (f) ||
      GST_VIDEO_FORMAT_INFO_IS_COMPLEX (f) || info->width < GRID_X ||
      info->height < GRID_Y)
    return FALSE;
  if (!GST_VIDEO_FORMAT_INFO_IS_YUV (f) && !GST_VIDEO_FORMAT_INFO_IS_GRAY (f)
      && !GST_VIDEO_FORMAT_INFO_IS_RGB (f))
    return FALSE;
  for (c = 0; c < n; c++)
    if (GST_VIDEO_FORMAT_INFO_DEPTH (f, c) < 8 ||
        GST_VIDEO_FORMAT_INFO_DEPTH (f, c) > 16)
      return FALSE;
  return TRUE;
}

static gboolean
system_memory (GstCaps * caps)
{
  GstCapsFeatures *features = gst_caps_get_features (caps, 0);

  return features == NULL || gst_caps_features_is_any (features) ||
      gst_caps_features_contains (features, GST_CAPS_FEATURE_MEMORY_SYSTEM_MEMORY);
}

void
pm_sink_check_caps (PmSinkCheck * check, GstCaps * caps)
{
  GstStructure *s = caps && gst_caps_get_size (caps) > 0 ?
      gst_caps_get_structure (caps, 0) : NULL;
  PmSinkCheckKind kind = PM_SINK_CHECK_NONE;
  const PmFrameReader *reader = NULL;
  gchar *reason = NULL;

  if (s != NULL && gst_structure_has_name (s, "video/x-raw"))
    reader = pm_frame_reader_for (caps, &reason);
  g_free (reason);

  g_mutex_lock (&check->lock);
  if (reader != NULL && pm_frame_info (caps, &check->vinfo) &&
      video_readable (&check->vinfo)) {
    kind = PM_SINK_CHECK_VIDEO;
    check->every = reader->every;
    check->read_us = 0;
  } else if (s != NULL && system_memory (caps) &&
      gst_structure_has_name (s, "audio/x-raw") &&
      gst_audio_info_from_caps (&check->ainfo, caps) &&
      GST_AUDIO_INFO_CHANNELS (&check->ainfo) > 0) {
    kind = PM_SINK_CHECK_AUDIO;
    check->shown = MIN (GST_AUDIO_INFO_CHANNELS (&check->ainfo),
        PM_SINK_CHECK_CHANNELS);
  }
  /* Another stream: what came before says nothing about it. */
  pm_sync_video_init (&check->sync_video);
  pm_sync_audio_init (&check->sync_audio);
  check->fresh = FALSE;
  if (kind != check->kind) {
    check->has_grid = FALSE;
    check->count = 0;
    check->first_us = 0;
    check->exact_since = check->quiet_since = check->black_since = 0;
    check->part_since = 0;
    memset (check->cell_changed, 0, sizeof (check->cell_changed));
    memset (check->channels, 0, sizeof (check->channels));
    check->had_sound = FALSE;
    check->silent_since = 0;
  }
  check->next_pts = GST_CLOCK_TIME_NONE;
  check->drift_next = GST_CLOCK_TIME_NONE;
  check->drift = check->drift_duration = check->drift_second = 0;
  memset (check->drift_duration_at, 0, sizeof (check->drift_duration_at));
  check->kind = kind;
  g_mutex_unlock (&check->lock);
}

/* Each cell of the grid: the average of 4x4 points spread over its area,
 * so that something small moving inside it changes it. */
static void
read_grid (PmSinkCheck * check, const GstVideoFrame * frame, guint8 * grid)
{
  gint w = GST_VIDEO_FRAME_WIDTH (frame), h = GST_VIDEO_FRAME_HEIGHT (frame);
  guint i, j, a, b;

  for (j = 0; j < GRID_Y; j++)
    for (i = 0; i < GRID_X; i++) {
      gint x0 = i * w / GRID_X, x1 = (i + 1) * w / GRID_X;
      gint y0 = j * h / GRID_Y, y1 = (j + 1) * h / GRID_Y;
      guint sum = 0;

      for (b = 0; b < 4; b++)
        for (a = 0; a < 4; a++)
          sum += pm_frame_luma (frame, x0 + (x1 - x0) * (2 * a + 1) / 8,
              y0 + (y1 - y0) * (2 * b + 1) / 8);
      grid[j * GRID_X + i] = sum / 16;
    }
}

static gint
compare_floats (gconstpointer a, gconstpointer b)
{
  gfloat x = *(const gfloat *) a, y = *(const gfloat *) b;

  return (x > y) - (x < y);
}

/* Over the 10 s before at: the share of frames that changed, and the
 * median share of points that changed; FALSE with under 5 s of history. */
static gboolean
history_before (PmSinkCheck * check, gint64 at, gdouble * changing,
    gdouble * median)
{
  gfloat values[HISTORY_SLOTS];
  guint i, n = 0, moved = 0;

  if (check->first_us == 0 || at - check->first_us < HISTORY_MIN_US)
    return FALSE;
  for (i = 0; i < check->count; i++) {
    guint k = (check->head + HISTORY_SLOTS - 1 - i) % HISTORY_SLOTS;

    if (check->times[k] >= at)
      continue;
    if (check->times[k] < at - HISTORY_US)
      break;
    values[n++] = check->changed[k];
    moved += check->changed[k] > 0;
  }
  if (n == 0)
    return FALSE;
  qsort (values, n, sizeof (gfloat), compare_floats);
  *changing = (gdouble) moved / n;
  *median = values[n / 2];
  return TRUE;
}

static void
video_buffer (PmSinkCheck * check, GstBuffer * buffer, gint64 now)
{
  GstVideoFrame frame;
  guint8 grid[GRID];
  guint i, max = 0, differ = 0;
  gfloat changed;
  gboolean black;

  /* A GPU frame is read only now and then: its copy down waits for the
   * GPU. */
  if (check->every && !check->sync && check->read_us &&
      now - check->read_us < (gint64) (check->every / GST_USECOND))
    return;
  check->read_us = now;
  if (!gst_video_frame_map (&frame, &check->vinfo, buffer, GST_MAP_READ))
    return;
  read_grid (check, &frame, grid);
  gst_video_frame_unmap (&frame);
  if (check->sync) {
    guint sum = 0;

    for (i = 0; i < GRID; i++)
      sum += grid[i];
    check->brightness = sum / (255.0 * GRID);
    check->fresh = TRUE;
  }

  for (i = 0; i < GRID; i++) {
    max = MAX (max, grid[i]);
    differ += check->has_grid && grid[i] != check->grid[i];
  }
  changed = check->has_grid ? (gfloat) differ / GRID : 1.0f;
  black = max <= BLACK_MAX;

  check->frames++;
  check->black_frames += black;
  check->repeated_frames += check->has_grid && differ == 0;
  if (check->first_us == 0)
    check->first_us = now;
  check->black_since = black ? (check->black_since ? check->black_since :
      now) : 0;
  if (check->has_grid) {
    gdouble changing, median;

    if (differ == 0 && check->exact_since == 0) {
      check->exact_since = now;
      check->exact_ok = history_before (check, now, &changing, &median) &&
          changing >= CHANGING_SHARE;
    } else if (differ != 0) {
      check->exact_since = 0;
    }
    if (changed <= QUIET_POINTS && check->quiet_since == 0) {
      check->quiet_since = now;
      check->quiet_ok = history_before (check, now, &changing, &median) &&
          median >= BUSY_POINTS;
    } else if (changed > QUIET_POINTS) {
      check->quiet_since = 0;
    }
  }
  if (check->has_grid) {
    guint moved_area = 0;

    if (check->part_since != 0) {
      for (i = 0; i < GRID; i++)
        if (grid[i] != check->grid[i] && !check->part[i]) {
          check->part[i] = 1;
          check->part_size++;
        }
      if (check->part_size > FIXED_PART * GRID)
        check->part_since = 0;
    }
    if (check->part_since == 0 && changed <= FIXED_PART) {
      gdouble changing, median;

      for (i = 0; i < GRID; i++) {
        moved_area += check->cell_changed[i] >= now - HISTORY_US;
        check->part[i] = grid[i] != check->grid[i];
      }
      check->part_size = differ;
      check->part_since = now;
      check->part_ok = moved_area >= MOVED_AREA * GRID &&
          history_before (check, now, &changing, &median) &&
          changing >= CHANGING_SHARE;
    }
    for (i = 0; i < GRID; i++)
      if (grid[i] != check->grid[i])
        check->cell_changed[i] = now;
  }
  check->times[check->head] = now;
  check->changed[check->head] = changed;
  check->head = (check->head + 1) % HISTORY_SLOTS;
  check->count = MIN (check->count + 1, HISTORY_SLOTS);
  memcpy (check->grid, grid, GRID);
  check->has_grid = TRUE;
}

static void
add_dropout (PmSinkCheck * check, gint64 now, gint64 length)
{
  check->dropout_at[check->dropout_head] = now;
  check->dropout_len[check->dropout_head] = length;
  check->dropout_head = (check->dropout_head + 1) % DROPOUT_SLOTS;
  check->dropouts_total++;
}

/* Runs of exact zeros inside sound, in the first channels of 16-bit or
 * float interleaved audio; returns the longest that ended here (µs), 0 if
 * none. */
static gint64
zero_runs (PmSinkCheck * check, const GstAudioBuffer * ab,
    const gboolean * sound)
{
  GstAudioFormat format = GST_AUDIO_INFO_FORMAT (&check->ainfo);
  guint channels = GST_AUDIO_INFO_CHANNELS (&check->ainfo);
  guint rate = GST_AUDIO_INFO_RATE (&check->ainfo), c;
  guint64 min = (guint64) rate * ZERO_RUN_MIN_US / G_USEC_PER_SEC;
  guint64 max = (guint64) rate * ZERO_RUN_MAX_US / G_USEC_PER_SEC;
  gint64 longest = 0;
  gsize i;

  if ((format != GST_AUDIO_FORMAT_S16 && format != GST_AUDIO_FORMAT_F32) ||
      GST_AUDIO_INFO_LAYOUT (&check->ainfo) != GST_AUDIO_LAYOUT_INTERLEAVED)
    return 0;
  for (c = 0; c < check->shown; c++) {
    Channel *ch = &check->channels[c];

    for (i = 0; i < ab->n_samples; i++) {
      gboolean zero, full;
      gint side;

      if (format == GST_AUDIO_FORMAT_S16) {
        gint16 v = ((const gint16 *) ab->planes[0])[i * channels + c];

        zero = v == 0;
        full = v == G_MAXINT16 || v == G_MININT16;
        side = v > 0 ? 1 : -1;
      } else {
        gfloat v = ((const gfloat *) ab->planes[0])[i * channels + c];

        zero = v == 0.0f;
        full = fabsf (v) >= 1.0f;
        side = v > 0 ? 1 : -1;
      }
      /* A top on the other side (a square at full scale goes from one to
       * the other at once) is another flat top. */
      if (!full || side != ch->full_side)
        ch->full_run = 0;
      ch->full_side = full ? side : 0;
      if (full && ++ch->full_run == FLAT_TOP) {
        check->clipped[check->clip_second % 4]++;
        ch->clipped[check->clip_second % 4]++;
      }
      if (zero) {
        ch->zero_run++;
        continue;
      }
      if (ch->sound_before && ch->zero_run >= min && ch->zero_run <= max)
        longest = MAX (longest, (gint64) (ch->zero_run * G_USEC_PER_SEC /
                rate));
      ch->zero_run = 0;
      /* Sound before the next run: this buffer has some. */
      ch->sound_before = sound[c];
    }
  }
  return longest;
}

static void
audio_buffer (PmSinkCheck * check, GstBuffer * buffer, gint64 now)
{
  PmAudioSum *sums = g_newa (PmAudioSum, MAX (check->shown, 1));
  gboolean *sound = g_newa (gboolean, MAX (check->shown, 1));
  gboolean any = FALSE, zero = TRUE;
  GstClockTime pts = GST_BUFFER_PTS (buffer), duration;
  gboolean gap;
  GstAudioBuffer ab;
  gint64 run;
  guint c;

  if (!pm_audio_measure (&check->ainfo, check->shown, buffer, sums))
    return;
  for (c = 0; c < check->shown; c++) {
    Channel *ch = &check->channels[c];
    gdouble rms = sums[c].samples ? sqrt (sums[c].sum_squares /
        sums[c].samples) : 0;
    gboolean z = sums[c].nonzero == 0;

    sound[c] = rms > SOUND_RMS;
    any |= sound[c];
    zero &= z;
    if (sound[c]) {
      ch->quiet_since = 0;
      ch->had_sound = TRUE;
    } else if (ch->quiet_since == 0) {
      ch->quiet_since = now;
      ch->quiet_zero = z;
    } else {
      ch->quiet_zero &= z;
    }
  }
  if (any) {
    check->had_sound = TRUE;
    check->silent_since = 0;
  } else if (check->silent_since == 0) {
    check->silent_since = now;
    check->silent_zero = zero;
  } else {
    check->silent_zero &= zero;
  }

  /* Clipped samples, per second of arrival. */
  if (now / G_USEC_PER_SEC != check->clip_second) {
    gint64 second = now / G_USEC_PER_SEC, s;

    for (s = check->clip_second + 1; s <= second &&
        s <= check->clip_second + 4; s++) {
      guint c2;

      check->clipped[s % 4] = 0;
      for (c2 = 0; c2 < check->shown; c2++)
        check->channels[c2].clipped[s % 4] = 0;
    }
    check->clip_second = second;
  }

  /* Samples missing or doubled between this buffer and the last. */
  duration = GST_BUFFER_DURATION_IS_VALID (buffer) ? GST_BUFFER_DURATION
      (buffer) : gst_util_uint64_scale_int (gst_buffer_get_size (buffer) /
      MAX (GST_AUDIO_INFO_BPF (&check->ainfo), 1), GST_SECOND,
      MAX (GST_AUDIO_INFO_RATE (&check->ainfo), 1));
  gap = FALSE;
  if (GST_CLOCK_TIME_IS_VALID (pts)) {
    if (GST_CLOCK_TIME_IS_VALID (check->next_pts)) {
      GstClockTimeDiff diff = GST_CLOCK_DIFF (check->next_pts, pts);

      gap = ABS (diff) > GAP_US * GST_USECOND;
      if (gap)
        add_dropout (check, now, ABS (diff) / GST_USECOND);
    }
    check->next_pts = pts + duration;
  }
  /* Drift: against the samples' own duration, whatever the buffer says. */
  if (GST_CLOCK_TIME_IS_VALID (pts) && GST_AUDIO_INFO_RATE (&check->ainfo)) {
    gint64 samples = gst_buffer_get_size (buffer) /
        MAX (GST_AUDIO_INFO_BPF (&check->ainfo), 1);
    GstClockTime own = gst_util_uint64_scale_int (samples, GST_SECOND,
        GST_AUDIO_INFO_RATE (&check->ainfo));
    gint64 second = now / G_USEC_PER_SEC, s;

    /* A gap (against the buffers' own durations) is a dropout. */
    if (GST_CLOCK_TIME_IS_VALID (check->drift_next) && !gap)
      check->drift += GST_CLOCK_DIFF (check->drift_next, pts);
    check->drift_next = pts + own;
    check->drift_duration += own;
    if (second != check->drift_second) {
      for (s = check->drift_second + 1; s < second &&
          s <= check->drift_second + DRIFT_SECONDS + 1; s++)
        check->drift_duration_at[s % (DRIFT_SECONDS + 1)] = 0;
      check->drift_second = second;
    }
    check->drift_at[second % (DRIFT_SECONDS + 1)] = check->drift;
    check->drift_duration_at[second % (DRIFT_SECONDS + 1)] =
        MAX (check->drift_duration, 1);
  }

  if (gst_audio_buffer_map (&ab, &check->ainfo, buffer, GST_MAP_READ)) {
    run = zero_runs (check, &ab, sound);
    gst_audio_buffer_unmap (&ab);
    if (run > 0)
      add_dropout (check, now, run);
  }
}

void
pm_sink_check_sync_reset (PmSinkCheck * check)
{
  g_mutex_lock (&check->lock);
  pm_sync_video_init (&check->sync_video);
  pm_sync_audio_init (&check->sync_audio);
  check->fresh = FALSE;
  g_mutex_unlock (&check->lock);
}

PmSinkCheckKind
pm_sink_check_kind (PmSinkCheck * check)
{
  PmSinkCheckKind kind;

  g_mutex_lock (&check->lock);
  kind = check->kind;
  g_mutex_unlock (&check->lock);
  return kind;
}

void
pm_sink_check_set_sync (PmSinkCheck * check, gboolean sync)
{
  g_mutex_lock (&check->lock);
  check->sync = sync;
  g_mutex_unlock (&check->lock);
}

guint
pm_sink_check_sync (PmSinkCheck * check, GstBuffer * buffer,
    GstClockTime running, GstClockTime * events, guint max)
{
  guint found = 0;

  g_mutex_lock (&check->lock);
  if (check->sync && GST_CLOCK_TIME_IS_VALID (running) && max > 0) {
    if (check->kind == PM_SINK_CHECK_VIDEO && check->fresh) {
      check->fresh = FALSE;
      found = pm_sync_video_frame (&check->sync_video, check->brightness,
          running, events);
    } else if (check->kind == PM_SINK_CHECK_AUDIO) {
      found = pm_sync_audio_buffer (&check->sync_audio, &check->ainfo,
          buffer, running, events, max);
    }
  }
  g_mutex_unlock (&check->lock);
  return found;
}

void
pm_sink_check_buffer (PmSinkCheck * check, GstBuffer * buffer, gint64 now_us)
{
  g_mutex_lock (&check->lock);
  check->last_us = now_us;
  if (check->kind == PM_SINK_CHECK_VIDEO)
    video_buffer (check, buffer, now_us);
  else if (check->kind == PM_SINK_CHECK_AUDIO)
    audio_buffer (check, buffer, now_us);
  g_mutex_unlock (&check->lock);
}

void
pm_sink_check_state (PmSinkCheck * check, gint64 now_us,
    PmSinkCheckState * state)
{
  guint c, i;

  memset (state, 0, sizeof (*state));
  g_mutex_lock (&check->lock);
  state->kind = check->kind;
  state->last_us = check->last_us;
  state->frames = check->frames;
  state->black_frames = check->black_frames;
  state->repeated_frames = check->repeated_frames;
  state->black_since = check->black_since;
  if (check->black_since == 0) {
    gint64 starts[] = { check->exact_ok ? check->exact_since : 0,
      check->quiet_ok ? check->quiet_since : 0,
      check->part_ok ? check->part_since : 0
    };
    guint k;

    for (k = 0; k < G_N_ELEMENTS (starts); k++)
      if (starts[k] != 0 && (state->frozen_since == 0 ||
              starts[k] < state->frozen_since))
        state->frozen_since = starts[k];
  }
  state->had_sound = check->had_sound;
  state->silent_since = check->had_sound ? check->silent_since : 0;
  state->silent_zero = check->silent_zero;
  state->channels = check->kind == PM_SINK_CHECK_AUDIO ? check->shown : 0;
  for (c = 0; c < state->channels; c++) {
    gchar buf[16];

    state->channel_silent_since[c] = check->channels[c].quiet_since;
    state->channel_zero[c] = check->channels[c].quiet_zero;
    state->channel_partner[c] = pm_audio_channel_partner (&check->ainfo, c);
    g_strlcpy (state->channel_label[c], GST_AUDIO_INFO_IS_UNPOSITIONED
        (&check->ainfo) ? (g_snprintf (buf, sizeof (buf), "%u", c + 1),
            buf) : pm_audio_channel_label (check->ainfo.position[c], c, buf),
        sizeof (state->channel_label[c]));
  }
  if (check->kind == PM_SINK_CHECK_AUDIO) {
    gint64 second = now_us / G_USEC_PER_SEC, s;

    for (s = second - 3; s < second; s++) {
      /* Not before the start (a negative second: a negative index). */
      if (s < 0 || s <= check->clip_second - 4 || s > check->clip_second)
        continue;
      if (check->clipped[s % 4] >= FLAT_TOPS_PER_SECOND)
        state->clipping_seconds++;
      for (c = 0; c < state->channels; c++)
        if (check->channels[c].clipped[s % 4] >= FLAT_TOPS_PER_SECOND)
          state->channel_clipping[c]++;
    }
    /* Clipping: in 2 of the last 3 s, as the pad's. */
    for (c = 0; c < state->channels; c++)
      state->channel_clipping[c] = state->channel_clipping[c] >= 2;
  }
  for (i = 0; i < DROPOUT_SLOTS; i++)
    if (check->dropout_at[i] != 0 &&
        now_us - check->dropout_at[i] <= DROPOUT_WINDOW_US) {
      state->dropouts++;
      state->dropout_longest = MAX (state->dropout_longest,
          check->dropout_len[i]);
    }
  state->dropouts_total = check->dropouts_total;
  /* Drift over the last DRIFT_SECONDS: both ends seen. */
  if (check->kind == PM_SINK_CHECK_AUDIO &&
      check->drift_second >= DRIFT_SECONDS &&
      now_us / G_USEC_PER_SEC - check->drift_second <= 1) {
    guint then = (check->drift_second - DRIFT_SECONDS) % (DRIFT_SECONDS + 1);
    guint last = check->drift_second % (DRIFT_SECONDS + 1);
    gint64 span = check->drift_duration_at[last] -
        check->drift_duration_at[then];

    if (check->drift_duration_at[then] != 0 && span > G_GINT64_CONSTANT (5) *
        GST_SECOND)
      state->drift = (gdouble) (check->drift_at[last] -
          check->drift_at[then]) / span;
  }
  g_mutex_unlock (&check->lock);
}
