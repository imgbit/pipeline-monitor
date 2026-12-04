/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmtransport.h"
#include "pmjson.h"
#include "pmdomain.h"
#include "pmaddons.h"

#include <string.h>

static gboolean
is_type (GstElement * element, const gchar * name)
{
  GType type = g_type_from_name (name);

  return type != 0 && g_type_is_a (G_OBJECT_TYPE (element), type);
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

/* Providers of the "srt" and "rtp" domains. */

static void
srt_link (const GstStructure * link, gpointer data)
{
  gpointer *d = data;
  GArray *links = d[0];
  gboolean receive = GPOINTER_TO_INT (d[1]);
  PmSrtLink l;

  l.packets = count (link, receive ? "packets-received" : "packets-sent");
  l.lost = count (link, receive ? "packets-received-lost" :
      "packets-sent-lost");
  l.retransmitted = count (link, receive ? "packets-received-retransmitted" :
      "packets-retransmitted");
  l.dropped = count (link, receive ? "packets-received-dropped" :
      "packets-sent-dropped");
  l.rtt_ms = real (link, "rtt-ms");
  l.rate_mbps = real (link, receive ? "receive-rate-mbps" :
      "send-rate-mbps");
  l.latency_ms = count (link, "negotiated-latency-ms");
  g_array_append_val (links, l);
}

PmSrtStats *
pm_srt_stats_from (const GstStructure * stats, gboolean receive)
{
  GArray *links = g_array_new (FALSE, FALSE, sizeof (PmSrtLink));
  gpointer data[] = { links, GINT_TO_POINTER (receive) };
  PmSrtStats *s;

  each_link (stats, srt_link, data);
  s = g_malloc (sizeof (PmSrtStats) + sizeof (PmSrtLink) * links->len);
  s->receive = receive;
  s->n_links = links->len;
  if (links->len > 0)
    memcpy (s->links, links->data, sizeof (PmSrtLink) * links->len);
  g_array_free (links, TRUE);
  return s;
}

PmRtpStats *
pm_rtp_stats_from (const GstStructure * stats)
{
  PmRtpStats *r = g_new (PmRtpStats, 1);

  r->pushed = count (stats, "num-pushed");
  r->lost = count (stats, "num-lost");
  r->late = count (stats, "num-late");
  r->duplicates = count (stats, "num-duplicates");
  r->jitter = count (stats, "avg-jitter");
  r->rtx_requests = count (stats, "rtx-count");
  r->rtx_success = count (stats, "rtx-success-count");
  r->rtx_rtt = count (stats, "rtx-rtt");
  return r;
}

static gboolean
srt_matches (GstElement * element)
{
  return is_type (element, "GstSRTSrc") || is_type (element, "GstSRTSink");
}

static gpointer
srt_read (GstElement * element)
{
  GstStructure *stats = stats_of (element);
  PmSrtStats *s;

  if (stats == NULL)
    return NULL;
  s = pm_srt_stats_from (stats, is_type (element, "GstSRTSrc"));
  gst_structure_free (stats);
  return s;
}

static gboolean
rtp_matches (GstElement * element)
{
  return is_type (element, "GstRtpJitterBuffer");
}

static gpointer
rtp_read (GstElement * element)
{
  GstStructure *stats = stats_of (element);
  PmRtpStats *r;

  if (stats == NULL)
    return NULL;
  r = pm_rtp_stats_from (stats);
  gst_structure_free (stats);
  return r;
}

/* Reached by functions, not globals: the tests load the plugin and also
 * build this file in, and a global would be defined twice. */
const PmElementProvider *
pm_srt_provider (void)
{
  static const PmElementProvider provider = {
    .size = sizeof (PmElementProvider),
    .name = "srt",
    .version = PM_VERSION (1, 0, 0),
    .domain = "srt",
    .matches = srt_matches,
    .read = srt_read,
  };

  return &provider;
}

const PmElementProvider *
pm_rtp_provider (void)
{
  static const PmElementProvider provider = {
    .size = sizeof (PmElementProvider),
    .name = "rtp",
    .version = PM_VERSION (1, 0, 0),
    .domain = "rtp",
    .matches = rtp_matches,
    .read = rtp_read,
  };

  return &provider;
}

/* The provider for element (modules' first), or NULL. */
static const PmElementProvider *
provider_for (GstElement * element)
{
  const PmElementProvider *p;
  guint i;

  for (i = 0; (p = pm_addons_element_provider (i)) != NULL; i++)
    if (p->matches (element))
      return p;
  return NULL;
}

PmTransportKind
pm_transport_kind (GstElement * element)
{
  const PmElementProvider *p = provider_for (element);

  if (p != NULL && g_strcmp0 (p->domain, "srt") == 0)
    return is_type (element, "GstSRTSrc") ? PM_TRANSPORT_SRT_RECEIVE :
        PM_TRANSPORT_SRT_SEND;
  return p != NULL && g_strcmp0 (p->domain, "rtp") == 0 ? PM_TRANSPORT_RTP :
      PM_TRANSPORT_NONE;
}

/* What the problems need, from the domains' values. */
gboolean
pm_transport_totals (GstElement * element, PmTransportTotals * t)
{
  const PmElementProvider *p = provider_for (element);
  gpointer values;
  guint i;

  memset (t, 0, sizeof (*t));
  t->kind = pm_transport_kind (element);
  t->latency_ms = -1;
  if (p == NULL || !(values = p->read (element)))
    return FALSE;
  if (g_strcmp0 (p->domain, "rtp") == 0) {
    const PmRtpStats *r = values;

    t->lost = MAX (r->lost, 0);
    t->late = MAX (r->late, 0);
  } else {
    const PmSrtStats *s = values;

    for (i = 0; i < s->n_links; i++) {
      if (s->links[i].dropped > 0)
        t->dropped += s->links[i].dropped;
      if (s->links[i].latency_ms >= 0)
        t->latency_ms = s->links[i].latency_ms;
    }
  }
  pm_element_domain (p->domain)->free (values);
  return TRUE;
}

static gboolean
transport_filter (GstElement * element, gboolean top_level)
{
  return provider_for (element) != NULL;
}

static gint
compare_refs (gconstpointer a, gconstpointer b)
{
  const PmElementRef *ra = *(PmElementRef * const *) a;
  const PmElementRef *rb = *(PmElementRef * const *) b;

  return (ra->id > rb->id) - (ra->id < rb->id);
}

/* "transport":[{"element","path", then the domain's members}], for every
 * element a provider reads. */
void
pm_transport_append_json (GString * json, PmModel * model)
{
  GPtrArray *found = pm_model_find_elements (model, transport_filter);
  guint i;

  g_ptr_array_sort (found, compare_refs);
  g_string_append (json, "\"transport\":[");
  for (i = 0; i < found->len; i++) {
    PmElementRef *ref = g_ptr_array_index (found, i);
    const PmElementProvider *p = provider_for (ref->element);
    gpointer values = p ? p->read (ref->element) : NULL;

    if (values == NULL)
      continue;
    g_string_append_printf (json, "{\"element\":%" G_GUINT64_FORMAT ",",
        ref->id);
    pm_json_append_member_string (json, "path", ref->path);
    pm_element_domain (p->domain)->write (json, values);
    pm_element_domain (p->domain)->free (values);
    pm_json_close (json, '}');
    g_string_append_c (json, ',');
  }
  pm_json_close (json, ']');
  g_string_append_c (json, ',');
  g_ptr_array_unref (found);
}
