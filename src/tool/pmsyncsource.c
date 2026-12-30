/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmsyncsource.h"
#include "pmwatch.h"

#include <gst/gst.h>
#include <stdio.h>
#include <string.h>
#ifdef G_OS_UNIX
#include <glib-unix.h>
#endif

/* The encoders tried, in order: the first there is used. */
static const gchar *const video_encoders[] = {
  "x264enc tune=zerolatency speed-preset=veryfast key-int-max=30",
  "openh264enc", "vtenc_h264 realtime=true allow-frame-reordering=false",
  "mfh264enc", NULL
};
static const gchar *const audio_encoders[] = {
  "avenc_aac", "fdkaacenc", "voaacenc", "faac", NULL
};

typedef struct
{
  GMainLoop *loop;
  GstElement *pipeline;
  gboolean file, stopping;
  gint exit_code;
} Source;

/* The first of ENCODERS whose element is there, or NULL. */
static const gchar *
first_there (const gchar * const *encoders)
{
  guint i;

  for (i = 0; encoders[i] != NULL; i++) {
    gchar *name = g_strndup (encoders[i], strcspn (encoders[i], " "));
    GstElementFactory *f = gst_element_factory_find (name);

    g_free (name);
    if (f != NULL) {
      gst_object_unref (f);
      return encoders[i];
    }
  }
  return NULL;
}

static gboolean
on_bus (GstBus * bus, GstMessage * message, gpointer data)
{
  Source *s = data;

  if (GST_MESSAGE_TYPE (message) == GST_MESSAGE_EOS) {
    g_main_loop_quit (s->loop);
  } else if (GST_MESSAGE_TYPE (message) == GST_MESSAGE_ERROR) {
    GError *error;
    gchar *debug;

    gst_message_parse_error (message, &error, &debug);
    g_printerr ("pipeline-monitor sync-source: %s\n", error->message);
    if (debug != NULL)
      g_printerr ("  %s\n", debug);
    g_error_free (error);
    g_free (debug);
    s->exit_code = 1;
    g_main_loop_quit (s->loop);
  }
  return G_SOURCE_CONTINUE;
}

/* Ctrl+C: a file is ended properly (its index written), a stream just
 * stops. */
static gboolean
interrupted (gpointer data)
{
  Source *s = data;

  if (s->file && !s->stopping) {
    s->stopping = TRUE;
    gst_element_send_event (s->pipeline, gst_event_new_eos ());
  } else {
    g_main_loop_quit (s->loop);
  }
  return G_SOURCE_CONTINUE;
}

int
pm_sync_source_main (int argc, char **argv, const gchar * program)
{
  gchar *file = NULL, *framerate = NULL, *size = NULL, *desc;
  gdouble seconds = -1;
  GOptionEntry entries[] = {
    {"file", 0, 0, G_OPTION_ARG_FILENAME, &file,
        "Write an MP4 file (H.264, AAC) instead of sending a stream", "FILE"},
    {"duration", 0, 0, G_OPTION_ARG_DOUBLE, &seconds,
        "How long, in seconds (a file: 120; a stream: until Ctrl+C)", "S"},
    {"framerate", 0, 0, G_OPTION_ARG_STRING, &framerate,
        "Frames per second (default 30/1; 25, 30000/1001, 50...)", "N/D"},
    {"size", 0, 0, G_OPTION_ARG_STRING, &size,
        "Picture size (default 1280x720)", "WxH"},
    {NULL, 0, 0, 0, NULL, NULL, NULL}
  };
  GOptionContext *context = g_option_context_new ("[URI]\n\n"
      "Makes the A/V sync test signal (a white frame and a beep at the "
      "same\nmoments, at irregular gaps), as a file or a live stream, to "
      "feed a\nsystem; then measure what it gives out with\n"
      "pipeline-monitor watch URI --sync-test.\n\n"
      "  pipeline-monitor sync-source --file test.mp4\n"
      "  pipeline-monitor sync-source \"srt://encoder.local:7001\"\n"
      "  pipeline-monitor sync-source udp://239.0.0.1:5004\n"
      "  pipeline-monitor sync-source rtmp://server/live/key\n\n"
      "Streams are MPEG-TS (SRT, UDP) or FLV (RTMP). AAC audio comes out\n"
      "21 ms or more later than its timestamps say (the encoder's start-up\n"
      "delay); a player that does not take it off shows audio that late.");
  GError *error = NULL;
  const gchar *venc, *aenc, *uri = NULL;
  gint width = 1280, height = 720, fps_n = 30, fps_d = 1;
  Source s = { 0, };
  GstElement *mux, *sink;
  GstBus *bus;

  g_option_context_add_main_entries (context, entries, NULL);
  if (!g_option_context_parse (context, &argc, &argv, &error)) {
    g_printerr ("pipeline-monitor sync-source: %s\n", error->message);
    g_error_free (error);
    g_option_context_free (context);
    return 2;
  }
  g_option_context_free (context);
  if ((file == NULL) == (argc != 2)) {
    g_printerr ("pipeline-monitor sync-source: give a URI or --file (see "
        "sync-source --help)\n");
    return 2;
  }
  if (argc == 2)
    uri = argv[1];
  if ((size != NULL && (sscanf (size, "%dx%d", &width, &height) != 2 ||
              width < 16 || height < 16 || width > 8192 || height > 8192)) ||
      (framerate != NULL && sscanf (framerate, "%d/%d", &fps_n, &fps_d) < 1) ||
      fps_n < 1 || fps_d < 1 || fps_n > 240 * fps_d) {
    g_printerr ("pipeline-monitor sync-source: --size is WxH (1280x720), "
        "--framerate N/D (30/1)\n");
    return 2;
  }
  if (uri != NULL && !gst_uri_is_valid (uri)) {
    g_printerr ("pipeline-monitor sync-source: not a URI: %s\n", uri);
    return 2;
  }
  if (file != NULL && seconds < 0)
    seconds = 120;
  s.file = file != NULL;

  pm_tool_find_plugin (program);
  /* The signal is made here, not watched. */
  g_unsetenv ("GST_TRACERS");
  gst_init (NULL, NULL);
  {
    GstElementFactory *f = gst_element_factory_find ("pmsyncsrc");

    if (f == NULL) {
      g_printerr ("pipeline-monitor sync-source: the plugin was not found "
          "(set GST_PLUGIN_PATH to its folder)\n");
      return 1;
    }
    gst_object_unref (f);
  }
  venc = first_there (video_encoders);
  aenc = first_there (audio_encoders);
  if (venc == NULL || aenc == NULL) {
    g_printerr ("pipeline-monitor sync-source: no %s encoder (one of x264enc, "
        "openh264enc, vtenc_h264, mfh264enc; avenc_aac, fdkaacenc, voaacenc, "
        "faac): install GStreamer's ugly, bad or libav plugins\n",
        venc == NULL ? "H.264" : "AAC");
    return 1;
  }

  /* Encoded, then muxed into what the file or the URI needs. */
  {
    gboolean rtmp = uri != NULL && (g_str_has_prefix (uri, "rtmp:") ||
        g_str_has_prefix (uri, "rtmps:"));
    gchar *until = seconds >= 0 ? g_strdup_printf (" duration=%"
        G_GUINT64_FORMAT, (guint64) (seconds * GST_SECOND)) : g_strdup ("");

    desc = g_strdup_printf ("pmsyncsrc name=s is-live=%s framerate=%d/%d%s "
        "s.video ! video/x-raw,width=%d,height=%d ! videoconvert ! %s ! "
        "h264parse config-interval=-1 ! queue ! %s name=mux s.audio ! "
        "audioconvert ! audioresample ! %s ! aacparse ! queue ! mux.",
        s.file ? "false" : "true", fps_n, fps_d, until, width, height, venc,
        s.file ? "mp4mux" : rtmp ? "flvmux streamable=true" :
        "mpegtsmux alignment=7", aenc);
    g_free (until);
  }
  s.pipeline = gst_parse_launch (desc, &error);
  g_free (desc);
  if (s.pipeline == NULL) {
    g_printerr ("pipeline-monitor sync-source: %s\n", error->message);
    g_error_free (error);
    return 1;
  }
  sink = s.file ? gst_element_factory_make ("filesink", NULL) :
      gst_element_make_from_uri (GST_URI_SINK, uri, NULL, &error);
  if (sink == NULL) {
    g_printerr ("pipeline-monitor sync-source: cannot send to %s (%s)\n",
        uri, error ? error->message : "no element for it");
    g_clear_error (&error);
    gst_object_unref (s.pipeline);
    return 1;
  }
  if (s.file)
    g_object_set (sink, "location", file, NULL);
  mux = gst_bin_get_by_name (GST_BIN (s.pipeline), "mux");
  gst_bin_add (GST_BIN (s.pipeline), sink);
  gst_element_link (mux, sink);
  gst_object_unref (mux);

  s.loop = g_main_loop_new (NULL, FALSE);
  bus = gst_element_get_bus (s.pipeline);
  gst_bus_add_watch (bus, on_bus, &s);
  gst_object_unref (bus);
#ifdef G_OS_UNIX
  g_unix_signal_add (SIGINT, interrupted, &s);
  g_unix_signal_add (SIGTERM, interrupted, &s);
#endif
  if (gst_element_set_state (s.pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    g_printerr ("pipeline-monitor sync-source: cannot start (%s)\n",
        s.file ? file : uri);
    s.exit_code = 1;
  } else {
    g_print ("pipeline-monitor sync-source: %s %s, %dx%d at %d/%d fps "
        "(%.*s, %.*s)%s\n", s.file ? "writing" : "sending to",
        s.file ? file : uri, width, height, fps_n, fps_d,
        (int) strcspn (venc, " "), venc, (int) strcspn (aenc, " "), aenc,
        s.file ? "" : "; Ctrl+C to stop");
    g_main_loop_run (s.loop);
  }
  gst_element_set_state (s.pipeline, GST_STATE_NULL);
  if (s.file && s.exit_code == 0)
    g_print ("pipeline-monitor sync-source: %s written\n", file);
  gst_object_unref (s.pipeline);
  g_main_loop_unref (s.loop);
  g_free (file);
  g_free (framerate);
  g_free (size);
  gst_deinit ();
  return s.exit_code;
}
