/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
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
const PmPadDomain *
pm_levels_domain (void)
{
  static const PmPadDomain domain = {
    .name = "audio",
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
  static const gchar *names[PM_PAD_DOMAINS] = { "audio", "video" };

  return index < PM_PAD_DOMAINS ? names[index] : NULL;
}

const PmPadDomain *
pm_pad_domain (const gchar * name)
{
  if (g_strcmp0 (name, "audio") == 0)
    return pm_levels_domain ();
  if (g_strcmp0 (name, "video") == 0)
    return pm_picture_domain ();
  return NULL;
}

const PmElementDomain *
pm_element_domain (const gchar * name)
{
  if (g_strcmp0 (name, "srt") == 0)
    return pm_srt_domain ();
  if (g_strcmp0 (name, "rtp") == 0)
    return pm_rtp_domain ();
  return NULL;
}
