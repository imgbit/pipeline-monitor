plugin_c_args = [
  '-DPACKAGE="pipeline-monitor"',
  '-DVERSION="@0@"'.format(meson.project_version()),
  '-DPACKAGE_ORIGIN="https://github.com/imgbit/pipeline-monitor"',
  '-DGST_USE_UNSTABLE_API',
]

plugin_sources = files(
  'core/pmjson.c',
  'core/pmmodel.c',
  'core/pmthread.c',
  'core/pmperf.c',
  'core/pmmonitor.c', 'core/pmpadlog.c',
  'core/pmaudio.c', 'core/pmdomain.c',
  'core/pmvideo.c',
  'core/pmlevels.c',
  'core/pmsinks.c',
  'core/pmtransport.c',
  'core/pmprops.c',
  'core/pmlatency.c',
  'core/pmfindings.c',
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
  c_args : plugin_c_args,
  include_directories : include_directories('core', 'server'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep, soup_dep, json_glib_dep],
  install : true,
  install_dir : plugins_install_dir)

plugin_build_dir = meson.current_build_dir()

# The pipeline-monitor command: shows recordings without a program.
pipeline_monitor_tool = executable('pipeline-monitor',
  'tool/pipeline-monitor.c', 'tool/pmstatus.c',
  'core/pmjson.c', 'core/pmmodel.c', 'core/pmthread.c', 'core/pmperf.c', 'core/pmmonitor.c', 'core/pmpadlog.c', 'core/pmaudio.c', 'core/pmdomain.c', 'core/pmvideo.c', 'core/pmlevels.c', 'core/pmsinks.c', 'core/pmtransport.c',
  'core/pmprops.c', 'core/pmlatency.c', 'core/pmfindings.c',
  'server/pmrecorder.c', 'server/pmflight.c', 'server/pmserver.c',
  ui_resources,
  c_args : plugin_c_args,
  include_directories : include_directories('core', 'server'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep, soup_dep, json_glib_dep],
  install : true)
