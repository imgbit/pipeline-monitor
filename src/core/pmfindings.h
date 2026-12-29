/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_FINDINGS_H__
#define __PM_FINDINGS_H__

#include "pmmodel.h"

G_BEGIN_DECLS

/* A pipeline counts as stuck when its pending state is not reached after
 * this long. */
#define PM_STUCK_AFTER_US (3 * G_USEC_PER_SEC)

typedef struct _PmFindings PmFindings;

/* A thread this busy for this many seconds is reported. */
#define PM_BUSY_SECONDS 5

typedef struct _PmPerf PmPerf;

PmFindings *pm_findings_new (PmModel * model);
/* Threads' CPU, for the busy-thread finding (NULL: none). */
void pm_findings_set_perf (PmFindings * findings, PmPerf * perf);

/* Elements out of their pipeline this long and alive are reported; they
 * pile up when their count grew over each of the last two windows. */
#define PM_LEFTOVER_GRACE_US (30 * G_USEC_PER_SEC)
#define PM_LEFTOVER_WINDOW_US (300 * G_USEC_PER_SEC)
/* Other times, for tests. */
/* A source quiet this long after sending is "stalled" (0: off). */
#define PM_STALLED_AFTER_MS 5000
void pm_findings_set_stalled_after (PmFindings * findings, gint ms);
/* A picture frozen or black, sound silent this long at a sink is a
 * problem (ms; 0: off). Black is off by default (dark scenes, fades). */
#define PM_FROZEN_AFTER_MS 10000
#define PM_SILENCE_AFTER_MS 30000
void pm_findings_set_checks (PmFindings * findings, gint frozen_ms,
    gint black_ms, gint silence_ms);
/* sync-test: audio later or earlier than video than this is a problem
 * (ns). ITU-R BT.1359 (the default), EBU R37. */
#define PM_SYNC_LATE_ITU (45 * GST_MSECOND)
#define PM_SYNC_EARLY_ITU (125 * GST_MSECOND)
#define PM_SYNC_LATE_EBU (40 * GST_MSECOND)
#define PM_SYNC_EARLY_EBU (60 * GST_MSECOND)
void pm_findings_set_sync_tolerance (PmFindings * findings, gint64 late,
    gint64 early);
/* The kinds of problem (a finding's id starts with one, then ':'): whether
 * name (its first len bytes, or all if len < 0) is one, and whether it
 * means data stopped moving (problem recordings save those). */
gboolean pm_finding_kind_known (const gchar * name, gssize len);
gboolean pm_finding_kind_stops (const gchar * name, gssize len);
/* Problems not to report: "KIND[:ELEMENT]+..." (ELEMENT: its name, or the
 * end of its path). bad: the parts it could not read or whose kind it does
 * not know (to free), or NULL. */
typedef struct _PmIgnore PmIgnore;
PmIgnore *pm_ignore_new (const gchar * spec, gchar ** bad);
void pm_ignore_free (PmIgnore * ignore);
gboolean pm_ignore_matches (const PmIgnore * ignore, const gchar * id,
    const gchar * path);
/* Returns the parts it could not read (to free), or NULL. */
gchar *pm_findings_set_ignore (PmFindings * findings, const gchar * spec);
void pm_findings_set_leftover_times (PmFindings * findings, gint64 grace_us,
    gint64 window_us);
void pm_findings_free (PmFindings * findings);
gchar *pm_findings_tick (PmFindings * findings, gint64 stuck_after_us);

G_END_DECLS

#endif /* __PM_FINDINGS_H__ */
