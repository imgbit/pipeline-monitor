/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmpadlog.h"
#include "pmjson.h"

#include <string.h>

/* How far back a QoS repeat is looked for (others: only the last entry). */
#define REPEAT_WINDOW 8

typedef struct
{
  guint64 id, seq;
  gint64 first, last;
  GstClockTime running;
  guint64 count;
  gboolean upstream, query, sticky;
  /* Queries: -1 waiting for the answer (not shown yet), 0 refused, 1
   * answered. Events: 1. */
  gint ok;
  gpointer pending;
  const gchar *type;
  /* A JSON object with the values that matter for this type, or NULL; and
   * the whole of it as text. */
  gchar *info;
  gchar *text;
} PmPadLogEntry;

/* Set on pipeline-monitor's own threads: what they ask is not shown. */
static GPrivate own_thread;

void
pm_pad_log_ignore_this_thread (void)
{
  g_private_set (&own_thread, GINT_TO_POINTER (1));
}

struct _PmPadLog
{
  GMutex lock;
  GQueue entries;
  guint64 next_id, seq;
};

static void
entry_free (PmPadLogEntry * e)
{
  g_free (e->info);
  g_free (e->text);
  g_free (e);
}

PmPadLog *
pm_pad_log_new (void)
{
  PmPadLog *log = g_new0 (PmPadLog, 1);

  g_mutex_init (&log->lock);
  g_queue_init (&log->entries);
  return log;
}

void
pm_pad_log_free (PmPadLog * log)
{
  g_queue_clear_full (&log->entries, (GDestroyNotify) entry_free);
  g_mutex_clear (&log->lock);
  g_free (log);
}

/* At most PM_PAD_LOG_TEXT_MAX bytes, cut at a whole character. */
static gchar *
cut (gchar * text)
{
  gsize len;
  const gchar *end;
  gchar *out;

  if (text == NULL || (len = strlen (text)) <= PM_PAD_LOG_TEXT_MAX)
    return text;
  end = g_utf8_find_prev_char (text, text + PM_PAD_LOG_TEXT_MAX);
  out = g_strdup_printf ("%.*s… (cut: %" G_GSIZE_FORMAT " bytes in all)",
      (gint) (end ? end - text : PM_PAD_LOG_TEXT_MAX), text, len);
  g_free (text);
  return out;
}

static void
append_time (GString * json, const gchar * key, guint64 value)
{
  pm_json_append_value (json, key, GST_CLOCK_TIME_IS_VALID (value) ? value
      : G_MAXUINT64);
}

static void
append_caps (GString * json, const gchar * key, GstCaps * caps)
{
  gchar *text = caps ? cut (gst_caps_to_string (caps)) : NULL;

  pm_json_append_member_string (json, key, text);
  g_free (text);
}

static const gchar *
format_name (GstFormat format)
{
  return gst_format_get_name (format) ? gst_format_get_name (format) :
      "undefined";
}

static void
append_flag_names (GString * json, const gchar * key, GType type,
    guint flags)
{
  GFlagsClass *klass = g_type_class_ref (type);
  guint i;

  g_string_append_printf (json, "\"%s\":[", key);
  for (i = 0; i < klass->n_values; i++) {
    GFlagsValue *v = &klass->values[i];

    if (v->value != 0 && (flags & v->value) == v->value) {
      if (json->str[json->len - 1] != '[')
        g_string_append_c (json, ',');
      pm_json_append_string (json, v->value_nick);
    }
  }
  g_string_append (json, "],");
  g_type_class_unref (klass);
}

/* The values worth a summary, as a JSON object; *text the whole event. */
static gchar *
event_info (GstEvent * event, gchar ** text)
{
  GString *json = g_string_new ("{");
  const GstStructure *s = gst_event_get_structure (event);

  *text = s ? gst_structure_to_string (s) : NULL;
  switch (GST_EVENT_TYPE (event)) {
    case GST_EVENT_CAPS:{
      GstCaps *caps;

      gst_event_parse_caps (event, &caps);
      append_caps (json, "caps", caps);
      g_free (*text);
      *text = gst_caps_to_string (caps);
      break;
    }
    case GST_EVENT_SEGMENT:{
      const GstSegment *seg;

      gst_event_parse_segment (event, &seg);
      pm_json_append_member_string (json, "format", format_name
          (seg->format));
      g_string_append_printf (json, "\"rate\":%g,\"applied_rate\":%g,",
          seg->rate, seg->applied_rate);
      append_time (json, "start", seg->start);
      append_time (json, "stop", seg->stop);
      append_time (json, "base", seg->base);
      append_time (json, "position", seg->position);
      break;
    }
    case GST_EVENT_SEEK:{
      gdouble rate;
      GstFormat format;
      GstSeekFlags flags;
      GstSeekType start_type, stop_type;
      gint64 start, stop;

      gst_event_parse_seek (event, &rate, &format, &flags, &start_type,
          &start, &stop_type, &stop);
      g_string_append_printf (json, "\"rate\":%g,", rate);
      pm_json_append_member_string (json, "format", format_name (format));
      append_flag_names (json, "flags", GST_TYPE_SEEK_FLAGS, flags);
      append_time (json, "start", start_type == GST_SEEK_TYPE_NONE ?
          GST_CLOCK_TIME_NONE : (guint64) start);
      append_time (json, "stop", stop_type == GST_SEEK_TYPE_NONE ?
          GST_CLOCK_TIME_NONE : (guint64) stop);
      break;
    }
    case GST_EVENT_QOS:{
      GstQOSType type;
      gdouble proportion;
      GstClockTimeDiff diff;
      GstClockTime timestamp;

      gst_event_parse_qos (event, &type, &proportion, &diff, &timestamp);
      pm_json_append_member_string (json, "type", type == GST_QOS_TYPE_OVERFLOW
          ? "overflow" : type == GST_QOS_TYPE_UNDERFLOW ? "underflow" :
          "throttle");
      g_string_append_printf (json, "\"proportion\":%g,\"diff\":%"
          G_GINT64_FORMAT ",", proportion, (gint64) diff);
      append_time (json, "timestamp", timestamp);
      break;
    }
    case GST_EVENT_FLUSH_STOP:{
      gboolean reset;

      gst_event_parse_flush_stop (event, &reset);
      g_string_append_printf (json, "\"reset_time\":%s,", reset ? "true" :
          "false");
      break;
    }
    case GST_EVENT_STREAM_START:{
      const gchar *id;
      guint group;

      gst_event_parse_stream_start (event, &id);
      pm_json_append_member_string (json, "stream_id", id);
      if (gst_event_parse_group_id (event, &group))
        g_string_append_printf (json, "\"group\":%u,", group);
      break;
    }
    case GST_EVENT_TAG:{
      GstTagList *tags;

      gst_event_parse_tag (event, &tags);
      g_free (*text);
      *text = gst_tag_list_to_string (tags);
      g_string_append_printf (json, "\"tags\":%d,", gst_tag_list_n_tags
          (tags));
      pm_json_append_member_string (json, "scope",
          gst_tag_list_get_scope (tags) == GST_TAG_SCOPE_GLOBAL ? "global" :
          "stream");
      break;
    }
    case GST_EVENT_GAP:{
      GstClockTime timestamp, duration;

      gst_event_parse_gap (event, &timestamp, &duration);
      append_time (json, "timestamp", timestamp);
      append_time (json, "duration", duration);
      break;
    }
    case GST_EVENT_LATENCY:{
      GstClockTime latency;

      gst_event_parse_latency (event, &latency);
      append_time (json, "latency", latency);
      break;
    }
    default:
      break;
  }
  *text = cut (*text);
  pm_json_close (json, '}');
  if (json->len == 2) {
    g_string_free (json, TRUE);
    return NULL;
  }
  return g_string_free (json, FALSE);
}

/* The values worth a summary of a query, with its answer when answered;
 * *ok becomes 0 for an accept-caps answered "no". */
static gchar *
query_info (GstQuery * query, gboolean answered, gint * ok, gchar ** text)
{
  GString *json = g_string_new ("{");
  const GstStructure *s = gst_query_get_structure (query);

  *text = s ? cut (gst_structure_to_string (s)) : NULL;
  switch (GST_QUERY_TYPE (query)) {
    case GST_QUERY_CAPS:{
      GstCaps *filter, *caps = NULL;

      gst_query_parse_caps (query, &filter);
      append_caps (json, "filter", filter);
      if (answered)
        gst_query_parse_caps_result (query, &caps);
      append_caps (json, "caps", caps);
      if (caps != NULL) {
        g_free (*text);
        *text = cut (gst_caps_to_string (caps));
      }
      break;
    }
    case GST_QUERY_ACCEPT_CAPS:{
      GstCaps *caps;
      gboolean result = FALSE;

      gst_query_parse_accept_caps (query, &caps);
      append_caps (json, "caps", caps);
      g_free (*text);
      *text = cut (gst_caps_to_string (caps));
      if (answered) {
        gst_query_parse_accept_caps_result (query, &result);
        g_string_append_printf (json, "\"result\":%s,", result ? "true" :
            "false");
        if (!result)
          *ok = 0;
      }
      break;
    }
    case GST_QUERY_ALLOCATION:{
      GstCaps *caps;
      gboolean need_pool;
      guint i, n;

      gst_query_parse_allocation (query, &caps, &need_pool);
      append_caps (json, "caps", caps);
      g_string_append_printf (json, "\"need_pool\":%s,", need_pool ? "true" :
          "false");
      if (!answered)
        break;
      g_string_append (json, "\"pools\":[");
      n = gst_query_get_n_allocation_pools (query);
      for (i = 0; i < n; i++) {
        GstBufferPool *pool;
        guint size, min, max;

        gst_query_parse_nth_allocation_pool (query, i, &pool, &size, &min,
            &max);
        g_string_append_printf (json, "%s{\"size\":%u,\"min\":%u,\"max\":%u,"
            "\"pool\":", i ? "," : "", size, min, max);
        pm_json_append_string (json, pool ? G_OBJECT_TYPE_NAME (pool) : NULL);
        g_string_append_c (json, '}');
        gst_clear_object (&pool);
      }
      g_string_append (json, "],\"metas\":[");
      n = gst_query_get_n_allocation_metas (query);
      for (i = 0; i < n; i++) {
        if (i > 0)
          g_string_append_c (json, ',');
        pm_json_append_string (json, g_type_name
            (gst_query_parse_nth_allocation_meta (query, i, NULL)));
      }
      g_string_append (json, "],");
      break;
    }
    case GST_QUERY_LATENCY:{
      gboolean live;
      GstClockTime min, max;

      if (!answered)
        break;
      gst_query_parse_latency (query, &live, &min, &max);
      g_string_append_printf (json, "\"live\":%s,", live ? "true" : "false");
      append_time (json, "min", min);
      append_time (json, "max", max);
      break;
    }
    case GST_QUERY_POSITION:
    case GST_QUERY_DURATION:{
      GstFormat format;
      gint64 value = -1;

      if (GST_QUERY_TYPE (query) == GST_QUERY_POSITION)
        gst_query_parse_position (query, &format, &value);
      else
        gst_query_parse_duration (query, &format, &value);
      pm_json_append_member_string (json, "format", format_name (format));
      if (answered)
        append_time (json, "value", value < 0 ? GST_CLOCK_TIME_NONE :
            (guint64) value);
      break;
    }
    case GST_QUERY_SEEKING:{
      GstFormat format;
      gboolean seekable;
      gint64 start, end;

      gst_query_parse_seeking (query, &format, &seekable, &start, &end);
      pm_json_append_member_string (json, "format", format_name (format));
      if (answered)
        g_string_append_printf (json, "\"seekable\":%s,", seekable ? "true" :
            "false");
      break;
    }
    case GST_QUERY_BUFFERING:{
      gboolean busy;
      gint percent;

      if (!answered)
        break;
      gst_query_parse_buffering_percent (query, &busy, &percent);
      g_string_append_printf (json, "\"busy\":%s,\"percent\":%d,", busy ?
          "true" : "false", percent);
      break;
    }
    default:
      break;
  }
  pm_json_close (json, '}');
  if (json->len == 2) {
    g_string_free (json, TRUE);
    return NULL;
  }
  return g_string_free (json, FALSE);
}

/* QoS and latency repeat with new values: one line, the latest values. */
static gboolean
repeats_by_type (const gchar * type)
{
  return g_strcmp0 (type, "qos") == 0 || g_strcmp0 (type, "latency") == 0;
}

/* An earlier entry e repeats: it counts up and takes e's values. Only the
 * last one, but QoS comes between other entries all the time: up to
 * REPEAT_WINDOW back. */
static gboolean
fold (PmPadLog * log, PmPadLogEntry * e)
{
  GList *l = g_queue_peek_tail_link (&log->entries);
  guint i, window = g_strcmp0 (e->type, "qos") == 0 ? REPEAT_WINDOW : 1;

  for (i = 0; l != NULL && i < window; l = l->prev) {
    PmPadLogEntry *old = l->data;

    /* Waiting queries are not shown: they do not count. */
    if (old == e || old->ok < 0)
      continue;
    i++;

    if (old->sticky || old->type != e->type ||
        old->query != e->query || old->upstream != e->upstream ||
        old->ok != e->ok)
      continue;
    if (!repeats_by_type (e->type) && g_strcmp0 (old->text, e->text) != 0)
      continue;
    old->count++;
    old->last = e->last;
    old->running = e->running;
    if (repeats_by_type (e->type)) {
      g_free (old->info);
      old->info = g_steal_pointer (&e->info);
      g_free (old->text);
      old->text = g_steal_pointer (&e->text);
    }
    old->seq = ++log->seq;
    return TRUE;
  }
  return FALSE;
}

static void
add (PmPadLog * log, PmPadLogEntry * e)
{
  if (e->ok >= 0 && fold (log, e)) {
    entry_free (e);
    return;
  }
  e->id = ++log->next_id;
  e->seq = ++log->seq;
  g_queue_push_tail (&log->entries, e);
  while (g_queue_get_length (&log->entries) > PM_PAD_LOG_MAX)
    entry_free (g_queue_pop_head (&log->entries));
}

static PmPadLogEntry *
entry_new (const gchar * type, gboolean upstream, gboolean query,
    GstClockTime running)
{
  PmPadLogEntry *e = g_new0 (PmPadLogEntry, 1);

  e->type = type;
  e->upstream = upstream;
  e->query = query;
  e->first = e->last = g_get_real_time ();
  e->running = running;
  e->count = 1;
  e->ok = 1;
  return e;
}

void
pm_pad_log_event (PmPadLog * log, GstEvent * event, gboolean upstream,
    gboolean sticky, GstClockTime running)
{
  PmPadLogEntry *e;

  if (!sticky && g_private_get (&own_thread))
    return;
  e = entry_new (gst_event_type_get_name (GST_EVENT_TYPE (event)), upstream,
      FALSE, running);
  e->sticky = sticky;
  e->info = event_info (event, &e->text);
  g_mutex_lock (&log->lock);
  add (log, e);
  g_mutex_unlock (&log->lock);
}

static void
refuse (PmPadLog * log, PmPadLogEntry * e)
{
  e->ok = 0;
  e->pending = NULL;
  /* Shown now: as a new entry, or counting up an earlier refusal. */
  if (fold (log, e)) {
    g_queue_remove (&log->entries, e);
    entry_free (e);
  } else {
    e->seq = ++log->seq;
  }
}

static PmPadLogEntry *
find_pending (PmPadLog * log, gpointer query)
{
  GList *l;

  for (l = g_queue_peek_tail_link (&log->entries); l != NULL; l = l->prev) {
    PmPadLogEntry *e = l->data;

    if (e->pending == query)
      return e;
  }
  return NULL;
}

void
pm_pad_log_query (PmPadLog * log, GstQuery * query, gboolean upstream,
    gboolean answered, GstClockTime running)
{
  PmPadLogEntry *e;

  if (g_private_get (&own_thread))
    return;
  g_mutex_lock (&log->lock);
  e = find_pending (log, query);
  if (!answered) {
    /* The same query again: the last time it got no answer. */
    if (e != NULL)
      refuse (log, e);
    e = entry_new (gst_query_type_get_name (GST_QUERY_TYPE (query)),
        upstream, TRUE, running);
    e->ok = -1;
    e->pending = query;
    e->info = query_info (query, FALSE, &e->ok, &e->text);
    add (log, e);
  } else if (e != NULL) {
    g_queue_remove (&log->entries, e);
    g_free (e->info);
    g_free (e->text);
    e->ok = 1;
    e->pending = NULL;
    e->last = g_get_real_time ();
    e->running = running;
    e->info = query_info (query, TRUE, &e->ok, &e->text);
    add (log, e);
  }
  g_mutex_unlock (&log->lock);
}

void
pm_pad_log_expire (PmPadLog * log, gint64 now)
{
  GList *l, *prev;

  g_mutex_lock (&log->lock);
  for (l = g_queue_peek_tail_link (&log->entries); l != NULL; l = prev) {
    PmPadLogEntry *e = l->data;

    prev = l->prev;
    if (e->ok < 0 && now - e->first >= PM_PAD_LOG_WAIT_US)
      refuse (log, e);
  }
  g_mutex_unlock (&log->lock);
}

guint64
pm_pad_log_json (PmPadLog * log, guint64 since, GString * json)
{
  GList *l;
  guint64 seq;

  g_mutex_lock (&log->lock);
  g_string_append_c (json, '[');
  for (l = g_queue_peek_head_link (&log->entries); l != NULL; l = l->next) {
    PmPadLogEntry *e = l->data;

    if (e->seq <= since || e->ok < 0)
      continue;
    if (json->str[json->len - 1] != '[')
      g_string_append_c (json, ',');
    g_string_append_printf (json, "{\"id\":%" G_GUINT64_FORMAT ","
        "\"what\":\"%s\",", e->id, e->query ? "query" : "event");
    pm_json_append_member_string (json, "type", e->type);
    g_string_append_printf (json, "\"dir\":\"%s\",", e->upstream ? "up" :
        "down");
    if (e->query)
      g_string_append_printf (json, "\"ok\":%s,", e->ok ? "true" : "false");
    if (e->sticky)
      g_string_append (json, "\"sticky\":true,");
    g_string_append_printf (json, "\"first\":%" G_GINT64_FORMAT ",\"last\":%"
        G_GINT64_FORMAT ",", e->first, e->last);
    append_time (json, "running", e->running);
    g_string_append_printf (json, "\"count\":%" G_GUINT64_FORMAT ",",
        e->count);
    if (e->info != NULL)
      g_string_append_printf (json, "\"info\":%s,", e->info);
    pm_json_append_member_string (json, "text", e->text);
    pm_json_close (json, '}');
  }
  g_string_append_c (json, ']');
  seq = log->seq;
  g_mutex_unlock (&log->lock);
  return seq;
}
