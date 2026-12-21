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

/* WebRTC: webrtcbin answers "get-stats" on its own thread. Each read asks
 * again and uses the last answer (at most one update old): waiting could
 * hold the server. The answer is kept in a box shared with the request,
 * so one that comes after the element is gone touches nothing freed. */
typedef struct
{
  GMutex lock;
  GstStructure *last;
  gboolean pending;
} WebRtcAsk;

static void
ask_clear (gpointer data)
{
  WebRtcAsk *a = data;

  g_clear_pointer (&a->last, gst_structure_free);
  g_mutex_clear (&a->lock);
}

static void
ask_unref (gpointer data)
{
  g_atomic_rc_box_release_full (data, ask_clear);
}

static void
stats_came (GstPromise * promise, gpointer data)
{
  WebRtcAsk *a = data;
  const GstStructure *reply =
      gst_promise_wait (promise) == GST_PROMISE_RESULT_REPLIED ?
      gst_promise_get_reply (promise) : NULL;

  g_mutex_lock (&a->lock);
  if (reply) {
    g_clear_pointer (&a->last, gst_structure_free);
    a->last = gst_structure_copy (reply);
  }
  a->pending = FALSE;
  g_mutex_unlock (&a->lock);
  gst_promise_unref (promise);
}

/* The last answer (a copy), or NULL; asks for the next. */
static GstStructure *
webrtc_ask (GstElement * element)
{
  static GMutex create;
  static GQuark quark;
  WebRtcAsk *a;
  GstStructure *last;
  gboolean ask;

  g_mutex_lock (&create);
  if (quark == 0)
    quark = g_quark_from_static_string ("pm-webrtc-ask");
  a = g_object_get_qdata (G_OBJECT (element), quark);
  if (a == NULL) {
    a = g_atomic_rc_box_new0 (WebRtcAsk);
    g_mutex_init (&a->lock);
    g_object_set_qdata_full (G_OBJECT (element), quark, a, ask_unref);
  }
  g_mutex_lock (&a->lock);
  g_mutex_unlock (&create);
  last = a->last ? gst_structure_copy (a->last) : NULL;
  ask = !a->pending;
  a->pending = TRUE;
  g_mutex_unlock (&a->lock);
  if (ask)
    g_signal_emit_by_name (element, "get-stats", NULL,
        gst_promise_new_with_change_func (stats_came,
            g_atomic_rc_box_acquire (a), ask_unref));
  return last;
}

/* An enum as its nick ("connected"), "" if not one. */
static void
nick_to (gchar * out, gsize size, const GValue * v)
{
  GEnumValue *e = NULL;

  out[0] = 0;
  if (v && G_VALUE_HOLDS_ENUM (v)) {
    GEnumClass *c = g_type_class_ref (G_VALUE_TYPE (v));

    e = g_enum_get_value (c, g_value_get_enum (v));
    if (e)
      g_strlcpy (out, e->value_nick, size);
    g_type_class_unref (c);
  }
}

static void
property_nick (GstElement * element, const gchar * name, gchar * out,
    gsize size)
{
  GParamSpec *spec = g_object_class_find_property (G_OBJECT_GET_CLASS
      (element), name);
  GValue v = G_VALUE_INIT;

  out[0] = 0;
  if (spec == NULL)
    return;
  g_value_init (&v, spec->value_type);
  g_object_get_property (G_OBJECT (element), name, &v);
  nick_to (out, size, &v);
  g_value_unset (&v);
}

static gboolean
index_entry (GQuark field, const GValue * v, gpointer data)
{
  if (GST_VALUE_HOLDS_STRUCTURE (v)) {
    const GstStructure *s = gst_value_get_structure (v);
    const gchar *id = gst_structure_get_string (s, "id");

    if (id)
      g_hash_table_insert (data, (gpointer) id, (gpointer) s);
  }
  return TRUE;
}

/* "outbound-rtp": webrtcbin gives an enum (GstWebRTCStatsType); text works
 * too (the tests). */
static const gchar *
entry_type (const GstStructure * s, gchar * out, gsize size)
{
  const GValue *v = gst_structure_get_value (s, "type");

  if (v && G_VALUE_HOLDS_STRING (v))
    g_strlcpy (out, g_value_get_string (v), size);
  else
    nick_to (out, size, v);
  return out;
}

/* A nested structure's count ("gst-rtpsource-stats" bitrate). */
static gint64
nested_count (const GstStructure * s, const gchar * name, const gchar * key)
{
  const GValue *v = gst_structure_get_value (s, name);

  return v && GST_VALUE_HOLDS_STRUCTURE (v) ?
      count (gst_value_get_structure (v), key) : -1;
}

/* "video/VP8" as "VP8". */
static void
codec_of (GHashTable * by_id, const GstStructure * s, gchar * out, gsize size)
{
  const GstStructure *c = g_hash_table_lookup (by_id,
      gst_structure_get_string (s, "codec-id") ?
      gst_structure_get_string (s, "codec-id") : "");
  const gchar *mime = c ? gst_structure_get_string (c, "mime-type") : NULL;

  g_strlcpy (out, mime ? (strchr (mime, '/') ? strchr (mime, '/') + 1 : mime)
      : "", size);
}

/* The domain's values from a "get-stats" answer and the element's states
 * (for the tests too). */
PmWebRtcStats *
pm_webrtc_stats_from (const GstStructure * stats, const gchar * connection,
    const gchar * ice)
{
  GHashTable *by_id = g_hash_table_new (g_str_hash, g_str_equal);
  GHashTableIter iter;
  gpointer value;
  GArray *streams = g_array_new (FALSE, TRUE, sizeof (PmWebRtcStream));
  PmWebRtcStats *w;
  gchar type[32];

  /* A sent stream's report from the far end, by the stream's id: the
   * report names its stream ("local-id"); the stream does not always name
   * its report. */
  GHashTable *reports = g_hash_table_new (g_str_hash, g_str_equal);

  gst_structure_foreach (stats, index_entry, by_id);
  g_hash_table_iter_init (&iter, by_id);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    const gchar *local = gst_structure_get_string (value, "local-id");

    if (local && g_str_equal (entry_type (value, type, sizeof (type)),
            "remote-inbound-rtp"))
      g_hash_table_insert (reports, (gpointer) local, value);
  }
  w = g_malloc0 (sizeof (PmWebRtcStats));
  g_strlcpy (w->connection, connection ? connection : "",
      sizeof (w->connection));
  g_strlcpy (w->ice, ice ? ice : "", sizeof (w->ice));
  w->rtt_ms = -1;

  g_hash_table_iter_init (&iter, by_id);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    const GstStructure *s = value;
    PmWebRtcStream t = { 0, };
    gboolean send;

    entry_type (s, type, sizeof (type));
    if (g_str_equal (type, "transport")) {
      const GstStructure *pair = g_hash_table_lookup (by_id,
          gst_structure_get_string (s, "selected-candidate-pair-id") ?
          gst_structure_get_string (s, "selected-candidate-pair-id") : "");
      const GstStructure *local = pair ? g_hash_table_lookup (by_id,
          gst_structure_get_string (pair, "local-candidate-id") ?
          gst_structure_get_string (pair, "local-candidate-id") : "") : NULL;
      const GstStructure *remote = pair ? g_hash_table_lookup (by_id,
          gst_structure_get_string (pair, "remote-candidate-id") ?
          gst_structure_get_string (pair, "remote-candidate-id") : "") : NULL;

      nick_to (w->dtls, sizeof (w->dtls), gst_structure_get_value (s,
              "dtls-state"));
      if (local) {
        g_strlcpy (w->local, gst_structure_get_string (local,
                "candidate-type") ? gst_structure_get_string (local,
                "candidate-type") : "", sizeof (w->local));
        g_strlcpy (w->protocol, gst_structure_get_string (local,
                "protocol") ? gst_structure_get_string (local, "protocol") :
            "", sizeof (w->protocol));
      }
      if (remote)
        g_strlcpy (w->remote, gst_structure_get_string (remote,
                "candidate-type") ? gst_structure_get_string (remote,
                "candidate-type") : "", sizeof (w->remote));
      continue;
    }
    send = g_str_equal (type, "outbound-rtp");
    if (!send && !g_str_equal (type, "inbound-rtp"))
      continue;
    t.send = send;
    g_strlcpy (t.media, gst_structure_get_string (s, "kind") ?
        gst_structure_get_string (s, "kind") : "", sizeof (t.media));
    codec_of (by_id, s, t.codec, sizeof (t.codec));
    t.packets = count (s, send ? "packets-sent" : "packets-received");
    t.bytes = count (s, send ? "bytes-sent" : "bytes-received");
    t.nack = count (s, "nack-count");
    t.pli = count (s, "pli-count");
    t.fir = count (s, "fir-count");
    t.bitrate = nested_count (s, "gst-rtpsource-stats", "bitrate");
    t.fraction_lost = -1;
    t.rtt_ms = -1;
    if (send) {
      const GstStructure *r = g_hash_table_lookup (reports,
          gst_structure_get_string (s, "id") ?
          gst_structure_get_string (s, "id") : "");

      t.lost = r ? count (r, "packets-lost") : -1;
      t.fraction_lost = r ? real (r, "fraction-lost") : -1;
      t.jitter_ms = r && real (r, "jitter") >= 0 ? real (r, "jitter") * 1000 :
          -1;
      t.rtt_ms = r && real (r, "round-trip-time") >= 0 ?
          real (r, "round-trip-time") * 1000 : -1;
      t.discarded = t.duplicated = -1;
      if (t.rtt_ms > w->rtt_ms)
        w->rtt_ms = t.rtt_ms;
    } else {
      t.lost = count (s, "packets-lost");
      t.jitter_ms = real (s, "jitter") >= 0 ? real (s, "jitter") * 1000 : -1;
      t.discarded = count (s, "packets-discarded");
      t.duplicated = count (s, "packets-duplicated");
    }
    g_array_append_val (streams, t);
  }
  g_hash_table_unref (reports);
  g_hash_table_unref (by_id);
  w = g_realloc (w, sizeof (PmWebRtcStats) + streams->len *
      sizeof (PmWebRtcStream));
  w->n_streams = streams->len;
  if (streams->len > 0)
    memcpy (w->streams, streams->data, streams->len *
        sizeof (PmWebRtcStream));
  g_array_unref (streams);
  return w;
}

static gboolean
webrtc_matches (GstElement * element)
{
  return is_type (element, "GstWebRTCBin");
}

static gpointer
webrtc_read (GstElement * element)
{
  GstStructure *stats = webrtc_ask (element);
  gchar connection[16], ice[16];
  PmWebRtcStats *w;

  property_nick (element, "connection-state", connection,
      sizeof (connection));
  property_nick (element, "ice-connection-state", ice, sizeof (ice));
  if (stats == NULL) {
    w = g_malloc0 (sizeof (PmWebRtcStats));
    g_strlcpy (w->connection, connection, sizeof (w->connection));
    g_strlcpy (w->ice, ice, sizeof (w->ice));
    w->rtt_ms = -1;
    return w;
  }
  w = pm_webrtc_stats_from (stats, connection, ice);
  gst_structure_free (stats);
  return w;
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
pm_webrtc_provider (void)
{
  static const PmElementProvider provider = {
    .size = sizeof (PmElementProvider),
    .name = "webrtc",
    .version = PM_VERSION (1, 0, 0),
    .domain = "webrtc",
    .matches = webrtc_matches,
    .read = webrtc_read,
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
  if (p != NULL && g_strcmp0 (p->domain, "webrtc") == 0)
    return PM_TRANSPORT_WEBRTC;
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
  t->send_loss = -1;
  if (p == NULL || !(values = p->read (element)))
    return FALSE;
  if (g_strcmp0 (p->domain, "webrtc") == 0) {
    const PmWebRtcStats *w = values;

    t->ice_failed = g_str_equal (w->ice, "failed");
    t->failed = t->ice_failed || g_str_equal (w->connection, "failed");
    t->disconnected = g_str_equal (w->connection, "disconnected") ||
        g_str_equal (w->ice, "disconnected");
    for (i = 0; i < w->n_streams; i++) {
      const PmWebRtcStream *s = &w->streams[i];

      if (s->send && s->fraction_lost > t->send_loss)
        t->send_loss = s->fraction_lost;
      t->keyframes += MAX (s->pli, 0) + MAX (s->fir, 0);
    }
  } else if (g_strcmp0 (p->domain, "rtp") == 0) {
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

/* Running, and not being stopped: a stopped element has no connection to
 * report, and one on its way to NULL may soon be freed (an SRT element's
 * stats read then crashed once, under ThreadSanitizer). */
static gboolean
running (GstElement * element)
{
  gboolean yes;

  GST_OBJECT_LOCK (element);
  yes = GST_STATE (element) >= GST_STATE_PAUSED &&
      GST_STATE_TARGET (element) >= GST_STATE_PAUSED;
  GST_OBJECT_UNLOCK (element);
  return yes;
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
    gpointer values = p && running (ref->element) ?
        p->read (ref->element) : NULL;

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
