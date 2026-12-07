/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_TRANSPORT_H__
#define __PM_TRANSPORT_H__

#include <gst/gst.h>

#include "pmmodel.h"
#include "pmdomain.h"

G_BEGIN_DECLS

/* What SRT elements and RTP jitter buffers report in their "stats":
 * totals since they started, as they count them. */
typedef enum
{
  PM_TRANSPORT_NONE,
  PM_TRANSPORT_SRT_RECEIVE,
  PM_TRANSPORT_SRT_SEND,
  PM_TRANSPORT_RTP,
  PM_TRANSPORT_WEBRTC,
} PmTransportKind;

PmTransportKind pm_transport_kind (GstElement * element);

/* The totals that are damage: SRT packets dropped (summed over a
 * listener's callers) and its latency in ms (-1 if unknown); a jitter
 * buffer's lost and late packets. FALSE if there are no stats. */
typedef struct
{
  PmTransportKind kind;
  guint64 dropped, lost, late;
  gint64 latency_ms;
  /* WebRTC: the connection or ICE failed (ice_failed: ICE did), it is
   * disconnected; the highest loss the far end reports for a sent stream
   * (0..1, -1 none yet); keyframe requests (PLI and FIR) so far. */
  gboolean failed, ice_failed, disconnected;
  gdouble send_loss;
  guint64 keyframes;
} PmTransportTotals;

gboolean pm_transport_totals (GstElement * element, PmTransportTotals * t);

/* "transport":[...] for the levels message, with a comma after. */
void pm_transport_append_json (GString * json, PmModel * model);
/* A domain's values from an element's stats (for the tests too). */
PmSrtStats *pm_srt_stats_from (const GstStructure * stats,
    gboolean receive);
PmRtpStats *pm_rtp_stats_from (const GstStructure * stats);

const PmElementProvider *pm_srt_provider (void);
const PmElementProvider *pm_rtp_provider (void);
const PmElementProvider *pm_webrtc_provider (void);
PmWebRtcStats *pm_webrtc_stats_from (const GstStructure * stats,
    const gchar * connection, const gchar * ice);

G_END_DECLS

#endif
