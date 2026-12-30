/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <gst/gst.h>
#include <gst/gsttracer.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

#include "envelope.h"

/* GST_TRACERS is read once by gst_init(), so each case runs in a child
 * process that sets it first. */

static gchar *
start_tracer (const gchar * tracers)
{
  GList *list, *l;
  gchar *url = NULL;

  g_setenv ("GST_TRACERS", tracers, TRUE);
  gst_init (NULL, NULL);

  list = gst_tracing_get_active_tracers ();
  for (l = list; l != NULL; l = l->next) {
    if (g_strcmp0 (G_OBJECT_TYPE_NAME (l->data),
            "GstPipelineMonitorTracer") == 0)
      g_object_get (l->data, "url", &url, NULL);
  }
  g_list_free_full (list, gst_object_unref);
  g_assert_nonnull (url);
  return url;
}

static guint
url_port (const gchar * url)
{
  GUri *uri = g_uri_parse (url, G_URI_FLAGS_NONE, NULL);
  guint port = g_uri_get_port (uri);

  g_uri_unref (uri);
  return port;
}

/* The default port, or one of the next nine if another program has it. */
static void
assert_default_port (const gchar * url)
{
  guint port = url_port (url);

  g_assert_cmpuint (port, >=, 8765);
  g_assert_cmpuint (port, <, 8775);
}

static void
run_in_subprocess (void)
{
  g_test_trap_subprocess (NULL, 0, G_TEST_SUBPROCESS_INHERIT_STDERR);
  g_test_trap_assert_passed ();
}

static void
test_ui_dir (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-options-XXXXXX", NULL);
    gchar *file = g_build_filename (dir, "app.js", NULL);
    /* Quoted with forward slashes: the option syntax cannot take a bare
     * Windows path (backslashes, short names with '~'). */
    gchar *path = g_strdelimit (g_strdup (dir), "\\", '/');
    gchar *tracers = g_strdup_printf ("pipeline-monitor(port=0,ui-dir=\"%s\")",
        path);
    SoupSession *session = soup_session_new ();
    SoupMessage *msg;
    GBytes *body;
    gchar *url, *app;

    g_assert_true (g_file_set_contents (file, "// from ui-dir", -1, NULL));
    url = start_tracer (tracers);
    g_assert_cmpuint (url_port (url), !=, 0);

    app = g_strconcat (url, "app.js", NULL);
    msg = soup_message_new ("GET", app);
    body = soup_session_send_and_read (session, msg, NULL, NULL);
    g_assert_cmpuint (soup_message_get_status (msg), ==, 200);
    g_assert_cmpmem (g_bytes_get_data (body, NULL), g_bytes_get_size (body),
        "// from ui-dir", 14);

    g_bytes_unref (body);
    g_object_unref (msg);
    g_object_unref (session);
    g_unlink (file);
    g_rmdir (dir);
    g_free (app);
    g_free (url);
    g_free (tracers);
    g_free (path);
    g_free (file);
    g_free (dir);
    return;
  }
  run_in_subprocess ();
}

static void
test_ui_dir_missing (void)
{
  if (g_test_subprocess ()) {
    gchar *url = start_tracer ("pipeline-monitor(port=0,ui-dir=pm-no-such-dir)");

    g_free (url);
    return;
  }
  g_test_trap_subprocess (NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stderr ("*ui-dir 'pm-no-such-dir' is not a folder*");
}

static void
test_log_off (void)
{
  if (g_test_subprocess ()) {
    gchar *url = start_tracer ("pipeline-monitor(port=0,log=false)");
    gchar *log_url = g_strconcat (url, "api/log", NULL);
    GstElement *element = gst_element_factory_make ("identity", NULL);
    GError *error = g_error_new_literal (GST_CORE_ERROR,
        GST_CORE_ERROR_FAILED, "ignored");
    SoupSession *session = soup_session_new ();
    SoupMessage *msg = soup_message_new ("GET", log_url);
    GBytes *body;
    gchar *text;

    gst_element_post_message (element,
        gst_message_new_warning (GST_OBJECT (element), error, NULL));
    body = soup_session_send_and_read (session, msg, NULL, NULL);
    text = without_envelope (g_strndup (g_bytes_get_data (body, NULL),
            g_bytes_get_size (body)), "log");
    g_assert_cmpstr (text, ==, "{\"enabled\":false,\"seq\":0,\"entries\":[]}");
    g_free (text);

    g_bytes_unref (body);
    g_object_unref (msg);
    g_object_unref (session);
    g_error_free (error);
    gst_object_unref (element);
    g_free (log_url);
    g_free (url);
    return;
  }
  run_in_subprocess ();
}

static void
test_port_out_of_range (void)
{
  if (g_test_subprocess ()) {
    gchar *url = start_tracer ("pipeline-monitor(port=99999)");

    assert_default_port (url);
    g_free (url);
    return;
  }
  run_in_subprocess ();
}

static void
test_port_not_a_number (void)
{
  if (g_test_subprocess ()) {
    gchar *url = start_tracer ("pipeline-monitor(port=abc)");

    assert_default_port (url);
    g_free (url);
    return;
  }
  run_in_subprocess ();
}

static void
test_unparsable_options (void)
{
  if (g_test_subprocess ()) {
    gchar *url = start_tracer ("pipeline-monitor(port 9000)");

    assert_default_port (url);
    g_free (url);
    return;
  }
  run_in_subprocess ();
}

/* A plain WebSocket client on its own thread: connects to the port after
 * a delay, then collects the text of every message until the server
 * closes. Enough for the server's unmasked, unfragmented messages. */
typedef struct
{
  guint port;
  guint delay_ms;
  GString *received;
} PageThread;

static gboolean
read_all (GInputStream * in, guint8 * buf, gsize size)
{
  gsize got = 0;

  return g_input_stream_read_all (in, buf, size, &got, NULL, NULL) &&
      got == size;
}

static gpointer
page_thread (gpointer data)
{
  PageThread *page = data;
  GSocketClient *client = g_socket_client_new ();
  GSocketConnection *conn = NULL;
  GInputStream *in;
  gchar *request;
  gint tries;

  g_usleep (page->delay_ms * 1000);
  for (tries = 0; tries < 100 && conn == NULL; tries++) {
    conn = g_socket_client_connect_to_host (client, "127.0.0.1", page->port,
        NULL, NULL);
    if (conn == NULL)
      g_usleep (50 * 1000);
  }
  g_assert_nonnull (conn);
  request = g_strdup_printf ("GET /ws HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
      "Upgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n\r\n", page->port);
  g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM
          (conn)), request, strlen (request), NULL, NULL, NULL);
  g_free (request);

  /* Skip the response headers, then read frames until the end. */
  in = g_io_stream_get_input_stream (G_IO_STREAM (conn));
  {
    guint8 c;
    gint newlines = 0;

    while (newlines < 2 && read_all (in, &c, 1))
      newlines = c == '\n' ? newlines + 1 : c == '\r' ? newlines : 0;
  }
  while (TRUE) {
    guint8 head[2], ext[8];
    guint64 len;
    gchar *payload;

    if (!read_all (in, head, 2))
      break;
    len = head[1] & 0x7f;
    if (len == 126) {
      if (!read_all (in, ext, 2))
        break;
      len = (ext[0] << 8) | ext[1];
    } else if (len == 127) {
      guint i;

      if (!read_all (in, ext, 8))
        break;
      for (len = 0, i = 0; i < 8; i++)
        len = (len << 8) | ext[i];
    }
    payload = g_malloc (len + 1);
    if (!read_all (in, (guint8 *) payload, len)) {
      g_free (payload);
      break;
    }
    payload[len] = '\0';
    /* Text frames only; a close frame ends it. */
    if ((head[0] & 0x0f) == 0x8) {
      g_free (payload);
      break;
    }
    g_string_append (page->received, payload);
    g_string_append_c (page->received, '\n');
    g_free (payload);
  }
  g_object_unref (conn);
  g_object_unref (client);
  return NULL;
}

static guint
free_port (void)
{
  GSocket *socket = g_socket_new (G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
      G_SOCKET_PROTOCOL_TCP, NULL);
  GInetAddress *loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  GSocketAddress *address = g_inet_socket_address_new (loopback, 0);
  GSocketAddress *bound;
  guint port;

  g_assert_true (g_socket_bind (socket, address, FALSE, NULL));
  bound = g_socket_get_local_address (socket, NULL);
  port = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (bound));
  g_object_unref (bound);
  g_object_unref (address);
  g_object_unref (loopback);
  g_object_unref (socket);
  return port;
}

/* wait=true holds gst_init until a page connects. */
static void
test_wait (void)
{
  if (g_test_subprocess ()) {
    PageThread page = { free_port (), 300, g_string_new (NULL) };
    gchar *tracers = g_strdup_printf ("pipeline-monitor(port=%u,wait=true)",
        page.port);
    gint64 before = g_get_monotonic_time ();
    GThread *thread = g_thread_new ("page", page_thread, &page);
    gchar *url = start_tracer (tracers);

    /* gst_init returned only once the page was there: the page connects
     * after its delay. */
    g_assert_cmpint (g_get_monotonic_time () - before, >=,
        page.delay_ms * G_TIME_SPAN_MILLISECOND);
    g_assert_cmpuint (url_port (url), ==, page.port);
    gst_deinit ();
    g_thread_join (thread);
    g_string_free (page.received, TRUE);
    g_free (url);
    g_free (tracers);
    return;
  }
  run_in_subprocess ();
}

/* A pipeline fails and the program ends: the page gets the problem and
 * "bye" before the connection closes. */
static void
test_final_state (void)
{
  if (g_test_subprocess ()) {
    PageThread page = { free_port (), 0, g_string_new (NULL) };
    gchar *tracers = g_strdup_printf ("pipeline-monitor(port=%u,wait=true)",
        page.port);
    GThread *thread = g_thread_new ("page", page_thread, &page);
    GstElement *pipeline, *filter;
    GstCaps *video;
    GstBus *bus;
    GstMessage *msg;

    g_free (start_tracer (tracers));
    /* Linked first, impossible caps set afterwards: the source cannot
     * negotiate when it starts. */
    pipeline = gst_parse_launch ("audiotestsrc ! capsfilter name=f ! "
        "fakesink", NULL);
    filter = gst_bin_get_by_name (GST_BIN (pipeline), "f");
    video = gst_caps_from_string ("video/x-raw");
    g_object_set (filter, "caps", video, NULL);
    gst_caps_unref (video);
    gst_object_unref (filter);
    gst_element_set_state (pipeline, GST_STATE_PLAYING);
    bus = gst_element_get_bus (pipeline);
    msg = gst_bus_timed_pop_filtered (bus, 5 * GST_SECOND,
        GST_MESSAGE_ERROR);
    g_assert_nonnull (msg);
    gst_message_unref (msg);
    gst_object_unref (bus);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();

    g_thread_join (thread);
    g_assert_nonnull (strstr (page.received->str, "\"type\":\"findings\""));
    g_assert_nonnull (strstr (page.received->str, "not-negotiated"));
    g_assert_nonnull (strstr (page.received->str, "{\"type\":\"bye\","));
    g_string_free (page.received, TRUE);
    g_free (tracers);
    return;
  }
  run_in_subprocess ();
}

/* A page's view (its pins and charts) sent as one WebSocket message, as
 * the page does; the server has it once this returns. */
#define TEST_VIEW "{\"pins\":[{\"path\":\"pipeline1/fr-queue:src\"}]," \
  "\"charts\":[{\"name\":\"fill\",\"series\":" \
  "[\"queue|pipeline1/fr-queue|0|buffers\"]}]}"

static void
send_view (const gchar * url)
{
  GSocketClient *client = g_socket_client_new ();
  GSocketConnection *conn = g_socket_client_connect_to_host (client,
      "127.0.0.1", url_port (url), NULL, NULL);
  GOutputStream *out;
  GInputStream *in;
  gchar *request, *text = g_strdup_printf ("{\"type\":\"view\",\"view\":%s}",
      TEST_VIEW);
  gsize len = strlen (text);
  guint8 head[8] = { 0x81, 0x80 | 126, len >> 8, len & 0xff, 0, 0, 0, 0 };
  guint8 c;
  gint newlines = 0;

  g_assert_nonnull (conn);
  g_assert_cmpuint (len, >=, 126);
  out = g_io_stream_get_output_stream (G_IO_STREAM (conn));
  in = g_io_stream_get_input_stream (G_IO_STREAM (conn));
  request = g_strdup_printf ("GET /ws HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
      "Upgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n\r\n", url_port (url));
  g_output_stream_write_all (out, request, strlen (request), NULL, NULL,
      NULL);
  while (newlines < 2 && read_all (in, &c, 1))
    newlines = c == '\n' ? newlines + 1 : c == '\r' ? newlines : 0;
  /* A client's frame is masked: with a key of zeros, the text as it is. */
  g_output_stream_write_all (out, head, sizeof (head), NULL, NULL, NULL);
  g_output_stream_write_all (out, text, len, NULL, NULL, NULL);
  g_usleep (500 * G_TIME_SPAN_MILLISECOND);
  g_object_unref (conn);
  g_object_unref (client);
  g_free (request);
  g_free (text);
}

/* record=on records from the start into the given folder; the program's
 * end closes the recording. */
/* The recordings in dir saved around a problem: their names, sorted. */
static GPtrArray *
problem_files (const gchar * dir)
{
  GPtrArray *names = g_ptr_array_new_with_free_func (g_free);
  GDir *folder = g_dir_open (dir, 0, NULL);
  const gchar *name;

  while (folder != NULL && (name = g_dir_read_name (folder)) != NULL)
    if (strstr (name, "-problem-") != NULL &&
        g_str_has_suffix (name, ".jsonl"))
      g_ptr_array_add (names, g_strdup (name));
  if (folder != NULL)
    g_dir_close (folder);
  g_ptr_array_sort (names, (GCompareFunc) g_strcmp0);
  return names;
}

static void
remove_dir (const gchar * dir)
{
  GDir *folder = g_dir_open (dir, 0, NULL);
  const gchar *name;

  while (folder != NULL && (name = g_dir_read_name (folder)) != NULL) {
    gchar *path = g_build_filename (dir, name, NULL);

    g_unlink (path);
    g_free (path);
  }
  if (folder != NULL)
    g_dir_close (folder);
  g_rmdir (dir);
}

static gchar *
problems_tracers (const gchar * dir)
{
  /* In GST_TRACERS a backslash escapes: Windows paths use "/". */
  gchar *option = g_strdelimit (g_strdup (dir), "\\", '/');
  gchar *tracers = g_strdup_printf ("pipeline-monitor(port=0,"
      "record=problems,record-last=5s,recordings=\"%s\")", option);

  g_free (option);
  return tracers;
}

static GstPadProbeReturn
hold (GstPad * pad, GstPadProbeInfo * info, gpointer data)
{
  return GST_PAD_PROBE_OK;
}

/* record=problems: data that stops saves the seconds around it, once, as
 * a recording that starts with the whole state; a sink that is only late
 * saves nothing. */
static void
test_record_problems (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-flight-XXXXXX", NULL);
    gchar *tracers = problems_tracers (dir);
    GstElement *pipeline, *late;
    GPtrArray *files;
    gchar *path, *text, *url;
    gint i;

    url = start_tracer (tracers);
    /* A page's pins and charts, kept after it closes: the recording has
     * them. */
    send_view (url);
    g_free (url);
    /* Late only: behind its time, data still moving. */
    late = gst_parse_launch ("videotestsrc is-live=true ! "
        "video/x-raw,framerate=30/1 ! identity sleep-time=50000 ! "
        "fakesink name=fr-late sync=true", NULL);
    gst_element_set_state (late, GST_STATE_PLAYING);
    g_usleep (12 * G_USEC_PER_SEC);
    files = problem_files (dir);
    g_assert_cmpuint (files->len, ==, 0);
    g_ptr_array_unref (files);
    gst_element_set_state (late, GST_STATE_NULL);
    gst_object_unref (late);

    pipeline = gst_parse_launch ("videotestsrc is-live=true ! "
        "video/x-raw,framerate=30/1 ! queue name=fr-queue "
        "max-size-buffers=5 ! identity name=fr-id ! fakesink sync=true",
        NULL);
    gst_element_set_state (pipeline, GST_STATE_PLAYING);
    /* Data held after the queue; slower under sanitizers. */
    {
      GstElement *id = gst_bin_get_by_name (GST_BIN (pipeline), "fr-id");
      GstPad *src = gst_element_get_static_pad (id, "src");

      g_usleep (G_USEC_PER_SEC);
      gst_pad_add_probe (src, GST_PAD_PROBE_TYPE_BLOCK |
          GST_PAD_PROBE_TYPE_BUFFER, hold, NULL, NULL);
      gst_object_unref (src);
      gst_object_unref (id);
    }
    for (i = 0; i < 60; i++) {
      files = problem_files (dir);
      if (files->len > 0)
        break;
      g_ptr_array_unref (files);
      files = NULL;
      g_usleep (G_USEC_PER_SEC / 2);
    }
    g_assert_nonnull (files);
    g_ptr_array_unref (files);
    /* The same problem again: no second file. */
    g_usleep (4 * G_USEC_PER_SEC);
    files = problem_files (dir);
    g_assert_cmpuint (files->len, ==, 1);
    /* Named with the kind of problem it was saved for. */
    g_assert_true (g_str_has_suffix (g_ptr_array_index (files, 0),
            "-problem-blocked.jsonl"));
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);

    path = g_build_filename (dir, g_ptr_array_index (files, 0), NULL);
    g_assert_true (g_file_get_contents (path, &text, NULL, NULL));
    g_assert_true (g_str_has_prefix (text, "{\"format\":"
            "\"pipeline-monitor-recording\",\"version\":1,"
            "\"protocol\":1,\"kind\":\"problem\","));
    g_assert_nonnull (strstr (text,
            "\"reason\":\"Data flow blocked at pipeline1/fr-id:src "));
    g_assert_nonnull (strstr (text, ",\"view\":" TEST_VIEW ","));
    /* It starts with the whole state, the properties too. */
    g_assert_nonnull (strstr (text, "}\n{\"type\":\"graph\","));
    g_assert_nonnull (strstr (text, "\n{\"type\":\"properties\","));
    g_assert_nonnull (strstr (text,
            "\"id\":\"blocked:pipeline1/fr-id:src\""));
    g_assert_true (g_str_has_suffix (text, "\"reason\":\"problem\"}\n"));
    g_free (text);
    g_free (path);
    g_ptr_array_unref (files);
    gst_deinit ();
    remove_dir (dir);
    g_free (tracers);
    g_free (dir);
    return;
  }
  run_in_subprocess ();
}

/* Problem recordings in the folder once there are n (up to timeout_s). */
static guint
wait_problem_files (const gchar * dir, guint n, gint timeout_s)
{
  guint got = 0;
  gint i;

  for (i = 0; i < timeout_s * 2; i++) {
    GPtrArray *files = problem_files (dir);

    got = files->len;
    g_ptr_array_unref (files);
    if (got >= n)
      break;
    g_usleep (G_USEC_PER_SEC / 2);
  }
  return got;
}

/* A stream that stalls (an identity dropping everything) and comes back. */
static void
gate (GstElement * pipeline, gboolean open)
{
  GstElement *g = gst_bin_get_by_name (GST_BIN (pipeline), "fr-gate");

  g_object_set (g, "drop-probability", open ? 0.0f : 1.0f, NULL);
  gst_object_unref (g);
}

static GstElement *
gated_pipeline (void)
{
  GstElement *p = gst_parse_launch ("videotestsrc is-live=true ! "
      "video/x-raw,width=64,height=36,framerate=30/1 ! "
      "identity name=fr-gate ! fakesink sync=true", NULL);

  gst_element_set_state (p, GST_STATE_PLAYING);
  g_usleep (2 * G_USEC_PER_SEC);
  return p;
}

/* A problem that comes back after it was gone for 10 s is saved again;
 * one back within 10 s (flickering) is not. */
static void
test_record_problems_again (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-flight-XXXXXX", NULL);
    gchar *tracers = problems_tracers (dir);
    GstElement *pipeline;

    g_free (start_tracer (tracers));
    pipeline = gated_pipeline ();
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 1, 30), ==, 1);
    gate (pipeline, TRUE);
    g_usleep (12 * G_USEC_PER_SEC);
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 2, 30), ==, 2);
    /* Back for 3 s only, then stalled again: no third. */
    gate (pipeline, TRUE);
    g_usleep (3 * G_USEC_PER_SEC);
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 3, 15), ==, 2);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();
    remove_dir (dir);
    g_free (tracers);
    g_free (dir);
    return;
  }
  run_in_subprocess ();
}

/* Two problems 4 s apart (two streams stalling) are one incident: one
 * file with both. */
static void
test_record_problems_incident (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-flight-XXXXXX", NULL);
    gchar *option = g_strdelimit (g_strdup (dir), "\\", '/');
    gchar *tracers = g_strdup_printf ("pipeline-monitor(port=0,"
        "record=problems,recordings=\"%s\")", option);
    GstElement *pipeline, *g;
    GPtrArray *files;
    gchar *path, *text;
    gint i;

    g_free (start_tracer (tracers));
    pipeline = gst_parse_launch ("videotestsrc is-live=true ! "
        "video/x-raw,width=64,height=36,framerate=30/1 ! "
        "identity name=inc-a ! fakesink sync=true "
        "videotestsrc is-live=true ! "
        "video/x-raw,width=64,height=36,framerate=30/1 ! "
        "identity name=inc-b ! fakesink sync=true", NULL);
    gst_element_set_state (pipeline, GST_STATE_PLAYING);
    g_usleep (2 * G_USEC_PER_SEC);
    for (i = 0; i < 2; i++) {
      g = gst_bin_get_by_name (GST_BIN (pipeline), i ? "inc-b" : "inc-a");
      g_object_set (g, "drop-probability", 1.0f, NULL);
      gst_object_unref (g);
      if (i == 0)
        g_usleep (4 * G_USEC_PER_SEC);
    }
    g_assert_cmpuint (wait_problem_files (dir, 1, 40), ==, 1);
    g_assert_cmpuint (wait_problem_files (dir, 2, 15), ==, 1);
    files = problem_files (dir);
    path = g_build_filename (dir, g_ptr_array_index (files, 0), NULL);
    g_assert_true (g_file_get_contents (path, &text, NULL, NULL));
    g_assert_nonnull (strstr (text, "\"id\":\"stalled:pipeline0/inc-a\""));
    g_assert_nonnull (strstr (text, "\"id\":\"stalled:pipeline0/inc-b\""));
    g_free (text);
    g_free (path);
    g_ptr_array_unref (files);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();
    remove_dir (dir);
    g_free (tracers);
    g_free (option);
    g_free (dir);
    return;
  }
  run_in_subprocess ();
}

/* A tracer option string for record=problems in dir, with more options. */
static gchar *
problems_with (const gchar * dir, const gchar * more)
{
  gchar *option = g_strdelimit (g_strdup (dir), "\\", '/');
  gchar *tracers = g_strdup_printf ("pipeline-monitor(port=0,"
      "record=problems,record-last=5s,%s,recordings=\"%s\")", more, option);

  g_free (option);
  return tracers;
}

/* ignore=KIND:ELEMENT: the problem is not made at all, so not recorded
 * either. */
static void
test_ignore_option (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-flight-XXXXXX", NULL);
    gchar *tracers = problems_with (dir, "ignore=stalled:fr-gate");
    GstElement *pipeline;

    g_free (start_tracer (tracers));
    pipeline = gated_pipeline ();
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 1, 15), ==, 0);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();
    remove_dir (dir);
    g_free (tracers);
    g_free (dir);
    return;
  }
  run_in_subprocess ();
}

/* record-problems-max: no more files than that in a run, said once. */
static void
test_record_problems_max (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-flight-XXXXXX", NULL);
    gchar *tracers = problems_with (dir, "record-problems-max=1");
    GstElement *pipeline;

    g_free (start_tracer (tracers));
    pipeline = gated_pipeline ();
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 1, 30), ==, 1);
    gate (pipeline, TRUE);
    g_usleep (12 * G_USEC_PER_SEC);
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 2, 15), ==, 1);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();
    remove_dir (dir);
    g_free (tracers);
    g_free (dir);
    return;
  }
  g_test_trap_subprocess (NULL, 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stderr ("*problem recordings: limit reached (1,*");
}

/* record-problems-size: once the run's problem recordings reach it, no
 * more, and it says so once. */
static void
test_record_problems_size (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-flight-XXXXXX", NULL);
    gchar *option = g_strdelimit (g_strdup (dir), "\\", '/');
    gchar *tracers = g_strdup_printf ("pipeline-monitor(port=0,"
        "record=problems,record-last=5s,record-problems-size=1K,"
        "recordings=\"%s\")", option);
    GstElement *pipeline;

    g_free (start_tracer (tracers));
    pipeline = gated_pipeline ();
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 1, 30), ==, 1);
    gate (pipeline, TRUE);
    g_usleep (12 * G_USEC_PER_SEC);
    gate (pipeline, FALSE);
    g_assert_cmpuint (wait_problem_files (dir, 2, 15), ==, 1);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();
    remove_dir (dir);
    g_free (tracers);
    g_free (option);
    g_free (dir);
    return;
  }
  g_test_trap_subprocess (NULL, 0, 0);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stderr ("*problem recordings: limit reached (1, 0 MB*");
}

/* An error just before the program ends: saved at its end, not lost. */
static void
test_record_problems_at_end (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-flight-XXXXXX", NULL);
    gchar *tracers = problems_tracers (dir);
    gchar *missing = g_build_filename (dir, "missing.raw", NULL);
    gchar *launch, *path, *text;
    GstElement *pipeline;
    GPtrArray *files;

    g_free (start_tracer (tracers));
    launch = g_strdup_printf ("filesrc name=fr-file location=\"%s\" ! "
        "fakesink", missing);
    g_strdelimit (launch, "\\", '/');
    pipeline = gst_parse_launch (launch, NULL);
    g_assert_cmpint (gst_element_set_state (pipeline, GST_STATE_PLAYING), ==,
        GST_STATE_CHANGE_FAILURE);
    /* Two ticks: the error is seen, its save waits. */
    g_usleep (2 * G_USEC_PER_SEC);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();

    files = problem_files (dir);
    g_assert_cmpuint (files->len, ==, 1);
    path = g_build_filename (dir, g_ptr_array_index (files, 0), NULL);
    g_assert_true (g_file_get_contents (path, &text, NULL, NULL));
    g_assert_nonnull (strstr (text, "\"reason\":\"pipeline0/fr-file: "));
    g_free (text);
    g_free (path);
    g_ptr_array_unref (files);
    remove_dir (dir);
    g_free (launch);
    g_free (missing);
    g_free (tracers);
    g_free (dir);
    return;
  }
  run_in_subprocess ();
}

/* record-last outside 5 s to 10 min: the default, with a warning. */
static void
test_record_last_invalid (void)
{
  if (g_test_subprocess ()) {
    g_free (start_tracer ("pipeline-monitor(port=0,record=problems,"
            "record-last=2s)"));
    gst_deinit ();
    return;
  }
  g_test_trap_subprocess (NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
  g_test_trap_assert_passed ();
  g_test_trap_assert_stderr ("*invalid record-last, using 30 s*");
}

static void
test_record (void)
{
  if (g_test_subprocess ()) {
    gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
    /* In GST_TRACERS a backslash escapes: Windows paths use "/". */
    gchar *option = g_strdelimit (g_strdup (dir), "\\", '/');
    gchar *tracers = g_strdup_printf ("pipeline-monitor(port=0,record=on,"
        "recordings=\"%s\",record-file-max=10M)", option);
    GstElement *pipeline, *late;
    GstBus *bus;
    GstMessage *msg;
    GDir *folder;
    const gchar *name;
    gchar *path, *text, *url;

    url = start_tracer (tracers);
    /* An element outside any bin for more than a round of reading: it is
     * read once it is in the pipeline, under its path there. */
    late = gst_element_factory_make ("queue", "rec-late");
    g_usleep (1500 * G_TIME_SPAN_MILLISECOND);
    /* About 4 s: the properties of new elements are read once a second,
     * also when sanitizers slow it down. */
    pipeline = gst_parse_launch ("videotestsrc is-live=true num-buffers=120 ! "
        "queue name=rec-queue ! fakesink", NULL);
    gst_bin_add (GST_BIN (pipeline), late);
    gst_element_set_state (pipeline, GST_STATE_PLAYING);
    /* A page's view while it records: written in as a "view" message. */
    send_view (url);
    g_free (url);
    bus = gst_element_get_bus (pipeline);
    msg = gst_bus_timed_pop_filtered (bus, 10 * GST_SECOND, GST_MESSAGE_EOS);
    g_assert_nonnull (msg);
    gst_message_unref (msg);
    gst_object_unref (bus);
    gst_element_set_state (pipeline, GST_STATE_NULL);
    gst_object_unref (pipeline);
    gst_deinit ();

    folder = g_dir_open (dir, 0, NULL);
    name = g_dir_read_name (folder);
    g_assert_nonnull (name);
    g_assert_true (g_str_has_prefix (name, "pipeline-monitor-"));
    path = g_build_filename (dir, name, NULL);
    g_assert_true (g_file_get_contents (path, &text, NULL, NULL));
    g_assert_true (g_str_has_prefix (text, "{\"format\":"
            "\"pipeline-monitor-recording\",\"version\":1,"));
    g_assert_nonnull (strstr (text, "\n{\"type\":\"graph\","));
    g_assert_nonnull (strstr (text, "rec-queue"));
    g_assert_nonnull (strstr (text, ",\"view\":" TEST_VIEW "}\n"));
    g_assert_nonnull (strstr (text, "\n{\"type\":\"levels\","));
    /* Elements added after the start get their properties too. */
    {
      gchar **lines = g_strsplit (text, "\n", -1);
      gboolean found = FALSE, found_late = FALSE, unplaced = FALSE;
      guint i;

      for (i = 0; lines[i] != NULL; i++) {
        if (!g_str_has_prefix (lines[i], "{\"type\":\"properties\","))
          continue;
        found |= strstr (lines[i], "\"path\":\"pipeline0/rec-queue\"") != NULL;
        found_late |= strstr (lines[i], "\"path\":\"pipeline0/rec-late\"")
            != NULL;
        unplaced |= strstr (lines[i], "\"path\":\"rec-late\"") != NULL;
      }
      g_assert_true (found);
      g_assert_true (found_late);
      g_assert_false (unplaced);
      g_strfreev (lines);
    }
    g_assert_true (g_str_has_suffix (text, "\"reason\":\"program-ended\"}\n"));
    g_unlink (path);
    g_dir_close (folder);
    g_rmdir (dir);
    g_free (text);
    g_free (path);
    g_free (tracers);
    g_free (option);
    g_free (dir);
    return;
  }
  run_in_subprocess ();
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/options/ui-dir", test_ui_dir);
  g_test_add_func ("/options/ui-dir-missing", test_ui_dir_missing);
  g_test_add_func ("/options/log-off", test_log_off);
  g_test_add_func ("/options/port-out-of-range", test_port_out_of_range);
  g_test_add_func ("/options/port-not-a-number", test_port_not_a_number);
  g_test_add_func ("/options/unparsable", test_unparsable_options);
  g_test_add_func ("/options/wait", test_wait);
  g_test_add_func ("/options/final-state", test_final_state);
  g_test_add_func ("/options/record", test_record);
  g_test_add_func ("/options/record-problems", test_record_problems);
  g_test_add_func ("/options/record-problems-again",
      test_record_problems_again);
  g_test_add_func ("/options/record-problems-incident",
      test_record_problems_incident);
  g_test_add_func ("/options/ignore", test_ignore_option);
  g_test_add_func ("/options/record-problems-max", test_record_problems_max);
  g_test_add_func ("/options/record-problems-size",
      test_record_problems_size);
  g_test_add_func ("/options/record-problems-at-end",
      test_record_problems_at_end);
  g_test_add_func ("/options/record-last-invalid", test_record_last_invalid);

  return g_test_run ();
}
