/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_WATCH_H__
#define __PM_WATCH_H__

#include <glib.h>

G_BEGIN_DECLS

/* pipeline-monitor watch URI: argv[0] is "watch". */
int pm_watch_main (int argc, char **argv, const gchar * program);

/* GST_PLUGIN_PATH with the plugin's folder (next to PROGRAM, or where it
 * was installed) first: before gst_init. */
void pm_tool_find_plugin (const gchar * program);

G_END_DECLS

#endif
