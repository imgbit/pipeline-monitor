project('pipeline-monitor', 'c',
  version : '0.22.0',
  license : 'LGPL-2.1-or-later',
  meson_version : '>= 0.63',
  default_options : ['c_std=gnu11', 'warning_level=2', 'buildtype=debugoptimized'])

cc = meson.get_compiler('c')
add_project_arguments(cc.get_supported_arguments(['-Wno-unused-parameter']),
  language : 'c')

gst_req = '>= 1.22'
gst_dep = dependency('gstreamer-1.0', version : gst_req)
gst_base_dep = dependency('gstreamer-base-1.0', version : gst_req)
gst_audio_dep = dependency('gstreamer-audio-1.0', version : gst_req)
gst_video_dep = dependency('gstreamer-video-1.0', version : gst_req)
# log10, sqrt: a separate library on Linux.
m_dep = cc.find_library('m', required : false)
soup_dep = dependency('libsoup-3.0', version : '>= 3.0')
json_glib_dep = dependency('json-glib-1.0')
gmodule_dep = dependency('gmodule-2.0')
gst_net_dep = dependency('gstreamer-net-1.0', version : gst_req)
# A webrtcbin's session descriptions as text (gst-plugins-base, as audio
# and video).
gst_sdp_dep = dependency('gstreamer-sdp-1.0', version : gst_req)

gnome = import('gnome')

plugins_install_dir = get_option('libdir') / 'gstreamer-1.0'

subdir('src')
subdir('examples')
subdir('tests')
