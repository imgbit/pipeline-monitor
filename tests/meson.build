test_env = environment()
test_env.set('GST_PLUGIN_PATH', plugin_build_dir)
test_env.set('GST_REGISTRY', meson.current_build_dir() / 'registry.bin')
# Recordings go to the build folder, not the user's. In GST_TRACERS a
# backslash escapes, so Windows paths use "/".
test_env.set('GST_TRACERS', 'pipeline-monitor(port=0,recordings="@0@")'.format(
  (meson.current_build_dir() / 'recordings').replace('\\', '/')))
# The tests only connect to 127.0.0.1: keep the system's proxy settings
# (read through libproxy, which fails on some macOS exception lists) out.
test_env.set('GIO_USE_PROXY_RESOLVER', 'dummy')
# Software decoders only: macOS's VideoToolbox decoders fail on some CI
# machines (every frame an error), which the tests are not about.
test_env.set('GST_PLUGIN_FEATURE_RANK', 'vtdec_hw:NONE,vtdec:NONE')

test_load = executable('test_load', 'test_load.c',
  c_args : ['-DGST_USE_UNSTABLE_API'],
  dependencies : [gst_dep])

test('load', test_load,
  env : test_env,
  depends : [gstpipelinemonitor],
  timeout : 120)

test_model = executable('test_model', 'test_model.c',
  c_args : ['-DGST_USE_UNSTABLE_API'],
  dependencies : [gst_dep, json_glib_dep, soup_dep])

test('model', test_model,
  env : test_env,
  depends : [gstpipelinemonitor],
  timeout : 120)

core_args = []
if get_option('b_sanitize') != 'none'
  core_args += '-DPM_SANITIZED'
endif

test_core = executable('test_core',
  'test_core.c', '../src/core/pmjson.c', '../src/core/pmmodel.c', '../src/core/pmthread.c', '../src/core/pmperf.c',
  '../src/core/pmmonitor.c', '../src/core/pmpadlog.c', '../src/core/pmaudio.c', '../src/core/pmdomain.c', '../src/core/pmaddons.c', '../src/core/pmmeta.c', '../src/core/pmvideo.c', '../src/core/pmframes.c',
  '../src/core/pmlevels.c', '../src/core/pmsinks.c', '../src/core/pmsinkcheck.c', '../src/core/pmsync.c', '../src/core/pmtransport.c', '../src/core/pmprops.c', '../src/core/pmlatency.c',
  '../src/core/pmfindings.c',
  c_args : core_args,
  include_directories : include_directories('../src/core'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep, json_glib_dep, gmodule_dep, gst_net_dep, gst_sdp_dep])

test('core', test_core, timeout : 60)

test_audio = executable('test_audio',
  'test_audio.c', '../src/core/pmaudio.c', '../src/core/pmdomain.c', '../src/core/pmjson.c',
  include_directories : include_directories('../src/core'),
  dependencies : [gst_dep, gst_audio_dep, m_dep])

test('audio', test_audio, timeout : 60)

test_sync = executable('test_sync',
  'test_sync.c', '../src/core/pmsync.c', '../src/core/pmframes.c',
  include_directories : include_directories('../src/core'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep])

test('sync', test_sync, env : test_env, timeout : 120)

# A/V sync in real pipelines, with sync-test on: the default tolerance
# (itu), ebu, custom (20ms/20ms), and off.
test_avsync = executable('test_avsync', 'test_avsync.c',
  dependencies : [gst_dep, json_glib_dep, soup_dep])
foreach run : [['itu', 'sync-test=on', []],
    ['ebu', 'sync-test=on,sync-tolerance=ebu', ['--ebu']],
    ['custom', 'sync-test=on,sync-tolerance=20ms/20ms', ['--custom']],
    ['off', 'sync-test=off', ['--off']]]
  avsync_env = environment()
  avsync_env.set('GST_PLUGIN_PATH', plugin_build_dir)
  avsync_env.set('GST_REGISTRY', meson.current_build_dir() / 'registry.bin')
  avsync_env.set('GST_TRACERS', 'pipeline-monitor(port=0,recordings="@0@",@1@)'.format(
    (meson.current_build_dir() / 'recordings').replace('\\', '/'), run[1]))
  avsync_env.set('GIO_USE_PROXY_RESOLVER', 'dummy')
  avsync_env.set('GST_PLUGIN_FEATURE_RANK', 'vtdec_hw:NONE,vtdec:NONE')
  # Many live pipelines, timed as played: alone, not beside other tests.
  test('avsync-' + run[0], test_avsync, args : run[2], env : avsync_env,
    depends : [gstpipelinemonitor], timeout : 180, is_parallel : false)
endforeach

# What a Windows console shows of pipeline-monitor status.
if host_machine.system() == 'windows'
  test_console = executable('test_console', 'test_console.c',
    dependencies : [gst_dep])
  test('console', test_console, args : [pipeline_monitor_tool], timeout : 60)
endif

test_video = executable('test_video',
  'test_video.c', '../src/core/pmvideo.c', '../src/core/pmframes.c', '../src/core/pmdomain.c', '../src/core/pmjson.c',
  include_directories : include_directories('../src/core'),
  dependencies : [gst_dep, gst_video_dep, m_dep])

test('video', test_video, timeout : 120)

test_server = executable('test_server',
  'test_server.c', '../src/core/pmjson.c', '../src/core/pmmodel.c', '../src/core/pmthread.c', '../src/core/pmperf.c',
  '../src/core/pmmonitor.c', '../src/core/pmpadlog.c', '../src/core/pmaudio.c', '../src/core/pmdomain.c', '../src/core/pmaddons.c', '../src/core/pmmeta.c', '../src/core/pmvideo.c', '../src/core/pmframes.c',
  '../src/core/pmlevels.c', '../src/core/pmsinks.c', '../src/core/pmsinkcheck.c', '../src/core/pmsync.c', '../src/core/pmtransport.c', '../src/core/pmprops.c', '../src/core/pmlatency.c',
  '../src/core/pmfindings.c',
  '../src/server/pmrecorder.c', '../src/server/pmflight.c',
  '../src/server/pmserver.c',
  ui_resources,
  c_args : core_args + ['-DGST_USE_UNSTABLE_API',
    '-DVERSION="@0@"'.format(meson.project_version())],
  include_directories : include_directories('../src/core', '../src/server'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep, soup_dep, json_glib_dep, gmodule_dep, gst_net_dep, gst_sdp_dep])

# Many tests wait real seconds (problems after 5 s): about 230 s on a
# slow macOS runner.
test('server', test_server,
  env : test_env,
  depends : [gstpipelinemonitor],
  timeout : 360)

test_options = executable('test_options', 'test_options.c',
  c_args : ['-DGST_USE_UNSTABLE_API'],
  dependencies : [gst_dep, soup_dep])

test('options', test_options,
  env : test_env,
  depends : [gstpipelinemonitor],
  timeout : 300)

python = find_program('python3', required : false)
if python.found()
  test('status', python,
    args : [files('test_status.py'), serve, pipeline_monitor_tool],
    env : test_env,
    depends : [gstpipelinemonitor, serve, pipeline_monitor_tool],
    timeout : 240)
endif

# Fuzz targets (tests/fuzz). With -Dfuzz=true they are libFuzzer programs
# (clang); otherwise a small main runs each seed input once, as a test.
fuzz_args = get_option('fuzz') ? ['-fsanitize=fuzzer'] : []
fuzz_main = get_option('fuzz') ? [] : ['fuzz/standalone.c']

fuzz_command = executable('fuzz_command',
  'fuzz/fuzz_command.c', fuzz_main,
  '../src/core/pmjson.c', '../src/core/pmmodel.c', '../src/core/pmthread.c', '../src/core/pmperf.c',
  '../src/core/pmmonitor.c', '../src/core/pmpadlog.c', '../src/core/pmaudio.c', '../src/core/pmdomain.c', '../src/core/pmaddons.c', '../src/core/pmmeta.c', '../src/core/pmvideo.c', '../src/core/pmframes.c',
  '../src/core/pmlevels.c', '../src/core/pmsinks.c', '../src/core/pmsinkcheck.c', '../src/core/pmsync.c', '../src/core/pmtransport.c', '../src/core/pmprops.c', '../src/core/pmlatency.c',
  '../src/core/pmfindings.c', '../src/server/pmrecorder.c',
  '../src/server/pmflight.c',
  ui_resources,
  c_args : ['-DGST_USE_UNSTABLE_API',
    '-DVERSION="@0@"'.format(meson.project_version())] + fuzz_args,
  link_args : fuzz_args,
  include_directories : include_directories('../src/core', '../src/server'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep, soup_dep, json_glib_dep, gmodule_dep, gst_net_dep, gst_sdp_dep])

fuzz_recording = executable('fuzz_recording',
  'fuzz/fuzz_recording.c', fuzz_main,
  '../src/core/pmjson.c', '../src/server/pmrecorder.c',
  c_args : fuzz_args,
  link_args : fuzz_args,
  include_directories : include_directories('../src/core', '../src/server'),
  dependencies : [gst_dep, json_glib_dep])

# The seeds once ("-runs=0" makes a libFuzzer build do the same).
test('fuzz-command', fuzz_command,
  args : ['-runs=0', meson.current_source_dir() / 'fuzz/corpus/command'],
  env : test_env, timeout : 60)
test('fuzz-recording', fuzz_recording,
  args : ['-runs=0', meson.current_source_dir() / 'fuzz/corpus/recording'],
  env : test_env, timeout : 60)

# Add-on modules for test_addons: built with addon.h only, one per variant.
# They and the tests that use them are GPL-2.0-or-later (as addon.h): not
# with -Dlgpl_only=true.
addon_klv = []
if not get_option('lgpl_only')
  addon_inc = include_directories('../src/addon')
  addon_modules = []
  addon_args = []
  foreach v : ['a', 'b', 'c', 'o', 'x', 'm', 'k']
    m = shared_module('addon_' + v, 'addon_dummy.c',
      c_args : ['-DVARIANT=\'@0@\''.format(v), '-DVARIANT_NAME="@0@"'.format(v)],
      include_directories : addon_inc,
      dependencies : [gst_dep],
      name_prefix : '',
      gnu_symbol_visibility : 'hidden')
    addon_modules += m
    addon_args += '-DADDON_@0@="@1@"'.format(v.to_upper(), m.full_path().replace('\\', '/'))
    if v == 'k'
      addon_klv = m
    endif
  endforeach
  m = shared_module('addon_none', 'addon_none.c', name_prefix : '')
  addon_modules += m
  addon_args += '-DADDON_NONE="@0@"'.format(m.full_path().replace('\\', '/'))

  test_addons = executable('test_addons',
    'test_addons.c', 'addon_layout.c', '../src/core/pmjson.c', '../src/core/pmmodel.c', '../src/core/pmthread.c', '../src/core/pmperf.c',
    '../src/core/pmmonitor.c', '../src/core/pmpadlog.c', '../src/core/pmaudio.c', '../src/core/pmdomain.c', '../src/core/pmaddons.c', '../src/core/pmmeta.c', '../src/core/pmvideo.c', '../src/core/pmframes.c',
    '../src/core/pmlevels.c', '../src/core/pmsinks.c', '../src/core/pmsinkcheck.c', '../src/core/pmsync.c', '../src/core/pmtransport.c', '../src/core/pmprops.c', '../src/core/pmlatency.c',
    '../src/core/pmfindings.c',
    c_args : core_args + addon_args,
    include_directories : [include_directories('../src/core'), addon_inc],
    dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep, json_glib_dep, gmodule_dep, gst_net_dep, gst_sdp_dep])

  test('addons', test_addons,
    depends : addon_modules,
    timeout : 60)

endif

test_meta = executable('test_meta',
  'test_meta.c', '../src/core/pmmeta.c', '../src/core/pmdomain.c', '../src/core/pmjson.c',
  include_directories : include_directories('../src/core'),
  dependencies : [gst_dep, gst_video_dep, gst_net_dep, dependency('gio-2.0'), m_dep])

test('meta', test_meta, timeout : 60)

test_sinkcheck = executable('test_sinkcheck',
  'test_sinkcheck.c', '../src/core/pmsinkcheck.c', '../src/core/pmframes.c', '../src/core/pmaudio.c', '../src/core/pmsync.c',
  '../src/core/pmdomain.c', '../src/core/pmjson.c',
  include_directories : include_directories('../src/core'),
  dependencies : [gst_dep, gst_audio_dep, gst_video_dep, m_dep,
    dependency('gstreamer-allocators-1.0', version : gst_req,
      required : host_machine.system() == 'linux')])

test('sinkcheck', test_sinkcheck, timeout : 60)

# The page, in Chrome; with the KLV-decoding test module for one check.
if python.found()
  test('ui', python,
    args : [files('test_ui.py'), serve, '--tool', pipeline_monitor_tool] +
      (get_option('lgpl_only') ? [] : ['--klv-addon', addon_klv.full_path()]),
    env : test_env,
    depends : [gstpipelinemonitor, serve, pipeline_monitor_tool, addon_klv],
    timeout : 480)
endif
