/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_DOMAIN_H__
#define __PM_DOMAIN_H__

#include <gst/gst.h>

G_BEGIN_DECLS

/* Domains and providers of a pinned pad.
 *
 * A domain is what the core shows for a pad (audio levels, a picture): its
 * message, how its format and values are written, whether the newest
 * values are sent again to a page that comes later. A provider fills a
 * domain: it measures the pad's buffers and hands over a format (at caps)
 * and values (when the core takes them); it never writes messages.
 *
 * Streaming thread: start at each caps, buffer for every buffer (for a
 * list: each, last_of_list on the last one). Server thread: describe and
 * take. buffer and take of one state never run at the same time. */

typedef struct
{
  /* The message type: "audio", "video". */
  const gchar *name;
  /* The newest values stay and are sent again with the format (a
   * picture); otherwise only new values are sent (levels). */
  gboolean keep_values;
  /* The format's members, as JSON with a comma after each. */
  void (*write_format) (GString * json, gconstpointer format);
  /* The values' member; values NULL: none (yet). */
  void (*write_values) (GString * json, gconstpointer values,
      GstClockTime now);
  void (*free_format) (gpointer format);
  void (*free_values) (gpointer values);
} PmPadDomain;

typedef struct
{
  /* "levels-stereo", "picture". */
  const gchar *name;
  const PmPadDomain *(*domain) (void);
  /* For these caps a state, or NULL with a reason (NULL: nothing to
   * say). */
  gpointer (*start) (GstCaps * caps, gchar ** reason);
  void (*stop) (gpointer state);
  /* Arrival in ns; quick, the buffer is never kept. */
  void (*buffer) (gpointer state, GstBuffer * buffer, GstClockTime arrival,
      gboolean last_of_list);
  /* The domain's format for the current caps (owned by the caller). */
  gpointer (*describe) (gpointer state);
  /* What is new since the last take (owned by the caller), or NULL. */
  gpointer (*take) (gpointer state, GstClockTime now);
} PmPadProvider;

/* Domain "audio" (audio levels): the raw audio format, and one window's
 * levels per channel shown. */
typedef struct
{
  gchar *format;
  guint rate, channels;
  gboolean interleaved;
  /* One label per channel ("FL", "C", "3"). */
  gchar **positions;
  /* Channels measured. */
  guint shown;
} PmLevelsFormat;

/* One channel over one window. */
typedef struct
{
  /* -INFINITY for no signal at all. */
  gdouble peak_db, rms_db;
  guint64 clipped, clipped_total;
  /* Since when the channel is silent (arrival time), or NONE. */
  GstClockTime silent_since;
  /* Whether every sample since then was exactly 0. */
  gboolean digital_silence;
} PmAudioLevel;

typedef struct
{
  guint shown;
  PmAudioLevel levels[];
} PmLevels;

/* Domain "video" (a picture): the raw video format, and a small picture. */
typedef struct
{
  gchar *format;
  gint width, height;
} PmPictureFormat;

typedef struct
{
  gint width, height;
  guint8 *rgb;
  GstClockTime pts;
  /* Luma 0..1 over the picture. */
  gdouble brightness_avg, brightness_max;
  gboolean black;
  /* Since when the picture is the same (arrival time). */
  GstClockTime unchanged_since;
} PmPicture;

void pm_picture_free (PmPicture * picture);

const PmPadDomain *pm_levels_domain (void);
const PmPadDomain *pm_picture_domain (void);

/* An element's domain: what the core shows in its details and the
 * "transport" list of "levels" (its entry after "element" and "path"). */
typedef struct
{
  /* "srt", "rtp". */
  const gchar *name;
  void (*write) (GString * json, gconstpointer values);
  void (*free) (gpointer values);
} PmElementDomain;

/* Fills an element's domain from what the element counts itself. Server
 * thread. */
typedef struct
{
  const gchar *name;
  const PmElementDomain *(*domain) (void);
  gboolean (*matches) (GstElement * element);
  /* The values now (owned by the caller), or NULL. */
  gpointer (*read) (GstElement * element);
} PmElementProvider;

/* Domain "srt": one link per connection (a listener: per caller); -1 for
 * a value the element does not give. */
typedef struct
{
  gint64 packets, lost, retransmitted, dropped, latency_ms;
  gdouble rtt_ms, rate_mbps;
} PmSrtLink;

typedef struct
{
  gboolean receive;
  guint n_links;
  PmSrtLink links[];
} PmSrtStats;

/* Domain "rtp": a jitter buffer's counts; -1 for one it does not give. */
typedef struct
{
  gint64 pushed, lost, late, duplicates, jitter, rtx_requests, rtx_success,
      rtx_rtt;
} PmRtpStats;

const PmElementDomain *pm_srt_domain (void);
const PmElementDomain *pm_rtp_domain (void);

/* The element providers, in order; NULL after the last. */
const PmElementProvider *pm_element_provider (guint index);

/* The domains of a pinned pad, in message order, and the provider that
 * fills each. */
#define PM_PAD_DOMAINS 2
const PmPadProvider *pm_pad_provider (guint domain);

G_END_DECLS

#endif /* __PM_DOMAIN_H__ */
