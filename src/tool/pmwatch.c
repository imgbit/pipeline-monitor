/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* pipeline-monitor watch URI: plays a stream or file with the tracer on, in
 * this process, and opens its page. uridecodebin3 decodes it; each output
 * goes to a sink made here, named by its kind and number (video-0,
 * audio-0, other-0), so the pads to pin are known, not looked for. A
 * stream that stops (an error, or its end) is started again; a file ends
 * the command. */

#include "pmwatch.h"

#include <gio/gio.h>
#include <gst/gst.h>
#include <string.h>
#ifdef G_OS_UNIX
#include <glib-unix.h>
#endif
#ifdef G_OS_WIN32
#include <windows.h>
#endif

#define PIPELINE "watch"
/* Waits before starting a stopped stream again: doubling up to the most;
 * back to the first after it played this long. */
#define RETRY_FIRST_S 2
#define RETRY_MAX_S 30
#define PLAYED_US (30 * G_USEC_PER_SEC)

typedef struct
{
  gchar *uri;
  gboolean show, file, sync_test;
  GMainLoop *loop;
  GstElement *pipeline;
  guint bus_watch, retry_source;
  gint retry_s, exit_code;
  gint64 started_us;
  /* Outputs so far, counted atomically: they may come from different
   * streaming threads. */
  gint videos, audios, others;
} Watch;

static void start (Watch * w);

/* A branch for one output: the sink is named by kind and number. */
static void
pad_added (GstElement * decode, GstPad * pad, Watch * w)
{
  /* uridecodebin3 says what each output is (its caps may come later). */
  GstStream *stream = gst_pad_get_stream (pad);
  GstStreamType type = stream ? gst_stream_get_stream_type (stream) : 0;
  gboolean video = (type & GST_STREAM_TYPE_VIDEO) != 0;
  gboolean audio = !video && (type & GST_STREAM_TYPE_AUDIO) != 0;
  const gchar *kind = video ? "video" : audio ? "audio" : "other";
  gint n = g_atomic_int_add (video ? &w->videos : audio ? &w->audios :
      &w->others, 1);
  gchar *name = g_strdup_printf ("%s-%d", kind, n);
  gchar *queue_name = g_strconcat (name, "-queue", NULL);
  GstElement *queue = gst_element_factory_make ("queue", queue_name);
  GstElement *sink = NULL, *convert = NULL;
  GstPad *sinkpad;
  GPtrArray *branch = g_ptr_array_new_with_free_func (gst_object_unref);

  if (w->show && video) {
    convert = gst_element_factory_make ("videoconvert", NULL);
    sink = gst_element_factory_make ("autovideosink", name);
  } else if (w->show && audio) {
    convert = gst_element_factory_make ("audioconvert", NULL);
    sink = gst_element_factory_make ("autoaudiosink", name);
  }
  if (sink == NULL) {
    g_clear_object (&convert);
    sink = gst_element_factory_make ("fakesink", name);
    g_object_set (sink, "sync", video || audio, NULL);
  }
  gst_bin_add_many (GST_BIN (w->pipeline), queue, sink, NULL);
  if (convert != NULL) {
    gst_bin_add (GST_BIN (w->pipeline), convert);
    if (!gst_element_link_many (queue, convert, sink, NULL))
      g_printerr ("pipeline-monitor: cannot show %s\n", name);
    gst_element_sync_state_with_parent (convert);
  } else if (w->sync_test && video) {
    /* The A/V sync test reads every picture: in plain memory (a decoder
     * would else keep it on the GPU, as Vulkan, where it cannot). */
    GstCaps *caps = gst_caps_new_empty_simple ("video/x-raw");

    convert = gst_element_factory_make ("capsfilter", NULL);
    g_object_set (convert, "caps", caps, NULL);
    gst_caps_unref (caps);
    gst_bin_add (GST_BIN (w->pipeline), convert);
    gst_element_link_many (queue, convert, sink, NULL);
    gst_element_sync_state_with_parent (convert);
  } else {
    gst_element_link (queue, sink);
  }
  gst_element_sync_state_with_parent (sink);
  gst_element_sync_state_with_parent (queue);
  /* Kept on the pad: removed with it. */
  g_ptr_array_add (branch, gst_object_ref (queue));
  if (convert != NULL)
    g_ptr_array_add (branch, gst_object_ref (convert));
  g_ptr_array_add (branch, gst_object_ref (sink));
  g_object_set_data_full (G_OBJECT (pad), "pm-branch", branch,
      (GDestroyNotify) g_ptr_array_unref);
  g_object_set_data (G_OBJECT (pad), "pm-kind", (gpointer) (video ?
          &w->videos : audio ? &w->audios : &w->others));
  g_object_set_data (G_OBJECT (pad), "pm-index", GINT_TO_POINTER (n));
  sinkpad = gst_element_get_static_pad (queue, "sink");
  if (gst_pad_link (pad, sinkpad) != GST_PAD_LINK_OK)
    g_printerr ("pipeline-monitor: cannot link %s\n", name);
  gst_object_unref (sinkpad);
  gst_clear_object (&stream);
  g_free (queue_name);
  g_free (name);
}

/* An output gone (MPEG-TS gives one, then replaces it once it knows the
 * streams): its sink goes too, and its name is free again (if it was the
 * last of its kind), so the one replacing it is video-0 again (pinned). */
static void
pad_removed (GstElement * decode, GstPad * pad, Watch * w)
{
  GPtrArray *branch = g_object_steal_data (G_OBJECT (pad), "pm-branch");
  gint *count = g_object_get_data (G_OBJECT (pad), "pm-kind");
  gint n = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (pad), "pm-index"));
  guint i;

  if (branch == NULL)
    return;
  for (i = 0; i < branch->len; i++) {
    GstElement *e = g_ptr_array_index (branch, i);

    gst_element_set_locked_state (e, TRUE);
    gst_element_set_state (e, GST_STATE_NULL);
    gst_bin_remove (GST_BIN (w->pipeline), e);
  }
  g_ptr_array_unref (branch);
  if (count != NULL)
    g_atomic_int_compare_and_exchange (count, n + 1, n);
}

static gboolean
retry (gpointer data)
{
  Watch *w = data;

  w->retry_source = 0;
  start (w);
  return G_SOURCE_REMOVE;
}

static void
stop_pipeline (Watch * w)
{
  if (w->pipeline == NULL)
    return;
  if (w->bus_watch)
    g_source_remove (w->bus_watch);
  w->bus_watch = 0;
  gst_element_set_state (w->pipeline, GST_STATE_NULL);
  gst_clear_object (&w->pipeline);
}

/* A stream stopped: started again after a wait (a file: the end). */
static void
stopped (Watch * w, const gchar * why, gint file_code)
{
  stop_pipeline (w);
  if (w->file) {
    if (file_code != 0)
      g_printerr ("pipeline-monitor: %s\n", why);
    w->exit_code = file_code;
    g_main_loop_quit (w->loop);
    return;
  }
  if (g_get_monotonic_time () - w->started_us >= PLAYED_US)
    w->retry_s = RETRY_FIRST_S;
  g_printerr ("pipeline-monitor: the stream stopped (%s); starting again in "
      "%d s\n", why, w->retry_s);
  w->retry_source = g_timeout_add_seconds (w->retry_s, retry, w);
  w->retry_s = MIN (w->retry_s * 2, RETRY_MAX_S);
}

static gboolean
on_bus (GstBus * bus, GstMessage * message, gpointer data)
{
  Watch *w = data;

  if (GST_MESSAGE_TYPE (message) == GST_MESSAGE_ERROR) {
    GError *error = NULL;

    gst_message_parse_error (message, &error, NULL);
    stopped (w, error->message, 1);
    g_error_free (error);
    return G_SOURCE_REMOVE;
  }
  if (GST_MESSAGE_TYPE (message) == GST_MESSAGE_EOS) {
    if (w->file)
      g_print ("pipeline-monitor: the end of the file\n");
    stopped (w, "it ended", 0);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

/* The pipeline anew, with the same names: pins and charts go on. */
static void
start (Watch * w)
{
  GstElement *decode = gst_element_factory_make ("uridecodebin3", "decode");
  GstBus *bus;

  w->videos = w->audios = w->others = 0;
  w->pipeline = gst_pipeline_new (PIPELINE);
  g_object_set (decode, "uri", w->uri, NULL);
  g_signal_connect (decode, "pad-added", G_CALLBACK (pad_added), w);
  g_signal_connect (decode, "pad-removed", G_CALLBACK (pad_removed), w);
  gst_bin_add (GST_BIN (w->pipeline), decode);
  bus = gst_element_get_bus (w->pipeline);
  w->bus_watch = gst_bus_add_watch (bus, on_bus, w);
  gst_object_unref (bus);
  w->started_us = g_get_monotonic_time ();
  if (gst_element_set_state (w->pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    /* Why, from the error it posted (a file that is not there...). */
    GstBus *b = gst_element_get_bus (w->pipeline);
    GstMessage *m = gst_bus_pop_filtered (b, GST_MESSAGE_ERROR);
    GError *error = NULL;

    if (m != NULL)
      gst_message_parse_error (m, &error, NULL);
    stopped (w, error ? error->message : "it did not start", 1);
    g_clear_error (&error);
    if (m != NULL)
      gst_message_unref (m);
    gst_object_unref (b);
  }
}

/* Where the tracer plugin is: next to this program (the zips) and where
 * it was installed, before what GST_PLUGIN_PATH had. */
void
pm_tool_find_plugin (const gchar * program)
{
  GPtrArray *dirs = g_ptr_array_new_with_free_func (g_free);
  const gchar *had = g_getenv ("GST_PLUGIN_PATH");
  gchar *path = strchr (program, G_DIR_SEPARATOR) != NULL
#ifdef G_OS_WIN32
      || strchr (program, '/') != NULL
#endif
      ? g_canonicalize_filename (program, NULL)
      : g_find_program_in_path (program);
  gchar *joined;

  if (path != NULL)
    g_ptr_array_add (dirs, g_path_get_dirname (path));
  if (g_file_test (PM_PLUGIN_DIR, G_FILE_TEST_IS_DIR))
    g_ptr_array_add (dirs, g_strdup (PM_PLUGIN_DIR));
  if (had != NULL && *had != '\0')
    g_ptr_array_add (dirs, g_strdup (had));
  g_ptr_array_add (dirs, NULL);
  joined = g_strjoinv (G_SEARCHPATH_SEPARATOR_S, (gchar **) dirs->pdata);
  g_setenv ("GST_PLUGIN_PATH", joined, TRUE);
  g_free (joined);
  g_free (path);
  g_ptr_array_unref (dirs);
}

static gchar *
tracer_url (void)
{
  GList *list = gst_tracing_get_active_tracers (), *l;
  gchar *url = NULL;

  for (l = list; l != NULL; l = l->next)
    if (url == NULL && g_strcmp0 (G_OBJECT_TYPE_NAME (l->data),
            "GstPipelineMonitorTracer") == 0)
      g_object_get (l->data, "url", &url, NULL);
  g_list_free_full (list, gst_object_unref);
  return url;
}

static gboolean
quit (gpointer loop)
{
  g_main_loop_quit (loop);
  return G_SOURCE_REMOVE;
}

#ifdef G_OS_WIN32
/* Ctrl+C, Ctrl+Break or the window closed: stopped as on Unix (the loop
 * ends, the recording is closed), not cut off. */
static GMainLoop *console_loop;

static BOOL WINAPI
console_event (DWORD event)
{
  if (console_loop == NULL)
    return FALSE;
  g_main_loop_quit (console_loop);
  /* The window closing waits for this handler: time to stop. */
  if (event == CTRL_CLOSE_EVENT)
    Sleep (2000);
  return TRUE;
}
#endif

static int
watch_main (int argc, char **argv, gpointer program_data)
{
  const gchar *program = program_data;
  gchar *record = NULL, *options = NULL, *tracers, *url;
  gint port = 0;
  gboolean show = FALSE, no_browser = FALSE, sync_test = FALSE;
  GOptionEntry entries[] = {
    {"show", 0, 0, G_OPTION_ARG_NONE, &show,
        "Show the video and play the sound (default: only look at them)",
        NULL},
    {"record", 0, 0, G_OPTION_ARG_STRING, &record,
        "problems (default): save the seconds around each problem; on: "
          "everything; off", "WHAT"},
    {"port", 0, 0, G_OPTION_ARG_INT, &port,
        "Port for the page (default 8765, or the next free one)", "PORT"},
    {"options", 0, 0, G_OPTION_ARG_STRING, &options,
        "More tracer options, e.g. \"address=0.0.0.0,frozen-after=5s\"",
        "OPTIONS"},
    {"no-browser", 0, 0, G_OPTION_ARG_NONE, &no_browser,
        "Only print the address", NULL},
    {"sync-test", 0, 0, G_OPTION_ARG_NONE, &sync_test,
        "Measure A/V sync from the test signal (pipeline-monitor "
          "sync-source)", NULL},
    {NULL, 0, 0, 0, NULL, NULL, NULL}
  };
  GOptionContext *context = g_option_context_new ("URI\n\n"
      "Plays a stream or a file with pipeline-monitor on and opens its "
      "page.\nEach video and sound goes to a sink of its own (video-0, "
      "audio-0, ...);\nthe first video and the first sound are pinned. A "
      "stream that stops\nis started again; a file ends the command.\n\n"
      "  pipeline-monitor watch srt://encoder.local:7001\n"
      "  pipeline-monitor watch rtsp://camera.local/stream1\n"
      "  pipeline-monitor watch file:///home/me/video.mp4 --show\n"
      "  pipeline-monitor watch \"srt://:7001?mode=listener\" --sync-test");
  GError *error = NULL;
  Watch w = { 0, };
  const gchar *how;

  g_option_context_add_main_entries (context, entries, NULL);
  if (!g_option_context_parse (context, &argc, &argv, &error)) {
    g_printerr ("pipeline-monitor watch: %s\n", error->message);
    g_error_free (error);
    g_option_context_free (context);
    return 2;
  }
  g_option_context_free (context);
  if (argc != 2) {
    g_printerr ("pipeline-monitor watch: give one URI (see watch --help)\n");
    return 2;
  }
  how = record == NULL || strcmp (record, "problems") == 0 ?
      "record=problems" : strcmp (record, "on") == 0 ? "record=on" :
      strcmp (record, "off") == 0 ? "" : NULL;
  if (how == NULL) {
    g_printerr ("pipeline-monitor watch: --record is problems, on or "
        "off\n");
    return 2;
  }
  /* A path is a file. */
  w.uri = gst_uri_is_valid (argv[1]) ? g_strdup (argv[1]) :
      gst_filename_to_uri (argv[1], NULL);
  if (w.uri == NULL) {
    g_printerr ("pipeline-monitor watch: not a URI or a file: %s\n",
        argv[1]);
    return 2;
  }
  w.file = g_str_has_prefix (w.uri, "file:");
  w.show = show;
  w.sync_test = sync_test;
  w.retry_s = RETRY_FIRST_S;

  pm_tool_find_plugin (program);
  {
    GString *t = g_string_new ("pipeline-monitor(pin=" PIPELINE
        "/video-0:sink+" PIPELINE "/audio-0:sink");

    if (*how != '\0')
      g_string_append_printf (t, ",%s", how);
    if (port > 0)
      g_string_append_printf (t, ",port=%d", port);
    if (sync_test)
      g_string_append (t, ",sync-test=on");
    if (options != NULL && *options != '\0')
      g_string_append_printf (t, ",%s", options);
    g_string_append_c (t, ')');
    tracers = g_string_free (t, FALSE);
  }
  g_setenv ("GST_TRACERS", tracers, TRUE);
  g_free (tracers);
  gst_init (NULL, NULL);
  url = tracer_url ();
  if (url == NULL) {
    g_printerr ("pipeline-monitor watch: the tracer plugin was not found "
        "(set GST_PLUGIN_PATH to its folder)\n");
    gst_deinit ();
    return 1;
  }
  if (!no_browser && !g_app_info_launch_default_for_uri (url, NULL,
          &error)) {
    g_printerr ("pipeline-monitor: cannot start a browser (%s): open the "
        "address yourself\n", error->message);
    g_clear_error (&error);
  }
  g_print ("pipeline-monitor: watching %s\nPress Ctrl+C to stop.\n", w.uri);

  w.loop = g_main_loop_new (NULL, FALSE);
#ifdef G_OS_UNIX
  g_unix_signal_add (SIGINT, quit, w.loop);
  g_unix_signal_add (SIGTERM, quit, w.loop);
#endif
#ifdef G_OS_WIN32
  console_loop = w.loop;
  SetConsoleCtrlHandler (console_event, TRUE);
#endif
  /* From inside the loop: a pipeline that fails at once quits it. */
  w.retry_source = g_idle_add (retry, &w);
  g_main_loop_run (w.loop);

#ifdef G_OS_WIN32
  SetConsoleCtrlHandler (console_event, FALSE);
  console_loop = NULL;
#endif
  if (w.retry_source)
    g_source_remove (w.retry_source);
  stop_pipeline (&w);
  g_main_loop_unref (w.loop);
  g_free (w.uri);
  g_free (url);
  g_free (record);
  g_free (options);
  gst_deinit ();
  return w.exit_code;
}

int
pm_watch_main (int argc, char **argv, const gchar * program)
{
#ifdef __APPLE__
  /* Video windows on macOS need its application loop on the main thread
   * (as gst-launch-1.0 has); this runs on another one. */
  return gst_macos_main (watch_main, argc, argv, (gpointer) program);
#else
  return watch_main (argc, argv, (gpointer) program);
#endif
}
