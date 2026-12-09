/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_SINKS_H__
#define __PM_SINKS_H__

#include <gst/gst.h>

#include "pmmodel.h"
#include "pmsinkcheck.h"

G_BEGIN_DECLS

/* Sinks against the pipeline clock: when each buffer arrives, how long
 * before it is due (base time + running time + latency + ts-offset -
 * render-delay). Called on the streaming thread that pushes out of pad;
 * nothing is done for pads that do not go into a GstBaseSink. */
void pm_sinks_push_segment (GstPad * pad, PmPushTiming * t, GstEvent * event);
void pm_sinks_push_caps (GstPad * pad, PmPushTiming * t, GstEvent * event);
void pm_sinks_push_buffer (GstPad * pad, PmPushTiming * t, GstBuffer * buffer);

/* Over the last second, in ns: how long before they were due its buffers
 * arrived (positive: early), on average and the worst; how many, how many
 * late. FALSE when nothing was measured (sync off, no clock, no buffers). */
typedef struct
{
  gint64 avg, min;
  guint buffers, late;
} PmMargin;

gboolean pm_sinks_margin (GstElement * sink, PmMargin * m);

/* What a sink's checks found so far (see pmsinkcheck.h); FALSE when it
 * gets nothing they look at. */
gboolean pm_sinks_check_state (GstElement * sink, gint64 now_us,
    PmSinkCheckState * state);

/* For A/V sync: when a sink shows its buffers against their time on the
 * clock (ns; positive: later), over the last second. */
typedef struct
{
  const gchar *media;
  gboolean sync;
  gint64 ts_offset, late, shift;
} PmSinkAv;

/* FALSE when it gets no audio or video, or nothing in the last 2 s. */
gboolean pm_sinks_av (GstElement * sink, gint64 now_us, PmSinkAv * av);

/* pad was linked: whether its peer is a sink is found again (a new pad
 * can have the address of one gone). Any thread. */
void pm_sinks_linked (GstPad * pad);

/* "sinks":[...] for the levels message, with a comma after. */
void pm_sinks_append_json (GString * json, PmModel * model);

G_END_DECLS

#endif
