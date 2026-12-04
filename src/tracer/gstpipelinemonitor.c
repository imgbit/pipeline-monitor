/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "gstpipelinemonitortracer.h"
#include "pmaddons.h"

static gboolean
plugin_init (GstPlugin * plugin)
{
  const gchar *file = gst_plugin_get_filename (plugin);

  /* <lib>/gstreamer-1.0/plugin: add-ons in <lib>/pipeline-monitor/addons,
   * wherever the files were unpacked. */
  if (file != NULL) {
    gchar *dir = g_path_get_dirname (file);
    gchar *addons = g_build_filename (dir, "..", "pipeline-monitor",
        "addons", NULL);

    pm_addons_set_installed_dir (addons);
    g_free (addons);
    g_free (dir);
  }
  return gst_tracer_register (plugin, "pipeline-monitor",
      GST_TYPE_PIPELINE_MONITOR_TRACER);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, pipelinemonitor,
    "Pipeline monitor tracer", plugin_init, VERSION, "LGPL", PACKAGE,
    PACKAGE_ORIGIN)
