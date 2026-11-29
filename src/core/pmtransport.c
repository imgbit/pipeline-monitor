/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmtransport.h"
#include "pmjson.h"

#include <string.h>

static gboolean
is_type (GstElement * element, const gchar * name)
{
  GType type = g_type_from_name (name);

  return type != 0 && g_type_is_a (G_OBJECT_TYPE (element), type);
}

PmTransportKind
pm_transport_kind (GstElement * element)
{
  if (is_type (element, "GstSRTSrc"))
    return PM_TRANSPORT_SRT_RECEIVE;
  if (is_type (element, "GstSRTSink"))
    return PM_TRANSPORT_SRT_SEND;
  if (is_type (element, "GstRtpJitterBuffer"))
    return PM_TRANSPORT_RTP;
  return PM_TRANSPORT_NONE;
}

/* A counter however it is typed (SRT mixes int, gint64 and guint64); -1
 * if absent. */
static gint64
count (const GstStructure * s, const gchar * name)
{
  const GValue *v = gst_structure_get_value (s, name);
  GValue n = G_VALUE_INIT;
  gint64 result = -1;

  if (v == NULL)
    return -1;
  g_value_init (&n, G_TYPE_INT64);
  if (g_value_transform (v, &n))
    result = g_value_get_int64 (&n);
  g_value_unset (&n);
  return result;
}

static gdouble
real (const GstStructure * s, const gchar * name)
{
  gdouble d = -1;

  return gst_structure_get_double (s, name, &d) ? d : -1;
}

static GstStructure *
stats_of (GstElement * element)
{
  GstStructure *stats = NULL;

  g_object_get (element, "stats", &stats, NULL);
  return stats;
}

/* One SRT connection's stats; a listener has one per caller in
 * "callers". Calls each with data. */
static void
each_link (const GstStructure * stats,
    void (*func) (const GstStructure * link, gpointer data), gpointer data)
{
  const GValue *callers = gst_structure_get_value (stats, "callers");
  guint i;

  if (callers == NULL) {
    func (stats, data);
    return;
  }
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS;
  if (g_strcmp0 (G_VALUE_TYPE_NAME (callers), "GValueArray") == 0) {
    GValueArray *array = g_value_get_boxed (callers);

    for (i = 0; array && i < array->n_values; i++) {
      const GValue *v = g_value_array_get_nth (array, i);

      if (GST_VALUE_HOLDS_STRUCTURE (v))
        func (gst_value_get_structure (v), data);
    }
  }
  G_GNUC_END_IGNORE_DEPRECATIONS;
}

typedef struct
{
  PmTransportTotals *t;
} SumData;

static void
sum_link (const GstStructure * link, gpointer data)
{
  PmTransportTotals *t = ((SumData *) data)->t;
  gint64 dropped = count (link, t->kind == PM_TRANSPORT_SRT_RECEIVE ?
      "packets-received-dropped" : "packets-sent-dropped");
  gint64 latency = count (link, "negotiated-latency-ms");

  if (dropped > 0)
    t->dropped += dropped;
  if (latency >= 0)
    t->latency_ms = latency;
}

gboolean
pm_transport_totals (GstElement * element, PmTransportTotals * t)
{
  GstStructure *stats;

  memset (t, 0, sizeof (*t));
  t->kind = pm_transport_kind (element);
  t->latency_ms = -1;
  if (t->kind == PM_TRANSPORT_NONE || !(stats = stats_of (element)))
    return FALSE;
  if (t->kind == PM_TRANSPORT_RTP) {
    t->lost = MAX (count (stats, "num-lost"), 0);
    t->late = MAX (count (stats, "num-late"), 0);
  } else {
    SumData data = { t };

    each_link (stats, sum_link, &data);
  }
  gst_structure_free (stats);
  return TRUE;
}

static void
append_count (GString * json, const gchar * key, gint64 v)
{
  if (v < 0)
    g_string_append_printf (json, "\"%s\":null,", key);
  else
    g_string_append_printf (json, "\"%s\":%" G_GINT64_FORMAT ",", key, v);
}

static void
append_real (GString * json, const gchar * key, gdouble v)
{
  if (v < 0)
    g_string_append_printf (json, "\"%s\":null,", key);
  else
    g_string_append_printf (json, "\"%s\":%.3f,", key, v);
}

/* One SRT connection, as {"packets","lost","retransmitted","dropped",
 * "rtt_ms","rate_mbps","latency_ms"} for its direction. */
static void
append_link (const GstStructure * link, gpointer data)
{
  GString *json = ((gpointer *) data)[0];
  gboolean receive = GPOINTER_TO_INT (((gpointer *) data)[1]);

  g_string_append_c (json, '{');
  append_count (json, "packets", count (link, receive ? "packets-received" :
          "packets-sent"));
  append_count (json, "lost", count (link, receive ? "packets-received-lost" :
          "packets-sent-lost"));
  append_count (json, "retransmitted", count (link, receive ?
          "packets-received-retransmitted" : "packets-retransmitted"));
  append_count (json, "dropped", count (link, receive ?
          "packets-received-dropped" : "packets-sent-dropped"));
  append_real (json, "rtt_ms", real (link, "rtt-ms"));
  append_real (json, "rate_mbps", real (link, receive ? "receive-rate-mbps" :
          "send-rate-mbps"));
  append_count (json, "latency_ms", count (link, "negotiated-latency-ms"));
  pm_json_close (json, '}');
  g_string_append_c (json, ',');
}

static void
append_element (GString * json, PmElementRef * ref, PmTransportKind kind)
{
  GstStructure *stats = stats_of (ref->element);

  if (stats == NULL)
    return;
  g_string_append_printf (json, "{\"element\":%" G_GUINT64_FORMAT ",",
      ref->id);
  pm_json_append_member_string (json, "path", ref->path);
  if (kind == PM_TRANSPORT_RTP) {
    pm_json_append_member_string (json, "kind", "rtp");
    append_count (json, "pushed", count (stats, "num-pushed"));
    append_count (json, "lost", count (stats, "num-lost"));
    append_count (json, "late", count (stats, "num-late"));
    append_count (json, "duplicates", count (stats, "num-duplicates"));
    append_count (json, "jitter", count (stats, "avg-jitter"));
    append_count (json, "rtx_requests", count (stats, "rtx-count"));
    append_count (json, "rtx_success", count (stats, "rtx-success-count"));
    append_count (json, "rtx_rtt", count (stats, "rtx-rtt"));
  } else {
    gpointer data[] = { json, GINT_TO_POINTER (kind ==
          PM_TRANSPORT_SRT_RECEIVE) };

    pm_json_append_member_string (json, "kind", kind ==
        PM_TRANSPORT_SRT_RECEIVE ? "srt-receive" : "srt-send");
    g_string_append (json, "\"links\":[");
    each_link (stats, append_link, data);
    pm_json_close (json, ']');
    g_string_append_c (json, ',');
  }
  pm_json_close (json, '}');
  g_string_append_c (json, ',');
  gst_structure_free (stats);
}

static gboolean
transport_filter (GstElement * element, gboolean top_level)
{
  return pm_transport_kind (element) != PM_TRANSPORT_NONE;
}

static gint
compare_refs (gconstpointer a, gconstpointer b)
{
  const PmElementRef *ra = *(PmElementRef * const *) a;
  const PmElementRef *rb = *(PmElementRef * const *) b;

  return (ra->id > rb->id) - (ra->id < rb->id);
}

void
pm_transport_append_json (GString * json, PmModel * model)
{
  GPtrArray *found = pm_model_find_elements (model, transport_filter);
  guint i;

  g_ptr_array_sort (found, compare_refs);
  g_string_append (json, "\"transport\":[");
  for (i = 0; i < found->len; i++) {
    PmElementRef *ref = g_ptr_array_index (found, i);

    append_element (json, ref, pm_transport_kind (ref->element));
  }
  pm_json_close (json, ']');
  g_string_append_c (json, ',');
  g_ptr_array_unref (found);
}
