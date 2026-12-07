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
  /* Values taken at most this often (the core's rate); 0: every tick. */
  GstClockTime period;
  /* Several providers fill it side by side; merge joins their values
   * (taking them over) into one. */
  gboolean collecting;
  gpointer (*merge) (gpointer * values, guint n);
  /* For recordings, which keep one value a second: values joined into
   * into (NULL: a copy of values). Without it the newest is recorded. */
  gpointer (*fold) (gpointer into, gconstpointer values);
  /* The format's members, as JSON with a comma after each. */
  void (*write_format) (GString * json, gconstpointer format);
  /* The values' member; values NULL: none (yet). */
  void (*write_values) (GString * json, gconstpointer values,
      GstClockTime now);
  void (*free_format) (gpointer format);
  void (*free_values) (gpointer values);
} PmPadDomain;

/* A provider's version, comparable as a number: PM_VERSION (1, 3, 0). */
#define PM_VERSION(major, minor, micro) \
    ((major) * 1000000 + (minor) * 1000 + (micro))

typedef struct
{
  /* sizeof (PmPadProvider) it was built with: later versions add fields
   * at the end only. */
  gsize size;
  /* "levels-stereo", "picture". */
  const gchar *name;
  guint version;
  /* The domain it fills: "audio", "video". */
  const gchar *domain;
  /* The name of a provider it replaces, or NULL. */
  const gchar *replaces;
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
/* A domain by its name, or NULL. */
const PmPadDomain *pm_pad_domain (const gchar * name);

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
  gsize size;
  /* "srt", "rtp". */
  const gchar *name;
  guint version;
  /* The domain it fills: "srt", "rtp". */
  const gchar *domain;
  const gchar *replaces;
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

/* "webrtc": a webrtcbin's connection and its streams, as its "get-stats"
 * reports them; -1 (or < 0) for what it does not give. Text in fixed
 * fields ("" unknown). */
typedef struct
{
  /* TRUE: sent (outbound-rtp, with the far end's reports); FALSE:
   * received (inbound-rtp). */
  gboolean send;
  gchar media[8];
  gchar codec[24];
  gint64 packets, bytes, lost, discarded, duplicated;
  gint64 nack, pli, fir;
  /* bits a second, as RTP measures it. */
  gint64 bitrate;
  /* The far end's last report (sent streams): 0..1. */
  gdouble fraction_lost;
  gdouble jitter_ms, rtt_ms;
} PmWebRtcStream;

typedef struct
{
  /* "new", "connecting", "connected", "disconnected", "failed",
   * "closed"; ICE also "checking", "completed". */
  gchar connection[16], ice[16], dtls[16];
  /* The selected candidate pair: "host", "srflx", "prflx", "relay";
   * "udp", "tcp". */
  gchar local[8], remote[8], protocol[8];
  gdouble rtt_ms;
  guint n_streams;
  PmWebRtcStream streams[];
} PmWebRtcStats;

const PmElementDomain *pm_webrtc_domain (void);

/* A field's state: UNKNOWN (not looked at or cannot tell: not shown) is
 * the zero value; ABSENT: looked, not there; PRESENT: with its value. */
typedef enum
{
  PM_UNKNOWN = 0,
  PM_ABSENT = 1,
  PM_PRESENT = 2,
} PmState;

/* Domain "metadata" (collecting): what the pad's buffers carried, one item
 * per kind ("timecode", "captions"), with its newest fields. */
typedef struct
{
  gchar *key;
  PmState state;
  gchar *value;
} PmMetaField;

typedef struct
{
  gchar *kind;
  /* Buffers with it since watching started; of the buffers since the
   * last take, how many had it. */
  guint64 count;
  guint recent, recent_of;
  /* Arrival of the last buffer with it. */
  GstClockTime last_seen;
  guint n_fields;
  PmMetaField *fields;
  /* Where it was read: "GstVideoTimeCodeMeta", "custom meta", "stream
   * meta/x-klv" (g_strdup'ed), or NULL. */
  gchar *source;
} PmMetaItem;

typedef struct
{
  guint n_items;
  PmMetaItem items[];
} PmMetaItems;

const PmPadDomain *pm_meta_domain (void);
void pm_meta_items_free (PmMetaItems * items);
const PmElementDomain *pm_element_domain (const gchar * name);

/* The domains of a pinned pad, in message order. */
#define PM_PAD_DOMAINS 3
const gchar *pm_pad_domain_name (guint index);

G_END_DECLS

#endif /* __PM_DOMAIN_H__ */
