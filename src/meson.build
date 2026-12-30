plugin_c_args = [
  '-DPACKAGE="pipeline-monitor"',
  '-DVERSION="@0@"'.format(meson.project_version()),
  '-DPACKAGE_ORIGIN="https://github.com/imgbit/pipeline-monitor"',
  '-DGST_USE_UNSTABLE_API',
]
# Where installed add-on modules are looked for (and in PM_ADDONS_PATH).
addons_dir = get_option('prefix') / get_option('libdir') / 'pipeline-monitor' / 'addons'

plugin_sources = files(
  'core/pmjson.c',
  'core/pmmodel.c',
  'core/pmthread.c',
  'core/pmperf.c',
  'core/pmmonitor.c', 'core/pmpadlog.c',
  'core/pmaudio.c', 'core/pmdomain.c', 'core/pmaddons.c', 'core/pmmeta.c',
  'core/pmvideo.c', 'core/pmframes.c',
  'core/pmlevels.c',
  'core/pmsinks.c', 'core/pmsinkcheck.c',
  'core/pmtransport.c',
  'core/pmprops.c',
  'core/pmlatency.c',
  'core/pmfindings.c',
  'core/pmsync.c', 'element/pmsyncsrc.c',
  'server/pmrecorder.c', 'server/pmflight.c',
  'server/pmserver.c',
  'tracer/gstpipelinemonitor.c',
  'tracer/gstpipelinemonitortracer.c',
)

ui_resources = gnome.compile_resources('pmui', 'server/pmui.gresource.xml',
  source_dir : meson.project_source_root() / 'web',
  c_name : 'pm_ui')

gstpipelinemonitor = shared_module('gstpipelinemonitor',
  plugin_sources, ui_resources,
  c_args : plugin_c_args + ['-DPM_ADDONS_DIR="@0@"'.format(addons_dir)],
  include_directories : include_directories('core', 'server', 'element'),
  dependencies : [gst_dep, gst_base_dep, gst_audio_dep, gst_video_dep, m_dep, soup_dep, json_glib_dep, gmodule_dep, gst_net_dep, gst_sdp_dep],
  install : true,
  install_dir : plugins_install_dir)

plugin_build_dir = meson.current_build_dir()

# The pipeline-monitor command: shows recordings without a program.
pipeline_monitor_tool = executable('pipeline-monitor',
  'tool/pipeline-monitor.c', 'tool/pmstatus.c', 'tool/pmwatch.c', 'tool/pmsyncsource.c',
  'core/pmjson.c', 'core/pmmodel.c', 'core/pmthread.c', 'core/pmperf.c', 'core/pmmonitor.c', 'core/pmpadlog.c', 'core/pmaudio.c', 'core/pmdomain.c', 'core/pmaddons.c', 'core/pmmeta.c', 'core/pmvideo.c', 'core/pmframes.c', 'core/pmlevels.c', 'core/pmsinks.c', 'core/pmsinkcheck.c', 'core/pmsync.c', 'core/pmtransport.c',
  'core/pmprops.c', 'core/pmlatency.c', 'core/pmfindings.c',
  'server/pmrecorder.c', 'server/pmflight.c', 'server/pmserver.c',
  ui_resources,
  c_args : plugin_c_args + ['-DPM_PLUGIN_DIR="@0@"'.format(get_option('prefix') / plugins_install_dir)],
  include_directories : include_directories('core', 'server'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep, soup_dep, json_glib_dep, gmodule_dep, gst_net_dep, gst_sdp_dep],
  install : true)

# The header add-on modules are built with (GPL-2.0-or-later, see its first
# lines); not with -Dlgpl_only=true (packages).
if not get_option('lgpl_only')
  install_headers('addon/pipeline-monitor/addon.h', subdir : 'pipeline-monitor')
endif
