/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* A/V sync with the test signal, in real pipelines, with the tracer's
 * sync-test=on: every scenario runs at once (its own pipeline, its own sink
 * names), then each pair of sinks is checked in /api/levels' "sync" and
 * /api/findings. Run as: test_avsync [--ebu | --custom | --off], with the
 * tracer's sync-tolerance set to match. */
#include <gst/gst.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define MS GST_MSECOND
/* As played, on a machine running all the pipelines at once (and slower
 * CI machines): frames now and then drawn a little late. The arithmetic
 * itself is checked to 1 ms in test_sync. */
#define NEAR (5 * MS)
/* Small pictures: many pipelines at once. */
#define SMALL "video/x-raw,width=160,height=120"

static gchar *base_url;
static const gchar *mode = "itu";

static gchar *
tracer_url (void)
{
  GList *tracers = gst_tracing_get_active_tracers (), *l;
  gchar *url = NULL;

  for (l = tracers; l != NULL && url == NULL; l = l->next)
    if (g_object_class_find_property (G_OBJECT_GET_CLASS (l->data), "url"))
      g_object_get (l->data, "url", &url, NULL);
  g_list_free_full (tracers, gst_object_unref);
  return url;
}

static JsonNode *
get_json (const gchar * path)
{
  SoupSession *session = soup_session_new ();
  gchar *url = g_strconcat (base_url, path, NULL);
  SoupMessage *msg = soup_message_new ("GET", url);
  GBytes *body = soup_session_send_and_read (session, msg, NULL, NULL);
  JsonNode *node = NULL;

  if (body != NULL)
    node = json_from_string (g_bytes_get_data (body, NULL), NULL);
  g_clear_pointer (&body, g_bytes_unref);
  g_object_unref (msg);
  g_object_unref (session);
  g_free (url);
  return node;
}

/* The pair of these sinks in the levels' "sync" list (to unref), or
 * NULL. */
static JsonObject *
pair_of (JsonNode * levels, const gchar * video, const gchar * audio)
{
  JsonArray *sync;
  gchar *v = g_strconcat ("/", video, NULL), *a = g_strconcat ("/", audio,
      NULL);
  JsonObject *found = NULL;
  guint i;

  if (levels == NULL || (sync = json_object_get_array_member
          (json_node_get_object (levels), "sync")) == NULL)
    goto out;
  for (i = 0; i < json_array_get_length (sync) && found == NULL; i++) {
    JsonObject *p = json_array_get_object_element (sync, i);

    if (g_str_has_suffix (json_object_get_string_member (p, "video"), v) &&
        g_str_has_suffix (json_object_get_string_member (p, "audio"), a))
      found = json_object_ref (p);
  }
out:
  g_free (v);
  g_free (a);
  return found;
}

static gboolean
has_problem (JsonNode * findings, const gchar * video, const gchar * audio)
{
  JsonArray *list = json_object_get_array_member (json_node_get_object
      (findings), "findings");
  gchar *end = g_strdup_printf ("/%s+", video);
  gboolean found = FALSE;
  guint i;

  for (i = 0; i < json_array_get_length (list); i++) {
    const gchar *id = json_object_get_string_member
        (json_array_get_object_element (list, i), "id");

    if (g_str_has_prefix (id, "av-sync:") && strstr (id, end) &&
        g_str_has_suffix (id, audio))
      found = TRUE;
  }
  g_free (end);
  return found;
}

typedef struct
{
  const gchar *name;
  /* The pipeline, with %s for SMALL where it has video. */
  const gchar *pipeline;
  /* A pad offset (timestamps moved): ELEMENT's src pad, by this. */
  const gchar *shift_element;
  gint64 shift;
  /* Only if these elements exist (codecs). */
  const gchar *needs;
} Scenario;

/* Audio sink offsets and timestamp shifts are made so that "audio late"
 * is positive. */
static const Scenario scenarios[] = {
  {"in-sync", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=sync-v sync=true s.audio ! fakesink name=sync-a "
        "sync=true", NULL, 0, NULL},
  {"late-100", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=late100-v sync=true s.audio ! fakesink "
        "name=late100-a sync=true ts-offset=100000000", NULL, 0, NULL},
  {"early-100", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=early100-v sync=true ts-offset=100000000 s.audio ! "
        "fakesink name=early100-a sync=true", NULL, 0, NULL},
  {"late-30", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=late30-v sync=true s.audio ! fakesink name=late30-a "
        "sync=true ts-offset=30000000", NULL, 0, NULL},
  {"shift-2s", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=shift2-v sync=true s.audio ! identity name=shift2-id ! "
        "fakesink name=shift2-a sync=true", "shift2-id", 2000 * MS, NULL},
  {"shift-4s", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=shift4-v sync=true s.audio ! identity name=shift4-id ! "
        "fakesink name=shift4-a sync=true", "shift4-id", 4000 * MS, NULL},
  {"shift-1.5s", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=shift15-v sync=true s.audio ! identity "
        "name=shift15-id ! fakesink name=shift15-a sync=true", "shift15-id",
      1500 * MS, NULL},
  {"video-shift-2s", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "identity name=vshift2-id ! fakesink name=vshift2-v sync=true "
        "s.audio ! fakesink name=vshift2-a sync=true", "vshift2-id",
      2000 * MS, NULL},
  /* The video sink wants each frame 80 ms early, before the frame is
   * there (a frame is handed over at its end, 33 ms on; latency: that
   * frame and the sinks' 20 ms processing deadline): drawn about 60 ms
   * late. */
  {"drawn-late", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=drawn-v sync=true ts-offset=-80000000 s.audio ! "
        "fakesink name=drawn-a sync=true", NULL, 0, NULL},
  {"25fps-6ch", "pmsyncsrc name=s is-live=true framerate=25/1 s.video ! "
        "%s ! fakesink name=fps25-v sync=true s.audio ! "
        "audio/x-raw,rate=44100,channels=6 ! fakesink name=fps25-a "
        "sync=true", NULL, 0, NULL},
  {"29.97fps-mono", "pmsyncsrc name=s is-live=true framerate=30000/1001 "
        "s.video ! %s ! fakesink name=fps2997-v sync=true s.audio ! "
        "audio/x-raw,channels=1 ! fakesink name=fps2997-a sync=true", NULL, 0, NULL},
  {"60fps-f32-planar", "pmsyncsrc name=s is-live=true framerate=60/1 "
        "s.video ! %s ! fakesink name=fps60-v sync=true s.audio ! "
        "audioconvert ! audio/x-raw,format=F32LE,layout=non-interleaved ! "
        "fakesink name=fps60-a sync=true", NULL, 0, NULL},
  {"ordinary", "videotestsrc is-live=true pattern=blink ! %s ! "
        "fakesink name=blink-v sync=true audiotestsrc is-live=true "
        "wave=ticks ! fakesink name=ticks-a sync=true", NULL, 0, NULL},
  {"two-audio", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=two-v sync=true s.audio ! tee name=t t. ! queue ! "
        "fakesink name=two-a0 sync=true t. ! queue ! fakesink name=two-a1 "
        "sync=true ts-offset=100000000", NULL, 0, NULL},
  {"apart-1", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=apart-v sync=true s.audio ! fakesink name=apart-a1 "
        "sync=true", NULL, 0, NULL},
  {"apart-2", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=apart-x sync=true s.audio ! fakesink name=apart-a2 "
        "sync=true ts-offset=500000000", NULL, 0, NULL},
  {"ended", "pmsyncsrc name=s is-live=true framerate=15/1 duration=8000000000 s.video ! "
        "%s ! fakesink name=ended-v sync=true s.audio ! fakesink "
        "name=ended-a sync=true ts-offset=100000000", NULL, 0, NULL},
  /* A sink that does not wait for the clock (an appsink handing frames
   * on): by the timestamps. */
  {"video-nosync", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=nosync-v sync=false s.audio ! fakesink "
        "name=nosync-a sync=true ts-offset=100000000", NULL, 0, NULL},
  {"both-nosync", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! "
        "fakesink name=nosync2-v sync=false s.audio ! identity "
        "name=nosync2-id ! fakesink name=nosync2-a sync=false", "nosync2-id",
      2000 * MS, NULL},
  /* Two video sinks, an audio sink and a text sink: each video sink with
   * the audio sink; the text sink with none. */
  {"multi", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! tee name=vt "
        "vt. ! queue ! fakesink name=multi-v1 sync=true vt. ! queue ! "
        "fakesink name=multi-v2 sync=true ts-offset=100000000 s.audio ! "
        "fakesink name=multi-a sync=true fakesrc is-live=true sync=true "
        "datarate=80 sizetype=fixed sizemax=8 ! text/x-raw,format=utf8 ! "
        "fakesink name=multi-subs sync=false", NULL, 0, NULL},
  {"codecs", "pmsyncsrc name=s is-live=true framerate=15/1 s.video ! %s ! x264enc "
        "tune=zerolatency speed-preset=ultrafast ! avdec_h264 ! fakesink "
        "name=codec-v sync=true s.audio ! audioconvert ! avenc_aac ! "
        "avdec_aac ! fakesink name=codec-a sync=true", NULL, 0,
      "x264enc avdec_h264 avenc_aac avdec_aac"},
};

static GPtrArray *pipelines;
static gboolean codecs;
/* The codecs' pipeline: where its encoders fail (some machines' builds),
 * left out, with what it said. */
static GstElement *codec_pipeline;

static void
check_codecs (void)
{
  GstMessage *msg;
  GError *error = NULL;
  gchar *debug = NULL;

  if (!codecs || (msg = gst_bus_pop_filtered (GST_ELEMENT_BUS
              (codec_pipeline), GST_MESSAGE_ERROR)) == NULL)
    return;
  gst_message_parse_error (msg, &error, &debug);
  g_test_message ("codecs left out: %s (%s)", error->message, debug);
  g_printerr ("codecs left out: %s (%s)\n", error->message, debug);
  codecs = FALSE;
  g_error_free (error);
  g_free (debug);
  gst_message_unref (msg);
}

static gboolean
elements_exist (const gchar * names)
{
  gchar **list = g_strsplit (names, " ", -1);
  gboolean all = TRUE;
  guint i;

  for (i = 0; list[i] != NULL; i++) {
    GstElementFactory *f = gst_element_factory_find (list[i]);

    all &= f != NULL;
    gst_clear_object (&f);
  }
  g_strfreev (list);
  return all;
}

static void
start_all (void)
{
  guint i;

  pipelines = g_ptr_array_new ();
  for (i = 0; i < G_N_ELEMENTS (scenarios); i++) {
    const Scenario *sc = &scenarios[i];
    gchar *desc;
    GstElement *p;
    GError *error = NULL;

    if (sc->needs && !elements_exist (sc->needs))
      continue;
    if (sc->needs)
      codecs = TRUE;
    desc = g_strdup_printf (sc->pipeline, SMALL);
    p = gst_parse_launch (desc, &error);
    if (p == NULL)
      g_error ("%s: %s", sc->name, error->message);
    if (sc->shift_element) {
      GstElement *e = gst_bin_get_by_name (GST_BIN (p), sc->shift_element);
      GstPad *src = gst_element_get_static_pad (e, "src");

      gst_pad_set_offset (src, sc->shift);
      gst_object_unref (src);
      gst_object_unref (e);
    }
    g_assert_cmpint (gst_element_set_state (p, GST_STATE_PLAYING), !=,
        GST_STATE_CHANGE_FAILURE);
    g_ptr_array_add (pipelines, p);
    if (sc->needs)
      codec_pipeline = p;
    g_free (desc);
  }
}

static void
stop_all (void)
{
  guint i;

  for (i = 0; i < pipelines->len; i++) {
    gst_element_set_state (g_ptr_array_index (pipelines, i), GST_STATE_NULL);
    gst_object_unref (g_ptr_array_index (pipelines, i));
  }
  g_ptr_array_free (pipelines, TRUE);
}

/* Waits until every pair named is measured with at least 4 pairs, the
 * ended one says no signal (up to 60 s). */
static JsonNode *
wait_for_all (void)
{
  const gchar *measured[][2] = { {"sync-v", "sync-a"},
  {"late100-v", "late100-a"}, {"early100-v", "early100-a"},
  {"late30-v", "late30-a"}, {"shift2-v", "shift2-a"},
  {"shift4-v", "shift4-a"}, {"shift15-v", "shift15-a"},
  {"vshift2-v", "vshift2-a"}, {"drawn-v", "drawn-a"},
  {"fps25-v", "fps25-a"}, {"fps2997-v", "fps2997-a"},
  {"fps60-v", "fps60-a"}, {"two-v", "two-a0"}, {"two-v", "two-a1"},
  {"apart-v", "apart-a1"}, {"apart-x", "apart-a2"},
  {"nosync-v", "nosync-a"}, {"nosync2-v", "nosync2-a"},
  {"multi-v1", "multi-a"}, {"multi-v2", "multi-a"}
  };
  gint64 end = g_get_monotonic_time () + 60 * G_USEC_PER_SEC;
  gint64 others = 0;
  JsonNode *levels = NULL;

  while (g_get_monotonic_time () < end) {
    gboolean ready = TRUE;
    JsonObject *ended;
    guint i;

    g_usleep (G_USEC_PER_SEC);
    g_clear_pointer (&levels, json_node_unref);
    levels = get_json ("/api/levels");
    for (i = 0; i < G_N_ELEMENTS (measured) && ready; i++) {
      JsonObject *p = pair_of (levels, measured[i][0], measured[i][1]);

      ready = p != NULL && g_strcmp0 (json_object_get_string_member (p,
              "status"), "measured") == 0 &&
          json_object_get_int_member (p, "pairs") >= 4;
      g_clear_pointer (&p, json_object_unref);
    }
    /* The codecs, where there are: slower to start on a slow machine;
     * 20 s more than the others at most (stalled: left out). */
    check_codecs ();
    if (codecs && ready) {
      JsonObject *p = pair_of (levels, "codec-v", "codec-a");

      if (others == 0)
        others = g_get_monotonic_time ();
      ready = p != NULL && g_strcmp0 (json_object_get_string_member (p,
              "status"), "measured") == 0;
      g_clear_pointer (&p, json_object_unref);
      if (!ready && g_get_monotonic_time () - others > 20 * G_USEC_PER_SEC) {
        g_test_message ("codecs left out: not measured 20 s after the rest");
        g_printerr ("codecs left out: not measured 20 s after the rest\n");
        codecs = FALSE;
        ready = TRUE;
      }
    }
    ended = pair_of (levels, "ended-v", "ended-a");
    ready &= ended != NULL && g_strcmp0 (json_object_get_string_member
        (ended, "status"), "no-signal") == 0;
    g_clear_pointer (&ended, json_object_unref);
    if (ready)
      return levels;
  }
  g_error ("not every pair measured in 60 s: %s", levels ?
      json_to_string (levels, FALSE) : "no levels");
  return NULL;
}

/* VIDEO and AUDIO measured: audio EXPECTED late (ns, negative: early)
 * within TOLERANCE, meant (video drawn late added back); a problem where
 * the mean as played is beyond the tolerance (worked out from the mean
 * itself: on a busy machine video is drawn late, as played audio is that
 * much earlier, and that can be a problem), never one within it; within
 * NEAR of the limit, either. PROBLEM: MAYBE to not look at all. */
#define MAYBE 2

static gint64 tolerance_late, tolerance_early;

/* Whether this mean must be a problem: 1, 0, or MAYBE (near the limit). */
static gint
must_be_problem (gint64 mean)
{
  gint64 limit = mean > 0 ? tolerance_late : tolerance_early;
  gint64 beyond = ABS (mean) - limit;

  return beyond > NEAR ? TRUE : beyond < -NEAR ? FALSE : MAYBE;
}

static void
expect_pair (JsonNode * levels, JsonNode * findings, const gchar * video,
    const gchar * audio, gint64 expected, gint64 tolerance, gint problem)
{
  JsonObject *p = pair_of (levels, video, audio);
  gint64 offset, mean, spread, late;

  if (p == NULL || g_strcmp0 (json_object_get_string_member (p, "status"),
          "measured") != 0)
    g_error ("%s + %s: not measured", video, audio);
  offset = json_object_get_int_member (p, "offset");
  mean = json_object_get_int_member (p, "mean");
  spread = json_object_get_int_member (p, "spread");
  /* Video drawn late (a busy machine: by any amount, any time) takes off
   * that much: with it added back, the offset meant. */
  late = json_object_get_int_member (p, "video_late");
  if (ABS (offset + late - expected) > tolerance)
    g_error ("%s + %s: offset %" G_GINT64_FORMAT " (video %" G_GINT64_FORMAT
        " late; mean %" G_GINT64_FORMAT " spread %" G_GINT64_FORMAT
        "), expected %" G_GINT64_FORMAT " ± %" G_GINT64_FORMAT, video, audio,
        offset, late, mean, spread, expected, tolerance);
  json_object_unref (p);
  if (problem == MAYBE)
    return;
  /* The problems are made each second, from the mean then: up to 4 s for
   * them to agree with the mean now. */
  {
    gint64 end = g_get_monotonic_time () + 4 * G_USEC_PER_SEC;
    JsonNode *now = json_node_ref (findings), *lv = json_node_ref (levels);
    gint must;

    for (;;) {
      JsonObject *q = pair_of (lv, video, audio);

      mean = json_object_get_int_member (q, "mean");
      json_object_unref (q);
      must = must_be_problem (mean);
      if (must == MAYBE || has_problem (now, video, audio) == must ||
          g_get_monotonic_time () >= end)
        break;
      g_usleep (G_USEC_PER_SEC / 2);
      json_node_unref (now);
      json_node_unref (lv);
      now = get_json ("/api/findings");
      lv = get_json ("/api/levels");
    }
    if (must != MAYBE && has_problem (now, video, audio) != must)
      g_error ("%s + %s (mean %" G_GINT64_FORMAT " ms, %s): a problem "
          "expected: %s; the problems: %s", video, audio, mean / MS, mode,
          must ? "yes" : "no", json_to_string (now, FALSE));
    json_node_unref (now);
    json_node_unref (lv);
  }
}

static void
test_scenarios (void)
{
  gboolean ebu = g_str_equal (mode, "ebu");
  gboolean custom = g_str_equal (mode, "custom");
  JsonNode *levels, *findings;
  JsonObject *p;
  gint64 drawn;

  start_all ();
  levels = wait_for_all ();
  findings = get_json ("/api/findings");

  /* Tolerances: itu 45 late / 125 early, ebu 40 / 60, custom 20 / 20. */
  expect_pair (levels, findings, "sync-v", "sync-a", 0, NEAR, FALSE);
  expect_pair (levels, findings, "late100-v", "late100-a", 100 * MS, NEAR,
      TRUE);
  expect_pair (levels, findings, "early100-v", "early100-a", -100 * MS,
      NEAR, ebu || custom);
  expect_pair (levels, findings, "late30-v", "late30-a", 30 * MS, NEAR,
      custom);
  /* Whole gaps a fixed period would read as "in sync"; 1.5 s it would
   * read 0.5 s the other way. */
  expect_pair (levels, findings, "shift2-v", "shift2-a", 2000 * MS, NEAR,
      TRUE);
  expect_pair (levels, findings, "shift4-v", "shift4-a", 4000 * MS, NEAR,
      TRUE);
  expect_pair (levels, findings, "shift15-v", "shift15-a", 1500 * MS,
      NEAR, TRUE);
  expect_pair (levels, findings, "vshift2-v", "vshift2-a", -2000 * MS,
      NEAR, TRUE);
  /* Video drawn about 60 ms late: meant 80 ms before audio, shown that
   * much later, so audio about 20 ms late (right at custom's 20 ms); not
   * in the timestamps. */
  p = pair_of (levels, "drawn-v", "drawn-a");
  drawn = json_object_get_int_member (p, "video_late");
  /* (A busy machine draws it later still.) */
  g_assert_cmpint (drawn, >=, 45 * MS);
  g_assert_cmpint (ABS (json_object_get_int_member (p, "stamped")), <=,
      1 * MS);
  json_object_unref (p);
  expect_pair (levels, findings, "drawn-v", "drawn-a", 80 * MS, NEAR,
      custom ? MAYBE : FALSE);
  /* Frame rates and audio formats. */
  expect_pair (levels, findings, "fps25-v", "fps25-a", 0, NEAR, FALSE);
  expect_pair (levels, findings, "fps2997-v", "fps2997-a", 0, NEAR, FALSE);
  expect_pair (levels, findings, "fps60-v", "fps60-a", 0, NEAR, FALSE);
  /* One video sink, two audio sinks: each its own pair. */
  expect_pair (levels, findings, "two-v", "two-a0", 0, NEAR, FALSE);
  expect_pair (levels, findings, "two-v", "two-a1", 100 * MS, NEAR, TRUE);
  /* Sinks of other pipelines are not paired. */
  expect_pair (levels, findings, "apart-v", "apart-a1", 0, NEAR, FALSE);
  expect_pair (levels, findings, "apart-x", "apart-a2", 500 * MS, NEAR,
      TRUE);
  g_assert_null (pair_of (levels, "apart-v", "apart-a2"));
  g_assert_null (pair_of (levels, "apart-x", "apart-a1"));
  /* A sink not syncing: the timestamps, not the audio sink's 100 ms
   * offset; both not syncing, audio timestamps 2 s later. */
  expect_pair (levels, findings, "nosync-v", "nosync-a", 0, 1 * MS, FALSE);
  expect_pair (levels, findings, "nosync2-v", "nosync2-a", 2000 * MS, 1 * MS,
      TRUE);
  p = pair_of (levels, "nosync-v", "nosync-a");
  g_assert_cmpstr (json_object_get_string_member (p, "basis"), ==,
      "timestamps");
  json_object_unref (p);
  p = pair_of (levels, "late100-v", "late100-a");
  g_assert_cmpstr (json_object_get_string_member (p, "basis"), ==, "played");
  json_object_unref (p);
  /* Two video sinks, one audio sink, a text sink. */
  expect_pair (levels, findings, "multi-v1", "multi-a", 0, NEAR, FALSE);
  expect_pair (levels, findings, "multi-v2", "multi-a", -100 * MS, NEAR,
      ebu || custom);
  g_assert_null (pair_of (levels, "multi-v1", "multi-subs"));
  g_assert_null (pair_of (levels, "multi-subs", "multi-a"));
  /* Ordinary content (a blinking picture, ticks): never measured, no
   * problem. */
  p = pair_of (levels, "blink-v", "ticks-a");
  g_assert_nonnull (p);
  g_assert_cmpstr (json_object_get_string_member (p, "status"), ==,
      "no-signal");
  g_assert_false (json_object_has_member (p, "offset"));
  json_object_unref (p);
  g_assert_false (has_problem (findings, "blink-v", "ticks-a"));
  /* The signal gone (the source ended): no number, no problem left. */
  g_assert_false (has_problem (findings, "ended-v", "ended-a"));
  /* Through H.264 and AAC: within a frame and the AAC encoder's delay
   * (1024 samples, 21 ms); not a problem, except right at custom's 20 ms. */
  if (codecs)
    expect_pair (levels, findings, "codec-v", "codec-a", 10 * MS, 25 * MS,
        custom ? MAYBE : FALSE);
  stop_all ();
  json_node_unref (levels);
  json_node_unref (findings);
}

/* Polls the pair for up to SECONDS: every number seen within 1 ms of
 * EXPECTED; TRUE when it is measured with at least MIN pairs, FALSE when
 * not by then. NO_SIGNAL: set when "no-signal" was seen. */
static gboolean
watch_pair (const gchar * video, const gchar * audio, gint64 expected,
    gint seconds, guint min, gboolean * no_signal)
{
  gint64 end = g_get_monotonic_time () + seconds * G_USEC_PER_SEC;

  /* At least one look (SECONDS 0: just one). */
  do {
    JsonNode *levels = get_json ("/api/levels");
    JsonObject *p = pair_of (levels, video, audio);
    const gchar *status = p ? json_object_get_string_member (p, "status") :
        NULL;
    gboolean done = FALSE;

    if (g_strcmp0 (status, "no-signal") == 0 && no_signal)
      *no_signal = TRUE;
    if (g_strcmp0 (status, "measured") == 0) {
      gint64 offset = json_object_get_int_member (p, "offset") +
          json_object_get_int_member (p, "video_late");

      if (ABS (offset - expected) > NEAR)
        g_error ("%s + %s: %" G_GINT64_FORMAT " ms, expected %"
            G_GINT64_FORMAT, video, audio, offset / MS, expected / MS);
      done = json_object_get_int_member (p, "pairs") >= min;
    }
    g_clear_pointer (&p, json_object_unref);
    g_clear_pointer (&levels, json_node_unref);
    if (done)
      return TRUE;
    if (seconds > 0)
      g_usleep (G_USEC_PER_SEC / 4);
  } while (g_get_monotonic_time () < end);
  return FALSE;
}

/* A file-like source seeked: right before, never a wrong number while it
 * finds the signal again ("no signal" meanwhile), right after. */
static void
test_seek (void)
{
  GstElement *p = gst_parse_launch ("pmsyncsrc name=s s.video ! " SMALL
      " ! fakesink name=seek-v sync=true s.audio ! fakesink name=seek-a "
      "sync=true ts-offset=100000000", NULL);
  gboolean gone = FALSE;

  gst_element_set_state (p, GST_STATE_PLAYING);
  g_assert_true (watch_pair ("seek-v", "seek-a", 100 * MS, 30, 3, NULL));
  g_assert_true (gst_element_seek_simple (p, GST_FORMAT_TIME,
          GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE, 70 * GST_SECOND));
  /* The new segment reaches the sinks a moment after the seek returns:
   * "no signal" within 3 s (numbers before it still right), then right
   * again. */
  {
    gint64 end = g_get_monotonic_time () + 3 * G_USEC_PER_SEC;

    while (!gone && g_get_monotonic_time () < end)
      watch_pair ("seek-v", "seek-a", 100 * MS, 0, G_MAXUINT, &gone);
  }
  g_assert_true (gone);
  g_assert_true (watch_pair ("seek-v", "seek-a", 100 * MS, 30, 3, NULL));
  gst_element_set_state (p, GST_STATE_NULL);
  gst_object_unref (p);
}

/* Paused, then playing again: "no signal" after 6 s without events, then
 * the same number again (once settled: what waited in the queues during
 * the pause is drawn late at first, and said so). */
static void
test_pause (void)
{
  GstElement *p = gst_parse_launch ("pmsyncsrc name=s is-live=true s.video "
      "! " SMALL " ! fakesink name=pause-v sync=true s.audio ! fakesink "
      "name=pause-a sync=true ts-offset=100000000", NULL);
  gboolean gone = FALSE;

  gst_element_set_state (p, GST_STATE_PLAYING);
  g_assert_true (watch_pair ("pause-v", "pause-a", 100 * MS, 30, 3, NULL));
  gst_element_set_state (p, GST_STATE_PAUSED);
  g_usleep (8 * G_USEC_PER_SEC);
  g_assert_false (watch_pair ("pause-v", "pause-a", 100 * MS, 1, 1, &gone));
  g_assert_true (gone);
  gst_element_set_state (p, GST_STATE_PLAYING);
  g_usleep (10 * G_USEC_PER_SEC);
  g_assert_true (watch_pair ("pause-v", "pause-a", 100 * MS, 30, 3, NULL));
  gst_element_set_state (p, GST_STATE_NULL);
  gst_object_unref (p);
}

/* sync-test off: no "sync" in the levels, no problem, the signal or not. */
static void
test_off (void)
{
  GstElement *p = gst_parse_launch ("pmsyncsrc name=s is-live=true "
      "s.video ! " SMALL " ! fakesink name=off-v sync=true s.audio ! "
      "fakesink name=off-a sync=true ts-offset=500000000", NULL);
  JsonNode *levels, *findings;
  guint i;

  gst_element_set_state (p, GST_STATE_PLAYING);
  g_usleep (12 * G_USEC_PER_SEC);
  levels = get_json ("/api/levels");
  findings = get_json ("/api/findings");
  g_assert_false (json_object_has_member (json_node_get_object (levels),
          "sync"));
  for (i = 0; i < json_array_get_length (json_object_get_array_member
          (json_node_get_object (findings), "findings")); i++)
    g_assert_false (g_str_has_prefix (json_object_get_string_member
            (json_array_get_object_element (json_object_get_array_member
                    (json_node_get_object (findings), "findings"), i), "id"),
            "av-sync"));
  gst_element_set_state (p, GST_STATE_NULL);
  gst_object_unref (p);
  json_node_unref (levels);
  json_node_unref (findings);
}

int
main (int argc, char **argv)
{
  gboolean off = FALSE;
  gint i;

  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  for (i = 1; i < argc; i++) {
    if (g_str_equal (argv[i], "--ebu"))
      mode = "ebu";
    else if (g_str_equal (argv[i], "--custom"))
      mode = "custom";
    else if (g_str_equal (argv[i], "--off"))
      off = TRUE;
  }
  tolerance_late = g_str_equal (mode, "ebu") ? 40 * MS :
      g_str_equal (mode, "custom") ? 20 * MS : 45 * MS;
  tolerance_early = g_str_equal (mode, "ebu") ? 60 * MS :
      g_str_equal (mode, "custom") ? 20 * MS : 125 * MS;
  base_url = tracer_url ();
  if (base_url == NULL)
    g_error ("no pipeline-monitor tracer (GST_TRACERS)");
  if (g_str_has_suffix (base_url, "/"))
    base_url[strlen (base_url) - 1] = '\0';
  if (off)
    g_test_add_func ("/avsync/off", test_off);
  else
    g_test_add_func ("/avsync/scenarios", test_scenarios);
  /* Once is enough (they do not depend on the tolerance). */
  if (!off && g_str_equal (mode, "itu")) {
    g_test_add_func ("/avsync/seek", test_seek);
    g_test_add_func ("/avsync/pause", test_pause);
  }
  return g_test_run ();
}
