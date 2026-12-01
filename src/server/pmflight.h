/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_FLIGHT_H__
#define __PM_FLIGHT_H__

#include <glib.h>

G_BEGIN_DECLS

/* The last seconds of messages, in memory, for saving when a problem
 * appears (record=problems). Two halves, each started with the whole state
 * by the caller; a third drops the oldest. Thread-safe. */
typedef struct _PmFlight PmFlight;

PmFlight *pm_flight_new (gint64 span_us, guint64 max_bytes);
void pm_flight_free (PmFlight * self);

/* A new half is due: none yet, the current one is span old, or full. */
gboolean pm_flight_due (PmFlight * self, gint64 now);
/* Starts a new half at now (real time, µs); the caller adds the state. */
void pm_flight_begin (PmFlight * self, gint64 now);
void pm_flight_add (PmFlight * self, const gchar * message);

/* The messages, oldest first, at most max_bytes (the newest half alone if
 * both are larger); *since is when the first half began. */
GPtrArray *pm_flight_lines (PmFlight * self, guint64 max_bytes,
    gint64 * since);
guint64 pm_flight_size (PmFlight * self);

G_END_DECLS

#endif
