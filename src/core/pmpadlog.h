/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_PAD_LOG_H__
#define __PM_PAD_LOG_H__

#include <gst/gst.h>

G_BEGIN_DECLS

/* The events and queries that passed a watched pad, newest last, at most
 * PM_PAD_LOG_MAX; a repeat of a recent one counts up instead. A query is
 * shown once answered, or refused (no answer within PM_PAD_LOG_WAIT_US).
 * Thread-safe. */
typedef struct _PmPadLog PmPadLog;

#define PM_PAD_LOG_MAX 200
#define PM_PAD_LOG_WAIT_US G_USEC_PER_SEC
/* The longest text kept of one entry, in bytes. */
#define PM_PAD_LOG_TEXT_MAX (16 * 1024)

PmPadLog *pm_pad_log_new (void);
void pm_pad_log_free (PmPadLog * log);

/* running: the pipeline's running time then, or GST_CLOCK_TIME_NONE.
 * sticky: already on the pad when watching started. */
void pm_pad_log_event (PmPadLog * log, GstEvent * event, gboolean upstream,
    gboolean sticky, GstClockTime running);
/* Before the query is answered (answered FALSE) and after (TRUE). */
void pm_pad_log_query (PmPadLog * log, GstQuery * query, gboolean upstream,
    gboolean answered, GstClockTime running);
/* Queries with no answer by now (µs, real time) are refused. */
void pm_pad_log_expire (PmPadLog * log, gint64 now);

/* Events and queries from the calling thread are not logged: for
 * pipeline-monitor's own threads. */
void pm_pad_log_ignore_this_thread (void);

/* The entries changed after since, as a JSON array appended to json;
 * returns the newest change. */
guint64 pm_pad_log_json (PmPadLog * log, guint64 since, GString * json);

G_END_DECLS

#endif
