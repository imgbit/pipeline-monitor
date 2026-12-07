/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <string.h>
#include "pmdomain.h"
#include "pmjson.h"

#include <math.h>

/* Audio levels: "audio" messages. */

static void
levels_write_format (GString * json, gconstpointer data)
{
  const PmLevelsFormat *f = data;
  guint c;

  pm_json_append_member_string (json, "format", f->format);
  pm_json_append_value (json, "rate", f->rate);
  pm_json_append_value (json, "channels", f->channels);
  g_string_append_printf (json, "\"interleaved\":%s,", f->interleaved ?
      "true" : "false");
  g_string_append (json, "\"positions\":[");
  for (c = 0; c < f->channels; c++) {
    if (c > 0)
      g_string_append_c (json, ',');
    pm_json_append_string (json, f->positions[c]);
  }
  g_string_append (json, "],");
  pm_json_append_value (json, "shown", f->shown);
}

static void
append_db (GString * json, gdouble db)
{
  if (isfinite (db))
    g_string_append_printf (json, "%.2f", db);
  else
    g_string_append (json, "null");
}

static void
levels_write_values (GString * json, gconstpointer data, GstClockTime now)
{
  const PmLevels *t = data;
  guint c;

  if (t == NULL) {
    g_string_append (json, "\"levels\":null,");
    return;
  }
  /* One window per value; a recording may hold several. */
  g_string_append (json, "\"levels\":[");
  for (c = 0; c < t->shown; c++) {
    const PmAudioLevel *l = &t->levels[c];

    g_string_append (json, c ? ",{\"peak\":[" : "{\"peak\":[");
    append_db (json, l->peak_db);
    g_string_append (json, "],\"rms\":[");
    append_db (json, l->rms_db);
    g_string_append (json, "],");
    pm_json_append_value (json, "clipped", l->clipped);
    pm_json_append_value (json, "clipped_total", l->clipped_total);
    if (GST_CLOCK_TIME_IS_VALID (l->silent_since))
      g_string_append_printf (json, "\"silent_for\":%" G_GUINT64_FORMAT ","
          "\"digital_silence\":%s}", now - l->silent_since,
          l->digital_silence ? "true" : "false");
    else
      g_string_append (json, "\"silent_for\":null,"
          "\"digital_silence\":false}");
  }
  g_string_append (json, "],");
}

static void
levels_free_format (gpointer data)
{
  PmLevelsFormat *f = data;

  g_free (f->format);
  g_strfreev (f->positions);
  g_free (f);
}

/* Reached by a function, not a global: the tests load the plugin and also
 * build this file in, and a global would be defined twice. */
/* The loudest of the windows; clips added up; the newest totals and
 * silence. */
static gpointer
levels_fold (gpointer into, gconstpointer data)
{
  const PmLevels *v = data;
  PmLevels *t = into;
  guint c;

  if (t == NULL || t->shown != v->shown) {
    g_free (t);
    return g_memdup2 (v, sizeof (PmLevels) + v->shown *
        sizeof (PmAudioLevel));
  }
  for (c = 0; c < v->shown; c++) {
    PmAudioLevel *a = &t->levels[c];
    const PmAudioLevel *b = &v->levels[c];

    a->peak_db = MAX (a->peak_db, b->peak_db);
    a->rms_db = MAX (a->rms_db, b->rms_db);
    a->clipped += b->clipped;
    a->clipped_total = b->clipped_total;
    a->silent_since = b->silent_since;
    a->digital_silence = b->digital_silence;
  }
  return t;
}

const PmPadDomain *
pm_levels_domain (void)
{
  static const PmPadDomain domain = {
    .name = "audio",
    .fold = levels_fold,
    .keep_values = FALSE,
    .write_format = levels_write_format,
    .write_values = levels_write_values,
    .free_format = levels_free_format,
    .free_values = g_free,
  };

  return &domain;
}

/* A picture: "video" messages. */

void
pm_picture_free (PmPicture * picture)
{
  if (picture == NULL)
    return;
  g_free (picture->rgb);
  g_free (picture);
}

static void
picture_write_format (GString * json, gconstpointer data)
{
  const PmPictureFormat *f = data;

  pm_json_append_member_string (json, "format", f->format);
  pm_json_append_value (json, "width", f->width);
  pm_json_append_value (json, "height", f->height);
}

static void
picture_write_values (GString * json, gconstpointer data, GstClockTime now)
{
  const PmPicture *p = data;
  gchar *rgb;

  if (p == NULL) {
    g_string_append (json, "\"picture\":null,");
    return;
  }
  g_string_append (json, "\"picture\":{");
  pm_json_append_value (json, "width", p->width);
  pm_json_append_value (json, "height", p->height);
  pm_json_append_value (json, "pts", p->pts);
  g_string_append_printf (json, "\"brightness_avg\":%.3f,"
      "\"brightness_max\":%.3f,\"black\":%s,", p->brightness_avg,
      p->brightness_max, p->black ? "true" : "false");
  pm_json_append_value (json, "unchanged_for", now - p->unchanged_since);
  rgb = g_base64_encode (p->rgb, (gsize) p->width * p->height * 3);
  pm_json_append_member_string (json, "rgb", rgb);
  g_free (rgb);
  pm_json_close (json, '}');
  g_string_append_c (json, ',');
}

static void
picture_free_format (gpointer data)
{
  PmPictureFormat *f = data;

  g_free (f->format);
  g_free (f);
}

static void
picture_free_values (gpointer data)
{
  pm_picture_free (data);
}

const PmPadDomain *
pm_picture_domain (void)
{
  static const PmPadDomain domain = {
    .name = "video",
    .keep_values = TRUE,
    .write_format = picture_write_format,
    .write_values = picture_write_values,
    .free_format = picture_free_format,
    .free_values = picture_free_values,
  };

  return &domain;
}

/* Metadata: {"items":[{"kind":…,"count":…,"recent":…,"recent_of":…,
 * "seen_ago":ns,"fields":{key:"value" or null (absent)}}]}; unknown
 * fields are left out. */

static void
meta_write_format (GString * json, gconstpointer data)
{
}

static void
meta_write_values (GString * json, gconstpointer data, GstClockTime now)
{
  const PmMetaItems *t = data;
  guint i, f;

  if (t == NULL)
    return;
  g_string_append (json, "\"items\":[");
  for (i = 0; i < t->n_items; i++) {
    const PmMetaItem *item = &t->items[i];
    gboolean first = TRUE;

    g_string_append (json, i ? ",{" : "{");
    pm_json_append_member_string (json, "kind", item->kind);
    if (item->source)
      pm_json_append_member_string (json, "source", item->source);
    pm_json_append_value (json, "count", item->count);
    pm_json_append_value (json, "recent", item->recent);
    pm_json_append_value (json, "recent_of", item->recent_of);
    pm_json_append_value (json, "seen_ago", now > item->last_seen ?
        now - item->last_seen : 0);
    g_string_append (json, "\"fields\":{");
    for (f = 0; f < item->n_fields; f++) {
      const PmMetaField *field = &item->fields[f];

      if (field->state == PM_UNKNOWN)
        continue;
      if (!first)
        g_string_append_c (json, ',');
      first = FALSE;
      pm_json_append_string (json, field->key);
      g_string_append_c (json, ':');
      if (field->state == PM_PRESENT)
        pm_json_append_string (json, field->value);
      else
        g_string_append (json, "null");
    }
    g_string_append (json, "}}");
  }
  g_string_append (json, "],");
}

void
pm_meta_items_free (PmMetaItems * items)
{
  guint i, f;

  if (items == NULL)
    return;
  for (i = 0; i < items->n_items; i++) {
    for (f = 0; f < items->items[i].n_fields; f++) {
      g_free (items->items[i].fields[f].key);
      g_free (items->items[i].fields[f].value);
    }
    g_free (items->items[i].fields);
    g_free (items->items[i].kind);
    g_free (items->items[i].source);
  }
  g_free (items);
}

static void
meta_free_values (gpointer data)
{
  pm_meta_items_free (data);
}

static void
meta_free_format (gpointer data)
{
  g_free (data);
}

/* The items of several providers, side by side (their arrays move). */
static gpointer
meta_merge (gpointer * values, guint n)
{
  PmMetaItems *all;
  guint i, total = 0, at = 0;

  for (i = 0; i < n; i++)
    if (values[i])
      total += ((PmMetaItems *) values[i])->n_items;
  all = g_malloc0 (sizeof (PmMetaItems) + total * sizeof (PmMetaItem));
  all->n_items = total;
  for (i = 0; i < n; i++) {
    PmMetaItems *v = values[i];

    if (v == NULL)
      continue;
    memcpy (&all->items[at], v->items, v->n_items * sizeof (PmMetaItem));
    at += v->n_items;
    g_free (v);
  }
  return all;
}

const PmPadDomain *
pm_meta_domain (void)
{
  static const PmPadDomain domain = {
    .name = "metadata",
    .keep_values = TRUE,
    .period = 250 * GST_MSECOND,
    .collecting = TRUE,
    .merge = meta_merge,
    .write_format = meta_write_format,
    .write_values = meta_write_values,
    .free_format = meta_free_format,
    .free_values = meta_free_values,
  };

  return &domain;
}

/* SRT and RTP: entries of "transport". A count of -1 is sent as null. */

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
  if (v < 0 || !isfinite (v))
    g_string_append_printf (json, "\"%s\":null,", key);
  else
    g_string_append_printf (json, "\"%s\":%.3f,", key, v);
}

static void
srt_write (GString * json, gconstpointer values)
{
  const PmSrtStats *s = values;
  guint i;

  pm_json_append_member_string (json, "kind", s->receive ? "srt-receive" :
      "srt-send");
  g_string_append (json, "\"links\":[");
  for (i = 0; i < s->n_links; i++) {
    const PmSrtLink *l = &s->links[i];

    g_string_append_c (json, '{');
    append_count (json, "packets", l->packets);
    append_count (json, "lost", l->lost);
    append_count (json, "retransmitted", l->retransmitted);
    append_count (json, "dropped", l->dropped);
    append_real (json, "rtt_ms", l->rtt_ms);
    append_real (json, "rate_mbps", l->rate_mbps);
    append_count (json, "latency_ms", l->latency_ms);
    pm_json_close (json, '}');
    g_string_append_c (json, ',');
  }
  pm_json_close (json, ']');
  g_string_append_c (json, ',');
}

const PmElementDomain *
pm_srt_domain (void)
{
  static const PmElementDomain domain = {
    .name = "srt",
    .write = srt_write,
    .free = g_free,
  };

  return &domain;
}

static void
rtp_write (GString * json, gconstpointer values)
{
  const PmRtpStats *r = values;

  pm_json_append_member_string (json, "kind", "rtp");
  append_count (json, "pushed", r->pushed);
  append_count (json, "lost", r->lost);
  append_count (json, "late", r->late);
  append_count (json, "duplicates", r->duplicates);
  append_count (json, "jitter", r->jitter);
  append_count (json, "rtx_requests", r->rtx_requests);
  append_count (json, "rtx_success", r->rtx_success);
  append_count (json, "rtx_rtt", r->rtx_rtt);
}

/* Text of a fixed field, or null when empty. */
static void
append_text (GString * json, const gchar * key, const gchar * text)
{
  pm_json_append_member_string (json, key, text && *text ? text : NULL);
}

static void
webrtc_write (GString * json, gconstpointer values)
{
  const PmWebRtcStats *w = values;
  guint i;

  g_string_append (json, "\"kind\":\"webrtc\",");
  append_text (json, "connection", w->connection);
  append_text (json, "ice", w->ice);
  append_text (json, "dtls", w->dtls);
  g_string_append (json, "\"route\":{");
  append_text (json, "local", w->local);
  append_text (json, "remote", w->remote);
  append_text (json, "protocol", w->protocol);
  pm_json_close (json, '}');
  g_string_append_c (json, ',');
  append_real (json, "rtt_ms", w->rtt_ms);
  g_string_append (json, "\"streams\":[");
  for (i = 0; i < w->n_streams; i++) {
    const PmWebRtcStream *t = &w->streams[i];

    g_string_append (json, i ? ",{" : "{");
    append_text (json, "media", t->media);
    pm_json_append_member_string (json, "direction", t->send ? "send" :
        "receive");
    append_text (json, "codec", t->codec);
    append_count (json, "packets", t->packets);
    append_count (json, "bytes", t->bytes);
    append_count (json, "bitrate", t->bitrate);
    append_count (json, "lost", t->lost);
    append_real (json, "fraction_lost", t->fraction_lost);
    append_real (json, "jitter_ms", t->jitter_ms);
    append_real (json, "rtt_ms", t->rtt_ms);
    append_count (json, "nack", t->nack);
    append_count (json, "pli", t->pli);
    append_count (json, "fir", t->fir);
    append_count (json, "discarded", t->discarded);
    append_count (json, "duplicated", t->duplicated);
    pm_json_close (json, '}');
  }
  g_string_append (json, "],");
}

const PmElementDomain *
pm_webrtc_domain (void)
{
  static const PmElementDomain domain = {
    .name = "webrtc",
    .write = webrtc_write,
    .free = g_free,
  };

  return &domain;
}

const PmElementDomain *
pm_rtp_domain (void)
{
  static const PmElementDomain domain = {
    .name = "rtp",
    .write = rtp_write,
    .free = g_free,
  };

  return &domain;
}

const gchar *
pm_pad_domain_name (guint index)
{
  static const gchar *names[PM_PAD_DOMAINS] = { "audio", "video",
    "metadata"
  };

  return index < PM_PAD_DOMAINS ? names[index] : NULL;
}

const PmPadDomain *
pm_pad_domain (const gchar * name)
{
  if (g_strcmp0 (name, "audio") == 0)
    return pm_levels_domain ();
  if (g_strcmp0 (name, "video") == 0)
    return pm_picture_domain ();
  if (g_strcmp0 (name, "metadata") == 0)
    return pm_meta_domain ();
  return NULL;
}

const PmElementDomain *
pm_element_domain (const gchar * name)
{
  if (g_strcmp0 (name, "srt") == 0)
    return pm_srt_domain ();
  if (g_strcmp0 (name, "rtp") == 0)
    return pm_rtp_domain ();
  if (g_strcmp0 (name, "webrtc") == 0)
    return pm_webrtc_domain ();
  return NULL;
}
