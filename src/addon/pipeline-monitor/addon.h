/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pipeline-monitor add-on modules: the one header a module uses.
 *
 * Modules built with this header are covered by the GPL. For a module under
 * another licence, a commercial licence is available: see the README.
 *
 * A module is a shared library (.so, .dylib, .dll) in pipeline-monitor's
 * add-ons folder or a folder named by PM_ADDONS_PATH. It exports one
 * function, pm_addon_module_info, which returns what the module has: its
 * providers, each with its own functions that pipeline-monitor calls. A
 * provider fills one of pipeline-monitor's domains
 * (the data pipeline-monitor shows, records and checks); it never draws,
 * sends or records anything itself.
 *
 * Rules:
 * - A module calls nothing of pipeline-monitor; pipeline-monitor calls
 *   the providers' functions.
 * - Allocate everything you hand over (formats, values, their strings and
 *   pixels) with g_malloc / g_new / g_strdup: pipeline-monitor frees it with
 *   g_free.
 * - buffer () runs on the pipeline's streaming thread: quick, never keep
 *   the buffer, never block. buffer () and take () of one state never run
 *   at the same time.
 * - Set size to sizeof the structure you fill: later versions only add
 *   fields at the end.
 */
#ifndef __PIPELINE_MONITOR_ADDON_H__
#define __PIPELINE_MONITOR_ADDON_H__

#include <gst/gst.h>

G_BEGIN_DECLS

#define PM_ADDON_API_VERSION 1

#ifdef _WIN32
#define PM_ADDON_EXPORT __declspec(dllexport)
#else
#define PM_ADDON_EXPORT __attribute__ ((visibility ("default")))
#endif

/* A provider's version, comparable as a number. */
#define PM_VERSION(major, minor, micro) \
    ((major) * 1000000 + (minor) * 1000 + (micro))

/* ---- Providers ---- */

/* Fills a domain of a pinned pad ("audio", "video"). */
typedef struct
{
  gsize size;
  const gchar *name;
  guint version;
  const gchar *domain;
  /* The name of a provider it replaces, or NULL. */
  const gchar *replaces;
  /* For these caps a state, or NULL with a reason (NULL: nothing to
   * say); the reason is g_strdup'ed. */
  gpointer (*start) (GstCaps * caps, gchar ** reason);
  void (*stop) (gpointer state);
  /* Every buffer (of a list: each, last_of_list on the last); arrival in
   * ns. */
  void (*buffer) (gpointer state, GstBuffer * buffer, GstClockTime arrival,
      gboolean last_of_list);
  /* The domain's format for the current caps. */
  gpointer (*describe) (gpointer state);
  /* What is new since the last take, or NULL. */
  gpointer (*take) (gpointer state, GstClockTime now);
} PmPadProvider;

/* Fills a domain of an element ("srt", "rtp") from its own counts. */
typedef struct
{
  gsize size;
  const gchar *name;
  guint version;
  const gchar *domain;
  const gchar *replaces;
  gboolean (*matches) (GstElement * element);
  /* The values now, or NULL. */
  gpointer (*read) (GstElement * element);
} PmElementProvider;

/* ---- Domains: what providers fill ---- */

/* "audio": the format at start (describe), one window's levels per
 * channel measured (take). */
typedef struct
{
  gchar *format;
  guint rate, channels;
  gboolean interleaved;
  /* One label per channel, NULL-terminated. */
  gchar **positions;
  /* Channels measured. */
  guint shown;
} PmLevelsFormat;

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

/* "video": the format, and a small RGB picture (rgb: width * height * 3,
 * g_malloc'ed). */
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

/* "srt": one link per connection (a listener: per caller); -1 for a value
 * the element does not give. */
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

/* "rtp": a jitter buffer's counts; -1 for one it does not give. */
typedef struct
{
  gint64 pushed, lost, late, duplicates, jitter, rtx_requests, rtx_success,
      rtx_rtt;
} PmRtpStats;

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

/* A field's state: UNKNOWN (not looked at or cannot tell: not shown) is
 * the zero value; ABSENT: looked, not there; PRESENT: with its value. */
typedef enum
{
  PM_UNKNOWN = 0,
  PM_ABSENT = 1,
  PM_PRESENT = 2,
} PmState;

/* "metadata" (collecting: every provider's items are shown side by side):
 * what the pad's buffers carried, one item per kind, with its newest
 * fields (key and value g_strdup'ed; value NULL unless PRESENT). describe
 * returns NULL; take returns NULL when nothing came. */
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

/* ---- The module ---- */

/* What pm_addon_module_info returns; static, it lives as long as the
 * module. Lists end with NULL. */
typedef struct
{
  /* sizeof (PmAddonInfo) */
  gsize size;
  /* PM_ADDON_API_VERSION it was built with. */
  guint api_version;
  /* For pipeline-monitor's messages: "loudness", "1.0". */
  const gchar *name;
  const gchar *version;
  const PmPadProvider *const *pad_providers;
  const PmElementProvider *const *element_providers;
} PmAddonInfo;

/* The function a module exports, by this name. */
#define PM_ADDON_INFO "pm_addon_module_info"
typedef const PmAddonInfo *(*PmAddonInfoFunc) (void);

G_END_DECLS

#endif /* __PIPELINE_MONITOR_ADDON_H__ */
