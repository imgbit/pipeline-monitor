/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_SYNC_SOURCE_H__
#define __PM_SYNC_SOURCE_H__

#include <glib.h>

G_BEGIN_DECLS

/* pipeline-monitor sync-source [URI | --file FILE]: argv[0] is
 * "sync-source". */
int pm_sync_source_main (int argc, char **argv, const gchar * program);

G_END_DECLS

#endif
