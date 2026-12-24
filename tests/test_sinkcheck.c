/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* What reaches a sink, on made-up streams with their own times: the facts
 * (black, repeated frames, silence, zeros, clipping, dropouts) and when a
 * picture counts as frozen. Each case says what a person would expect. */
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include <gst/audio/audio.h>
#include <gst/video/video.h>
#include <math.h>
#include <string.h>
#ifdef __linux__
#include <gst/allocators/allocators.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "pmsinkcheck.h"

#define W 160
#define H 90
#define FPS 30
#define US(s) ((gint64) ((s) * G_USEC_PER_SEC))

static GRand *rnd;

/* A GRAY8 frame: a flat level, optionally a bright square at x, noise. */
static GstBuffer *
frame (guint8 base, gint square, guint8 level, gint noise)
{
  GstBuffer *b = gst_buffer_new_allocate (NULL, W * H, NULL);
  GstMapInfo m;
  gint x, y;

  gst_buffer_map (b, &m, GST_MAP_WRITE);
  memset (m.data, base, W * H);
  if (square >= 0)
    for (y = 30; y < 60; y++)
      for (x = square; x < MIN (square + 24, W); x++)
        m.data[y * W + x] = level;
  if (noise)
    for (x = 0; x < W * H; x++)
      m.data[x] = CLAMP (m.data[x] + g_rand_int_range (rnd, -noise,
              noise + 1), 0, 255);
  gst_buffer_unmap (b, &m);
  return b;
}

static PmSinkCheck *
video_check (void)
{
  PmSinkCheck *check = pm_sink_check_new ();
  GstCaps *caps = gst_caps_from_string ("video/x-raw,format=GRAY8,"
      "width=160,height=90,framerate=30/1");

  pm_sink_check_caps (check, caps);
  gst_caps_unref (caps);
  return check;
}

/* Feeds n frames from make (frame index -> buffer, owned), at 30 fps
 * plus a jump at frame jump_at; returns the last frame's time. */
typedef GstBuffer *(*Maker) (guint i);

static gint64
feed (PmSinkCheck * check, Maker make, guint n, guint jump_at, gint64 jump)
{
  gint64 now = 0;
  guint i;

  for (i = 0; i < n; i++) {
    GstBuffer *b = make (i);

    now = US (1.0) + (gint64) i * G_USEC_PER_SEC / FPS +
        (jump_at && i >= jump_at ? jump : 0);
    pm_sink_check_buffer (check, b, now);
    gst_buffer_unref (b);
  }
  return now;
}

static gboolean
frozen_at (PmSinkCheck * check, gint64 now, gint64 * since)
{
  PmSinkCheckState s;

  pm_sink_check_state (check, now, &s);
  *since = s.frozen_since;
  return s.frozen_since != 0 && now - s.frozen_since >= US (10);
}

/* Frames of the scenarios. */
static GstBuffer *moving (guint i) { return frame (90, (i * 5) % (W - 24), 255, 0); }
static GstBuffer *freeze_12s (guint i) { return moving (i >= 20 * FPS && i < 32 * FPS ? 20 * FPS : i); }
static GstBuffer *freeze_3s (guint i) { return moving (i >= 20 * FPS && i < 23 * FPS ? 20 * FPS : i); }
static GstBuffer *slide (guint i) { return frame (200, 20, 30, 0); }
static GstBuffer *slides_30s (guint i) { return (i / (30 * FPS)) % 2 ? frame (60, 100, 230, 0) : slide (i); }
static GstBuffer *noisy_static (guint i) { return frame (90, 70, 255, 3); }
static GstBuffer *noisy_frozen_buffer;
static GstBuffer *noisy_freezes (guint i) {
  return i < 20 * FPS ? noisy_static (i) : gst_buffer_ref (noisy_frozen_buffer);
}
static GstBuffer *cadence (guint i) {
  /* 25 fps content at 30 fps: every 6th frame repeats; frozen from 20 s. */
  guint src = i - i / 6;
  return moving (i >= 20 * FPS && i < 35 * FPS ? 20 * FPS - (20 * FPS) / 6 : src);
}
static GstBuffer *osd_clock (guint i, gboolean freeze)
{
  GstBuffer *b = freeze && i >= 20 * FPS ? gst_buffer_copy_deep
      (noisy_frozen_buffer) : noisy_static (i);
  GstMapInfo m;
  gint x, y;

  gst_buffer_map (b, &m, GST_MAP_WRITE);
  for (y = 2; y < 12; y++)
    for (x = 2; x < 40; x++)
      m.data[y * W + x] = (x + i / FPS) % 7 < 3 ? 255 : 0;
  gst_buffer_unmap (b, &m);
  return b;
}
static GstBuffer *osd_freezes (guint i) { return osd_clock (i, TRUE); }
static GstBuffer *osd_live (guint i) { return osd_clock (i, FALSE); }
static GstBuffer *black_one (guint i) { return i == 20 * FPS ? frame (16, -1, 0, 0) : moving (i); }
static GstBuffer *dark (guint i) { return frame (24, (i * 3) % (W - 24), 45, 6); }
/* A ticker: a small fixed strip that keeps changing, over a picture
 * (moving, then frozen from 20 s). */
static GstBuffer *
with_ticker (guint i, gboolean freeze)
{
  GstBuffer *b = moving (freeze && i >= 20 * FPS ? 20 * FPS : i);
  GstMapInfo m;
  gint x, y;

  b = gst_buffer_make_writable (b);
  gst_buffer_map (b, &m, GST_MAP_WRITE);
  for (y = 80; y < 90; y++)
    for (x = 0; x < W; x++)
      m.data[y * W + x] = (x + i * 4) % 23 < 9 ? 250 : 10;
  gst_buffer_unmap (b, &m);
  return b;
}
static GstBuffer *ticker_freezes (guint i) { return with_ticker (i, TRUE); }
static GstBuffer *ticker_live (guint i) { return with_ticker (i, FALSE); }

static void
expect_frozen (const gchar * name, Maker make, gboolean frozen, gdouble from)
{
  PmSinkCheck *check = video_check ();
  gint64 last = feed (check, make, 60 * FPS, 0, 0), since = 0;
  gint64 at = frozen ? US (1.0 + from + 11) : last;
  gboolean got;

  if (frozen) {
    /* Look at it 11 s into the freeze (before the picture moves again). */
    pm_sink_check_free (check);
    check = video_check ();
    feed (check, make, (guint) ((from + 11) * FPS), 0, 0);
  }
  got = frozen_at (check, at, &since);
  if (got != frozen)
    g_error ("%s: frozen %s, expected %s (since %.1f s)", name,
        got ? "yes" : "no", frozen ? "yes" : "no", (since - US (1)) / 1e6);
  if (frozen && ABS (since - US (1.0 + from)) > US (0.1))
    g_error ("%s: frozen since %.1f s, expected %.1f s", name,
        (since - US (1)) / 1e6, from);
  pm_sink_check_free (check);
}

/* Frozen only where a person would say so. */
static void
test_frozen (void)
{
  noisy_frozen_buffer = frame (90, 70, 255, 3);
  expect_frozen ("moving", moving, FALSE, 0);
  expect_frozen ("freeze 12 s", freeze_12s, TRUE, 20);
  expect_frozen ("freeze 3 s", freeze_3s, FALSE, 0);
  expect_frozen ("static slide", slide, FALSE, 0);
  expect_frozen ("slides every 30 s", slides_30s, FALSE, 0);
  expect_frozen ("static noisy camera", noisy_static, FALSE, 0);
  expect_frozen ("noisy camera freezes", noisy_freezes, TRUE, 20);
  expect_frozen ("25 fps at 30 fps, frozen", cadence, TRUE, 20);
  expect_frozen ("camera clock ticks, frozen", osd_freezes, TRUE, 20);
  expect_frozen ("camera clock ticks, live", osd_live, FALSE, 0);
  expect_frozen ("dark scene", dark, FALSE, 0);
  expect_frozen ("frozen under a ticker", ticker_freezes, TRUE, 20);
  expect_frozen ("moving under a ticker", ticker_live, FALSE, 0);
  gst_buffer_unref (noisy_frozen_buffer);
}

/* Black frames are counted; a black stretch is reported with its start;
 * a dark scene is not black. */
static void
test_black (void)
{
  PmSinkCheck *check = video_check ();
  PmSinkCheckState s;
  gint64 now;

  now = feed (check, black_one, 60 * FPS, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.frames, ==, 60 * FPS);
  g_assert_cmpuint (s.black_frames, ==, 1);
  g_assert_cmpint (s.black_since, ==, 0);
  pm_sink_check_free (check);

  check = video_check ();
  now = feed (check, dark, 30 * FPS, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.black_frames, ==, 0);
  pm_sink_check_free (check);
}

/* Formats: a 10-bit planar and an RGB picture are read too; memory the
 * CPU cannot map is left alone. */
static void
test_formats (void)
{
  const gchar *caps[] = {
    "video/x-raw,format=I420_10LE,width=64,height=36,framerate=30/1",
    "video/x-raw,format=BGRx,width=64,height=36,framerate=30/1",
    "video/x-raw,format=NV12,width=64,height=36,framerate=30/1",
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (caps); i++) {
    PmSinkCheck *check = pm_sink_check_new ();
    GstCaps *c = gst_caps_from_string (caps[i]);
    GstVideoInfo info;
    GstBuffer *b;
    PmSinkCheckState s;

    pm_sink_check_caps (check, c);
    gst_video_info_from_caps (&info, c);
    b = gst_buffer_new_allocate (NULL, info.size, NULL);
    gst_buffer_memset (b, 0, 0, info.size);
    pm_sink_check_buffer (check, b, US (1));
    pm_sink_check_state (check, US (1), &s);
    g_assert_cmpint (s.kind, ==, PM_SINK_CHECK_VIDEO);
    g_assert_cmpuint (s.frames, ==, 1);
    gst_buffer_unref (b);
    gst_caps_unref (c);
    pm_sink_check_free (check);
  }
  {
    PmSinkCheck *check = pm_sink_check_new ();
    GstCaps *c = gst_caps_from_string ("video/x-raw(memory:VulkanImage),"
        "format=RGBA,width=64,height=36");
    PmSinkCheckState s;

    /* Memory no frame reader reads: not looked at. */
    pm_sink_check_caps (check, c);
    pm_sink_check_state (check, US (1), &s);
    g_assert_cmpint (s.kind, ==, PM_SINK_CHECK_NONE);
    gst_caps_unref (c);
    pm_sink_check_free (check);
  }
  {
    PmSinkCheck *check = pm_sink_check_new ();
    GstCaps *c = gst_caps_from_string ("video/x-raw(memory:GLMemory),"
        "format=RGBA,width=64,height=36");
    GstVideoInfo info;
    PmSinkCheckState s;
    gint i;

    /* GL frames (mapped here from a plain buffer, as GL memory maps): read,
     * at most one per 200 ms. */
    pm_sink_check_caps (check, c);
    gst_video_info_from_caps (&info, c);
    for (i = 0; i < 10; i++) {
      GstBuffer *b = gst_buffer_new_allocate (NULL, GST_VIDEO_INFO_SIZE
          (&info), NULL);

      gst_buffer_memset (b, 0, 0, GST_VIDEO_INFO_SIZE (&info));
      pm_sink_check_buffer (check, b, US (1) + i * 50000);
      gst_buffer_unref (b);
    }
    pm_sink_check_state (check, US (1) + 450000, &s);
    g_assert_cmpint (s.kind, ==, PM_SINK_CHECK_VIDEO);
    g_assert_cmpuint (s.frames, ==, 3);
    gst_caps_unref (c);
    pm_sink_check_free (check);
  }
}

#ifdef __linux__
/* Black frames in DMABuf (a memory file, mapped as a camera's or decoder's
 * buffers are): read at most five times a second, black. */
static void
check_dmabuf (const gchar * caps_text)
{
  PmSinkCheck *check = pm_sink_check_new ();
  GstCaps *c = gst_caps_from_string (caps_text);
  GstAllocator *allocator = gst_dmabuf_allocator_new ();
  gsize size = 64 * 36 * 4;
  PmSinkCheckState s;
  gint i;

  pm_sink_check_caps (check, c);
  for (i = 0; i < 10; i++) {
    gint fd = memfd_create ("frame", 0);
    GstBuffer *b = gst_buffer_new ();

    g_assert_cmpint (fd, >=, 0);
    g_assert_cmpint (ftruncate (fd, size), ==, 0);
    gst_buffer_append_memory (b, gst_dmabuf_allocator_alloc (allocator, fd,
            size));
    pm_sink_check_buffer (check, b, US (1) + i * 100000);
    gst_buffer_unref (b);
  }
  pm_sink_check_state (check, US (2), &s);
  g_assert_cmpint (s.kind, ==, PM_SINK_CHECK_VIDEO);
  g_assert_cmpuint (s.frames, ==, 5);
  g_assert_cmpuint (s.black_frames, ==, 5);
  gst_object_unref (allocator);
  gst_caps_unref (c);
  pm_sink_check_free (check);
}

static void
test_dmabuf (void)
{
  check_dmabuf ("video/x-raw(memory:DMABuf),format=RGBA,width=64,height=36");
#if GST_CHECK_VERSION(1, 24, 0)
  check_dmabuf ("video/x-raw(memory:DMABuf),format=DMA_DRM,width=64,"
      "height=36,drm-format=AB24");
#endif
}
#endif

/* Audio: 48 kHz stereo S16, 10 ms buffers, made by a function of the
 * channel and the sample's time. */
#define RATE 48000
#define BLOCK 480

typedef gdouble (*Wave) (guint channel, guint64 sample);

static PmSinkCheck *
audio_check (const gchar * format)
{
  PmSinkCheck *check = pm_sink_check_new ();
  gchar *text = g_strdup_printf ("audio/x-raw,format=%s,rate=48000,"
      "channels=2,layout=interleaved,channel-mask=(bitmask)0x3", format);
  GstCaps *caps = gst_caps_from_string (text);

  pm_sink_check_caps (check, caps);
  gst_caps_unref (caps);
  g_free (text);
  return check;
}

/* Timestamps this much faster than the samples (1.01: 1 %). */
static gdouble pts_scale = 1.0;

/* Feeds seconds of audio; skip: buffers (by index) left out, as missing
 * samples. Returns the time after the last. */
static gint64
feed_audio (PmSinkCheck * check, Wave wave, gdouble seconds, guint skip_from,
    guint skip_n)
{
  guint blocks = (guint) (seconds * RATE / BLOCK), i, j, c;
  gint64 now = 0;

  for (i = 0; i < blocks; i++) {
    GstBuffer *b;
    GstMapInfo m;

    if (skip_n && i >= skip_from && i < skip_from + skip_n)
      continue;
    b = gst_buffer_new_allocate (NULL, BLOCK * 2 * 2, NULL);
    gst_buffer_map (b, &m, GST_MAP_WRITE);
    for (j = 0; j < BLOCK; j++)
      for (c = 0; c < 2; c++) {
        gdouble v = wave (c, (guint64) i * BLOCK + j);

        ((gint16 *) m.data)[j * 2 + c] = (gint16) CLAMP (v * 32767, -32768,
            32767);
      }
    gst_buffer_unmap (b, &m);
    GST_BUFFER_PTS (b) = (GstClockTime) (gst_util_uint64_scale (i * BLOCK,
            GST_SECOND, RATE) * pts_scale);
    GST_BUFFER_DURATION (b) = gst_util_uint64_scale (BLOCK, GST_SECOND,
        RATE);
    now = US (1.0) + (gint64) i * BLOCK * G_USEC_PER_SEC / RATE;
    pm_sink_check_buffer (check, b, now);
    gst_buffer_unref (b);
  }
  return now;
}

static gdouble
tone (guint c, guint64 n)
{
  return 0.3 * sin (2 * G_PI * (c ? 554 : 440) * n / RATE);
}

static gdouble t_silent_after_10s (guint c, guint64 n) { return n < 10 * RATE ? tone (c, n) : 0; }
static gdouble t_quiet_after_10s (guint c, guint64 n) {
  /* Noise around -70 dBFS: not zero, but nothing to hear. */
  return n < 10 * RATE ? tone (c, n) : 0.0003 * sin (n * 12.9898);
}
static gdouble t_right_dead (guint c, guint64 n) { return c == 1 && n > 2 * RATE ? 0 : tone (c, n); }
static gdouble t_clipping (guint c, guint64 n) { return tone (c, n) * 5; }
static gdouble t_hot_master (guint c, guint64 n) {
  /* A few flat tops a second (5 on each channel), as in a film's loud
   * moments. */
  guint64 k = n % (RATE / 5);
  return k < 4 ? 1.0 : tone (c, n) * 3.2;
}
static gdouble t_peaks (guint c, guint64 n) {
  /* Loud, mastered: single samples at full scale (and two in a row), not
   * flat tops. */
  guint64 k = n % 480;
  return k == 0 || k == 200 || k == 201 ? (k == 0 ? -1.0 : 1.0) :
      tone (c, n) * 3.2;
}
static gdouble t_cracks (guint c, guint64 n) {
  /* 20 ms of zeros every 2 s inside the tone. */
  return n % (2 * RATE) < RATE / 50 ? 0 : tone (c, n);
}
static gdouble t_pauses (guint c, guint64 n) {
  /* Speech-like: 300 ms pauses of exact zeros: not dropouts. */
  return n % RATE < RATE * 3 / 10 ? 0 : tone (c, n);
}

/* Every channel of multichannel audio, interleaved S16: its pair, its
 * name, quiet and clipping per channel. wave gives a channel's sample. */
static PmSinkCheck *
feed_channels (const gchar * caps_text, guint channels, Wave wave,
    gdouble seconds, PmSinkCheckState * state)
{
  PmSinkCheck *check = pm_sink_check_new ();
  GstCaps *caps = gst_caps_from_string (caps_text);
  guint blocks = (guint) (seconds * RATE / BLOCK), i, j, c;
  gint64 now = 0;

  pm_sink_check_caps (check, caps);
  gst_caps_unref (caps);
  for (i = 0; i < blocks; i++) {
    GstBuffer *b = gst_buffer_new_allocate (NULL, BLOCK * channels * 2, NULL);
    GstMapInfo m;

    gst_buffer_map (b, &m, GST_MAP_WRITE);
    for (j = 0; j < BLOCK; j++)
      for (c = 0; c < channels; c++)
        ((gint16 *) m.data)[j * channels + c] = (gint16) CLAMP (wave (c,
                (guint64) i * BLOCK + j) * 32767, -32768, 32767);
    gst_buffer_unmap (b, &m);
    GST_BUFFER_PTS (b) = gst_util_uint64_scale (i * BLOCK, GST_SECOND, RATE);
    GST_BUFFER_DURATION (b) = gst_util_uint64_scale (BLOCK, GST_SECOND,
        RATE);
    now = US (1.0) + (gint64) i * BLOCK * G_USEC_PER_SEC / RATE;
    pm_sink_check_buffer (check, b, now);
    gst_buffer_unref (b);
  }
  pm_sink_check_state (check, now, state);
  return check;
}

/* 5.1: RR silent, FR clipping (a square from full scale on one side to
 * full scale on the other, with no sample between: each top counts), the
 * rest a sine. */
static gdouble
surround_wave (guint c, guint64 sample)
{
  gdouble sine = sin (2 * G_PI * 440.0 * sample / RATE);

  if (c == 5)
    return 0.0;
  if (c == 1)
    return sine > 0 ? 2.0 : -2.0;
  return 0.3 * sine;
}

/* 256 unpositioned channels (the most): channel 100 silent. */
static gdouble
many_wave (guint c, guint64 sample)
{
  return c == 99 ? 0.0 : 0.3 * sin (2 * G_PI * 440.0 * sample / RATE);
}

/* 16 unpositioned channels: channel 8 silent. */
static gdouble
sixteen_wave (guint c, guint64 sample)
{
  return c == 7 ? 0.0 : 0.3 * sin (2 * G_PI * 440.0 * sample / RATE);
}

static void
test_channels (void)
{
  PmSinkCheckState s;
  PmSinkCheck *check;

  /* FL FR C LFE RL RR. */
  check = feed_channels ("audio/x-raw,format=S16LE,rate=48000,channels=6,"
      "layout=interleaved,channel-mask=(bitmask)0x3f", 6, surround_wave, 3.0,
      &s);
  g_assert_cmpuint (s.channels, ==, 6);
  g_assert_cmpint (s.channel_partner[0], ==, 1);
  g_assert_cmpint (s.channel_partner[1], ==, 0);
  g_assert_cmpint (s.channel_partner[2], ==, -1);
  g_assert_cmpint (s.channel_partner[3], ==, -1);
  g_assert_cmpint (s.channel_partner[5], ==, 4);
  g_assert_cmpstr (s.channel_label[2], ==, "C");
  g_assert_cmpstr (s.channel_label[5], ==, "RR");
  g_assert_cmpint (s.channel_silent_since[5], !=, 0);
  g_assert_true (s.channel_zero[5]);
  g_assert_cmpint (s.channel_silent_since[4], ==, 0);
  g_assert_true (s.channel_clipping[1]);
  g_assert_false (s.channel_clipping[0]);
  g_assert_cmpuint (s.clipping_seconds, >=, 2);
  pm_sink_check_free (check);

  /* Without positions: pairs in order, names are numbers. */
  check = feed_channels ("audio/x-raw,format=S16LE,rate=48000,channels=16,"
      "layout=interleaved,channel-mask=(bitmask)0x0", 16, sixteen_wave, 1.0,
      &s);
  g_assert_cmpuint (s.channels, ==, 16);
  g_assert_cmpint (s.channel_partner[7], ==, 6);
  g_assert_cmpint (s.channel_partner[14], ==, 15);
  g_assert_cmpstr (s.channel_label[7], ==, "8");
  g_assert_cmpint (s.channel_silent_since[7], !=, 0);
  g_assert_cmpint (s.channel_silent_since[6], ==, 0);
  pm_sink_check_free (check);

  /* The most channels: every one looked at, paired 99-100. */
  check = feed_channels ("audio/x-raw,format=S16LE,rate=48000,channels=256,"
      "layout=interleaved,channel-mask=(bitmask)0x0", 256, many_wave, 0.5,
      &s);
  g_assert_cmpuint (s.channels, ==, 256);
  g_assert_cmpint (s.channel_partner[99], ==, 98);
  g_assert_cmpint (s.channel_partner[255], ==, 254);
  g_assert_cmpstr (s.channel_label[99], ==, "100");
  g_assert_cmpstr (s.channel_label[255], ==, "256");
  for (guint c = 0; c < 256; c++)
    g_assert_cmpint (s.channel_silent_since[c] != 0, ==, c == 99);
  pm_sink_check_free (check);
}

static void
test_audio (void)
{
  PmSinkCheck *check;
  PmSinkCheckState s;
  gint64 now;

  /* A tone: sound, nothing else. */
  check = audio_check ("S16LE");
  now = feed_audio (check, tone, 20, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpint (s.kind, ==, PM_SINK_CHECK_AUDIO);
  g_assert_true (s.had_sound);
  g_assert_cmpint (s.silent_since, ==, 0);
  g_assert_cmpuint (s.dropouts_total, ==, 0);
  g_assert_cmpuint (s.clipping_seconds, ==, 0);
  pm_sink_check_free (check);

  /* Silence after 10 s: digital zero, since 10 s. */
  check = audio_check ("S16LE");
  now = feed_audio (check, t_silent_after_10s, 45, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpint (s.silent_since, >, US (10.9));
  g_assert_cmpint (s.silent_since, <, US (11.1));
  g_assert_true (s.silent_zero);
  pm_sink_check_free (check);

  /* Quiet but not zero: silence, not digital zero. */
  check = audio_check ("S16LE");
  now = feed_audio (check, t_quiet_after_10s, 45, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpint (s.silent_since, >, 0);
  g_assert_false (s.silent_zero);
  pm_sink_check_free (check);

  /* The right channel dead while the left plays. */
  check = audio_check ("S16LE");
  now = feed_audio (check, t_right_dead, 40, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpint (s.silent_since, ==, 0);
  g_assert_cmpint (s.channel_silent_since[0], ==, 0);
  g_assert_cmpint (s.channel_silent_since[1], >, 0);
  g_assert_true (s.channel_zero[1]);
  pm_sink_check_free (check);

  /* Clipping in every second. */
  check = audio_check ("S16LE");
  now = feed_audio (check, t_clipping, 5, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.clipping_seconds, ==, 3);
  pm_sink_check_free (check);
  check = audio_check ("S16LE");
  now = feed_audio (check, t_peaks, 5, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.clipping_seconds, ==, 0);
  pm_sink_check_free (check);
  check = audio_check ("S16LE");
  now = feed_audio (check, t_hot_master, 5, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.clipping_seconds, ==, 0);
  pm_sink_check_free (check);

  /* Cracks: 20 ms of zeros every 2 s inside sound. */
  check = audio_check ("S16LE");
  now = feed_audio (check, t_cracks, 10.5, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.dropouts, >=, 4);
  g_assert_cmpint (s.dropout_longest, >=, 19000);
  g_assert_cmpint (s.dropout_longest, <=, 21000);
  pm_sink_check_free (check);

  /* Missing samples: two buffers (20 ms) left out. */
  check = audio_check ("S16LE");
  now = feed_audio (check, tone, 5, 200, 2);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.dropouts, ==, 1);
  g_assert_cmpint (s.dropout_longest, >=, 19000);
  pm_sink_check_free (check);

  /* Pauses of 300 ms: not dropouts. */
  check = audio_check ("S16LE");
  now = feed_audio (check, t_pauses, 10, 0, 0);
  pm_sink_check_state (check, now, &s);
  g_assert_cmpuint (s.dropouts_total, ==, 0);
  pm_sink_check_free (check);

  /* Drift: the timestamps against the samples, over the last 10 s. */
  {
    const gdouble scales[] = { 1.0, 1.0001, 1.01, 48000.0 / 44100 };
    guint k;

    for (k = 0; k < G_N_ELEMENTS (scales); k++) {
      pts_scale = scales[k];
      check = audio_check ("S16LE");
      now = feed_audio (check, tone, 15, 0, 0);
      pm_sink_check_state (check, now, &s);
      if (fabs (s.drift - (scales[k] - 1)) > 0.0002)
        g_error ("drift %.5f, expected %.5f", s.drift, scales[k] - 1);
      pm_sink_check_free (check);
    }
    pts_scale = 1.0;
    /* Missing buffers are dropouts, not drift. */
    check = audio_check ("S16LE");
    now = feed_audio (check, tone, 15, 900, 2);
    pm_sink_check_state (check, now, &s);
    g_assert_cmpfloat (fabs (s.drift), <, 0.0001);
    pm_sink_check_free (check);
  }
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  rnd = g_rand_new_with_seed (7);
  g_test_add_func ("/sinkcheck/frozen", test_frozen);
  g_test_add_func ("/sinkcheck/black", test_black);
  g_test_add_func ("/sinkcheck/formats", test_formats);
#ifdef __linux__
  g_test_add_func ("/sinkcheck/dmabuf", test_dmabuf);
#endif
  g_test_add_func ("/sinkcheck/audio", test_audio);
  g_test_add_func ("/sinkcheck/channels", test_channels);
  return g_test_run ();
}
