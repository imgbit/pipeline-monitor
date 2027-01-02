/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* The A/V sync test signal: its sequence, the pmsyncsrc element, and
 * finding its flashes and beeps again. */
#include <gst/gst.h>
#include <gst/audio/audio.h>
#include <gst/video/video.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "pmsync.h"

/* Gaps between 1 and 2.5 s, at least 100 ms apart from each other, every
 * two in a row a pair found nowhere else (also round the end), none twice
 * in a row; every event on a frame, its time within half a frame of the
 * sequence's, at the usual rates. */
static void
test_sequence (void)
{
  const gint rates[][2] = { {24, 1}, {25, 1}, {30000, 1001}, {30, 1},
  {50, 1}, {60, 1}
  };
  guint i, j, r;
  guint64 n, ms = 0;

  for (i = 0; i < PM_SYNC_GAPS; i++) {
    guint a = pm_sync_gap_ms (i), b = pm_sync_gap_ms ((i + 1) % PM_SYNC_GAPS);

    g_assert_cmpuint (a, >=, 1000);
    g_assert_cmpuint (a, <=, 2500);
    g_assert_cmpuint (a % 100, ==, 0);
    g_assert_cmpuint (a, !=, b);
    for (j = 0; j < i; j++)
      g_assert_false (pm_sync_gap_ms (j) == a &&
          pm_sync_gap_ms ((j + 1) % PM_SYNC_GAPS) == b);
  }
  for (r = 0; r < G_N_ELEMENTS (rates); r++) {
    ms = 0;
    /* Two rounds of the sequence. */
    for (n = 0; n < 2 * PM_SYNC_GAPS; n++) {
      guint64 frame = pm_sync_event_frame (n, rates[r][0], rates[r][1]);
      GstClockTime t = pm_sync_frame_time (frame, rates[r][0], rates[r][1]);
      GstClockTime half = pm_sync_frame_time (1, rates[r][0],
          rates[r][1]) / 2 + 1;

      ms += pm_sync_gap_ms (n % PM_SYNC_GAPS);
      g_assert_cmpuint (t + half, >=, ms * GST_MSECOND);
      g_assert_cmpuint (t, <=, ms * GST_MSECOND + half);
    }
  }
}

typedef struct
{
  PmSyncVideo video;
  PmSyncAudio audio;
  GArray *flashes, *beeps;
} Found;

static GstClockTime
running_of (GstPad * pad, GstBuffer * buffer)
{
  GstEvent *event = gst_pad_get_sticky_event (pad, GST_EVENT_SEGMENT, 0);
  const GstSegment *segment;
  GstClockTime running;

  gst_event_parse_segment (event, &segment);
  running = gst_segment_to_running_time (segment, GST_FORMAT_TIME,
      GST_BUFFER_PTS (buffer));
  gst_event_unref (event);
  return running;
}

static void
on_video (GstElement * sink, GstBuffer * buffer, GstPad * pad, Found * f)
{
  GstCaps *caps = gst_pad_get_current_caps (pad);
  GstVideoInfo info;
  GstVideoFrame frame;
  GstClockTime event;

  g_assert_true (gst_video_info_from_caps (&info, caps));
  gst_caps_unref (caps);
  g_assert_true (gst_video_frame_map (&frame, &info, buffer, GST_MAP_READ));
  if (pm_sync_video_frame (&f->video, pm_sync_frame_brightness (&frame),
          running_of (pad, buffer), &event))
    g_array_append_val (f->flashes, event);
  gst_video_frame_unmap (&frame);
}

static void
on_audio (GstElement * sink, GstBuffer * buffer, GstPad * pad, Found * f)
{
  GstCaps *caps = gst_pad_get_current_caps (pad);
  GstAudioInfo info;
  GstClockTime events[4];
  guint n, i;

  g_assert_true (gst_audio_info_from_caps (&info, caps));
  gst_caps_unref (caps);
  n = pm_sync_audio_buffer (&f->audio, &info, buffer, running_of (pad,
          buffer), events, G_N_ELEMENTS (events));
  for (i = 0; i < n; i++)
    g_array_append_val (f->beeps, events[i]);
}

/* pmsyncsrc for 30 s at this frame rate, its audio in these caps: every
 * event found, on both sides, at its time; the beep within 0.1 ms of the
 * flash. */
static void
check_source (const gchar * framerate, const gchar * audio_caps)
{
  gchar *desc = g_strdup_printf ("pmsyncsrc name=s duration=30000000000 "
      "framerate=%s s.video ! fakesink name=v sync=false "
      "signal-handoffs=true s.audio ! %s ! fakesink name=a sync=false "
      "signal-handoffs=true", framerate, audio_caps);
  GstElement *pipeline = gst_parse_launch (desc, NULL);
  GstElement *v = gst_bin_get_by_name (GST_BIN (pipeline), "v");
  GstElement *a = gst_bin_get_by_name (GST_BIN (pipeline), "a");
  GstMessage *msg;
  Found f;
  gint fps_n, fps_d;
  guint i, expected = 0;

  g_assert_nonnull (pipeline);
  g_assert_true (sscanf (framerate, "%d/%d", &fps_n, &fps_d) == 2);
  pm_sync_video_init (&f.video);
  pm_sync_audio_init (&f.audio);
  f.flashes = g_array_new (FALSE, FALSE, sizeof (GstClockTime));
  f.beeps = g_array_new (FALSE, FALSE, sizeof (GstClockTime));
  g_signal_connect (v, "handoff", G_CALLBACK (on_video), &f);
  g_signal_connect (a, "handoff", G_CALLBACK (on_audio), &f);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  msg = gst_bus_timed_pop_filtered (GST_ELEMENT_BUS (pipeline),
      60 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  g_assert_nonnull (msg);
  if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_ERROR) {
    GError *error;
    gchar *debug;

    gst_message_parse_error (msg, &error, &debug);
    g_error ("%s: %s (%s)", desc, error->message, debug);
  }
  gst_message_unref (msg);
  gst_element_set_state (pipeline, GST_STATE_NULL);

  while (pm_sync_frame_time (pm_sync_event_frame (expected, fps_n, fps_d),
          fps_n, fps_d) < 30 * GST_SECOND)
    expected++;
  g_assert_cmpuint (f.flashes->len, ==, expected);
  g_assert_cmpuint (f.beeps->len, ==, expected);
  for (i = 0; i < expected; i++) {
    GstClockTime flash = g_array_index (f.flashes, GstClockTime, i);
    GstClockTime beep = g_array_index (f.beeps, GstClockTime, i);

    g_assert_cmpuint (flash, ==, pm_sync_frame_time (pm_sync_event_frame (i,
                fps_n, fps_d), fps_n, fps_d));
    /* The beep's first sample over -20 dBFS: a few samples into it. */
    if (beep < flash || beep - flash > 100 * GST_USECOND)
      g_error ("%s %s: event %u: flash %" GST_TIME_FORMAT ", beep %"
          GST_TIME_FORMAT, framerate, audio_caps, i, GST_TIME_ARGS (flash),
          GST_TIME_ARGS (beep));
  }
  g_array_free (f.flashes, TRUE);
  g_array_free (f.beeps, TRUE);
  gst_object_unref (v);
  gst_object_unref (a);
  gst_object_unref (pipeline);
  g_free (desc);
}

static void
test_source (void)
{
  GstElementFactory *factory = gst_element_factory_find ("pmsyncsrc");

  /* Never picked by itself. */
  g_assert_nonnull (factory);
  g_assert_cmpuint (gst_plugin_feature_get_rank (GST_PLUGIN_FEATURE
          (factory)), ==, GST_RANK_NONE);
  gst_object_unref (factory);
  check_source ("30/1", "audio/x-raw");
  check_source ("25/1", "audio/x-raw,rate=44100,channels=6");
  check_source ("30000/1001", "audio/x-raw,rate=48000,channels=1");
  check_source ("60/1", "audioconvert ! audio/x-raw,format=F32LE");
}

/* Not live, seeked to 41 s: from there on every event, at its time (the
 * running time starts at the seek), flash and beep together; seeking is
 * refused live. */
static void
test_source_seek (void)
{
  GstElement *pipeline = gst_parse_launch ("pmsyncsrc name=s "
      "duration=52000000000 s.video ! fakesink name=v sync=false "
      "signal-handoffs=true s.audio ! fakesink name=a sync=false "
      "signal-handoffs=true", NULL);
  GstElement *v = gst_bin_get_by_name (GST_BIN (pipeline), "v");
  GstElement *a = gst_bin_get_by_name (GST_BIN (pipeline), "a");
  GstClockTime seek = 41 * GST_SECOND;
  GstMessage *msg;
  Found f;
  guint n = 0;
  guint64 e;

  pm_sync_video_init (&f.video);
  pm_sync_audio_init (&f.audio);
  f.flashes = g_array_new (FALSE, FALSE, sizeof (GstClockTime));
  f.beeps = g_array_new (FALSE, FALSE, sizeof (GstClockTime));
  g_signal_connect (v, "handoff", G_CALLBACK (on_video), &f);
  g_signal_connect (a, "handoff", G_CALLBACK (on_audio), &f);
  gst_element_set_state (pipeline, GST_STATE_PAUSED);
  g_assert_cmpint (gst_element_get_state (pipeline, NULL, NULL,
          10 * GST_SECOND), ==, GST_STATE_CHANGE_SUCCESS);
  g_assert_true (gst_element_seek_simple (pipeline, GST_FORMAT_TIME,
          GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE, seek));
  /* What came before the seek is not counted. */
  g_array_set_size (f.flashes, 0);
  g_array_set_size (f.beeps, 0);
  pm_sync_video_init (&f.video);
  pm_sync_audio_init (&f.audio);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  msg = gst_bus_timed_pop_filtered (GST_ELEMENT_BUS (pipeline),
      60 * GST_SECOND, GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  g_assert_nonnull (msg);
  g_assert_cmpint (GST_MESSAGE_TYPE (msg), ==, GST_MESSAGE_EOS);
  gst_message_unref (msg);
  gst_element_set_state (pipeline, GST_STATE_NULL);

  /* The events from 41 s (at least 150 ms after it: the beep is looked
   * for after 100 ms of quiet) to the end, 52 s. */
  for (e = 0; pm_sync_frame_time (pm_sync_event_frame (e, 30, 1), 30, 1) <
      52 * GST_SECOND; e++) {
    GstClockTime t = pm_sync_frame_time (pm_sync_event_frame (e, 30, 1), 30,
        1);

    if (t < seek + 150 * GST_MSECOND)
      continue;
    g_assert_cmpuint (n, <, f.flashes->len);
    g_assert_cmpuint (g_array_index (f.flashes, GstClockTime, n) + seek, ==,
        t);
    g_assert_cmpuint (g_array_index (f.beeps, GstClockTime, n) + seek, >=, t);
    g_assert_cmpuint (g_array_index (f.beeps, GstClockTime, n) + seek, <=,
        t + 100 * GST_USECOND);
    n++;
  }
  g_assert_cmpuint (n, >, 3);
  g_assert_cmpuint (f.flashes->len, ==, n);
  g_assert_cmpuint (f.beeps->len, ==, n);
  g_array_free (f.flashes, TRUE);
  g_array_free (f.beeps, TRUE);
  gst_object_unref (v);
  gst_object_unref (a);
  gst_object_unref (pipeline);

  /* Live: not seekable. */
  pipeline = gst_parse_launch ("pmsyncsrc name=s is-live=true s.video ! "
      "fakesink s.audio ! fakesink", NULL);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  g_assert_cmpint (gst_element_get_state (pipeline, NULL, NULL,
          10 * GST_SECOND), ==, GST_STATE_CHANGE_SUCCESS);
  {
    GstQuery *q = gst_query_new_seeking (GST_FORMAT_TIME);
    gboolean seekable = TRUE;

    g_assert_true (gst_element_query (pipeline, q));
    gst_query_parse_seeking (q, NULL, &seekable, NULL, NULL);
    g_assert_false (seekable);
    gst_query_unref (q);
  }
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
}

/* A flash a codec smeared over two frames: placed between them, by how
 * bright the first already is. */
static void
test_smeared_flash (void)
{
  PmSyncVideo v;
  GstClockTime frame = GST_SECOND / 25, event = 0;
  const gdouble seen[] = { 0.06, 0.06, 0.40, 0.92 };
  guint i;

  pm_sync_video_init (&v);
  for (i = 0; i < 3; i++)
    g_assert_false (pm_sync_video_frame (&v, seen[i], i * frame, &event));
  g_assert_true (pm_sync_video_frame (&v, seen[3], 3 * frame, &event));
  /* 0.34 of the 0.86 jump already in frame 2: that share of a frame
   * before frame 3. */
  g_assert_cmpuint (event, ==, 3 * frame - (GstClockTime) (frame * 0.34 /
          0.86));
  /* Not again until dark again. */
  g_assert_false (pm_sync_video_frame (&v, 0.9, 4 * frame, &event));
  g_assert_false (pm_sync_video_frame (&v, 0.05, 5 * frame, &event));
  g_assert_true (pm_sync_video_frame (&v, 0.9, 6 * frame, &event));
  g_assert_cmpuint (event, ==, 6 * frame);
}

/* A beep in the middle of a buffer: its first loud sample's time; not
 * before 100 ms of quiet; at the start of a stream, not at all. */
static void
test_beep (void)
{
  GstAudioInfo info;
  PmSyncAudio a;
  GstClockTime events[2];
  GstBuffer *quiet, *beep;
  gfloat *data;
  guint i;

  gst_audio_info_set_format (&info, GST_AUDIO_FORMAT_F32, 44100, 2, NULL);
  pm_sync_audio_init (&a);
  quiet = gst_buffer_new_allocate (NULL, 4410 * 2 * sizeof (gfloat), NULL);
  gst_buffer_memset (quiet, 0, 0, 4410 * 2 * sizeof (gfloat));
  beep = gst_buffer_new_allocate (NULL, 4410 * 2 * sizeof (gfloat), NULL);
  data = g_new0 (gfloat, 4410 * 2);
  for (i = 1000; i < 1882; i++)
    data[i * 2 + 1] = 0.5 * sin (2 * G_PI * 1000 * (i - 1000) / 44100.0);
  gst_buffer_fill (beep, 0, data, 4410 * 2 * sizeof (gfloat));
  /* Loud from the start: not a beep. */
  g_assert_cmpuint (pm_sync_audio_buffer (&a, &info, beep, 0, events, 2), ==,
      0);
  /* 100 ms quiet, then the beep. */
  g_assert_cmpuint (pm_sync_audio_buffer (&a, &info, quiet, GST_SECOND,
          events, 2), ==, 0);
  g_assert_cmpuint (pm_sync_audio_buffer (&a, &info, beep,
          GST_SECOND + 100 * GST_MSECOND, events, 2), ==, 1);
  /* The first sample over 0.1: 0.5 sin(2 pi 1000 t) > 0.1 from sample 2. */
  g_assert_cmpuint (events[0], ==, GST_SECOND + 100 * GST_MSECOND +
      gst_util_uint64_scale (1002, GST_SECOND, 44100));
  gst_buffer_unref (quiet);
  gst_buffer_unref (beep);
  g_free (data);
}

/* 100 ms of F32 stereo at 44.1 kHz: a 300 Hz hum at NOISE, and from
 * sample 1000 a 20 ms beep at BEEP (0: none). */
static GstBuffer *
room_buffer (gdouble noise, gdouble beep)
{
  gfloat *data = g_new0 (gfloat, 4410 * 2);
  GstBuffer *buffer;
  guint i;

  for (i = 0; i < 4410; i++) {
    gdouble v = noise * sin (2 * G_PI * 300 * i / 44100.0);

    if (beep > 0 && i >= 1000 && i < 1882)
      v = beep * sin (2 * G_PI * 1000 * (i - 1000) / 44100.0);
    data[i * 2] = data[i * 2 + 1] = v;
  }
  buffer = gst_buffer_new_allocate (NULL, 4410 * 2 * sizeof (gfloat), NULL);
  gst_buffer_fill (buffer, 0, data, 4410 * 2 * sizeof (gfloat));
  g_free (data);
  return buffer;
}

/* Through a microphone: a beep 10 dB above the room counts, down to
 * -30 dBFS; in a loud room not below -20 dBFS; before 500 ms of the room
 * were heard, -20 dBFS. */
static guint
beeps_in_room (gdouble noise, gdouble beep, guint quiet_buffers,
    GstClockTime * event)
{
  GstAudioInfo info;
  PmSyncAudio a;
  GstClockTime events[2];
  guint i, found = 0;

  gst_audio_info_set_format (&info, GST_AUDIO_FORMAT_F32, 44100, 2, NULL);
  pm_sync_audio_init (&a);
  for (i = 0; i <= quiet_buffers; i++) {
    GstBuffer *b = room_buffer (noise, i == quiet_buffers ? beep : 0);

    found += pm_sync_audio_buffer (&a, &info, b, i * 100 * GST_MSECOND,
        events, 2);
    gst_buffer_unref (b);
  }
  if (found > 0 && event != NULL)
    *event = events[0];
  return found;
}

static void
test_beep_room (void)
{
  GstClockTime event = 0;
  /* -21 dBFS, as recorded through a MacBook's microphone. */
  gdouble quiet_beep = 0.089;

  /* A room at -40 dBFS: the beep from its first sample over -30 dBFS
   * (0.089 sin(2 pi 1000 i / 44100) > 0.0316 from i = 3). */
  g_assert_cmpuint (beeps_in_room (0.01, quiet_beep, 8, &event), ==, 1);
  g_assert_cmpuint (event, ==, 800 * GST_MSECOND +
      gst_util_uint64_scale (1003, GST_SECOND, 44100));
  /* Only 300 ms of the room heard: -20 dBFS still. */
  g_assert_cmpuint (beeps_in_room (0.01, quiet_beep, 3, NULL), ==, 0);
  g_assert_cmpuint (beeps_in_room (0.01, 0.5, 3, NULL), ==, 1);
  /* A room at -25 dBFS: not below -20 dBFS. */
  g_assert_cmpuint (beeps_in_room (0.056, quiet_beep, 8, NULL), ==, 0);
  g_assert_cmpuint (beeps_in_room (0.056, 0.5, 8, NULL), ==, 1);
  /* A silent room: -30 dBFS at the lowest (a codec's pre-echo). */
  g_assert_cmpuint (beeps_in_room (0, 0.02, 8, NULL), ==, 0);
  g_assert_cmpuint (beeps_in_room (0, quiet_beep, 8, NULL), ==, 1);
}

/* Events FIRST .. FIRST + COUNT - 1 of the sequence, on frames at
 * FPS_N/FPS_D (1000/1: exact), from 10 s; their timestamps SHIFT later,
 * played LATE after them; the ones in DROP (bits from FIRST) left out;
 * JITTER added and taken away in turn. */
static void
make_track (PmSyncTrack * t, guint64 first, guint count, gint fps_n,
    gint fps_d, GstClockTimeDiff shift, GstClockTime late, guint64 drop,
    GstClockTimeDiff jitter)
{
  guint i;

  memset (t, 0, sizeof (*t));
  for (i = 0; i < count; i++) {
    PmSyncEvent e;
    GstClockTimeDiff wobble = i % 2 ? jitter : -jitter;

    if (i < 64 && (drop & (G_GUINT64_CONSTANT (1) << i)))
      continue;
    e.stamped = 200 * GST_SECOND + pm_sync_frame_time (pm_sync_event_frame
        (first + i, fps_n, fps_d), fps_n, fps_d) + shift + wobble;
    e.late = late;
    e.played = e.stamped + late;
    pm_sync_track_add (t, &e);
  }
}

static void
expect_places (const PmSyncTrack * t, guint64 first, guint64 drop)
{
  gint places[PM_SYNC_KEEP];
  guint i, k = 0;

  g_assert_true (pm_sync_track_places (t, places));
  for (i = 0; k < t->n; i++) {
    if (i < 64 && (drop & (G_GUINT64_CONSTANT (1) << i)))
      continue;
    g_assert_cmpint (places[k], ==, (gint) ((first + i) % PM_SYNC_GAPS));
    k++;
  }
}

/* Recognised from 4 gaps (5 events), not from 3; anywhere in the
 * sequence, across its end, at the usual frame rates; with events 20 ms
 * off either way (gaps 40 ms off), not 40 ms (80 ms); with one or two
 * events missing in a row. */
static void
test_recognise (void)
{
  const gint rates[][2] = { {24, 1}, {25, 1}, {30000, 1001}, {60, 1} };
  PmSyncTrack t;
  gint places[PM_SYNC_KEEP];
  guint r;

  make_track (&t, 0, 5, 1000, 1, 0, 0, 0, 0);
  expect_places (&t, 0, 0);
  make_track (&t, 0, 4, 1000, 1, 0, 0, 0, 0);
  g_assert_false (pm_sync_track_places (&t, places));
  make_track (&t, 37, 6, 1000, 1, 0, 0, 0, 0);
  expect_places (&t, 37, 0);
  make_track (&t, 61, 7, 1000, 1, 0, 0, 0, 0);
  expect_places (&t, 61, 0);
  for (r = 0; r < G_N_ELEMENTS (rates); r++) {
    make_track (&t, 10, 8, rates[r][0], rates[r][1], 0, 0, 0, 0);
    expect_places (&t, 10, 0);
  }
  make_track (&t, 5, 8, 25, 1, 0, 0, 0, 20 * GST_MSECOND);
  expect_places (&t, 5, 0);
  make_track (&t, 5, 8, 25, 1, 0, 0, 0, 40 * GST_MSECOND);
  g_assert_false (pm_sync_track_places (&t, places));
  /* One missing (the 3rd), two in a row (the 6th, 7th). */
  make_track (&t, 20, 12, 25, 1, 0, 0, (1 << 2) | (1 << 5) | (1 << 6), 0);
  expect_places (&t, 20, (1 << 2) | (1 << 5) | (1 << 6));
  /* Many events, more than are kept: the newest. */
  make_track (&t, 3, 100, 25, 1, 0, 0, 0, 0);
  g_assert_cmpuint (t.n, ==, PM_SYNC_KEEP);
  expect_places (&t, 3 + 100 - PM_SYNC_KEEP, 0);
}

static void
add_at (PmSyncTrack * t, GstClockTime at)
{
  PmSyncEvent e = { at, at, 0 };

  pm_sync_track_add (t, &e);
}

/* Not the signal: flashes or sounds every 1 s or 2 s (ticks), every other
 * frame (a blinking picture), at random gaps (cuts and loud sounds in a
 * film), checked after every event: never recognised. A stray event (a
 * click) stops it until four gaps fit again; one missing among the newest
 * gaps too. */
static void
test_ordinary_content (void)
{
  PmSyncTrack t;
  gint places[PM_SYNC_KEEP];
  GRand *rand = g_rand_new_with_seed (2026);
  guint i, round;
  GstClockTime at;

  for (round = 0; round < 3; round++) {
    const GstClockTime every[] = { GST_SECOND, 2 * GST_SECOND,
      2 * GST_SECOND / 25
    };

    memset (&t, 0, sizeof (t));
    for (i = 0; i < 40; i++)
      add_at (&t, 10 * GST_SECOND + i * every[round]);
    g_assert_false (pm_sync_track_places (&t, places));
  }
  for (round = 0; round < 200; round++) {
    memset (&t, 0, sizeof (t));
    at = 10 * GST_SECOND;
    for (i = 0; i < 12; i++) {
      at += g_rand_int_range (rand, 300, 3000) * GST_MSECOND;
      add_at (&t, at);
      g_assert_false (pm_sync_track_places (&t, places));
    }
  }
  g_rand_free (rand);

  /* The signal, then a click 400 ms after an event: not recognised; again
   * once four more gaps fit. */
  make_track (&t, 0, 8, 25, 1, 0, 0, 0, 0);
  add_at (&t, t.events[t.n - 1].stamped + 400 * GST_MSECOND);
  g_assert_false (pm_sync_track_places (&t, places));
  for (i = 8; i < 13; i++) {
    PmSyncEvent e;

    e.stamped = e.played = 200 * GST_SECOND + pm_sync_frame_time
        (pm_sync_event_frame (i, 25, 1), 25, 1);
    e.late = 0;
    pm_sync_track_add (&t, &e);
    g_assert_true (pm_sync_track_places (&t, places) == (i >= 12));
  }
  /* An event missing among the newest four gaps: not yet. */
  make_track (&t, 0, 10, 25, 1, 0, 0, 1 << 8, 0);
  g_assert_false (pm_sync_track_places (&t, places));
}

static void
expect_offset (GstClockTimeDiff shift)
{
  PmSyncTrack video, audio;
  PmSyncResult r;

  make_track (&video, 40, 30, 25, 1, 0, 0, 0, 0);
  make_track (&audio, 40, 30, 25, 1, shift, 0, 0, 0);
  pm_sync_pair (&video, &audio, &r);
  if (r.status != PM_SYNC_MEASURED || r.offset != shift ||
      r.stamped != shift || r.mean != shift || r.spread != 0 ||
      r.pairs != PM_SYNC_PAIRS)
    g_error ("shift %" G_GINT64_FORMAT ": status %d offset %" G_GINT64_FORMAT
        " pairs %u", shift, r.status, r.offset, r.pairs);
}

/* Audio shifted by any amount within half a cycle (±56 s) is read as
 * exactly that: also whole gaps (2 s, 4 s) a fixed period would hide, and
 * 1.5 s it would read as 0.5 s the other way. */
static void
test_pair_offsets (void)
{
  const GstClockTimeDiff ms = GST_MSECOND;
  const GstClockTimeDiff shifts[] = { 0, 1 * ms, -1 * ms, 45 * ms,
    -125 * ms, 100 * ms, -100 * ms, 1500 * ms, 2000 * ms, -2000 * ms,
    4000 * ms, 20000 * ms, -45000 * ms, 55000 * ms, -55000 * ms
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (shifts); i++)
    expect_offset (shifts[i]);
}

/* Video drawn 48 ms late: as played, audio 48 ms earlier than the
 * timestamps say. */
static void
test_pair_late_video (void)
{
  PmSyncTrack video, audio;
  PmSyncResult r;

  make_track (&video, 0, 20, 30, 1, 0, 48 * GST_MSECOND, 0, 0);
  make_track (&audio, 0, 20, 30, 1, 12 * GST_MSECOND, 0, 0, 0);
  pm_sync_pair (&video, &audio, &r);
  g_assert_cmpint (r.status, ==, PM_SYNC_MEASURED);
  g_assert_cmpint (r.stamped, ==, 12 * GST_MSECOND);
  g_assert_cmpint (r.offset, ==, -36 * GST_MSECOND);
  g_assert_cmpint (r.video_late, ==, 48 * GST_MSECOND);
}

/* Flashes missing (dropped frames) and beeps missing elsewhere: the rest
 * still paired, right. The spread of offsets that wobble by ±5 ms. */
static void
test_pair_missing_and_spread (void)
{
  PmSyncTrack video, audio;
  PmSyncResult r;

  /* Older than the newest four gaps (missing there is not recognised). */
  make_track (&video, 7, 25, 25, 1, 0, 0, (1 << 15) | (1 << 17), 0);
  make_track (&audio, 7, 25, 25, 1, 300 * GST_MSECOND, 0, (1 << 16), 0);
  pm_sync_pair (&video, &audio, &r);
  g_assert_cmpint (r.status, ==, PM_SYNC_MEASURED);
  g_assert_cmpint (r.offset, ==, 300 * GST_MSECOND);
  g_assert_cmpuint (r.pairs, ==, PM_SYNC_PAIRS);

  make_track (&video, 7, 25, 25, 1, 0, 0, 0, 0);
  make_track (&audio, 7, 25, 25, 1, 80 * GST_MSECOND, 0, 0,
      5 * GST_MSECOND);
  pm_sync_pair (&video, &audio, &r);
  g_assert_cmpint (r.status, ==, PM_SYNC_MEASURED);
  g_assert_cmpint (r.mean, >=, 79 * GST_MSECOND);
  g_assert_cmpint (r.mean, <=, 81 * GST_MSECOND);
  g_assert_cmpint (r.spread, ==, 10 * GST_MSECOND);
}

/* An offset changed (Sync Offset set in OBS): once the newest four gaps
 * are after it (recognised again), the average starts from the pairs
 * after it; readings that jump (±20 ms) keep the window whole. */
static void
test_pair_change (void)
{
  PmSyncTrack video, audio, later;
  PmSyncResult r;
  guint i;

  make_track (&video, 7, 25, 25, 1, 0, 0, 0, 0);
  /* 19 beeps at 0, the newest 6 200 ms later. */
  make_track (&audio, 7, 19, 25, 1, 0, 0, 0, 0);
  make_track (&later, 26, 6, 25, 1, 200 * GST_MSECOND, 0, 0, 0);
  for (i = 0; i < later.n; i++)
    pm_sync_track_add (&audio, &later.events[i]);
  pm_sync_pair (&video, &audio, &r);
  g_assert_cmpint (r.status, ==, PM_SYNC_MEASURED);
  g_assert_cmpuint (r.pairs, ==, 6);
  g_assert_cmpint (r.mean, ==, 200 * GST_MSECOND);
  g_assert_cmpint (r.spread, ==, 0);

  /* Readings that jump (as through a camera): the window whole. */
  make_track (&audio, 7, 25, 25, 1, 40 * GST_MSECOND, 0, 0,
      20 * GST_MSECOND);
  pm_sync_pair (&video, &audio, &r);
  /* (One flash of the oldest may get no place: its gaps jumped.) */
  g_assert_cmpuint (r.pairs, >=, PM_SYNC_PAIRS - 1);
  g_assert_cmpint (r.mean, >=, 37 * GST_MSECOND);
  g_assert_cmpint (r.mean, <=, 43 * GST_MSECOND);
  g_assert_cmpint (r.spread, ==, 40 * GST_MSECOND);
}

/* No signal on one side: nothing measured. The signal on both, but no
 * event on both sides within half a cycle: not paired. */
static void
test_pair_states (void)
{
  PmSyncTrack video, audio;
  PmSyncResult r;

  make_track (&video, 0, 10, 25, 1, 0, 0, 0, 0);
  make_track (&audio, 0, 3, 25, 1, 0, 0, 0, 0);
  pm_sync_pair (&video, &audio, &r);
  g_assert_cmpint (r.status, ==, PM_SYNC_NO_SIGNAL);
  g_assert_cmpuint (r.pairs, ==, 0);
  /* Events 0-5 against 20-25 at the same times: no place on both. */
  make_track (&video, 0, 6, 25, 1, 0, 0, 0, 0);
  make_track (&audio, 20, 6, 25, 1, 0, 0, 0, 0);
  pm_sync_pair (&video, &audio, &r);
  g_assert_cmpint (r.status, ==, PM_SYNC_UNPAIRED);
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/sync/sequence", test_sequence);
  g_test_add_func ("/sync/smeared-flash", test_smeared_flash);
  g_test_add_func ("/sync/beep", test_beep);
  g_test_add_func ("/sync/beep-room", test_beep_room);
  g_test_add_func ("/sync/source", test_source);
  g_test_add_func ("/sync/source-seek", test_source_seek);
  g_test_add_func ("/sync/recognise", test_recognise);
  g_test_add_func ("/sync/ordinary-content", test_ordinary_content);
  g_test_add_func ("/sync/pair-offsets", test_pair_offsets);
  g_test_add_func ("/sync/pair-late-video", test_pair_late_video);
  g_test_add_func ("/sync/pair-missing-and-spread",
      test_pair_missing_and_spread);
  g_test_add_func ("/sync/pair-states", test_pair_states);
  g_test_add_func ("/sync/pair-change", test_pair_change);
  return g_test_run ();
}
