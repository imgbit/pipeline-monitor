/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <gst/gst.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

#include "pmmodel.h"
#include "pmmonitor.h"
#include "pmprops.h"
#include "pmlatency.h"
#include "pmfindings.h"
#include "pmjson.h"
#include "pmthread.h"
#include "pmperf.h"

/* Model tests without a pipeline: objects are created and destroyed by the
 * test itself, in orders the tracer hooks can't easily produce. */

typedef struct
{
  PmModel *model;
  GstElement *element;
  GstPad *pad;
  GstPad *sink;
  PmMonitor *monitor;
} Fixture;

/* Any pointer serves as a client. */
#define CLIENT GINT_TO_POINTER (1)

static void
fixture_setup (Fixture * f, gconstpointer data)
{
  f->model = pm_model_new ();
  f->element = gst_object_ref_sink (gst_bin_new ("core-pipeline"));
  f->pad = gst_object_ref_sink (gst_pad_new ("core-pad", GST_PAD_SRC));
  pm_model_update_element (f->model, f->element, "core-pipeline", "bin",
      "GstBin", TRUE, TRUE);
  pm_model_add_pad (f->model, f->element, f->pad, "core-pad", GST_PAD_SRC,
      NULL, FALSE);
}

static void
fixture_teardown (Fixture * f, gconstpointer data)
{
  g_clear_pointer (&f->monitor, pm_monitor_free);
  pm_model_free (f->model);
  gst_clear_object (&f->sink);
  gst_clear_object (&f->pad);
  gst_object_unref (f->element);
}

/* The id the model gave the pad, read from its JSON like the page does. */
static guint64
pad_id (PmModel * model)
{
  gchar *json = pm_model_to_json (model);
  JsonParser *parser = json_parser_new ();
  JsonObject *element;
  guint64 id;

  g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));
  element = json_array_get_object_element (json_object_get_array_member
      (json_node_get_object (json_parser_get_root (parser)), "pipelines"), 0);
  id = json_object_get_int_member (json_array_get_object_element
      (json_object_get_array_member (element, "pads"), 0), "id");
  g_object_unref (parser);
  g_free (json);
  return id;
}

static void
test_get_pad (Fixture * f, gconstpointer data)
{
  guint64 id = pad_id (f->model);
  GstPad *pad = pm_model_get_pad (f->model, id);

  g_assert_true (pad == f->pad);
  /* The caller gets its own reference. */
  g_assert_cmpint (GST_OBJECT_REFCOUNT_VALUE (f->pad), ==, 2);
  gst_object_unref (pad);

  g_assert_null (pm_model_get_pad (f->model, id + 1000));
}

static void
test_removed_pad (Fixture * f, gconstpointer data)
{
  guint64 id = pad_id (f->model);

  pm_model_remove_pad (f->model, f->pad);
  g_assert_null (pm_model_get_pad (f->model, id));
}

/* The pad is destroyed while the model still lists it, as when it goes
 * away just before the tracer's object-destroyed hook updates the model. */
static void
test_destroyed_pad (Fixture * f, gconstpointer data)
{
  guint64 id = pad_id (f->model);

  gst_clear_object (&f->pad);
  g_assert_null (pm_model_get_pad (f->model, id));
}

static void
test_removed_element (Fixture * f, gconstpointer data)
{
  guint64 id = pad_id (f->model);

  pm_model_remove_object (f->model, f->element);
  g_assert_null (pm_model_get_pad (f->model, id));
}

/* Pad monitoring: buffers are pushed by the test from core-pad into a sink
 * pad that drops them. */

static GstFlowReturn
drop_buffer (GstPad * pad, GstObject * parent, GstBuffer * buffer)
{
  gst_buffer_unref (buffer);
  return GST_FLOW_OK;
}

static void
link_sink (Fixture * f)
{
  gst_element_add_pad (f->element, f->pad);
  f->sink = gst_object_ref_sink (gst_pad_new ("core-sink", GST_PAD_SINK));
  gst_pad_set_chain_function (f->sink, drop_buffer);
  g_assert_cmpint (gst_pad_link (f->pad, f->sink), ==, GST_PAD_LINK_OK);
  gst_pad_set_active (f->sink, TRUE);
  gst_pad_set_active (f->pad, TRUE);
  f->monitor = pm_monitor_new (f->model);
}

static void
push_start (Fixture * f, GstClockTime base)
{
  GstSegment segment;

  gst_segment_init (&segment, GST_FORMAT_TIME);
  segment.base = base;
  g_assert_true (gst_pad_push_event (f->pad,
          gst_event_new_stream_start ("core")));
  g_assert_true (gst_pad_push_event (f->pad,
          gst_event_new_caps (gst_caps_new_empty_simple ("video/x-raw"))));
  g_assert_true (gst_pad_push_event (f->pad,
          gst_event_new_segment (&segment)));
}

static GstBuffer *
new_buffer (gsize size, GstClockTime pts)
{
  GstBuffer *buffer = gst_buffer_new_allocate (NULL, size, NULL);

  GST_BUFFER_PTS (buffer) = pts;
  return buffer;
}

/* The client's entry for the pad, as the page gets it. */
static JsonObject *
stats_of (Fixture * f, JsonNode ** root)
{
  gchar *json = pm_monitor_stats_json (f->monitor, CLIENT);
  JsonParser *parser = json_parser_new ();
  JsonArray *pads;

  g_assert_nonnull (json);
  g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));
  *root = json_node_copy (json_parser_get_root (parser));
  g_object_unref (parser);
  g_free (json);
  pads = json_object_get_array_member (json_node_get_object (*root), "pads");
  g_assert_cmpuint (json_array_get_length (pads), ==, 1);
  return json_array_get_object_element (pads, 0);
}

static gboolean
has_flag (JsonObject * last, const gchar * flag)
{
  JsonArray *flags = json_object_get_array_member (last, "flags");
  guint i;

  for (i = 0; i < json_array_get_length (flags); i++)
    if (g_strcmp0 (json_array_get_string_element (flags, i), flag) == 0)
      return TRUE;
  return FALSE;
}

static void
test_monitor_values (Fixture * f, gconstpointer data)
{
  GstBuffer *buffer;
  GstBufferList *list;
  JsonNode *root;
  JsonObject *stats, *last, *segment, *events;
  gint i;

  link_sink (f);
  g_assert_true (pm_monitor_add (f->monitor, CLIENT, pad_id (f->model)));
  push_start (f, 0);

  buffer = new_buffer (100, GST_SECOND);
  GST_BUFFER_DURATION (buffer) = 40 * GST_MSECOND;
  GST_BUFFER_OFFSET (buffer) = 5;
  GST_BUFFER_FLAG_SET (buffer, GST_BUFFER_FLAG_DISCONT |
      GST_BUFFER_FLAG_DELTA_UNIT);
  g_assert_cmpint (gst_pad_push (f->pad, buffer), ==, GST_FLOW_OK);

  stats = stats_of (f, &root);
  g_assert_cmpint (json_object_get_int_member (stats, "buffers"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (stats, "bytes"), ==, 100);
  last = json_object_get_object_member (stats, "last");
  g_assert_cmpint (json_object_get_int_member (last, "pts"), ==, GST_SECOND);
  g_assert_true (json_object_get_null_member (last, "dts"));
  g_assert_cmpint (json_object_get_int_member (last, "duration"), ==,
      40 * GST_MSECOND);
  g_assert_cmpint (json_object_get_int_member (last, "running_time"), ==,
      GST_SECOND);
  /* The element has no clock. */
  g_assert_true (json_object_get_null_member (last, "delay"));
  g_assert_cmpint (json_object_get_int_member (last, "size"), ==, 100);
  g_assert_cmpint (json_object_get_int_member (last, "offset"), ==, 5);
  g_assert_true (json_object_get_null_member (last, "offset_end"));
  g_assert_true (has_flag (last, "discont"));
  g_assert_true (has_flag (last, "delta-unit"));
  g_assert_false (has_flag (last, "header"));
  segment = json_object_get_object_member (stats, "segment");
  g_assert_cmpstr (json_object_get_string_member (segment, "format"), ==,
      "time");
  g_assert_cmpfloat (json_object_get_double_member (segment, "rate"), ==, 1);
  g_assert_true (json_object_get_null_member (segment, "stop"));
  events = json_object_get_object_member (stats, "events");
  g_assert_cmpint (json_object_get_int_member (events, "segment"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (events, "caps"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (events, "eos"), ==, 0);
  /* No tick yet. */
  g_assert_true (json_object_get_null_member (stats, "window"));
  json_node_unref (root);

  /* A list counts all its buffers; the last one is shown. */
  list = gst_buffer_list_new ();
  for (i = 0; i < 3; i++)
    gst_buffer_list_add (list, new_buffer (10, 2 * GST_SECOND + i));
  g_assert_cmpint (gst_pad_push_list (f->pad, list), ==, GST_FLOW_OK);
  g_assert_true (gst_pad_push_event (f->pad,
          gst_event_new_gap (3 * GST_SECOND, GST_SECOND)));
  g_assert_true (gst_pad_push_event (f->pad, gst_event_new_flush_start ()));
  g_assert_true (gst_pad_push_event (f->pad,
          gst_event_new_flush_stop (FALSE)));
  g_assert_true (gst_pad_push_event (f->pad, gst_event_new_eos ()));

  stats = stats_of (f, &root);
  g_assert_cmpint (json_object_get_int_member (stats, "buffers"), ==, 4);
  g_assert_cmpint (json_object_get_int_member (stats, "bytes"), ==, 130);
  g_assert_cmpint (json_object_get_int_member (stats, "lists"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (stats, "list_buffers"), ==, 3);
  last = json_object_get_object_member (stats, "last");
  g_assert_cmpint (json_object_get_int_member (last, "pts"), ==,
      2 * GST_SECOND + 2);
  events = json_object_get_object_member (stats, "events");
  g_assert_cmpint (json_object_get_int_member (events, "flush"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (events, "eos"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (events, "gap"), ==, 1);
  json_node_unref (root);
}

/* Watching starts mid-stream: the segment sent before is used. */
static void
test_monitor_sticky_segment (Fixture * f, gconstpointer data)
{
  JsonNode *root;
  JsonObject *stats;

  link_sink (f);
  push_start (f, 5 * GST_SECOND);
  g_assert_true (pm_monitor_add (f->monitor, CLIENT, pad_id (f->model)));
  g_assert_cmpint (gst_pad_push (f->pad, new_buffer (1, GST_SECOND)), ==,
      GST_FLOW_OK);

  stats = stats_of (f, &root);
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
          (stats, "segment"), "base"), ==, 5 * GST_SECOND);
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
          (stats, "last"), "running_time"), ==, 6 * GST_SECOND);
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
          (stats, "events"), "segment"), ==, 0);
  json_node_unref (root);
}

static void
test_monitor_delay (Fixture * f, gconstpointer data)
{
  GstClock *clock = gst_system_clock_obtain ();
  JsonNode *root;
  JsonObject *stats;
  gint64 delay;

  link_sink (f);
  gst_element_set_clock (f->element, clock);
  /* The pipeline started 10 s ago; a buffer for running time 0 is late. */
  gst_element_set_base_time (f->element, gst_clock_get_time (clock) -
      10 * GST_SECOND);
  g_assert_true (pm_monitor_add (f->monitor, CLIENT, pad_id (f->model)));
  push_start (f, 0);
  g_assert_cmpint (gst_pad_push (f->pad, new_buffer (1, 0)), ==,
      GST_FLOW_OK);

  stats = stats_of (f, &root);
  delay = json_object_get_int_member (json_object_get_object_member (stats,
          "last"), "delay");
  g_assert_cmpint (delay, >=, 10 * GST_SECOND);
  g_assert_cmpint (delay, <, 11 * GST_SECOND);
  json_node_unref (root);
  gst_element_set_clock (f->element, NULL);
  gst_object_unref (clock);
}

static void
test_monitor_window (Fixture * f, gconstpointer data)
{
  JsonNode *root;
  JsonObject *window;
  gint64 gap_min, gap_avg, gap_max;
  gint i;

  link_sink (f);
  g_assert_true (pm_monitor_add (f->monitor, CLIENT, pad_id (f->model)));
  push_start (f, 0);
  for (i = 0; i < 10; i++) {
    g_assert_cmpint (gst_pad_push (f->pad, new_buffer (50, i)), ==,
        GST_FLOW_OK);
    g_usleep (2 * G_TIME_SPAN_MILLISECOND);
  }
  pm_monitor_tick (f->monitor);

  window = json_object_get_object_member (stats_of (f, &root), "window");
  g_assert_cmpfloat (json_object_get_double_member (window, "buffers_per_s"),
      >, 0);
  g_assert_cmpfloat (json_object_get_double_member (window, "bytes_per_s"),
      >, 0);
  gap_min = json_object_get_int_member (window, "gap_min");
  gap_avg = json_object_get_int_member (window, "gap_avg");
  gap_max = json_object_get_int_member (window, "gap_max");
  g_assert_cmpint (gap_min, >=, 2 * GST_MSECOND);
  g_assert_cmpint (gap_min, <=, gap_avg);
  g_assert_cmpint (gap_avg, <=, gap_max);
  json_node_unref (root);

  /* After quiet slots the window reaches back to the buffers... */
  for (i = 0; i < 4; i++)
    pm_monitor_tick (f->monitor);
  window = json_object_get_object_member (stats_of (f, &root), "window");
  g_assert_cmpfloat (json_object_get_double_member (window, "buffers_per_s"),
      >, 0);
  json_node_unref (root);

  /* ... but not further than the history. */
  for (i = 0; i < 40; i++)
    pm_monitor_tick (f->monitor);
  window = json_object_get_object_member (stats_of (f, &root), "window");
  g_assert_cmpfloat (json_object_get_double_member (window, "buffers_per_s"),
      ==, 0);
  g_assert_true (json_object_get_null_member (window, "gap_avg"));
  json_node_unref (root);
}

/* A sparse stream (subtitles): the window grows until it holds two
 * buffers, so the gap between them is shown. */
static void
test_monitor_sparse (Fixture * f, gconstpointer data)
{
  JsonNode *root;
  JsonObject *stats, *window;
  gint i;

  link_sink (f);
  g_assert_true (pm_monitor_add (f->monitor, CLIENT, pad_id (f->model)));
  push_start (f, 0);
  g_assert_cmpint (gst_pad_push (f->pad, new_buffer (5, 0)), ==, GST_FLOW_OK);
  for (i = 0; i < 6; i++)
    pm_monitor_tick (f->monitor);
  g_usleep (50 * G_TIME_SPAN_MILLISECOND);
  g_assert_cmpint (gst_pad_push (f->pad, new_buffer (5, GST_SECOND)), ==,
      GST_FLOW_OK);
  pm_monitor_tick (f->monitor);

  stats = stats_of (f, &root);
  window = json_object_get_object_member (stats, "window");
  g_assert_cmpfloat (json_object_get_double_member (window, "buffers_per_s"),
      >, 0);
  g_assert_cmpint (json_object_get_int_member (window, "gap_min"), >=,
      50 * GST_MSECOND);
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
          (stats, "last"), "age"), <, GST_SECOND);
  json_node_unref (root);
}

#define OVERHEAD_BUFFERS 100000
#define OVERHEAD_LIMIT_NS 5000

static GstClockTime
push_many (Fixture * f)
{
  GstClockTime start = gst_util_get_timestamp ();
  gint i;

  for (i = 0; i < OVERHEAD_BUFFERS; i++)
    gst_pad_push (f->pad, new_buffer (0, i));
  return gst_util_get_timestamp () - start;
}

/* What a watched pad costs per buffer. Best of three runs each way. */
static void
test_monitor_overhead (Fixture * f, gconstpointer data)
{
  GstClockTime plain = GST_CLOCK_TIME_NONE, watched = GST_CLOCK_TIME_NONE;
  guint64 id;
  gdouble cost;
  gint run;

  link_sink (f);
  id = pad_id (f->model);
  push_start (f, 0);
  for (run = 0; run < 3; run++) {
    plain = MIN (plain, push_many (f));
    g_assert_true (pm_monitor_add (f->monitor, CLIENT, id));
    watched = MIN (watched, push_many (f));
    pm_monitor_remove (f->monitor, CLIENT, id);
  }
  cost = ((gdouble) watched - (gdouble) plain) / OVERHEAD_BUFFERS;
  g_test_message ("probe overhead: %.0f ns per buffer (%.0f ns without)",
      cost, (gdouble) plain / OVERHEAD_BUFFERS);
#ifndef PM_SANITIZED
  g_assert_cmpfloat (cost, <, OVERHEAD_LIMIT_NS);
#endif
}

/* Element properties */

static gchar *
value_json (const GValue * value)
{
  GString *json = g_string_new (NULL);

  pm_props_append_value (json, value);
  return g_string_free (json, FALSE);
}

static void
check_value (GValue * value, const gchar * expected)
{
  gchar *json = value_json (value);

  g_assert_cmpstr (json, ==, expected);
  g_free (json);
  g_value_unset (value);
}

static void
test_props_values (void)
{
  GValue v = G_VALUE_INIT;
  GstStructure *s;
  GstCaps *caps;
  GstElement *element;
  const gchar *strv[] = { "a", "b\"c", NULL };

  g_value_init (&v, G_TYPE_BOOLEAN);
  g_value_set_boolean (&v, TRUE);
  check_value (&v, "true");
  g_value_init (&v, G_TYPE_INT64);
  g_value_set_int64 (&v, -5);
  check_value (&v, "-5");
  g_value_init (&v, G_TYPE_UINT64);
  g_value_set_uint64 (&v, G_MAXUINT64);
  check_value (&v, "18446744073709551615");
  g_value_init (&v, G_TYPE_DOUBLE);
  g_value_set_double (&v, NAN);
  check_value (&v, "null");
  g_value_init (&v, G_TYPE_STRING);
  check_value (&v, "null");
  g_value_init (&v, G_TYPE_STRING);
  g_value_set_string (&v, "a\"b\n");
  check_value (&v, "\"a\\\"b\\n\"");
  g_value_init (&v, GST_TYPE_STATE);
  g_value_set_enum (&v, GST_STATE_PAUSED);
  check_value (&v, "{\"nick\":\"paused\",\"value\":3}");
  g_value_init (&v, GST_TYPE_BUFFER_FLAGS);
  g_value_set_flags (&v, GST_BUFFER_FLAG_DISCONT | GST_BUFFER_FLAG_GAP);
  check_value (&v, "{\"flags\":[\"discont\",\"gap\"]}");
  g_value_init (&v, G_TYPE_STRV);
  g_value_set_boxed (&v, strv);
  check_value (&v, "[\"a\",\"b\\\"c\"]");
  g_value_init (&v, G_TYPE_CHAR);
  g_value_set_schar (&v, -3);
  check_value (&v, "-3");
  g_value_init (&v, G_TYPE_UCHAR);
  g_value_set_uchar (&v, 200);
  check_value (&v, "200");
  g_value_init (&v, G_TYPE_LONG);
  g_value_set_long (&v, -7);
  check_value (&v, "-7");
  g_value_init (&v, G_TYPE_ULONG);
  g_value_set_ulong (&v, 7);
  check_value (&v, "7");
  g_value_init (&v, G_TYPE_FLOAT);
  g_value_set_float (&v, 0.5f);
  check_value (&v, "0.5");
  g_value_init (&v, GST_TYPE_CAPS);
  check_value (&v, "{\"caps\":null}");
  g_value_init (&v, GST_TYPE_STRUCTURE);
  check_value (&v, "null");
  {
    GValue item = G_VALUE_INIT;

    g_value_init (&v, GST_TYPE_LIST);
    g_value_init (&item, G_TYPE_INT);
    g_value_set_int (&item, 1);
    gst_value_list_append_value (&v, &item);
    g_value_set_int (&item, 2);
    gst_value_list_append_value (&v, &item);
    g_value_unset (&item);
    check_value (&v, "[1,2]");
  }
  /* Other types: only their name. */
  g_value_init (&v, G_TYPE_DATE);
  g_value_take_boxed (&v, g_date_new_dmy (1, 1, 2026));
  check_value (&v, "{\"type\":\"GDate\"}");

  caps = gst_caps_from_string ("video/x-raw, width=(int)2");
  g_value_init (&v, GST_TYPE_CAPS);
  gst_value_set_caps (&v, caps);
  check_value (&v, "{\"caps\":\"video/x-raw, width=(int)2\"}");
  gst_caps_unref (caps);

  /* Nested structures, fractions and arrays come out as JSON too. */
  s = gst_structure_from_string ("stats, rendered=(guint64)3, "
      "rate=(fraction)30/1, inner=(structure)\"in, x=(int)1;\", "
      "list=(int)< 1, 2 >", NULL);
  g_assert_nonnull (s);
  g_value_init (&v, GST_TYPE_STRUCTURE);
  gst_value_set_structure (&v, s);
  check_value (&v, "{\"structure\":\"stats\",\"fields\":{"
      "\"rendered\":3,\"rate\":\"30/1\",\"inner\":{\"structure\":\"in\","
      "\"fields\":{\"x\":1}},\"list\":[1,2]}}");
  gst_structure_free (s);

  element = gst_object_ref_sink (gst_bin_new ("named"));
  g_value_init (&v, GST_TYPE_ELEMENT);
  g_value_set_object (&v, element);
  check_value (&v, "{\"object\":\"named\",\"type\":\"GstBin\"}");
  gst_object_unref (element);
}

static JsonObject *
find_property (JsonArray * props, const gchar * name)
{
  guint i;

  for (i = 0; i < json_array_get_length (props); i++) {
    JsonObject *p = json_array_get_object_element (props, i);

    if (g_strcmp0 (json_object_get_string_member (p, "name"), name) == 0)
      return p;
  }
  return NULL;
}

/* Reads a bin's properties: "changed" follows the default, name and
 * parent are not compared, only the names asked for are read. */
static void
test_props_read (void)
{
  GstElement *bin = gst_object_ref_sink (gst_bin_new ("props-bin"));
  const gchar *only[] = { "async-handling", NULL };
  JsonParser *parser = json_parser_new ();
  JsonArray *props;
  JsonObject *p;
  gchar *json;

  g_object_set (bin, "async-handling", TRUE, NULL);
  json = pm_props_read (bin, NULL, G_USEC_PER_SEC);
  g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));
  props = json_object_get_array_member (json_node_get_object
      (json_parser_get_root (parser)), "properties");
  p = find_property (props, "async-handling");
  g_assert_true (json_object_get_boolean_member (p, "value"));
  g_assert_true (json_object_get_boolean_member (p, "changed"));
  p = find_property (props, "message-forward");
  g_assert_false (json_object_get_boolean_member (p, "changed"));
  g_assert_false (json_object_has_member (find_property (props, "name"),
          "changed"));
  g_free (json);

  json = pm_props_read (bin, only, G_USEC_PER_SEC);
  g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));
  props = json_object_get_array_member (json_node_get_object
      (json_parser_get_root (parser)), "properties");
  g_assert_cmpuint (json_array_get_length (props), ==, 1);
  g_free (json);

  g_object_unref (parser);
  gst_object_unref (bin);
}

/* Latency between two pads: data pushed on pad A arrives later on pad B
 * (both pushed by the test into sinks that drop it). */

typedef struct
{
  PmModel *model;
  GstElement *bin;
  GstPad *a, *b, *a_sink, *b_sink;
} PathFixture;

static GstPad *
path_pad (PathFixture * f, const gchar * name)
{
  GstPad *pad = gst_object_ref_sink (gst_pad_new (name, GST_PAD_SRC));
  GstPad *sink = gst_object_ref_sink (gst_pad_new (NULL, GST_PAD_SINK));
  GstSegment segment;

  gst_element_add_pad (f->bin, pad);
  pm_model_add_pad (f->model, f->bin, pad, name, GST_PAD_SRC, NULL, FALSE);
  gst_pad_set_chain_function (sink, drop_buffer);
  g_assert_cmpint (gst_pad_link (pad, sink), ==, GST_PAD_LINK_OK);
  gst_pad_set_active (sink, TRUE);
  gst_pad_set_active (pad, TRUE);
  gst_segment_init (&segment, GST_FORMAT_TIME);
  gst_pad_push_event (pad, gst_event_new_stream_start (name));
  gst_pad_push_event (pad, gst_event_new_segment (&segment));
  if (f->a_sink == NULL)
    f->a_sink = sink;
  else
    f->b_sink = sink;
  return pad;
}

static void
path_setup (PathFixture * f, gconstpointer data)
{
  f->model = pm_model_new ();
  f->bin = gst_object_ref_sink (gst_bin_new ("path-bin"));
  pm_model_update_element (f->model, f->bin, "path-bin", "bin", "GstBin",
      TRUE, TRUE);
  f->a = path_pad (f, "a");
  f->b = path_pad (f, "b");
}

static void
path_teardown (PathFixture * f, gconstpointer data)
{
  pm_model_free (f->model);
  gst_object_unref (f->a);
  gst_object_unref (f->b);
  gst_object_unref (f->a_sink);
  gst_object_unref (f->b_sink);
  gst_object_unref (f->bin);
}

static void
push_span (GstPad * pad, GstClockTime pts, GstClockTime duration)
{
  GstBuffer *buffer = gst_buffer_new ();

  GST_BUFFER_PTS (buffer) = pts;
  GST_BUFFER_DURATION (buffer) = duration;
  g_assert_cmpint (gst_pad_push (pad, buffer), ==, GST_FLOW_OK);
}

/* n buffers of duration from pts, as one list. */
static void
push_list (GstPad * pad, GstClockTime pts, GstClockTime duration, guint n)
{
  GstBufferList *list = gst_buffer_list_new ();
  guint i;

  for (i = 0; i < n; i++) {
    GstBuffer *buffer = gst_buffer_new ();

    GST_BUFFER_PTS (buffer) = pts + i * duration;
    GST_BUFFER_DURATION (buffer) = duration;
    gst_buffer_list_add (list, buffer);
  }
  g_assert_cmpint (gst_pad_push_list (pad, list), ==, GST_FLOW_OK);
}

/* An output a little later than its input. */
static void
push_out (GstPad * pad, GstClockTime pts, GstClockTime duration)
{
  g_usleep (12 * G_TIME_SPAN_MILLISECOND);
  push_span (pad, pts, duration);
}

/* The "measured" object of the only path. */
static JsonObject *
path_measured (PmLatency * latency, JsonParser * parser)
{
  gchar *json;
  JsonArray *paths;

  pm_latency_tick (latency);
  json = pm_latency_message (latency, CLIENT);

  g_assert_true (json_parser_load_from_data (parser, json, -1, NULL));
  g_free (json);
  paths = json_object_get_array_member (json_node_get_object
      (json_parser_get_root (parser)), "paths");
  g_assert_cmpuint (json_array_get_length (paths), ==, 1);
  return json_object_get_object_member (json_array_get_object_element (paths,
          0), "measured");
}

static void
test_latency_path (PathFixture * f, gconstpointer data)
{
  PmLatency *latency = pm_latency_new (f->model);
  JsonParser *parser = json_parser_new ();
  guint64 a = pm_model_pad_id (f->model, f->a);
  guint64 b = pm_model_pad_id (f->model, f->b);
  JsonObject *m;
  gchar *json;
  gint i;

  pm_latency_measure_path (latency, CLIENT, a, b, TRUE);

  /* Buffers that went in before measuring started: not counted. */
  push_out (f->b, 5 * GST_SECOND, 40 * GST_MSECOND);
  push_out (f->b, 5 * GST_SECOND + 40 * GST_MSECOND, 40 * GST_MSECOND);

  /* Three frames in, then out in another order (a decoder with B-frames),
   * 30 ms later. */
  for (i = 0; i < 3; i++)
    push_span (f->a, i * 40 * GST_MSECOND, 40 * GST_MSECOND);
  g_usleep (30 * G_TIME_SPAN_MILLISECOND);
  push_out (f->b, 80 * GST_MSECOND, 40 * GST_MSECOND);
  push_out (f->b, 0, 40 * GST_MSECOND);
  push_out (f->b, 40 * GST_MSECOND, 40 * GST_MSECOND);
  m = path_measured (latency, parser);
  g_assert_cmpint (json_object_get_int_member (m, "matched"), ==, 3);
  g_assert_cmpint (json_object_get_int_member (m, "unmatched"), ==, 0);
  g_assert_cmpint (json_object_get_int_member (m, "min"), >=,
      30 * GST_MSECOND);
  g_assert_cmpint (json_object_get_int_member (m, "min"), <=,
      json_object_get_int_member (m, "avg"));
  g_assert_cmpint (json_object_get_int_member (m, "avg"), <=,
      json_object_get_int_member (m, "max"));

  /* One long input cut into smaller outputs (audio re-chunked). */
  push_span (f->a, GST_SECOND, 100 * GST_MSECOND);
  for (i = 0; i < 3; i++)
    push_out (f->b, GST_SECOND + i * 20 * GST_MSECOND, 20 * GST_MSECOND);
  /* A time that never went in: new timestamps. */
  push_out (f->b, 9 * GST_SECOND, 20 * GST_MSECOND);
  m = path_measured (latency, parser);
  /* The window still holds the first three. */
  g_assert_cmpint (json_object_get_int_member (m, "matched"), ==, 6);
  g_assert_cmpint (json_object_get_int_member (m, "unmatched"), ==, 1);

  /* Lists count as one span, from the first buffer to the last. A buffer
   * without a time cannot be matched. */
  push_list (f->a, 2 * GST_SECOND, 20 * GST_MSECOND, 3);
  g_usleep (12 * G_TIME_SPAN_MILLISECOND);
  push_list (f->b, 2 * GST_SECOND + 40 * GST_MSECOND, 20 * GST_MSECOND, 2);
  push_out (f->b, GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE);
  m = path_measured (latency, parser);
  g_assert_cmpint (json_object_get_int_member (m, "matched"), ==, 7);
  g_assert_cmpint (json_object_get_int_member (m, "unmatched"), ==, 2);

  /* After the last measurement, one empty message, then none. */
  pm_latency_measure_path (latency, CLIENT, a, b, FALSE);
  pm_latency_tick (latency);
  json = pm_latency_message (latency, CLIENT);
  g_assert_nonnull (strstr (json, "\"paths\":[]"));
  g_free (json);
  pm_latency_tick (latency);
  g_assert_null (pm_latency_message (latency, CLIENT));

  g_object_unref (parser);
  pm_latency_free (latency);
}

/* One path measured from scratch. */
static PmLatency *
measure_path (PathFixture * f)
{
  PmLatency *latency = pm_latency_new (f->model);

  pm_latency_measure_path (latency, CLIENT, pm_model_pad_id (f->model, f->a),
      pm_model_pad_id (f->model, f->b), TRUE);
  return latency;
}

#define MS GST_MSECOND

/* What real elements do: release frames in bursts, newest first (a
 * hardware encoder); stamp anew outputs of inputs without a duration (RTP,
 * appsrc with do-timestamp); round timestamps they convert (a jitter
 * buffer). */
static void
test_latency_matching (PathFixture * f, gconstpointer data)
{
  JsonParser *parser = json_parser_new ();
  PmLatency *latency;
  JsonObject *m;
  gint i;

  /* Four frames in, 20 ms apart, then out at once, newest first: all four
   * count, the oldest has waited about 60 ms. */
  latency = measure_path (f);
  for (i = 0; i < 4; i++) {
    push_span (f->a, i * 33 * MS, 33 * MS);
    g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  }
  push_span (f->b, 3 * 33 * MS, 33 * MS);
  for (i = 0; i < 3; i++)
    push_span (f->b, i * 33 * MS, 33 * MS);
  m = path_measured (latency, parser);
  g_assert_cmpint (json_object_get_int_member (m, "matched"), ==, 4);
  g_assert_cmpint (json_object_get_int_member (m, "max"), >=, 60 * MS);
  pm_latency_free (latency);

  /* Inputs without a duration; an output stamped within the second one's
   * time matches it (just in), not the first (200 ms older), not none. A
   * slow machine only makes the wrong one older. */
  latency = measure_path (f);
  push_span (f->a, GST_SECOND, GST_CLOCK_TIME_NONE);
  g_usleep (200 * G_TIME_SPAN_MILLISECOND);
  push_span (f->a, GST_SECOND + 33 * MS, GST_CLOCK_TIME_NONE);
  push_span (f->a, GST_SECOND + 66 * MS, GST_CLOCK_TIME_NONE);
  push_span (f->b, GST_SECOND + 45 * MS, 33 * MS);
  m = path_measured (latency, parser);
  g_assert_cmpint (json_object_get_int_member (m, "matched"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (m, "unmatched"), ==, 0);
  g_assert_cmpint (json_object_get_int_member (m, "max"), <, 100 * MS);
  pm_latency_free (latency);

  /* An output 0.7 ms before a frame's start is that frame (just in), not
   * the one before it (200 ms older). */
  latency = measure_path (f);
  push_span (f->a, 2 * GST_SECOND, 33 * MS);
  g_usleep (200 * G_TIME_SPAN_MILLISECOND);
  push_span (f->a, 2 * GST_SECOND + 33 * MS, 33 * MS);
  push_span (f->b, 2 * GST_SECOND + 33 * MS - 700 * GST_USECOND, 33 * MS);
  m = path_measured (latency, parser);
  g_assert_cmpint (json_object_get_int_member (m, "matched"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (m, "max"), <, 100 * MS);
  pm_latency_free (latency);

  g_object_unref (parser);
}

/* A new segment after measuring started: running times follow it. */
static void
test_latency_segment (PathFixture * f, gconstpointer data)
{
  PmLatency *latency = pm_latency_new (f->model);
  JsonParser *parser = json_parser_new ();
  GstSegment segment;
  JsonObject *m;

  pm_latency_measure_path (latency, CLIENT, pm_model_pad_id (f->model, f->a),
      pm_model_pad_id (f->model, f->b), TRUE);
  /* On b, time 1 s is running time 0. */
  gst_segment_init (&segment, GST_FORMAT_TIME);
  segment.start = segment.time = GST_SECOND;
  g_assert_true (gst_pad_push_event (f->b, gst_event_new_segment (&segment)));
  push_span (f->a, 0, 40 * GST_MSECOND);
  g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  push_out (f->b, GST_SECOND, 40 * GST_MSECOND);
  m = path_measured (latency, parser);
  g_assert_cmpint (json_object_get_int_member (m, "matched"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (m, "unmatched"), ==, 0);

  g_object_unref (parser);
  pm_latency_free (latency);
}

static void
count_change (gpointer data)
{
  (*(guint *) data)++;
}

/* A thread of its own that runs a task for the model on request: its id,
 * and the task started or ended from inside it. */
typedef struct
{
  PmModel *model;
  GAsyncQueue *todo, *done;
  GThread *thread;
  gint id;
} Worker;

enum
{ WORK_START = 1, WORK_END, WORK_QUIT };

static gpointer
work (gpointer data)
{
  Worker *w = data;
  gint what;

  while ((what = GPOINTER_TO_INT (g_async_queue_pop (w->todo))) != WORK_QUIT) {
    if (what == WORK_START) {
      w->id = pm_model_current_thread (w->model);
      pm_model_thread_task (w->model, "task:src");
    } else {
      pm_model_thread_ended (w->model);
    }
    g_async_queue_push (w->done, GINT_TO_POINTER (1));
  }
  return NULL;
}

static void
worker_do (Worker * w, gint what)
{
  g_async_queue_push (w->todo, GINT_TO_POINTER (what));
  if (what != WORK_QUIT)
    g_async_queue_pop (w->done);
}

static Worker *
worker_new (PmModel * model)
{
  Worker *w = g_new0 (Worker, 1);

  w->model = model;
  w->todo = g_async_queue_new ();
  w->done = g_async_queue_new ();
  w->thread = g_thread_new ("worker", work, w);
  worker_do (w, WORK_START);
  return w;
}

static void
worker_free (Worker * w)
{
  worker_do (w, WORK_QUIT);
  g_thread_join (w->thread);
  g_async_queue_unref (w->todo);
  g_async_queue_unref (w->done);
  g_free (w);
}

/* A pad's threads: the one pushing; a second also pushing is shown too and
 * reported once, however long either pauses (a funnel's two inputs take
 * turns); one whose task ends leaves the pad to the other; a new one takes
 * the place of one that ended (a restart). */
static void
test_pad_threads (void)
{
  PmModel *model = pm_model_new ();
  Worker *a = worker_new (model), *b = worker_new (model);
  Worker *c = worker_new (model);
  PmPushTiming t = { 0 };
  guint changes = 0;
  gint i;

  pm_model_set_changed_func (model, count_change, &changes);
  pm_model_note_pad_thread (model, &t, a->id);
  g_assert_cmpint (t.thread, ==, a->id);
  g_assert_cmpuint (changes, ==, 1);

  /* Two in turn: one change. A third at once is not shown. */
  for (i = 0; i < 300; i++)
    pm_model_note_pad_thread (model, &t, i % 2 ? b->id : a->id);
  pm_model_note_pad_thread (model, &t, c->id);
  g_assert_cmpint (t.thread, ==, a->id);
  g_assert_cmpint (t.other_thread, ==, b->id);
  g_assert_cmpuint (changes, ==, 2);

  /* a's task ends (this pad is not in the model, so it is seen at the
   * next push): b goes on, c joins it. */
  worker_do (a, WORK_END);
  pm_model_note_pad_thread (model, &t, c->id);
  g_assert_cmpint (t.thread, ==, b->id);
  g_assert_cmpint (t.other_thread, ==, c->id);
  /* The task's end, and c joining. */
  g_assert_cmpuint (changes, ==, 4);

  /* Both end: a new one alone (a restart). */
  worker_do (b, WORK_END);
  worker_do (c, WORK_END);
  worker_do (a, WORK_START);
  pm_model_note_pad_thread (model, &t, a->id);
  g_assert_cmpint (t.thread, ==, a->id);
  g_assert_cmpint (t.other_thread, ==, 0);

  pm_model_set_changed_func (model, NULL, NULL);
  worker_free (a);
  worker_free (b);
  worker_free (c);
  pm_model_free (model);
}

static gpointer
os_id_of (gpointer data)
{
  *(guint64 *) data = pm_thread_os_id ();
  return NULL;
}

/* The main thread is found exactly: this test's own (GLib runs tests on
 * the main thread), not another; and the performance message marks it. */
static void
test_main_thread (void)
{
  PmModel *model = pm_model_new ();
  PmPerf *perf = pm_perf_new (model);
  guint64 other = 0;
  gchar *json, *mark;

  g_assert_cmpuint (pm_thread_main_os_id (), !=, 0);
  g_assert_cmpuint (pm_thread_main_os_id (), ==, pm_thread_os_id ());
  g_thread_join (g_thread_new ("other", os_id_of, &other));
  g_assert_cmpuint (other, !=, pm_thread_main_os_id ());

  json = pm_perf_sample (perf);
  mark = g_strdup_printf ("{\"os\":%" G_GUINT64_FORMAT ",\"main\":true",
      pm_thread_os_id ());
  g_assert_nonnull (strstr (json, mark));
  /* Only one. */
  g_assert_null (strstr (strstr (json, "\"main\":true") + 1,
          "\"main\":true"));
  g_free (mark);
  g_free (json);
  pm_perf_free (perf);
  pm_model_free (model);
}

static gpointer
make_known (gpointer model)
{
  pm_model_current_thread (model);
  return NULL;
}

static gpointer
start_task (gpointer model)
{
  pm_model_thread_task (model, "task:src");
  return NULL;
}

/* Threads that ended are forgotten, so a program that keeps making
 * pipelines does not pile them up; a thread the sample could not have
 * seen yet is kept. */
static void
test_forget_threads (void)
{
  PmModel *model = pm_model_new ();
  GArray *none = g_array_new (FALSE, TRUE, sizeof (PmThreadSample));
  gint64 sampled;
  guint i;

  for (i = 0; i < 20; i++)
    g_thread_join (g_thread_new ("short", make_known, model));
  g_thread_join (g_thread_new ("task", start_task, model));
  g_assert_cmpuint (pm_model_thread_count (model), ==, 21);

  sampled = g_get_monotonic_time ();
  g_usleep (1000);
  g_thread_join (g_thread_new ("later", make_known, model));
  pm_model_forget_threads (model, none, sampled);
  /* Only the later one: the task's thread is gone too, though its end
   * was not reported. */
  g_assert_cmpuint (pm_model_thread_count (model), ==, 1);

  pm_model_forget_threads (model, none, g_get_monotonic_time ());
  g_assert_cmpuint (pm_model_thread_count (model), ==, 0);

  g_array_unref (none);
  pm_model_free (model);
}

/* A thread that keeps a core busy until it is told to stop (slow builds,
 * such as with ThreadSanitizer, must not outlast it), or until "until". */
typedef struct
{
  guint64 os_id;
  gint64 until;
  /* If set, the thread makes itself known to it, as a pushing thread. */
  PmModel *model;
  /* Set once os_id is; set by the test to end it. */
  gint started;
  gint stop;
} Spinner;

static gpointer
spin (gpointer data)
{
  Spinner *spinner = data;
  volatile guint64 n = 0;

  if (spinner->model)
    pm_model_current_thread (spinner->model);
  spinner->os_id = pm_thread_os_id ();
  g_atomic_int_set (&spinner->started, 1);
  while (!g_atomic_int_get (&spinner->stop) &&
      g_get_monotonic_time () < spinner->until)
    n++;
  return NULL;
}

static void
wait_started (Spinner * spinner)
{
  while (!g_atomic_int_get (&spinner->started))
    g_usleep (1000);
}

static void
stop_spinner (Spinner * spinner, GThread * thread)
{
  g_atomic_int_set (&spinner->stop, 1);
  g_thread_join (thread);
}

static guint64
cpu_of (GArray * all, guint64 os_id)
{
  guint i;

  for (i = 0; i < all->len; i++)
    if (g_array_index (all, PmThreadSample, i).os_id == os_id)
      return g_array_index (all, PmThreadSample, i).cpu_ns;
  g_error ("thread %" G_GUINT64_FORMAT " not listed", os_id);
  return 0;
}

/* Every thread of the process is listed with its CPU time: a busy one's
 * grows by about the time it spun, a sleeping one's hardly. */
static void
test_thread_sample (void)
{
  Spinner spinner = { .until = g_get_monotonic_time () + 60 * G_USEC_PER_SEC };
  GThread *thread = g_thread_new ("spinner", spin, &spinner);
  guint64 self = pm_thread_os_id ();
  GArray *before, *after;

  wait_started (&spinner);
  before = pm_thread_sample_all ();
  g_assert_nonnull (before);
  g_usleep (400000);
  after = pm_thread_sample_all ();
  g_assert_cmpuint (cpu_of (after, spinner.os_id) -
      cpu_of (before, spinner.os_id), >=, 200000000);
  g_assert_cmpuint (cpu_of (after, self) - cpu_of (before, self), <,
      100000000);
  g_array_unref (before);
  g_array_unref (after);
  stop_spinner (&spinner, thread);
}

/* The "performance" body: cores, every thread, the busy one listed first
 * with a good share of a core (a busy CI machine gives it half or less),
 * null before there are two samples. */
static void
test_perf_sample (void)
{
  PmModel *model = pm_model_new ();
  PmPerf *perf = pm_perf_new (model);
  Spinner spinner = { .until = g_get_monotonic_time () + 60 * G_USEC_PER_SEC };
  GThread *thread;
  gchar *first, *second, *os;
  JsonParser *parser = json_parser_new ();
  JsonArray *threads;
  JsonObject *busiest;

  thread = g_thread_new ("spinner", spin, &spinner);
  wait_started (&spinner);
  first = pm_perf_sample (perf);
  g_assert_nonnull (strstr (first, "\"cpu\":null"));
  g_usleep (500000);
  second = pm_perf_sample (perf);
  g_assert_true (json_parser_load_from_data (parser, second, -1, NULL));
  g_assert_cmpint (json_object_get_int_member (json_node_get_object
          (json_parser_get_root (parser)), "cores"), >=, 1);
  threads = json_object_get_array_member (json_node_get_object
      (json_parser_get_root (parser)), "threads");
  busiest = json_array_get_object_element (threads, 0);
  os = g_strdup_printf ("%" G_GUINT64_FORMAT, spinner.os_id);
  g_assert_cmpuint (json_object_get_int_member (busiest, "os"), ==,
      spinner.os_id);
  g_assert_cmpfloat (json_object_get_double_member (busiest, "cpu"), >, 0.3);
  /* The whole process: at least the spinner's CPU, some memory, threads. */
  {
    JsonObject *process = json_object_get_object_member (json_node_get_object
        (json_parser_get_root (parser)), "process");

    g_assert_cmpfloat (json_object_get_double_member (process, "cpu"), >,
        0.6);
    g_assert_cmpint (json_object_get_int_member (process, "memory"), >,
        1000000);
    g_assert_cmpint (json_object_get_int_member (process, "threads"), >=, 2);
  }
  g_free (os);
  g_object_unref (parser);
  g_free (first);
  g_free (second);
  stop_spinner (&spinner, thread);
  pm_perf_free (perf);
  pm_model_free (model);
}

/* A thread the graph knows is busy only after enough busy samples in a
 * row. Samples half a second apart: thread clocks count in steps of 10 to
 * 16 ms. On a machine too busy to give the spinner a whole core, the
 * second half cannot be shown: skipped, saying so; it fails only if the
 * spinner had a whole core (98 % or more) and was not reported. */
static void
test_perf_busy (void)
{
  PmModel *model = pm_model_new ();
  PmPerf *perf = pm_perf_new (model);
  Spinner spinner = { .until = g_get_monotonic_time () + 60 * G_USEC_PER_SEC,
    .model = model
  };
  GThread *thread = g_thread_new ("spinner", spin, &spinner);
  GPtrArray *busy = NULL;
  GArray *before, *after;
  gint64 start;
  gdouble share;
  gint i;

  pm_model_current_thread (model);
  wait_started (&spinner);
  before = pm_thread_sample_all ();
  start = g_get_monotonic_time ();
  g_free (pm_perf_sample (perf));
  for (i = 0; i < 3; i++) {
    g_usleep (500000);
    g_free (pm_perf_sample (perf));
  }
  /* At most three busy samples so far: not yet. */
  busy = pm_perf_busy (perf, 5);
  g_assert_cmpuint (busy->len, ==, 0);
  g_clear_pointer (&busy, g_ptr_array_unref);
  for (i = 0; i < 10 && busy == NULL; i++) {
    g_usleep (500000);
    g_free (pm_perf_sample (perf));
    busy = pm_perf_busy (perf, 5);
    if (busy->len == 0)
      g_clear_pointer (&busy, g_ptr_array_unref);
  }
  after = pm_thread_sample_all ();
  share = (cpu_of (after, spinner.os_id) - cpu_of (before, spinner.os_id)) /
      1e3 / (g_get_monotonic_time () - start);
  if (busy != NULL) {
    g_assert_cmpuint (busy->len, ==, 1);
    g_assert_cmpfloat (((PmBusyThread *) g_ptr_array_index (busy, 0))->cpu,
        >=, PM_PERF_BUSY);
    g_ptr_array_unref (busy);
  } else if (share < 0.98) {
    /* Short of a whole core, its samples go above and below the
     * threshold: five in a row may not come. */
    gchar *why = g_strdup_printf ("the spinning thread got only %.0f %% of "
        "a core on this machine, too uneven to show", share * 100);

    g_test_skip (why);
    g_free (why);
  } else {
    g_error ("busy at %.0f %% of a core, but not reported", share * 100);
  }
  g_array_unref (before);
  g_array_unref (after);
  stop_spinner (&spinner, thread);
  pm_perf_free (perf);
  pm_model_free (model);
}

/* Adds element to the model's pipeline, as the tracer would, and takes it
 * out again; the caller keeps a reference. */
static GstElement *
leftover (Fixture * f, const gchar * name)
{
  GstElement *e = gst_object_ref_sink (gst_element_factory_make ("identity",
          name));

  pm_model_update_element (f->model, e, name, "identity", "GstIdentity",
      FALSE, FALSE);
  pm_model_set_parent (f->model, e, f->element);
  pm_model_set_parent (f->model, e, NULL);
  return e;
}

/* Elements out of their pipeline: nothing within the grace time, then an
 * info at the pipeline; a warning once their count grew over two windows
 * in a row; gone when they are freed. */
static void
test_findings_leftovers (Fixture * f, gconstpointer data)
{
  PmFindings *findings = pm_findings_new (f->model);
  GPtrArray *kept = g_ptr_array_new_with_free_func (gst_object_unref);
  gchar *json;
  gint i;

  /* 100 ms grace, 500 ms windows: a count every 100 ms. */
  pm_findings_set_leftover_times (findings, 100000, 500000);
  g_ptr_array_add (kept, leftover (f, "lo-a"));
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_null (strstr (json, "leftovers:"));
  g_free (json);
  g_usleep (150000);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "\"id\":\"leftovers:core-pipeline\""));
  g_assert_nonnull (strstr (json, "\"severity\":\"info\""));
  g_assert_nonnull (strstr (json, "1 element taken out of core-pipeline is "
          "still alive: lo-a (removed 0 s ago)"));
  g_free (json);

  /* One more every 100 ms: after two windows of growth, a warning. */
  for (i = 0; i < 14; i++) {
    gchar *name = g_strdup_printf ("lo-%d", i);

    g_ptr_array_add (kept, leftover (f, name));
    g_free (name);
    g_usleep (110000);
    json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
    if (strstr (json, "keep piling up"))
      break;
    g_free (json);
    json = NULL;
  }
  g_assert_nonnull (json);
  g_assert_nonnull (strstr (json, "\"severity\":\"warning\""));
  g_assert_nonnull (strstr (json, " and "));
  g_free (json);

  /* No more for two windows: kept, but no longer growing. */
  for (i = 0; i < 12; i++) {
    g_usleep (110000);
    g_free (pm_findings_tick (findings, PM_STUCK_AFTER_US));
  }
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "\"id\":\"leftovers:core-pipeline\""));
  g_assert_null (strstr (json, "keep piling up"));
  g_assert_nonnull (strstr (json, "\"severity\":\"info\""));
  g_free (json);

  /* Freed: the finding goes. */
  g_ptr_array_set_size (kept, 0);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_null (strstr (json, "leftovers:"));
  g_free (json);
  g_ptr_array_unref (kept);
  pm_findings_free (findings);
}

/* Strings are escaped, and text that is not valid UTF-8 is repaired. */
static void
test_json_string (void)
{
  GString *json = g_string_new (NULL);

  pm_json_append_string (json, "q\" b\\ n\n t\t c\x01");
  g_assert_cmpstr (json->str, ==, "\"q\\\" b\\\\ n\\n t\\t c\\u0001\"");
  g_string_truncate (json, 0);
  pm_json_append_string (json, "bad \xff end");
  g_assert_cmpstr (json->str, ==, "\"bad \xef\xbf\xbd end\"");
  g_string_truncate (json, 0);
  pm_json_append_string (json, NULL);
  g_assert_cmpstr (json->str, ==, "null");
  g_string_free (json, TRUE);
}

/* Problems not to report: by kind, or by kind at an element (its name,
 * or the end of its path); unreadable parts are returned. */
static void
test_findings_ignore (Fixture * f, gconstpointer data)
{
  const gchar *specs[] = { "flow", "flow:core-pipeline",
    "busy+flow:core-pipeline", "flow:other", "flow:pipeline", "stalled"
  };
  const gboolean hidden[] = { TRUE, TRUE, TRUE, FALSE, FALSE, FALSE };
  PmFindings *findings = pm_findings_new (f->model);
  gchar *json, *bad;
  guint i;

  pm_model_record_flow (f->model, f->pad, GST_FLOW_NOT_NEGOTIATED);
  for (i = 0; i < G_N_ELEMENTS (specs); i++) {
    g_assert_null (pm_findings_set_ignore (findings, specs[i]));
    json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
    g_assert_cmpint (strstr (json, "not-negotiated") == NULL, ==,
        hidden[i]);
    g_free (json);
  }
  bad = pm_findings_set_ignore (findings, ":x+flow:+flow");
  g_assert_cmpstr (bad, ==, ":x, flow:");
  g_free (bad);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_null (strstr (json, "not-negotiated"));
  g_free (json);
  pm_findings_free (findings);
}

/* A failed push becomes a finding at its pad; repeats count up. */
static void
test_findings_flow (Fixture * f, gconstpointer data)
{
  PmFindings *findings = pm_findings_new (f->model);
  gchar *json;

  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_null (strstr (json, "flow:"));
  g_free (json);

  pm_model_record_flow (f->model, f->pad, GST_FLOW_NOT_NEGOTIATED);
  pm_model_record_flow (f->model, f->pad, GST_FLOW_NOT_NEGOTIATED);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "\"severity\":\"error\""));
  g_assert_nonnull (strstr (json, "core-pad: not-negotiated"));
  g_assert_nonnull (strstr (json, "\"count\":2"));
  g_free (json);

  /* A different result starts counting again. */
  pm_model_record_flow (f->model, f->pad, GST_FLOW_NOT_LINKED);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "\"count\":1"));
  g_assert_nonnull (strstr (json, "\"severity\":\"warning\""));
  g_free (json);

  pm_model_record_flow (f->model, f->pad, GST_FLOW_EOS);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "\"severity\":\"info\""));
  g_assert_nonnull (strstr (json, "downstream has already ended"));
  g_free (json);
  pm_model_record_flow (f->model, f->pad, GST_FLOW_NOT_SUPPORTED);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "returned not-supported."));
  g_free (json);
  pm_model_record_flow (f->model, f->pad, GST_FLOW_ERROR);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "\"severity\":\"error\""));
  g_assert_nonnull (strstr (json, "under errors and warnings"));
  g_free (json);

  /* On a sink pad the result is of a pull. */
  f->sink = gst_object_ref_sink (gst_pad_new ("core-sink", GST_PAD_SINK));
  pm_model_add_pad (f->model, f->element, f->sink, "core-sink", GST_PAD_SINK,
      NULL, FALSE);
  pm_model_record_flow (f->model, f->sink, GST_FLOW_ERROR);
  json = pm_findings_tick (findings, PM_STUCK_AFTER_US);
  g_assert_nonnull (strstr (json, "core-sink: error"));
  g_assert_nonnull (strstr (json, "Pulling data from upstream into this pad "
          "returned error."));
  g_free (json);
  pm_findings_free (findings);
}


/* Numbers above G_MAXINT64 pass json-glib exactly when protected. */
static void
test_json_big (void)
{
  const gchar *in = "{\"a\":18446744073709551615,\"b\":\"x "
      "18446744073709551615\",\"c\":-5,\"d\":9223372036854775807,"
      "\"e\":1.5e20,\"f\":[9223372036854775808],\"g\":\"q\\\"1\","
      "\"h\":18446744073709551615}";
  gchar *safe = pm_json_protect_big (in);
  JsonNode *root;
  gchar *out, *back;

  /* Outside strings only, and only above G_MAXINT64. */
  g_assert_cmpstr (safe, ==, "{\"a\":\"\\u0001u64:18446744073709551615\","
      "\"b\":\"x 18446744073709551615\",\"c\":-5,"
      "\"d\":9223372036854775807,\"e\":1.5e20,"
      "\"f\":[\"\\u0001u64:9223372036854775808\"],\"g\":\"q\\\"1\","
      "\"h\":\"\\u0001u64:18446744073709551615\"}");
  root = json_from_string (safe, NULL);
  g_assert_nonnull (root);
  g_assert_cmpstr (pm_json_big_digits (json_object_get_string_member
          (json_node_get_object (root), "a")), ==, "18446744073709551615");
  g_assert_null (pm_json_big_digits ("x"));
  /* A number at the very end (found by fuzzing: read past the end). */
  g_free (safe);
  safe = pm_json_protect_big ("18446744073709551615");
  g_assert_cmpstr (safe, ==, "\"\\u0001u64:18446744073709551615\"");
  g_free (safe);
  safe = pm_json_protect_big ("[1,-");
  g_assert_cmpstr (safe, ==, "[1,-");
  /* Text that is not UTF-8 (found by fuzzing: NULL came back). */
  g_free (safe);
  safe = pm_json_restore_big ("[\"\xff\",\"\\u0001u64:18446744073709551615\"]");
  g_assert_cmpstr (safe, ==, "[\"\xff\",18446744073709551615]");
  out = json_to_string (root, FALSE);
  back = pm_json_restore_big (out);
  g_assert_nonnull (strstr (back, "\"a\":18446744073709551615"));
  g_assert_nonnull (strstr (back, "[9223372036854775808]"));
  g_assert_nonnull (strstr (back, "\"b\":\"x 18446744073709551615\""));
  json_node_unref (root);
  g_free (back);
  g_free (out);
  g_free (safe);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);

  g_test_add ("/core/get-pad", Fixture, NULL, fixture_setup, test_get_pad,
      fixture_teardown);
  g_test_add ("/core/removed-pad", Fixture, NULL, fixture_setup,
      test_removed_pad, fixture_teardown);
  g_test_add ("/core/destroyed-pad", Fixture, NULL, fixture_setup,
      test_destroyed_pad, fixture_teardown);
  g_test_add ("/core/removed-element", Fixture, NULL, fixture_setup,
      test_removed_element, fixture_teardown);
  g_test_add ("/core/monitor-values", Fixture, NULL, fixture_setup,
      test_monitor_values, fixture_teardown);
  g_test_add ("/core/monitor-sticky-segment", Fixture, NULL, fixture_setup,
      test_monitor_sticky_segment, fixture_teardown);
  g_test_add ("/core/monitor-delay", Fixture, NULL, fixture_setup,
      test_monitor_delay, fixture_teardown);
  g_test_add ("/core/monitor-window", Fixture, NULL, fixture_setup,
      test_monitor_window, fixture_teardown);
  g_test_add ("/core/monitor-sparse", Fixture, NULL, fixture_setup,
      test_monitor_sparse, fixture_teardown);
  g_test_add_func ("/core/props-values", test_props_values);
  g_test_add_func ("/core/props-read", test_props_read);
  g_test_add_func ("/core/json-string", test_json_string);
  g_test_add_func ("/core/json-big", test_json_big);
  g_test_add_func ("/core/pad-threads", test_pad_threads);
  g_test_add_func ("/core/forget-threads", test_forget_threads);
  g_test_add_func ("/core/main-thread", test_main_thread);
  g_test_add_func ("/core/thread-sample", test_thread_sample);
  g_test_add_func ("/core/perf-sample", test_perf_sample);
  g_test_add_func ("/core/perf-busy", test_perf_busy);
  g_test_add ("/core/latency-path", PathFixture, NULL, path_setup,
      test_latency_path, path_teardown);
  g_test_add ("/core/latency-matching", PathFixture, NULL, path_setup,
      test_latency_matching, path_teardown);
  g_test_add ("/core/latency-segment", PathFixture, NULL, path_setup,
      test_latency_segment, path_teardown);
  g_test_add ("/core/findings-flow", Fixture, NULL, fixture_setup,
      test_findings_flow, fixture_teardown);
  g_test_add ("/core/findings-ignore", Fixture, NULL, fixture_setup,
      test_findings_ignore, fixture_teardown);
  g_test_add ("/core/findings-leftovers", Fixture, NULL, fixture_setup,
      test_findings_leftovers, fixture_teardown);
  g_test_add ("/core/monitor-overhead", Fixture, NULL, fixture_setup,
      test_monitor_overhead, fixture_teardown);

  return g_test_run ();
}
