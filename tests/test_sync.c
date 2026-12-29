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

/* All gaps different and between 1 and 2.5 s; every event on a frame, its
 * time within half a frame of the sequence's, at the usual rates. */
static void
test_sequence (void)
{
  const gint rates[][2] = { {24, 1}, {25, 1}, {30000, 1001}, {30, 1},
  {50, 1}, {60, 1}
  };
  guint i, j, r;
  guint64 n, ms = 0;

  for (i = 0; i < PM_SYNC_GAPS; i++) {
    g_assert_cmpuint (pm_sync_gaps_ms[i], >=, 1000);
    g_assert_cmpuint (pm_sync_gaps_ms[i], <=, 2500);
    for (j = 0; j < i; j++)
      g_assert_cmpuint (pm_sync_gaps_ms[i], !=, pm_sync_gaps_ms[j]);
  }
  for (r = 0; r < G_N_ELEMENTS (rates); r++) {
    ms = 0;
    /* Two rounds of the sequence. */
    for (n = 0; n < 2 * PM_SYNC_GAPS; n++) {
      guint64 frame = pm_sync_event_frame (n, rates[r][0], rates[r][1]);
      GstClockTime t = pm_sync_frame_time (frame, rates[r][0], rates[r][1]);
      GstClockTime half = pm_sync_frame_time (1, rates[r][0],
          rates[r][1]) / 2 + 1;

      ms += pm_sync_gaps_ms[n % PM_SYNC_GAPS];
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

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/sync/sequence", test_sequence);
  g_test_add_func ("/sync/smeared-flash", test_smeared_flash);
  g_test_add_func ("/sync/beep", test_beep);
  g_test_add_func ("/sync/source", test_source);
  return g_test_run ();
}
