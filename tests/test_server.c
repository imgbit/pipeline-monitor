/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <gst/gst.h>
#include <gst/audio/audio.h>
#include <gst/gsttracer.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef G_OS_WIN32
#include <sys/utime.h>
#else
#include <utime.h>
#endif
#ifdef G_OS_UNIX
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "envelope.h"
#include "pmrecorder.h"
#include "pmflight.h"
#include "pmpadlog.h"
#include "pmtransport.h"

#include <gst/video/video.h>
#include "pmserver.h"

static gboolean has_elements (const gchar * first, ...);

static gchar *pad_finding (const gchar * kind, const gchar * element,
    const gchar * pad);
static gchar *element_finding (const gchar * kind, const gchar * element);
static JsonNode *parse (const gchar * text);

#define EMPTY_GRAPH "{\"pipelines\":[],\"links\":[],\"threads\":[]}"

static gchar *
tracer_string (const gchar * property)
{
  GList *tracers, *l;
  gchar *value = NULL;

  tracers = gst_tracing_get_active_tracers ();
  for (l = tracers; l != NULL; l = l->next) {
    if (g_strcmp0 (G_OBJECT_TYPE_NAME (l->data),
            "GstPipelineMonitorTracer") == 0)
      g_object_get (l->data, property, &value, NULL);
  }
  g_list_free_full (tracers, gst_object_unref);
  g_assert_nonnull (value);
  return value;
}

static gchar *
server_url (const gchar * path)
{
  gchar *base = tracer_string ("url");
  gchar *url = g_strconcat (base, path, NULL);

  g_free (base);
  return url;
}

static GstElement *
start_pipeline (const gchar * description)
{
  GError *error = NULL;
  GstElement *pipeline = gst_parse_launch (description, &error);

  g_assert_no_error (error);
  g_assert_cmpint (gst_element_set_state (pipeline, GST_STATE_PLAYING), !=,
      GST_STATE_CHANGE_FAILURE);
  g_assert_cmpint (gst_element_get_state (pipeline, NULL, NULL,
          5 * GST_SECOND), ==, GST_STATE_CHANGE_SUCCESS);
  return pipeline;
}

static void
stop_pipeline (GstElement * pipeline)
{
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
}

/* Runs the default main context until *done is set or the timeout expires. */
static gboolean
wait_for (gboolean * done)
{
  gint64 deadline = g_get_monotonic_time () + 5 * G_TIME_SPAN_SECOND;

  while (!*done && g_get_monotonic_time () < deadline)
    if (!g_main_context_iteration (NULL, FALSE))
      g_usleep (1000);
  return *done;
}

static guint
get_status (const gchar * path, const gchar * method, const gchar * host,
    gchar ** body, gchar ** content_type)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url (path);
  SoupMessage *msg = soup_message_new (method, url);
  GBytes *bytes;
  GError *error = NULL;
  guint status;

  if (host != NULL)
    soup_message_headers_replace (soup_message_get_request_headers (msg),
        "Host", host);
  bytes = soup_session_send_and_read (session, msg, NULL, &error);
  g_assert_no_error (error);
  status = soup_message_get_status (msg);
  if (body != NULL)
    *body = g_strndup (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes));
  if (content_type != NULL)
    *content_type = g_strdup (soup_message_headers_get_content_type
        (soup_message_get_response_headers (msg), NULL));

  g_bytes_unref (bytes);
  g_object_unref (msg);
  g_free (url);
  g_object_unref (session);
  return status;
}

/* Sends a request line as is; HTTP clients would normalise "..". */
static guint
raw_status (const gchar * base_url, const gchar * path)
{
  GUri *uri = g_uri_parse (base_url, G_URI_FLAGS_NONE, NULL);
  GSocketClient *client = g_socket_client_new ();
  GSocketConnection *conn;
  GDataInputStream *in;
  gchar *request, *line;
  guint status = 0;

  conn = g_socket_client_connect_to_host (client, "127.0.0.1",
      g_uri_get_port (uri), NULL, NULL);
  g_assert_nonnull (conn);
  request = g_strdup_printf ("GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\n"
      "Connection: close\r\n\r\n", path, g_uri_get_port (uri));
  g_output_stream_write_all (g_io_stream_get_output_stream (G_IO_STREAM
          (conn)), request, strlen (request), NULL, NULL, NULL);
  in = g_data_input_stream_new (g_io_stream_get_input_stream (G_IO_STREAM
          (conn)));
  line = g_data_input_stream_read_line (in, NULL, NULL, NULL);
  if (line != NULL && g_str_has_prefix (line, "HTTP/1.1 "))
    status = atoi (line + strlen ("HTTP/1.1 "));

  g_free (line);
  g_object_unref (in);
  g_free (request);
  g_object_unref (conn);
  g_object_unref (client);
  g_uri_unref (uri);
  return status;
}

static void
test_url (void)
{
  gchar *url = tracer_string ("url");

  g_assert_true (g_str_has_prefix (url, "http://127.0.0.1:"));
  g_assert_true (g_str_has_suffix (url, "/"));
  g_assert_cmpstr (url, !=, "http://127.0.0.1:0/");
  g_free (url);
}

static void
test_http (void)
{
  GstElement *pipeline;
  gchar *body, *type;

  g_assert_cmpuint (get_status ("", "GET", NULL, &body, &type), ==, 200);
  g_assert_cmpstr (type, ==, "text/html");
  g_assert_nonnull (strstr (body, "<script type=\"module\" src=\"app.js\">"));
  g_free (body);
  g_free (type);

  g_assert_cmpuint (get_status ("api/graph", "GET", NULL, &body, &type), ==,
      200);
  g_assert_cmpstr (type, ==, "application/json");
  body = without_envelope (body, "graph");
  g_assert_cmpstr (body, ==, EMPTY_GRAPH);
  g_free (body);
  g_free (type);

  pipeline = start_pipeline ("fakesrc ! queue ! fakesink name=http-sink");
  g_assert_cmpuint (get_status ("api/graph", "GET", NULL, &body, NULL), ==,
      200);
  g_assert_nonnull (strstr (body, "\"name\":\"http-sink\""));
  g_free (body);
  stop_pipeline (pipeline);

  g_assert_cmpuint (get_status ("nope", "GET", NULL, NULL, NULL), ==, 404);
  g_assert_cmpuint (get_status ("api/graph", "POST", NULL, NULL, NULL), ==,
      405);
}

static void
test_ui_files (void)
{
  const gchar *scripts[] = { "app.js", "layout.js", "render.js", "panel.js",
    "log.js", "caps.js", "tooltip.js",
    "vendor/elkjs/elk-api.js", "vendor/elkjs/elk-worker.min.js"
  };
  gchar *body, *type, *url;
  guint i;

  for (i = 0; i < G_N_ELEMENTS (scripts); i++) {
    g_assert_cmpuint (get_status (scripts[i], "GET", NULL, &body, &type), ==,
        200);
    g_assert_cmpstr (type, ==, "text/javascript");
    g_assert_cmpuint (strlen (body), >, 100);
    g_free (body);
    g_free (type);
  }
  g_assert_cmpuint (get_status ("style.css", "GET", NULL, NULL, &type), ==,
      200);
  g_assert_cmpstr (type, ==, "text/css");
  g_free (type);
  g_assert_cmpuint (get_status ("icon.svg", "GET", NULL, NULL, &type), ==,
      200);
  g_assert_cmpstr (type, ==, "image/svg+xml");
  g_free (type);

  g_assert_cmpuint (get_status ("missing.js", "GET", NULL, NULL, NULL), ==,
      404);
  g_assert_cmpuint (get_status ("index.html.bak", "GET", NULL, NULL, NULL),
      ==, 404);

  url = tracer_string ("url");
  g_assert_cmpuint (raw_status (url, "/../meson.build"), ==, 404);
  /* libsoup removes dot segments, so this is just /app.js */
  g_assert_cmpuint (raw_status (url, "/vendor/../app.js"), ==, 200);
  g_assert_cmpuint (raw_status (url, "/.hidden.js"), ==, 404);
  g_assert_cmpuint (raw_status (url, "//app.js"), ==, 404);
  g_free (url);
}

static void
test_ui_dir (void)
{
  gchar *dir = g_dir_make_tmp ("pm-ui-XXXXXX", NULL);
  gchar *parent_file = g_build_filename (dir, "..", "pm-secret.js", NULL);
  gchar *file = g_build_filename (dir, "app.js", NULL);
  PmModel *model = pm_model_new ();
  PmServer *server;
  SoupSession *session = soup_session_new ();
  SoupMessage *msg;
  GBytes *bytes;
  gchar *url;

  g_assert_true (g_file_set_contents (file, "console.log('dev')", -1, NULL));
  g_assert_true (g_file_set_contents (parent_file, "secret", -1, NULL));
  server = pm_server_new (model, 0, dir, NULL);

  url = g_strconcat (pm_server_get_url (server), "app.js", NULL);
  msg = soup_message_new ("GET", url);
  bytes = soup_session_send_and_read (session, msg, NULL, NULL);
  g_assert_cmpuint (soup_message_get_status (msg), ==, 200);
  g_assert_cmpmem (g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes),
      "console.log('dev')", 18);
  g_bytes_unref (bytes);
  g_object_unref (msg);
  g_free (url);

  g_assert_cmpuint (raw_status (pm_server_get_url (server),
          "/../pm-secret.js"), ==, 404);

  pm_server_free (server);
  pm_model_free (model);
  g_object_unref (session);
  g_unlink (parent_file);
  g_unlink (file);
  g_rmdir (dir);
  g_free (parent_file);
  g_free (file);
  g_free (dir);
}

static void
test_host_check (void)
{
  gchar *url = tracer_string ("url");
  const gchar *port = strrchr (url, ':');
  gchar *localhost = g_strdup_printf ("localhost%.*s",
      (int) strlen (port) - 1, port);

  g_assert_cmpuint (get_status ("api/graph", "GET", "evil.example", NULL,
          NULL), ==, 403);
  g_assert_cmpuint (get_status ("api/graph", "GET", "127.0.0.1", NULL,
          NULL), ==, 403);
  g_assert_cmpuint (get_status ("api/graph", "GET", localhost, NULL,
          NULL), ==, 200);
  g_free (localhost);
  g_free (url);
}

typedef struct
{
  SoupWebsocketConnection *conn;
  GError *error;
  gboolean connected;
  GQueue messages;
  gboolean got_message;
  /* Shown in the latency log. */
  const gchar *name;
} WsClient;

static void
on_message (SoupWebsocketConnection * conn, gint type, GBytes * message,
    WsClient * client)
{
  g_queue_push_tail (&client->messages, g_strndup (g_bytes_get_data (message,
              NULL), g_bytes_get_size (message)));
  client->got_message = TRUE;
}

static void
on_connected (GObject * session, GAsyncResult * result, gpointer user_data)
{
  WsClient *client = user_data;

  client->conn = soup_session_websocket_connect_finish (SOUP_SESSION (session),
      result, &client->error);
  if (client->conn != NULL)
    g_signal_connect (client->conn, "message", G_CALLBACK (on_message),
        client);
  client->connected = TRUE;
}

static void
ws_connect (WsClient * client, SoupSession * session, const gchar * url,
    const gchar * origin)
{
  SoupMessage *msg = soup_message_new ("GET", url);

  memset (client, 0, sizeof (*client));
  g_queue_init (&client->messages);
  soup_session_websocket_connect_async (session, msg, origin, NULL,
      G_PRIORITY_DEFAULT, NULL, on_connected, client);
  g_assert_true (wait_for (&client->connected));
  g_object_unref (msg);
}

static void
ws_disconnect (WsClient * client)
{
  g_clear_object (&client->conn);
  g_clear_error (&client->error);
  g_queue_clear_full (&client->messages, g_free);
}

/* The next message of the given type; other messages are skipped. */
static gchar *
ws_next (WsClient * client, const gchar * type)
{
  gchar *prefix = g_strdup_printf ("{\"type\":\"%s\",", type);
  gchar *message = NULL;
  /* Other messages keep coming: give up after a while, do not hang (long
   * enough for sanitizer builds on slow machines). */
  gint64 end = g_get_monotonic_time () + 30 * G_USEC_PER_SEC;

  while (message == NULL) {
    if (g_get_monotonic_time () > end)
      g_error ("no \"%s\" message", type);
    if (g_queue_is_empty (&client->messages)) {
      client->got_message = FALSE;
      g_assert_true (wait_for (&client->got_message));
    }
    message = g_queue_pop_head (&client->messages);
    if (!g_str_has_prefix (message, prefix))
      g_clear_pointer (&message, g_free);
  }
  g_free (prefix);
  return message;
}

/* Waits for the next graph message and checks whether it mentions needle. */
static gboolean
ws_next_graph_has (WsClient * client, const gchar * needle)
{
  gchar *message = without_envelope (ws_next (client, "graph"), "graph");
  gboolean found;

  found = strstr (message, needle) != NULL;
  g_free (message);
  return found;
}

static void
post_warning (GstElement * element, const gchar * text)
{
  GError *error = g_error_new_literal (GST_CORE_ERROR, GST_CORE_ERROR_FAILED,
      text);

  gst_element_post_message (element,
      gst_message_new_warning (GST_OBJECT (element), error, NULL));
  g_error_free (error);
}

/* After connecting, only new or repeated entries are sent. */
static void
test_websocket_log (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstElement *element = gst_element_factory_make ("identity", "ws-log");
  GstBus *bus = gst_element_get_bus (pipeline);
  WsClient client;
  gchar *message;
  JsonNode *root;

  gst_bus_set_flushing (bus, TRUE);
  gst_bin_add (GST_BIN (pipeline), element);

  ws_connect (&client, session, url, NULL);
  g_assert_no_error (client.error);
  message = without_envelope (ws_next (&client, "log"), "log");
  g_assert_true (g_str_has_prefix (message, "{\"enabled\":true,"));
  g_free (message);

  post_warning (element, "ws first");
  message = ws_next (&client, "log");
  g_assert_nonnull (strstr (message, "\"text\":\"ws first\""));
  g_assert_nonnull (strstr (message, "\"count\":1,"));
  /* Times on the wall clock are µs since 1970 (2026: about 1.8e15). */
  root = parse (message);
  g_assert_cmpint (json_object_get_int_member (json_array_get_object_element
          (json_object_get_array_member (json_node_get_object (root),
                  "entries"), 0), "first"), >, G_GINT64_CONSTANT (1000000000000000));
  json_node_unref (root);
  g_free (message);

  post_warning (element, "ws second");
  message = ws_next (&client, "log");
  g_assert_nonnull (strstr (message, "\"text\":\"ws second\""));
  g_assert_null (strstr (message, "ws first"));
  g_free (message);

  post_warning (element, "ws first");
  message = ws_next (&client, "log");
  g_assert_nonnull (strstr (message, "\"text\":\"ws first\""));
  g_assert_nonnull (strstr (message, "\"count\":2,"));
  g_assert_null (strstr (message, "ws second"));
  g_free (message);

  ws_disconnect (&client);
  gst_object_unref (bus);
  gst_object_unref (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* Text that is not valid UTF-8 (GStreamer passes it on) still reaches the
 * page, with replacement characters. */
static void
test_invalid_utf8 (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = gst_pipeline_new (NULL);
  GstElement *element = gst_element_factory_make ("identity", "utf8-log");
  GstBus *bus = gst_element_get_bus (pipeline);
  WsClient client;
  gchar *message, *body;
  JsonNode *root;

  gst_bus_set_flushing (bus, TRUE);
  gst_bin_add (GST_BIN (pipeline), element);

  ws_connect (&client, session, url, NULL);
  g_free (ws_next (&client, "log"));
  post_warning (element, "bad \xff text");
  message = ws_next (&client, "log");
  g_assert_true (g_utf8_validate (message, -1, NULL));
  g_assert_nonnull (strstr (message, "\"text\":\"bad \xef\xbf\xbd text\""));
  g_free (message);

  g_assert_cmpuint (get_status ("api/log", "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  g_assert_true (g_utf8_validate (body, -1, NULL));
  root = parse (body);
  json_node_unref (root);
  g_free (body);

  ws_disconnect (&client);
  gst_object_unref (bus);
  gst_object_unref (pipeline);
  g_free (url);
  g_object_unref (session);
}

static void
test_websocket (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline;
  WsClient client;

  ws_connect (&client, session, url, NULL);
  g_assert_no_error (client.error);
  g_assert_false (ws_next_graph_has (&client, "ws-sink"));

  pipeline = start_pipeline ("fakesrc ! queue ! fakesink name=ws-sink");
  while (!ws_next_graph_has (&client, "\"ws-sink\""));

  stop_pipeline (pipeline);
  while (ws_next_graph_has (&client, "\"ws-sink\""));

  ws_disconnect (&client);
  g_free (url);
  g_object_unref (session);
}

static void
test_origin_check (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  gchar *base = tracer_string ("url");
  gchar *own = g_strndup (base, strlen (base) - 1);
  WsClient client;

  ws_connect (&client, session, url, "http://evil.example");
  g_assert_null (client.conn);
  g_assert_nonnull (client.error);
  ws_disconnect (&client);

  ws_connect (&client, session, url, own);
  g_assert_no_error (client.error);
  g_assert_nonnull (client.conn);
  ws_disconnect (&client);

  g_free (own);
  g_free (base);
  g_free (url);
  g_object_unref (session);
}

static void
test_port_fallback (void)
{
  GSocketListener *listener = g_socket_listener_new ();
  GInetAddress *loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  GSocketAddress *address = g_inet_socket_address_new (loopback, 0);
  GSocketAddress *bound = NULL;
  PmModel *model = pm_model_new ();
  PmServer *server;
  GError *error = NULL;
  guint busy;
  gchar *expected;

  g_socket_listener_add_address (listener, address, G_SOCKET_TYPE_STREAM,
      G_SOCKET_PROTOCOL_TCP, NULL, (GSocketAddress **) & bound, &error);
  g_assert_no_error (error);
  busy = g_inet_socket_address_get_port (G_INET_SOCKET_ADDRESS (bound));

  server = pm_server_new (model, busy, NULL, &error);
  g_assert_no_error (error);
  expected = g_strdup_printf ("http://127.0.0.1:%u/", busy);
  g_assert_cmpstr (pm_server_get_url (server), !=, expected);
  g_free (expected);

  pm_server_free (server);
  pm_model_free (model);
  g_object_unref (bound);
  g_object_unref (address);
  g_object_unref (loopback);
  g_socket_listener_close (listener);
  g_object_unref (listener);
}

/* The fallback must stop at the last port and report the failure. */
static void
test_no_free_port (void)
{
  GSocketListener *listener = g_socket_listener_new ();
  GInetAddress *loopback = g_inet_address_new_loopback (G_SOCKET_FAMILY_IPV4);
  GSocketAddress *address = g_inet_socket_address_new (loopback, G_MAXUINT16);
  PmModel *model = pm_model_new ();
  PmServer *server;
  GError *error = NULL;

  /* Fails harmlessly if another program already holds the port. */
  g_socket_listener_add_address (listener, address, G_SOCKET_TYPE_STREAM,
      G_SOCKET_PROTOCOL_TCP, NULL, NULL, NULL);

  server = pm_server_new (model, G_MAXUINT16, NULL, &error);
  g_assert_null (server);
  g_assert_nonnull (error);
  g_error_free (error);

  pm_model_free (model);
  g_object_unref (address);
  g_object_unref (loopback);
  g_socket_listener_close (listener);
  g_object_unref (listener);
}

static void
test_shutdown_with_client (void)
{
  SoupSession *session = soup_session_new ();
  PmModel *model = pm_model_new ();
  PmServer *server = pm_server_new (model, 0, NULL, NULL);
  gchar *url = g_strconcat (pm_server_get_url (server), "ws", NULL);
  WsClient client;

  ws_connect (&client, session, url, NULL);
  g_assert_no_error (client.error);
  g_assert_true (ws_next_graph_has (&client, EMPTY_GRAPH));

  pm_server_free (server);
  pm_model_free (model);

  ws_disconnect (&client);
  g_free (url);
  g_object_unref (session);
}

/* Pad monitoring */

static JsonNode *
parse (const gchar * text)
{
  JsonParser *parser = json_parser_new ();
  JsonNode *root;

  g_assert_true (json_parser_load_from_data (parser, text, -1, NULL));
  root = json_node_copy (json_parser_get_root (parser));
  g_object_unref (parser);
  return root;
}

static gint64
find_pad (JsonObject * element, const gchar * name, const gchar * pad)
{
  JsonArray *list = json_object_get_array_member (element, "pads");
  guint i;

  if (g_strcmp0 (json_object_get_string_member (element, "name"), name) == 0)
    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *p = json_array_get_object_element (list, i);
      if (g_strcmp0 (json_object_get_string_member (p, "name"), pad) == 0)
        return json_object_get_int_member (p, "id");
    }
  list = json_object_get_array_member (element, "children");
  for (i = 0; i < json_array_get_length (list); i++) {
    gint64 id = find_pad (json_array_get_object_element (list, i), name, pad);
    if (id > 0)
      return id;
  }
  return 0;
}

/* The id the page would use for element:pad. */
static gint64
pad_id (const gchar * name, const gchar * pad)
{
  gchar *graph;
  JsonNode *root;
  JsonArray *pipelines;
  gint64 id = 0;
  guint i;

  get_status ("api/graph", "GET", NULL, &graph, NULL);
  root = parse (graph);
  pipelines = json_object_get_array_member (json_node_get_object (root),
      "pipelines");
  for (i = 0; i < json_array_get_length (pipelines) && id == 0; i++)
    id = find_pad (json_array_get_object_element (pipelines, i), name, pad);
  json_node_unref (root);
  g_free (graph);
  g_assert_cmpint (id, >, 0);
  return id;
}

/* The path the graph gives element name, or its pad if pad is not NULL. */
static gchar *
find_path (JsonObject * element, const gchar * name, const gchar * pad)
{
  JsonArray *list = json_object_get_array_member (element, "pads");
  gchar *path = NULL;
  guint i;

  if (g_strcmp0 (json_object_get_string_member (element, "name"), name) == 0) {
    if (pad == NULL)
      return g_strdup (json_object_get_string_member (element, "path"));
    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *p = json_array_get_object_element (list, i);
      if (g_strcmp0 (json_object_get_string_member (p, "name"), pad) == 0)
        return g_strdup (json_object_get_string_member (p, "path"));
    }
  }
  list = json_object_get_array_member (element, "children");
  for (i = 0; i < json_array_get_length (list) && path == NULL; i++)
    path = find_path (json_array_get_object_element (list, i), name, pad);
  return path;
}

static gchar *
graph_path (const gchar * name, const gchar * pad)
{
  gchar *graph, *path = NULL;
  JsonNode *root;
  JsonArray *pipelines;
  guint i;

  get_status ("api/graph", "GET", NULL, &graph, NULL);
  root = parse (graph);
  pipelines = json_object_get_array_member (json_node_get_object (root),
      "pipelines");
  for (i = 0; i < json_array_get_length (pipelines) && path == NULL; i++)
    path = find_path (json_array_get_object_element (pipelines, i), name, pad);
  json_node_unref (root);
  g_free (graph);
  g_assert_nonnull (path);
  return path;
}

static void
ws_send (WsClient * client, const gchar * format, ...)
{
  va_list args;
  gchar *text;

  va_start (args, format);
  text = g_strdup_vprintf (format, args);
  va_end (args);
  soup_websocket_connection_send_text (client->conn, text);
  g_free (text);
}

/* The next pads entry for pad: buffers, or -1 if it is gone. */
static gint64
next_stats (WsClient * client, gint64 pad)
{
  while (TRUE) {
    gchar *message = ws_next (client, "pads");
    JsonNode *root = parse (message);
    JsonArray *pads = json_object_get_array_member (json_node_get_object
        (root), "pads");
    gint64 result = -2;
    guint i;

    for (i = 0; i < json_array_get_length (pads); i++) {
      JsonObject *p = json_array_get_object_element (pads, i);
      if (json_object_get_int_member (p, "pad") != pad)
        continue;
      result = json_object_get_boolean_member_with_default (p, "gone", FALSE)
          ? -1 : json_object_get_int_member (p, "buffers");
    }
    json_node_unref (root);
    g_free (message);
    if (result != -2)
      return result;
  }
}

/* Number of viewers of pad according to /api/pads, 0 if not watched. */
static gint64
viewers (gint64 pad)
{
  gchar *text;
  JsonNode *root;
  JsonArray *pads;
  gint64 n = 0;
  guint i;

  get_status ("api/pads", "GET", NULL, &text, NULL);
  root = parse (text);
  pads = json_object_get_array_member (json_node_get_object (root), "pads");
  for (i = 0; i < json_array_get_length (pads); i++) {
    JsonObject *p = json_array_get_object_element (pads, i);
    if (json_object_get_int_member (p, "pad") == pad)
      n = json_object_get_int_member (p, "viewers");
  }
  json_node_unref (root);
  g_free (text);
  return n;
}

/* Waits up to 2 s for pad to have the given number of viewers. */
static gboolean
wait_viewers (gint64 pad, gint64 expected)
{
  gint tries;

  for (tries = 0; tries < 200; tries++) {
    if (viewers (pad) == expected)
      return TRUE;
    g_main_context_iteration (NULL, FALSE);
    g_usleep (10 * G_TIME_SPAN_MILLISECOND);
  }
  return FALSE;
}

/* The entries of pad from "pad-events" messages for about secs: id ->
 * the latest of each (JsonObject). */
static GHashTable *
collect_pad_events (WsClient * client, gint64 pad, GHashTable * into,
    gdouble secs)
{
  gint64 end = g_get_monotonic_time () + (gint64) (secs * G_USEC_PER_SEC);

  while (g_get_monotonic_time () < end) {
    gchar *message;

    g_main_context_iteration (NULL, FALSE);
    while ((message = g_queue_pop_head (&client->messages)) != NULL) {
      JsonNode *root;
      JsonArray *pads;
      guint i, j;

      if (!g_str_has_prefix (message, "{\"type\":\"pad-events\",")) {
        g_free (message);
        continue;
      }
      root = parse (message);
      pads = json_object_get_array_member (json_node_get_object (root),
          "pads");
      for (i = 0; i < json_array_get_length (pads); i++) {
        JsonObject *p = json_array_get_object_element (pads, i);
        JsonArray *entries;

        if (json_object_get_int_member (p, "pad") != pad)
          continue;
        entries = json_object_get_array_member (p, "entries");
        for (j = 0; j < json_array_get_length (entries); j++) {
          JsonObject *e = json_array_get_object_element (entries, j);
          gint64 *id = g_new (gint64, 1);

          *id = json_object_get_int_member (e, "id");
          g_hash_table_replace (into, id, json_object_ref (e));
        }
      }
      json_node_unref (root);
      g_free (message);
    }
    g_usleep (10 * G_TIME_SPAN_MILLISECOND);
  }
  return into;
}

/* The newest entry of this kind (what, type, dir), or NULL. */
static JsonObject *
pad_event (GHashTable * entries, const gchar * what, const gchar * type,
    const gchar * dir)
{
  GHashTableIter iter;
  gpointer key, value;
  JsonObject *found = NULL;
  gint64 newest = 0;

  g_hash_table_iter_init (&iter, entries);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    JsonObject *e = value;

    if (g_strcmp0 (json_object_get_string_member (e, "what"), what) == 0 &&
        g_strcmp0 (json_object_get_string_member (e, "type"), type) == 0 &&
        g_strcmp0 (json_object_get_string_member (e, "dir"), dir) == 0 &&
        *(gint64 *) key > newest) {
      found = e;
      newest = *(gint64 *) key;
    }
  }
  return found;
}

/* A pinned pad's events and queries: what was on it already, a seek with
 * its flush and new segment, an accept-caps answered "no" (three times:
 * one entry), a query no one answers (refused after a while); not what
 * pipeline-monitor itself asks. */
static void
test_pad_events (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc num-buffers=2000 ! "
      "video/x-raw,width=64,height=48,framerate=100/1 ! "
      "capsfilter name=pe-filter caps=video/x-raw ! fakesink sync=true");
  GstElement *sink = gst_bin_get_by_name (GST_BIN (pipeline), "pe-filter");
  GstPad *in = gst_element_get_static_pad (sink, "sink");
  gint64 pad = pad_id ("pe-filter", "sink");
  GHashTable *entries = g_hash_table_new_full (g_int64_hash, g_int64_equal,
      g_free, (GDestroyNotify) json_object_unref);
  GstCaps *audio = gst_caps_from_string ("audio/x-raw");
  GstQuery *custom;
  JsonObject *e, *info;
  WsClient c;
  gint i;

  ws_connect (&c, session, url, NULL);
  ws_send (&c, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  collect_pad_events (&c, pad, entries, 1.0);
  e = pad_event (entries, "event", "caps", "down");
  g_assert_nonnull (e);
  g_assert_true (json_object_get_boolean_member (e, "sticky"));
  g_assert_nonnull (strstr (json_object_get_string_member (e, "text"),
          "width=(int)64"));
  g_assert_nonnull (pad_event (entries, "event", "stream-start", "down"));
  /* pipeline-monitor asks for position and latency all the time. */
  g_assert_null (pad_event (entries, "query", "position", "down"));
  g_assert_null (pad_event (entries, "query", "latency", "up"));

  for (i = 0; i < 3; i++)
    g_assert_false (gst_pad_query_accept_caps (in, audio));
  custom = gst_query_new_custom (GST_QUERY_CUSTOM,
      gst_structure_new_empty ("pm-test"));
  g_assert_false (gst_pad_query (in, custom));
  gst_query_unref (custom);
  g_assert_true (gst_element_seek_simple (pipeline, GST_FORMAT_TIME,
          GST_SEEK_FLAG_FLUSH, 2 * GST_SECOND));
  collect_pad_events (&c, pad, entries, 2.5);

  e = pad_event (entries, "query", "accept-caps", "down");
  g_assert_nonnull (e);
  g_assert_false (json_object_get_boolean_member (e, "ok"));
  g_assert_cmpint (json_object_get_int_member (e, "count"), ==, 3);
  g_assert_cmpstr (json_object_get_string_member (e, "text"), ==,
      "audio/x-raw");
  e = pad_event (entries, "query", "custom", "down");
  g_assert_nonnull (e);
  g_assert_false (json_object_get_boolean_member (e, "ok"));

  g_assert_nonnull (pad_event (entries, "event", "seek", "up"));
  info = json_object_get_object_member (pad_event (entries, "event", "seek",
          "up"), "info");
  g_assert_cmpint (json_object_get_int_member (info, "start"), ==,
      2 * GST_SECOND);
  g_assert_nonnull (pad_event (entries, "event", "flush-start", "down"));
  g_assert_nonnull (pad_event (entries, "event", "flush-stop", "down"));
  e = pad_event (entries, "event", "segment", "down");
  g_assert_false (json_object_has_member (e, "sticky"));
  info = json_object_get_object_member (e, "info");
  g_assert_cmpint (json_object_get_int_member (info, "start"), ==,
      2 * GST_SECOND);
  g_assert_true (json_object_get_int_member (e, "running") >= 0);

  ws_disconnect (&c);
  g_hash_table_unref (entries);
  gst_caps_unref (audio);
  gst_object_unref (in);
  gst_object_unref (sink);
  stop_pipeline (pipeline);
  g_object_unref (session);
  g_free (url);
}

/* A password in a URI an element answers with (its location) is hidden in
 * pad events, as everywhere in the page. */
static void
test_pad_events_secret (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline, *sink;
  GHashTable *entries;
  GstPad *in;
  GstQuery *q;
  JsonObject *e;
  WsClient c;
  gint64 pad;

  if (!has_elements ("souphttpsrc", NULL)) {
    g_test_skip ("souphttpsrc not installed");
    g_object_unref (session);
    g_free (url);
    return;
  }
  /* Not started: it would try to connect. */
  pipeline = gst_parse_launch ("souphttpsrc name=ps-src "
      "location=http://bob:pa55@127.0.0.1:1/x ! fakesink name=ps-sink", NULL);
  sink = gst_bin_get_by_name (GST_BIN (pipeline), "ps-sink");
  in = gst_element_get_static_pad (sink, "sink");
  pad = pad_id ("ps-src", "src");
  entries = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      (GDestroyNotify) json_object_unref);
  ws_connect (&c, session, url, NULL);
  ws_send (&c, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  collect_pad_events (&c, pad, entries, 0.5);
  q = gst_query_new_uri ();
  g_assert_true (gst_pad_peer_query (in, q));
  gst_query_unref (q);
  collect_pad_events (&c, pad, entries, 1.0);
  e = pad_event (entries, "query", "uri", "up");
  g_assert_nonnull (e);
  g_assert_null (strstr (json_object_get_string_member (e, "text"), "pa55"));
  g_assert_nonnull (strstr (json_object_get_string_member (e, "text"),
          "http://(hidden)@127.0.0.1:1/x"));

  ws_disconnect (&c);
  g_hash_table_unref (entries);
  gst_object_unref (in);
  gst_object_unref (sink);
  gst_object_unref (pipeline);
  g_object_unref (session);
  g_free (url);
}

/* One pad's log on its own: a long text is cut; QoS repeats as one entry
 * with the latest values; what pipeline-monitor's own threads do is left
 * out. */
static gpointer
own_thread_query (gpointer log)
{
  GstQuery *q = gst_query_new_position (GST_FORMAT_TIME);

  pm_pad_log_ignore_this_thread ();
  pm_pad_log_query (log, q, FALSE, FALSE, GST_CLOCK_TIME_NONE);
  gst_query_unref (q);
  return NULL;
}

/* Every kind of event and query a log summarizes, with its values. */
static void
test_pad_log_kinds (void)
{
  PmPadLog *log = pm_pad_log_new ();
  GstCaps *caps = gst_caps_from_string ("video/x-raw, format=I420, "
      "width=64, height=48");
  GstBufferPool *pool = gst_buffer_pool_new ();
  GstTagList *tags = gst_tag_list_new (GST_TAG_TITLE, "pm", NULL);
  GString *json = g_string_new (NULL);
  GstSegment segment;
  GstQuery *q;
  GstEvent *e;
  JsonNode *root;
  JsonArray *entries;
  guint i, found = 0;
  struct
  {
    const gchar *type, *needle;
  } want[] = {
    {"allocation", "\"pools\":[{\"size\":4096,\"min\":2,\"max\":6,"},
    {"allocation", "\"metas\":[\"GstVideoMetaAPI\"]"},
    {"latency", "\"live\":true,\"min\":20000000,\"max\":null"},
    {"position", "\"value\":5000000000"},
    {"duration", "\"value\":null"},
    {"seeking", "\"seekable\":true"},
    {"buffering", "\"busy\":true,\"percent\":40"},
    {"caps", "\"filter\":null,\"caps\":\"video/x-raw"},
    {"gap", "\"timestamp\":1000000000,\"duration\":40000000"},
    {"latency", "\"latency\":30000000"},
    {"tag", "\"tags\":1,\"scope\":\"stream\""},
    {"seek", "\"stop\":9000000000"},
    {"segment", "\"rate\":2,"},
    {"eos", "\"what\":\"event\",\"type\":\"eos\""},
  };

  q = gst_query_new_allocation (caps, TRUE);
  pm_pad_log_query (log, q, FALSE, FALSE, 0);
  gst_query_add_allocation_pool (q, pool, 4096, 2, 6);
  gst_query_add_allocation_meta (q, GST_VIDEO_META_API_TYPE, NULL);
  pm_pad_log_query (log, q, FALSE, TRUE, 0);
  gst_query_unref (q);

  q = gst_query_new_latency ();
  pm_pad_log_query (log, q, TRUE, FALSE, 0);
  gst_query_set_latency (q, TRUE, 20 * GST_MSECOND, GST_CLOCK_TIME_NONE);
  pm_pad_log_query (log, q, TRUE, TRUE, 0);
  gst_query_unref (q);

  q = gst_query_new_position (GST_FORMAT_TIME);
  pm_pad_log_query (log, q, TRUE, FALSE, 0);
  gst_query_set_position (q, GST_FORMAT_TIME, 5 * GST_SECOND);
  pm_pad_log_query (log, q, TRUE, TRUE, 0);
  gst_query_unref (q);

  q = gst_query_new_duration (GST_FORMAT_TIME);
  pm_pad_log_query (log, q, TRUE, FALSE, 0);
  pm_pad_log_query (log, q, TRUE, TRUE, 0);
  gst_query_unref (q);

  q = gst_query_new_seeking (GST_FORMAT_TIME);
  pm_pad_log_query (log, q, TRUE, FALSE, 0);
  gst_query_set_seeking (q, GST_FORMAT_TIME, TRUE, 0, -1);
  pm_pad_log_query (log, q, TRUE, TRUE, 0);
  gst_query_unref (q);

  q = gst_query_new_buffering (GST_FORMAT_TIME);
  pm_pad_log_query (log, q, TRUE, FALSE, 0);
  gst_query_set_buffering_percent (q, TRUE, 40);
  pm_pad_log_query (log, q, TRUE, TRUE, 0);
  gst_query_unref (q);

  q = gst_query_new_caps (NULL);
  pm_pad_log_query (log, q, TRUE, FALSE, 0);
  gst_query_set_caps_result (q, caps);
  pm_pad_log_query (log, q, TRUE, TRUE, 0);
  gst_query_unref (q);

  e = gst_event_new_gap (GST_SECOND, 40 * GST_MSECOND);
  pm_pad_log_event (log, e, FALSE, FALSE, 0);
  gst_event_unref (e);
  e = gst_event_new_latency (30 * GST_MSECOND);
  pm_pad_log_event (log, e, TRUE, FALSE, 0);
  gst_event_unref (e);
  e = gst_event_new_tag (gst_tag_list_ref (tags));
  pm_pad_log_event (log, e, FALSE, FALSE, 0);
  gst_event_unref (e);
  e = gst_event_new_seek (1.0, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH,
      GST_SEEK_TYPE_SET, 2 * GST_SECOND, GST_SEEK_TYPE_SET, 9 * GST_SECOND);
  pm_pad_log_event (log, e, TRUE, FALSE, 0);
  gst_event_unref (e);
  gst_segment_init (&segment, GST_FORMAT_TIME);
  segment.rate = 2.0;
  e = gst_event_new_segment (&segment);
  pm_pad_log_event (log, e, FALSE, FALSE, 0);
  gst_event_unref (e);
  e = gst_event_new_eos ();
  pm_pad_log_event (log, e, FALSE, FALSE, 0);
  gst_event_unref (e);

  pm_pad_log_json (log, 0, json);
  g_test_message ("%s", json->str);
  root = json_from_string (json->str, NULL);
  entries = json_node_get_array (root);
  for (i = 0; i < G_N_ELEMENTS (want); i++)
    if (strstr (json->str, want[i].needle) != NULL)
      found++;
    else
      g_test_message ("not found: %s %s", want[i].type, want[i].needle);
  g_assert_cmpuint (found, ==, G_N_ELEMENTS (want));
  g_assert_cmpuint (json_array_get_length (entries), ==, 13);

  json_node_unref (root);
  g_string_free (json, TRUE);
  gst_tag_list_unref (tags);
  gst_object_unref (pool);
  gst_caps_unref (caps);
  pm_pad_log_free (log);
}

static void
test_pad_log (void)
{
  PmPadLog *log = pm_pad_log_new ();
  gchar *big = g_strnfill (40000, 'x');
  GstCaps *caps = gst_caps_new_simple ("video/x-raw", "note", G_TYPE_STRING,
      big, NULL);
  GstEvent *event = gst_event_new_caps (caps);
  GString *json = g_string_new (NULL);
  guint64 seq;
  gint i;

  pm_pad_log_event (log, event, FALSE, FALSE, 0);
  gst_event_unref (event);
  for (i = 0; i < 5; i++) {
    event = gst_event_new_qos (GST_QOS_TYPE_UNDERFLOW, 1.0 + i / 10.0,
        (i + 1) * GST_MSECOND, i * GST_SECOND);
    pm_pad_log_event (log, event, TRUE, FALSE, i * GST_SECOND);
    gst_event_unref (event);
  }
  g_thread_join (g_thread_new ("pm-test-own", own_thread_query, log));
  seq = pm_pad_log_json (log, 0, json);
  g_assert_cmpuint (seq, >, 0);
  g_assert_cmpuint (json->len, <, PM_PAD_LOG_TEXT_MAX * 2 + 2000);
  g_assert_nonnull (strstr (json->str, "(cut: "));
  g_assert_nonnull (strstr (json->str, "\"type\":\"qos\""));
  g_assert_nonnull (strstr (json->str, "\"count\":5"));
  g_assert_nonnull (strstr (json->str, "\"diff\":5000000"));
  g_assert_null (strstr (json->str, "\"position\""));
  /* Nothing new since. */
  g_string_truncate (json, 0);
  g_assert_cmpuint (pm_pad_log_json (log, seq, json), ==, seq);
  g_assert_cmpstr (json->str, ==, "[]");

  g_string_free (json, TRUE);
  gst_caps_unref (caps);
  g_free (big);
  pm_pad_log_free (log);
}

static void
test_monitor (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=mon-sink");
  gint64 pad = pad_id ("mon-sink", "sink");
  WsClient a, b;
  gint64 first, second;

  ws_connect (&a, session, url, NULL);
  ws_connect (&b, session, url, NULL);

  ws_send (&a, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  first = next_stats (&a, pad);
  second = next_stats (&a, pad);
  g_assert_cmpint (first, >=, 0);
  g_assert_cmpint (second, >, first);
  g_assert_true (wait_viewers (pad, 1));

  /* A second viewer shares the probe. */
  ws_send (&b, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  g_assert_cmpint (next_stats (&b, pad), >=, 0);
  g_assert_true (wait_viewers (pad, 2));

  ws_send (&a, "{\"type\":\"unwatch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  g_assert_true (wait_viewers (pad, 1));
  g_assert_cmpint (next_stats (&b, pad), >, 0);

  /* Closing the page drops its pads. */
  ws_disconnect (&b);
  g_assert_true (wait_viewers (pad, 0));

  ws_disconnect (&a);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

static guint count_messages (WsClient * client, const gchar * type, gint ms);
static gint64 element_id (const gchar * name);

/* Runs the main loop for ms, then counts the messages of two types that
 * came in that time, and drops all of them. */
static void
count_pair (WsClient * client, const gchar * a, const gchar * b, gint ms,
    guint * na, guint * nb)
{
  gchar *pa = g_strdup_printf ("{\"type\":\"%s\",", a);
  gchar *pb = g_strdup_printf ("{\"type\":\"%s\",", b);
  gint64 end;

  g_queue_clear_full (&client->messages, g_free);
  end = g_get_monotonic_time () + ms * G_TIME_SPAN_MILLISECOND;
  while (g_get_monotonic_time () < end)
    if (!g_main_context_iteration (NULL, FALSE))
      g_usleep (1000);
  *na = *nb = 0;
  while (!g_queue_is_empty (&client->messages)) {
    gchar *message = g_queue_pop_head (&client->messages);

    *na += g_str_has_prefix (message, pa);
    *nb += g_str_has_prefix (message, pb);
    g_free (message);
  }
  g_free (pa);
  g_free (pb);
}

/* The audio levels of a watched pad, from its next "audio" message. */
static JsonObject *
next_audio (WsClient * client, gint64 pad)
{
  for (;;) {
    gchar *message = ws_next (client, "audio");
    JsonNode *root = parse (message);
    JsonArray *list = json_object_get_array_member (json_node_get_object
        (root), "audio");
    JsonObject *found = NULL;
    guint i;

    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *a = json_array_get_object_element (list, i);

      if (json_object_get_int_member (a, "pad") == pad)
        found = json_object_ref (a);
    }
    json_node_unref (root);
    g_free (message);
    if (found != NULL)
      return found;
  }
}

/* The "warnings" count of a graph message's element, or -1. */
static gint64
graph_warnings (const gchar * message, const gchar * element)
{
  gchar *needle = g_strdup_printf ("\"name\":\"%s\"", element);
  const gchar *at = strstr (message, needle);
  gint64 n = -1;

  if (at != NULL) {
    const gchar *pads = strstr (at, "\"pads\":");
    const gchar *w = strstr (at, "\"warnings\":");

    n = (w != NULL && (pads == NULL || w < pads)) ? g_ascii_strtoll (w + 11,
        NULL, 10) : 0;
  }
  g_free (needle);
  return n;
}

/* A program that keeps warning: the last count arrives, and a change of
 * the pipeline in the middle of the warnings still shows at once. */
static void
test_counts_burst (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "identity name=warner ! fakesink");
  GstElement *warner = gst_bin_get_by_name (GST_BIN (pipeline), "warner");
  WsClient client;
  guint i;
  gint64 last = -1;

  ws_connect (&client, session, url, NULL);
  g_assert_true (ws_next_graph_has (&client, "warner"));
  count_messages (&client, "graph", 300);

  for (i = 0; i < 30; i++) {
    GST_ELEMENT_WARNING (warner, STREAM, FAILED, ("again"), (NULL));
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
    while (g_main_context_iteration (NULL, FALSE))
      continue;
  }
  /* The last count arrives once the second is up. */
  for (i = 0; i < 40 && last != 30; i++) {
    gchar *message = ws_next (&client, "graph");

    last = graph_warnings (message, "warner");
    g_free (message);
  }
  g_assert_cmpint (last, ==, 30);

  /* Warnings again, and a new element in the middle of them: it shows at
   * once, not a second later. */
  GST_ELEMENT_WARNING (warner, STREAM, FAILED, ("again"), (NULL));
  while (g_main_context_iteration (NULL, FALSE))
    continue;
  {
    GstElement *extra = gst_element_factory_make ("identity", "late-one");
    gint64 start = g_get_monotonic_time ();

    gboolean found = FALSE;

    gst_bin_add (GST_BIN (pipeline), extra);
    while (!found && g_get_monotonic_time () - start < 3 * G_USEC_PER_SEC)
      found = ws_next_graph_has (&client, "late-one");
    g_assert_true (found);
    g_assert_cmpint (g_get_monotonic_time () - start, <,
        600 * G_TIME_SPAN_MILLISECOND);
  }

  gst_object_unref (warner);
  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* WebRTC: a "get-stats" answer as webrtcbin gives it (types as text
 * here), with a sent stream that does not name its report (only the
 * report names the stream), written as the domain's entry. */
static void
test_webrtc_entry (void)
{
  const gchar *answer = "stats, "
      "t=(structure)\"transport, type=(string)transport, "
      "id=(string)transport-stats_t0, selected-candidate-pair-id=(string)pair0;\", "
      "p=(structure)\"pair, type=(string)candidate-pair, id=(string)pair0, "
      "local-candidate-id=(string)local0, remote-candidate-id=(string)remote0;\", "
      "l=(structure)\"local, type=(string)local-candidate, id=(string)local0, "
      "candidate-type=(string)relay, protocol=(string)tcp;\", "
      "r=(structure)\"remote, type=(string)remote-candidate, id=(string)remote0, "
      "candidate-type=(string)srflx, protocol=(string)udp;\", "
      "c=(structure)\"codec, type=(string)codec, id=(string)codec0, "
      "mime-type=(string)video/VP8;\", "
      "o=(structure)\"out, type=(string)outbound-rtp, id=(string)out1, "
      "codec-id=(string)codec0, kind=(string)video, packets-sent=(guint64)300, "
      "bytes-sent=(guint64)250000, nack-count=(uint)4, pli-count=(uint)2, "
      "fir-count=(uint)1;\", "
      "ri=(structure)\"report, type=(string)remote-inbound-rtp, "
      "id=(string)rep1, local-id=(string)out1, fraction-lost=(double)0.03, "
      "jitter=(double)0.004, round-trip-time=(double)0.0425, "
      "packets-lost=(gint64)-1;\", "
      "i=(structure)\"in, type=(string)inbound-rtp, id=(string)in1, "
      "codec-id=(string)codec0, kind=(string)video, "
      "packets-received=(guint64)290, bytes-received=(guint64)240000, "
      "packets-lost=(gint64)9, jitter=(double)0.002, "
      "packets-discarded=(guint64)1, packets-duplicated=(guint64)0, "
      "nack-count=(uint)0, pli-count=(uint)3, fir-count=(uint)0;\";";
  GstStructure *stats = gst_structure_from_string (answer, NULL);
  PmWebRtcStats *w;
  GString *json = g_string_new (NULL);
  gchar *in, *out;

  g_assert_nonnull (stats);
  w = pm_webrtc_stats_from (stats, "connected", "completed");
  g_assert_cmpuint (w->n_streams, ==, 2);
  pm_webrtc_domain ()->write (json, w);
  /* The streams' order is the answer's: compare each. */
  out = strstr (json->str, "{\"media\":\"video\",\"direction\":\"send\"");
  in = strstr (json->str, "{\"media\":\"video\",\"direction\":\"receive\"");
  g_assert_nonnull (out);
  g_assert_nonnull (in);
  g_assert_true (g_str_has_prefix (json->str, "\"kind\":\"webrtc\","
          "\"connection\":\"connected\",\"ice\":\"completed\",\"dtls\":null,"
          "\"route\":{\"local\":\"relay\",\"remote\":\"srflx\","
          "\"protocol\":\"tcp\"},\"rtt_ms\":42.500,\"streams\":["));
  g_assert_true (g_str_has_prefix (out, "{\"media\":\"video\","
          "\"direction\":\"send\",\"codec\":\"VP8\",\"packets\":300,"
          "\"bytes\":250000,\"bitrate\":null,\"lost\":null,"
          "\"fraction_lost\":0.030,\"jitter_ms\":4.000,\"rtt_ms\":42.500,"
          "\"nack\":4,\"pli\":2,\"fir\":1,\"discarded\":null,"
          "\"duplicated\":null}"));
  g_assert_true (g_str_has_prefix (in, "{\"media\":\"video\","
          "\"direction\":\"receive\",\"codec\":\"VP8\",\"packets\":290,"
          "\"bytes\":240000,\"bitrate\":null,\"lost\":9,"
          "\"fraction_lost\":null,\"jitter_ms\":2.000,\"rtt_ms\":null,"
          "\"nack\":0,\"pli\":3,\"fir\":0,\"discarded\":1,"
          "\"duplicated\":0}"));
  g_free (w);
  g_string_free (json, TRUE);
  gst_structure_free (stats);
}

/* The next "metadata" entry for a watched pad. */
static JsonObject *
next_metadata (WsClient * client, gint64 pad)
{
  for (;;) {
    gchar *message = ws_next (client, "metadata");
    JsonNode *root = parse (message);
    JsonArray *list = json_object_get_array_member (json_node_get_object
        (root), "metadata");
    JsonObject *found = NULL;
    guint i;

    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *v = json_array_get_object_element (list, i);

      if (json_object_get_int_member (v, "pad") == pad)
        found = json_object_ref (v);
    }
    json_node_unref (root);
    g_free (message);
    if (found != NULL)
      return found;
  }
}

/* A watched pad's timecodes as "metadata", about 4 times a second; a pad
 * without metadata sends none. */
static void
test_metadata_messages (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,framerate=30/1,width=64,height=48 ! timecodestamper ! "
      "fakesink name=md-sink audiotestsrc is-live=true ! "
      "fakesink name=md-audio");
  gint64 pad = pad_id ("md-sink", "sink");
  gint64 audio = pad_id ("md-audio", "sink");
  WsClient a, b;
  JsonObject *entry, *item, *fields;
  gchar *first;
  gint64 start, took;

  ws_connect (&a, session, url, NULL);
  ws_connect (&b, session, url, NULL);
  ws_send (&b, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      audio);
  g_assert_cmpuint (count_messages (&b, "metadata", 1500), ==, 0);

  ws_send (&a, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  entry = next_metadata (&a, pad);
  item = json_array_get_object_element (json_object_get_array_member (entry,
          "items"), 0);
  g_assert_cmpstr (json_object_get_string_member (item, "kind"), ==,
      "timecode");
  g_assert_cmpint (json_object_get_int_member (item, "count"), >, 0);
  fields = json_object_get_object_member (item, "fields");
  g_assert_cmpstr (json_object_get_string_member (fields, "rate"), ==, "30");
  first = g_strdup (json_object_get_string_member (fields, "timecode"));
  json_object_unref (entry);

  start = g_get_monotonic_time ();
  entry = next_metadata (&a, pad);
  entry = (json_object_unref (entry), next_metadata (&a, pad));
  took = g_get_monotonic_time () - start;
  /* Two more at 4 a second: about half a second. */
  g_assert_cmpint (took, >, 350 * G_TIME_SPAN_MILLISECOND);
  item = json_array_get_object_element (json_object_get_array_member (entry,
          "items"), 0);
  fields = json_object_get_object_member (item, "fields");
  g_assert_cmpstr (json_object_get_string_member (fields, "timecode"), !=,
      first);
  g_assert_cmpint (json_object_get_int_member (item, "recent"), ==,
      json_object_get_int_member (item, "recent_of"));
  json_object_unref (entry);
  g_free (first);

  ws_disconnect (&a);
  ws_disconnect (&b);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* A pad without caps (udpsrc sends none) still shows its metadata: the
 * sender's address. */
static void
test_metadata_without_caps (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("udpsrc address=127.0.0.1 "
      "port=47913 ! fakesink name=nc-sink async=false "
      "audiotestsrc is-live=true samplesperbuffer=480 ! "
      "udpsink host=127.0.0.1 port=47913 async=false");
  gint64 pad = pad_id ("nc-sink", "sink");
  WsClient a;
  JsonObject *entry, *item;

  ws_connect (&a, session, url, NULL);
  ws_send (&a, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  entry = next_metadata (&a, pad);
  item = json_array_get_object_element (json_object_get_array_member (entry,
          "items"), 0);
  g_assert_cmpstr (json_object_get_string_member (item, "kind"), ==,
      "net-address");
  g_assert_true (g_str_has_prefix (json_object_get_string_member
          (json_object_get_object_member (item, "fields"), "from"),
          "127.0.0.1:"));
  json_object_unref (entry);
  ws_disconnect (&a);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* The next "video" entry for a watched pad. */
static JsonObject *
next_video (WsClient * client, gint64 pad)
{
  for (;;) {
    gchar *message = ws_next (client, "video");
    JsonNode *root = parse (message);
    JsonArray *list = json_object_get_array_member (json_node_get_object
        (root), "video");
    JsonObject *found = NULL;
    guint i;

    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *v = json_array_get_object_element (list, i);

      if (json_object_get_int_member (v, "pad") == pad)
        found = json_object_ref (v);
    }
    json_node_unref (root);
    g_free (message);
    if (found != NULL)
      return found;
  }
}

static void
test_video_pictures (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true "
      "pattern=white ! video/x-raw,format=I420,width=320,height=240,"
      "framerate=30/1 ! fakesink name=vi-sink "
      "audiotestsrc is-live=true ! fakesink name=vi-audio");
  gint64 pad = pad_id ("vi-sink", "sink");
  gint64 audio = pad_id ("vi-audio", "sink");
  WsClient a, b;
  JsonObject *video, *picture;
  gchar *rgb;
  gsize size;
  guint n;
  gint64 first_pts;

  ws_connect (&a, session, url, NULL);
  ws_connect (&b, session, url, NULL);

  /* An audio pad sends no pictures. */
  ws_send (&b, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      audio);
  g_assert_cmpuint (count_messages (&b, "video", 1500), ==, 0);

  ws_send (&a, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  do {
    video = next_video (&a, pad);
    picture = json_object_get_object_member (video, "picture");
    if (picture == NULL)
      json_object_unref (video);
  } while (picture == NULL);
  g_assert_cmpstr (json_object_get_string_member (video, "format"), ==,
      "I420");
  g_assert_cmpint (json_object_get_int_member (video, "width"), ==, 320);
  g_assert_cmpint (json_object_get_int_member (picture, "width"), ==, 160);
  g_assert_cmpint (json_object_get_int_member (picture, "height"), ==, 120);
  g_assert_cmpfloat (json_object_get_double_member (picture,
          "brightness_avg"), >, 0.95);
  g_assert_false (json_object_get_boolean_member (picture, "black"));
  rgb = (gchar *) g_base64_decode (json_object_get_string_member (picture,
          "rgb"), &size);
  g_assert_cmpuint (size, ==, 160 * 120 * 3);
  g_assert_cmpint ((guint8) rgb[0], >, 240);
  g_free (rgb);
  first_pts = json_object_get_int_member (picture, "pts");
  json_object_unref (video);

  /* The next one about a second later, the same picture. */
  video = next_video (&a, pad);
  picture = json_object_get_object_member (video, "picture");
  g_assert_cmpint (json_object_get_int_member (picture, "pts") - first_pts,
      >=, 900 * GST_MSECOND);
  g_assert_cmpint (json_object_get_int_member (picture, "unchanged_for"), >=,
      900 * GST_MSECOND);
  json_object_unref (video);

  /* About one a second, only to the page that watches the pad. */
  n = count_messages (&a, "video", 3000);
  g_assert_cmpuint (n, >=, 2);
  g_assert_cmpuint (n, <=, 4);
  g_assert_cmpuint (count_messages (&b, "video", 10), ==, 0);

  /* A second page gets the newest picture at once. */
  ws_send (&b, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  video = next_video (&b, pad);
  g_assert_nonnull (json_object_get_object_member (video, "picture"));
  json_object_unref (video);

  ws_disconnect (&b);
  ws_disconnect (&a);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

static void
test_audio_levels (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("audiotestsrc is-live=true "
      "volume=0.5 ! audio/x-raw,format=S16LE,channels=2 ! fakesink "
      "name=au-sink videotestsrc is-live=true ! fakesink name=au-video");
  gint64 pad = pad_id ("au-sink", "sink");
  gint64 video = pad_id ("au-video", "sink");
  WsClient a, b;
  JsonObject *audio, *level;
  JsonArray *positions, *levels;
  guint n, pads;

  ws_connect (&a, session, url, NULL);
  ws_connect (&b, session, url, NULL);

  /* A video pad has no levels and sends nothing. */
  ws_send (&b, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      video);
  g_assert_cmpuint (count_messages (&b, "audio", 500), ==, 0);

  ws_send (&a, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  audio = next_audio (&a, pad);
  g_assert_cmpstr (json_object_get_string_member (audio, "format"), ==,
      "S16LE");
  g_assert_cmpint (json_object_get_int_member (audio, "channels"), ==, 2);
  g_assert_cmpint (json_object_get_int_member (audio, "shown"), ==, 2);
  positions = json_object_get_array_member (audio, "positions");
  g_assert_cmpstr (json_array_get_string_element (positions, 0), ==, "FL");
  g_assert_cmpstr (json_array_get_string_element (positions, 1), ==, "FR");
  json_object_unref (audio);

  /* A sine at half scale: -6.02 dBFS peak, -9.03 dBFS RMS. */
  do {
    audio = next_audio (&a, pad);
    levels = json_object_get_array_member (audio, "levels");
    if (levels == NULL)
      json_object_unref (audio);
  } while (levels == NULL);
  g_assert_cmpuint (json_array_get_length (levels), ==, 2);
  level = json_array_get_object_element (levels, 0);
  g_assert_cmpfloat_with_epsilon (json_array_get_double_element
      (json_object_get_array_member (level, "peak"), 0), -6.02, 0.05);
  g_assert_cmpfloat_with_epsilon (json_array_get_double_element
      (json_object_get_array_member (level, "rms"), 0), -9.03, 0.1);
  g_assert_cmpint (json_object_get_int_member (level, "clipped_total"), ==,
      0);
  g_assert_true (json_object_get_null_member (level, "silent_for"));
  json_object_unref (audio);

  /* About every 50 ms: more often than the 250 ms "pads", counted over the
   * same time (a slow machine slows both); only to the page that watches
   * it. */
  count_pair (&a, "audio", "pads", 2000, &n, &pads);
  g_assert_cmpuint (n, >, pads);
  g_assert_cmpuint (n, <=, 48);
  g_assert_cmpuint (count_messages (&b, "audio", 10), ==, 0);

  /* A second page is told the format too. */
  ws_send (&b, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  audio = next_audio (&b, pad);
  g_assert_cmpstr (json_object_get_string_member (audio, "format"), ==,
      "S16LE");
  json_object_unref (audio);

  /* Nothing once no page watches it. */
  ws_send (&a, "{\"type\":\"unwatch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  ws_send (&b, "{\"type\":\"unwatch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  g_assert_true (wait_viewers (pad, 0));
  count_messages (&a, "audio", 100);
  g_assert_cmpuint (count_messages (&a, "audio", 300), ==, 0);

  ws_disconnect (&b);
  ws_disconnect (&a);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* The next error answer, as an object. */
static JsonObject *
next_error (WsClient * client)
{
  gchar *message = ws_next (client, "error");
  JsonNode *root = parse (message);
  JsonObject *error = json_object_ref (json_node_get_object (root));

  json_node_unref (root);
  g_free (message);
  return error;
}

/* Recordings */

static gchar *
read_file (const gchar * dir, const gchar * name)
{
  gchar *path = g_build_filename (dir, name, NULL);
  gchar *text = NULL;

  g_assert_true (g_file_get_contents (path, &text, NULL, NULL));
  g_free (path);
  return text;
}

/* The names in a recordings list, newest first, comma separated. */
static gchar *
recording_names (PmRecorder * recorder)
{
  gchar *list = pm_recorder_list_json (recorder);
  JsonNode *root = parse (list);
  JsonArray *items = json_object_get_array_member (json_node_get_object
      (root), "recordings");
  GString *names = g_string_new (NULL);
  guint i;

  for (i = 0; i < json_array_get_length (items); i++)
    g_string_append_printf (names, "%s%s", i ? "," : "",
        json_object_get_string_member (json_array_get_object_element (items,
                i), "name"));
  json_node_unref (root);
  g_free (list);
  return g_string_free (names, FALSE);
}

/* Passwords in URIs and secret properties are hidden; the rest is not. */
static void
test_recorder_secrets (void)
{
  gchar *out = pm_recorder_hide_secrets ("{\"type\":\"log\",\"text\":"
      "\"cannot open rtsp://admin:s3cret@cam/1 now\",\"properties\":["
      "{\"name\":\"password\",\"value\":\"pw\"},"
      "{\"name\":\"srtp-key\",\"value\":\"00ff\",\"default\":\"aa\"},"
      "{\"name\":\"key-int-max\",\"value\":30},"
      "{\"name\":\"location\",\"value\":\"file:///tmp/a.mp4\"}]}");

  g_assert_null (strstr (out, "s3cret"));
  g_assert_nonnull (strstr (out, "rtsp://(hidden)@cam/1"));
  g_assert_null (strstr (out, "\"pw\""));
  g_assert_null (strstr (out, "00ff"));
  g_assert_null (strstr (out, "\"aa\""));
  g_assert_nonnull (strstr (out, "\"key-int-max\",\"value\":30"));
  g_assert_nonnull (strstr (out, "file:///tmp/a.mp4"));
  g_free (out);

  /* A number too large to read stays JSON (found by fuzzing: it was
   * written back as "inf", and the file could not be read). */
  /* -pw: souphttpsrc's and rtspsrc's user-pw and proxy-pw. */
  out = pm_recorder_hide_secrets ("{\"properties\":[{\"name\":\"user-pw\","
      "\"value\":\"pw\"}]}");
  g_assert_null (strstr (out, "\"pw\""));
  g_free (out);

  /* A .dot: one property per line. */
  out = pm_recorder_hide_secrets_text ("label=\"x\nlocation=\\\"rtsp://a:b@c/\\\"\n"
      "user-pw=\\\"sekret\\\"\nqos=TRUE\"");
  g_assert_null (strstr (out, "a:b@"));
  g_assert_null (strstr (out, "sekret"));
  g_assert_nonnull (strstr (out, "rtsp://(hidden)@c/"));
  g_assert_nonnull (strstr (out, "qos=TRUE"));
  g_free (out);

  /* Older versions: one line, \n written between the properties. */
  out = pm_recorder_hide_secrets_text ("label=\"x\\nuser-pw=\\\"sekret\\\""
      "\\nqos=TRUE\\nlocation=\\\"rtsp://a:b@c/\\\"\"");
  g_assert_null (strstr (out, "sekret"));
  g_assert_null (strstr (out, "a:b@"));
  g_assert_nonnull (strstr (out, "\\nuser-pw=\\\"(hidden)\\\"\\nqos=TRUE"));
  g_free (out);

  out = pm_recorder_hide_secrets ("{\"view\":{\"x\":1e999,\"y\":2}}");
  g_assert_cmpstr (out, ==, "{\"view\":{\"x\":null,\"y\":2}}");
  g_free (out);

  /* A secret hidden next to GST_CLOCK_TIME_NONE: the number stays exact. */
  out = pm_recorder_hide_secrets ("{\"properties\":["
      "{\"name\":\"password\",\"value\":\"pw\"},"
      "{\"name\":\"duration\",\"value\":18446744073709551615}]}");
  g_assert_null (strstr (out, "\"pw\""));
  g_assert_nonnull (strstr (out, "\"value\":18446744073709551615"));
  g_free (out);

  /* A WebRTC session description: its ICE password, in each media. */
  out = pm_recorder_hide_secrets ("{\"properties\":[{\"name\":"
      "\"local-description\",\"value\":{\"type\":"
      "\"GstWebRTCSessionDescription\",\"sdp_type\":\"answer\",\"sdp\":"
      "\"v=0\\r\\nm=video 9 UDP/TLS/RTP/SAVPF 96\\r\\na=ice-ufrag:uf1\\r\\n"
      "a=ice-pwd:Secret/Pw+1\\r\\nm=audio 9 UDP/TLS/RTP/SAVPF 97\\r\\n"
      "a=ice-pwd:Secret/Pw+1\\r\\n\"}}]}");
  g_assert_null (strstr (out, "Secret"));
  g_assert_nonnull (strstr (out, "a=ice-pwd:(hidden)\\r\\nm=audio"));
  g_assert_nonnull (strstr (out, "a=ice-ufrag:uf1"));
  g_free (out);
  out = pm_recorder_hide_secrets_text ("local-description=\"v=0\\r\\n"
      "a=ice-pwd:Secret\\r\\na=mid:video0\"");
  g_assert_null (strstr (out, "Secret"));
  g_assert_nonnull (strstr (out, "a=mid:video0"));
  g_free (out);
}

/* A recording: header, messages, end line; listed, downloadable by name,
 * deletable when it is not running. */
static void
test_recorder_files (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  PmRecorder *recorder = pm_recorder_new (dir, 1024 * 1024, 1024 * 1024);
  gchar *names, *text, *path;
  gchar **lines;

  g_assert_true (pm_recorder_start (recorder, "recording", "my prog",
          "{\"version\":\"x\"}", "{\"pins\":[]}", NULL));
  g_assert_false (pm_recorder_start (recorder, "snapshot", "p", NULL, NULL,
          NULL));
  g_assert_true (pm_recorder_write (recorder, "{\"type\":\"levels\"}"));
  names = recording_names (recorder);
  g_assert_true (g_str_has_prefix (names, "pipeline-monitor-my_prog-"));
  g_assert_true (g_str_has_suffix (names, ".jsonl"));
  g_assert_false (pm_recorder_delete (recorder, names));
  pm_recorder_stop (recorder, "stopped");
  g_assert_false (pm_recorder_write (recorder, "{\"type\":\"levels\"}"));

  text = read_file (dir, names);
  lines = g_strsplit (text, "\n", -1);
  g_assert_cmpuint (g_strv_length (lines), ==, 4);
  g_assert_true (g_str_has_prefix (lines[0], "{\"format\":"
          "\"pipeline-monitor-recording\",\"version\":1,\"protocol\":1,"
          "\"kind\":\"recording\",\"started\":"));
  g_assert_nonnull (strstr (lines[0], "\"view\":{\"pins\":[]}"));
  g_assert_cmpstr (lines[1], ==, "{\"type\":\"levels\"}");
  g_assert_true (g_str_has_prefix (lines[2], "{\"type\":\"end\","));
  g_assert_nonnull (strstr (lines[2], "\"reason\":\"stopped\""));
  g_assert_cmpstr (lines[3], ==, "");
  g_strfreev (lines);
  g_free (text);

  path = pm_recorder_path (recorder, names);
  g_assert_nonnull (path);
  g_free (path);
  g_assert_null (pm_recorder_path (recorder, "../pipeline-monitor-x.jsonl"));
  g_assert_null (pm_recorder_path (recorder, "other.jsonl"));
  g_assert_true (pm_recorder_delete (recorder, names));
  g_free (names);
  names = recording_names (recorder);
  g_assert_cmpstr (names, ==, "");
  g_free (names);

  pm_recorder_free (recorder);
  g_rmdir (dir);
  g_free (dir);
}

/* A folder that cannot be made: the start fails and says why. */
static void
test_recorder_no_folder (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  gchar *file = g_build_filename (dir, "not-a-folder", NULL);
  PmRecorder *recorder;
  GError *error = NULL;

  g_assert_true (g_file_set_contents (file, "", 0, NULL));
  recorder = pm_recorder_new (file, 1024, 1024);
  g_assert_false (pm_recorder_start (recorder, "recording", "p", NULL, NULL,
          &error));
  g_assert_nonnull (error);
  g_assert_true (g_str_has_prefix (error->message, "Cannot create "));
  g_assert_false (pm_recorder_running (recorder));
  g_clear_error (&error);
  pm_recorder_free (recorder);
  g_unlink (file);
  g_rmdir (dir);
  g_free (file);
  g_free (dir);
}

static void remove_folder (const gchar * dir);

/* Many recordings: their headers are read once, not on every list (found
 * with 1,000 recordings: every list read every header again); a changed
 * file is read again, a deleted one forgotten. */
static void
test_recorder_many_files (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  PmRecorder *recorder = pm_recorder_new (dir, 1 << 30, (guint64) 1 << 40);
  gchar *view = g_strnfill (60000, 'v');
  gchar *text, *path, *list;
  gint64 start, first, again = G_MAXINT64;
  gint i;

  for (i = 0; i < 400; i++) {
    path = g_strdup_printf ("%s/pipeline-monitor-many-%03d.jsonl", dir, i);
    text = g_strdup_printf ("{\"format\":\"pipeline-monitor-recording\","
        "\"version\":1,\"kind\":\"snapshot\",\"started\":%d,"
        "\"view\":{\"x\":\"%s\"}}\n{\"type\":\"end\"}\n", i + 1, view);
    g_assert_true (g_file_set_contents (path, text, -1, NULL));
    g_free (text);
    g_free (path);
  }

  start = g_get_monotonic_time ();
  list = pm_recorder_list_json (recorder);
  first = g_get_monotonic_time () - start;
  g_assert_nonnull (strstr (list, "pipeline-monitor-many-399.jsonl"));
  g_assert_null (strstr (list, "\"kind\":null"));
  g_free (list);
  for (i = 0; i < 3; i++) {
    start = g_get_monotonic_time ();
    g_free (pm_recorder_list_json (recorder));
    again = MIN (again, g_get_monotonic_time () - start);
  }
  /* For information: how much faster depends on the system (listing the
   * folder itself costs more on Windows). */
  g_test_message ("listing 400 recordings: %" G_GINT64_FORMAT " us first, "
      "%" G_GINT64_FORMAT " us after", first, again);

  /* Not read again while it looks the same: another header of the same
   * size, with the file's time put back, still lists the first one. */
  {
    GStatBuf st;
    struct utimbuf times;
    gchar *before, *after;

    path = g_strdup_printf ("%s/pipeline-monitor-many-003.jsonl", dir);
    g_assert_cmpint (g_stat (path, &st), ==, 0);
    g_assert_true (g_file_get_contents (path, &before, NULL, NULL));
    after = g_strdup (before);
    memcpy (strstr (after, "snapshot"), "SNAPSHOT", 8);
    g_assert_true (g_file_set_contents (path, after, -1, NULL));
    times.actime = st.st_atime;
    times.modtime = st.st_mtime;
    g_assert_cmpint (g_utime (path, &times), ==, 0);
    list = pm_recorder_list_json (recorder);
    g_assert_null (strstr (list, "SNAPSHOT"));
    g_free (list);
    g_free (before);
    g_free (after);
    g_free (path);
  }

  /* Rewritten (another size): read again. */
  path = g_strdup_printf ("%s/pipeline-monitor-many-007.jsonl", dir);
  g_assert_true (g_file_set_contents (path, "{\"format\":"
          "\"pipeline-monitor-recording\",\"version\":1,\"kind\":"
          "\"recording\",\"started\":5}\n", -1, NULL));
  list = pm_recorder_list_json (recorder);
  g_assert_nonnull (strstr (list, "\"name\":\"pipeline-monitor-many-007.jsonl"
          "\",\"kind\":\"recording\""));
  g_free (list);
  /* Deleted: gone from the list. */
  g_assert_cmpint (g_unlink (path), ==, 0);
  g_free (path);
  list = pm_recorder_list_json (recorder);
  g_assert_null (strstr (list, "pipeline-monitor-many-007.jsonl"));
  g_free (list);

  pm_recorder_free (recorder);
  remove_folder (dir);
  g_free (dir);
  g_free (view);
}

/* A file ends at its limit; the oldest files go when the folder is full. */
static void
test_recorder_limits (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  PmRecorder *recorder = pm_recorder_new (dir, 2000, 5000);
  gchar *line = g_strdup_printf ("{\"type\":\"levels\",\"pad\":\"%s\"}",
      "0123456789012345678901234567890123456789");
  gchar *names, *text, **list;
  gint i, written = 0;

  g_assert_true (pm_recorder_start (recorder, "recording", "p", NULL, NULL,
          NULL));
  for (i = 0; i < 100 && pm_recorder_write (recorder, line); i++)
    written++;
  g_assert_cmpint (written, >, 10);
  g_assert_cmpint (written, <, 60);
  g_assert_false (pm_recorder_running (recorder));
  names = recording_names (recorder);
  text = read_file (dir, names);
  g_assert_nonnull (strstr (text, "\"reason\":\"limit\""));
  g_free (text);
  g_free (names);

  /* Each about 2 KB: with 5 KB in total, the oldest are removed. */
  for (i = 0; i < 4; i++) {
    g_usleep (1100 * G_TIME_SPAN_MILLISECOND);
    g_assert_true (pm_recorder_start (recorder, "recording", "p", NULL,
            NULL, NULL));
    while (pm_recorder_write (recorder, line));
  }
  names = recording_names (recorder);
  list = g_strsplit (names, ",", -1);
  g_assert_cmpuint (g_strv_length (list), <=, 3);
  g_strfreev (list);
  g_free (names);

  for (names = recording_names (recorder), list = g_strsplit (names, ",", -1),
      i = 0; list[i] != NULL && *list[i] != '\0'; i++)
    g_assert_true (pm_recorder_delete (recorder, list[i]));
  g_strfreev (list);
  g_free (names);
  pm_recorder_free (recorder);
  g_rmdir (dir);
  g_free (dir);
  g_free (line);
}

/* Removes the files in a test folder, then the folder. */
static void
remove_folder (const gchar * dir)
{
  GDir *d = g_dir_open (dir, 0, NULL);
  const gchar *name;

  while (d != NULL && (name = g_dir_read_name (d)) != NULL) {
    gchar *path = g_build_filename (dir, name, NULL);

    g_unlink (path);
    g_free (path);
  }
  if (d != NULL)
    g_dir_close (d);
  g_rmdir (dir);
}

static JsonObject *
recordings_list (PmRecorder * recorder)
{
  gchar *text = pm_recorder_list_json (recorder);
  JsonNode *root = parse (text);
  JsonObject *list = json_object_ref (json_node_get_object (root));

  json_node_unref (root);
  g_free (text);
  return list;
}

/* Files in the folder that are not (whole) recordings are listed without a
 * kind and can be deleted; the folder's limits keep a file in. */
static void
test_recorder_broken_files (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  const gchar *contents[] = { "", "not json\n", "[1,2]\n",
    "{\"format\":\"pipeline-monitor-recording\"}\n"
  };
  PmRecorder *recorder = pm_recorder_new (dir, 5000, 1000);
  JsonObject *list;
  JsonArray *items;
  guint i;

  for (i = 0; i < G_N_ELEMENTS (contents); i++) {
    gchar *name = g_strdup_printf ("pipeline-monitor-broken-%u.jsonl", i);
    gchar *path = g_build_filename (dir, name, NULL);

    g_assert_true (g_file_set_contents (path, contents[i], -1, NULL));
    g_free (path);
    g_free (name);
  }
  list = recordings_list (recorder);
  g_assert_cmpint (json_object_get_int_member (list, "total_max"), ==, 5000);
  g_assert_true (json_object_get_null_member (list, "failure"));
  items = json_object_get_array_member (list, "recordings");
  g_assert_cmpuint (json_array_get_length (items), ==, 4);
  for (i = 0; i < 4; i++) {
    JsonObject *item = json_array_get_object_element (items, i);

    g_assert_true (json_object_get_null_member (item, "kind"));
    g_assert_cmpint (json_object_get_int_member (item, "started"), ==, 0);
    g_assert_true (pm_recorder_delete (recorder,
            json_object_get_string_member (item, "name")));
  }
  json_object_unref (list);
  pm_recorder_free (recorder);
  remove_folder (dir);
  g_free (dir);
}

#ifdef G_OS_UNIX
/* Recordings are only for the user to read. */
static void
test_recorder_private (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  PmRecorder *recorder = pm_recorder_new (dir, 5000, 5000);
  gchar *names, *path;
  GStatBuf st;

  g_assert_true (pm_recorder_start (recorder, "snapshot", "p", NULL, NULL,
          NULL));
  pm_recorder_stop (recorder, "snapshot");
  names = recording_names (recorder);
  path = g_build_filename (dir, names, NULL);
  g_assert_cmpint (g_stat (path, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0600);
  g_free (path);
  g_free (names);
  pm_recorder_free (recorder);
  remove_folder (dir);
  g_free (dir);
}

/* A folder the user may not write in: the start fails and says why. */
static void
test_recorder_read_only (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  PmRecorder *recorder = pm_recorder_new (dir, 5000, 5000);
  GError *error = NULL;
  gchar *names;

  if (geteuid () == 0) {
    g_test_skip ("root may write anywhere");
    pm_recorder_free (recorder);
    g_rmdir (dir);
    g_free (dir);
    return;
  }
  g_assert_cmpint (g_chmod (dir, 0500), ==, 0);
  g_assert_false (pm_recorder_start (recorder, "recording", "p", NULL, NULL,
          &error));
  g_assert_nonnull (error);
  g_assert_true (g_str_has_prefix (error->message, "Cannot write in "));
  g_clear_error (&error);
  g_assert_false (pm_recorder_running (recorder));
  g_assert_false (pm_recorder_write (recorder, "{\"type\":\"levels\"}"));
  names = recording_names (recorder);
  g_assert_cmpstr (names, ==, "");
  g_free (names);
  g_chmod (dir, 0700);
  pm_recorder_free (recorder);
  remove_folder (dir);
  g_free (dir);
}

/* A full disk (here: a file size limit for the process). A recording that
 * cannot write its header does not start and leaves no file; one that
 * cannot write a message ends, and the list says why. */
static void
test_recorder_disk_full (void)
{
  gchar *dir = g_dir_make_tmp ("pm-rec-XXXXXX", NULL);
  PmRecorder *recorder = pm_recorder_new (dir, 1000000, 1000000);
  struct rlimit saved, small;
  void (*handler) (int) = signal (SIGXFSZ, SIG_IGN);
  GError *error = NULL;
  JsonObject *list;
  gchar *names;
  gint i;

  g_assert_cmpint (getrlimit (RLIMIT_FSIZE, &saved), ==, 0);
  small = saved;
  small.rlim_cur = 0;
  g_assert_cmpint (setrlimit (RLIMIT_FSIZE, &small), ==, 0);
  g_assert_false (pm_recorder_start (recorder, "recording", "p", NULL, NULL,
          &error));
  g_assert_nonnull (error);
  g_clear_error (&error);
  names = recording_names (recorder);
  g_assert_cmpstr (names, ==, "");
  g_free (names);

  small.rlim_cur = 2000;
  g_assert_cmpint (setrlimit (RLIMIT_FSIZE, &small), ==, 0);
  g_assert_true (pm_recorder_start (recorder, "recording", "p", NULL, NULL,
          NULL));
  for (i = 0; i < 1000 && pm_recorder_write (recorder,
          "{\"type\":\"levels\",\"queues\":[]}"); i++);
  g_assert_cmpint (setrlimit (RLIMIT_FSIZE, &saved), ==, 0);
  signal (SIGXFSZ, handler);
  g_assert_cmpint (i, <, 1000);
  g_assert_false (pm_recorder_running (recorder));
  list = recordings_list (recorder);
  g_assert_nonnull (strstr (json_object_get_string_member (list, "failure"),
          "ended"));
  json_object_unref (list);

  /* The next recording starts afresh. */
  g_assert_true (pm_recorder_start (recorder, "snapshot", "p", NULL, NULL,
          NULL));
  pm_recorder_stop (recorder, "snapshot");
  list = recordings_list (recorder);
  g_assert_true (json_object_get_null_member (list, "failure"));
  json_object_unref (list);
  pm_recorder_free (recorder);
  remove_folder (dir);
  g_free (dir);
}
#endif

static gchar *check_message (const gchar * text);

/* The newest recording in the next "recordings" message: name (to free),
 * kind and whether it runs; FALSE if the list is empty. */
static gboolean
next_recording (WsClient * client, gchar ** name, gchar ** kind,
    gboolean * running)
{
  gchar *message = ws_next (client, "recordings");
  JsonNode *root = parse (message);
  JsonArray *list = json_object_get_array_member (json_node_get_object (root),
      "recordings");
  gboolean any = json_array_get_length (list) > 0;

  if (any) {
    JsonObject *r = json_array_get_object_element (list, 0);

    *name = g_strdup (json_object_get_string_member (r, "name"));
    if (kind != NULL)
      *kind = g_strdup (json_object_get_string_member (r, "kind"));
    *running = json_object_get_boolean_member (r, "running");
  }
  json_node_unref (root);
  g_free (message);
  return any;
}

/* Records for about a second; the file's text. */
static gchar *
record_once (WsClient * client)
{
  gchar *name = NULL, *path, *body = NULL;
  gboolean running = FALSE;

  ws_send (client, "{\"type\":\"record-start\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (client, &name, NULL, &running));
  } while (!running);
  g_usleep (1500 * G_TIME_SPAN_MILLISECOND);
  ws_send (client, "{\"type\":\"record-stop\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (client, &name, NULL, &running));
  } while (running);
  path = g_strconcat ("api/recordings/", name, NULL);
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  g_free (path);
  g_free (name);
  return body;
}

/* Each recording has a pinned pad's events from the start (its caps), also
 * the second one in a run. */
/* Recordings keep watched pads' meters and metadata once a second;
 * pictures only with record-pictures=on (not set here). */
static void
test_recording_media (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,width=64,height=48,framerate=25/1 ! timecodestamper ! "
      "fakesink name=rm-video audiotestsrc is-live=true volume=0.5 ! "
      "fakesink name=rm-audio");
  gint64 video = pad_id ("rm-video", "sink");
  gint64 audio = pad_id ("rm-audio", "sink");
  WsClient client;
  gchar *body, **lines;
  guint j, meters = 0, metadata = 0, pictures = 0;

  ws_connect (&client, session, url, NULL);
  g_assert_cmpuint (count_messages (&client, "recordings", 300), >=, 1);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      video);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      audio);
  /* Both watched and measured before recording. */
  g_assert_cmpuint (count_messages (&client, "metadata", 600), >=, 1);
  body = record_once (&client);
  lines = g_strsplit (body, "\n", -1);
  for (j = 0; lines[j] != NULL; j++) {
    if (g_str_has_prefix (lines[j], "{\"type\":\"audio\","))
      meters += strstr (lines[j], "rm-audio:sink") != NULL &&
          strstr (lines[j], "\"peak\":[-6.0") != NULL;
    if (g_str_has_prefix (lines[j], "{\"type\":\"metadata\","))
      metadata += strstr (lines[j], "rm-video:sink") != NULL &&
          strstr (lines[j], "\"kind\":\"timecode\"") != NULL;
    pictures += g_str_has_prefix (lines[j], "{\"type\":\"video\",");
  }
  g_assert_cmpuint (meters, >=, 1);
  g_assert_cmpuint (metadata, >=, 1);
  g_assert_cmpuint (pictures, ==, 0);
  g_strfreev (lines);
  g_free (body);
  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_object_unref (session);
  g_free (url);
}

static void
test_recording_pad_events (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,width=64,height=48 ! fakesink name=rp-sink");
  gint64 pad = pad_id ("rp-sink", "sink");
  WsClient client;
  guint i;

  ws_connect (&client, session, url, NULL);
  g_assert_cmpuint (count_messages (&client, "recordings", 300), >=, 1);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  for (i = 0; i < 2; i++) {
    gchar *body = record_once (&client);
    gchar **lines = g_strsplit (body, "\n", -1);
    gboolean caps = FALSE;
    guint j;

    for (j = 0; lines[j] != NULL; j++)
      caps |= g_str_has_prefix (lines[j], "{\"type\":\"pad-events\",") &&
          strstr (lines[j], "\"type\":\"caps\"") != NULL &&
          strstr (lines[j], "width=(int)64") != NULL;
    g_assert_true (caps);
    g_strfreev (lines);
    g_free (body);
  }
  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_object_unref (session);
  g_free (url);
}

/* Queues added while recording: no levels message may name a queue that
 * the graph recorded before it does not have yet, and every recorded graph
 * is followed by the levels of its moment before the next graph. */
static void
test_recording_graph_first (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=gf-sink");
  GHashTable *known = g_hash_table_new (NULL, NULL);
  gchar *name = NULL, *path, *body, **lines;
  gboolean running = FALSE, graph_waiting = FALSE;
  guint i, checked = 0;
  WsClient client;

  ws_connect (&client, session, url, NULL);
  g_assert_cmpuint (count_messages (&client, "recordings", 300), >=, 1);
  ws_send (&client, "{\"type\":\"record-start\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&client, &name, NULL, &running));
  } while (!running);
  /* A new queue every 30 ms: a graph update is nearly always pending when
   * levels are recorded. */
  for (i = 0; i < 120; i++) {
    gchar *queue_name = g_strdup_printf ("gf-q%u", i);
    GstElement *queue = gst_element_factory_make ("queue", queue_name);

    gst_bin_add (GST_BIN (pipeline), queue);
    gst_element_sync_state_with_parent (queue);
    g_free (queue_name);
    g_usleep (30 * G_TIME_SPAN_MILLISECOND);
  }
  ws_send (&client, "{\"type\":\"record-stop\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&client, &name, NULL, &running));
  } while (running);

  path = g_strconcat ("api/recordings/", name, NULL);
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  lines = g_strsplit (body, "\n", -1);
  for (i = 1; lines[i] != NULL && *lines[i] != '\0'; i++) {
    JsonNode *root = parse (lines[i]);
    JsonObject *m = json_node_get_object (root);
    const gchar *type = json_object_get_string_member (m, "type");

    if (g_strcmp0 (type, "graph") == 0) {
      JsonArray *pipelines = json_object_get_array_member (m, "pipelines");
      guint j, k;

      if (graph_waiting)
        g_error ("line %u: a graph with no levels after the one before", i);
      graph_waiting = TRUE;
      g_hash_table_remove_all (known);
      for (j = 0; j < json_array_get_length (pipelines); j++) {
        JsonArray *children = json_object_get_array_member
            (json_array_get_object_element (pipelines, j), "children");

        for (k = 0; k < json_array_get_length (children); k++)
          g_hash_table_add (known, GSIZE_TO_POINTER (json_object_get_int_member
                  (json_array_get_object_element (children, k), "id")));
      }
    } else if (g_strcmp0 (type, "levels") == 0) {
      JsonArray *queues = json_object_get_array_member (m, "queues");
      guint j;

      for (j = 0; j < json_array_get_length (queues); j++) {
        JsonObject *q = json_array_get_object_element (queues, j);

        if (!g_hash_table_contains (known, GSIZE_TO_POINTER
                (json_object_get_int_member (q, "element"))))
          g_error ("levels of %s before the graph has it",
              json_object_get_string_member (q, "path"));
      }
      graph_waiting = FALSE;
      checked++;
    }
    json_node_unref (root);
  }
  g_assert_false (graph_waiting);
  g_assert_cmpuint (checked, >=, 2);

  ws_send (&client, "{\"type\":\"record-delete\",\"name\":\"%s\"}", name);
  g_strfreev (lines);
  g_free (body);
  g_free (path);
  g_free (name);
  g_hash_table_unref (known);
  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* A pipeline stopped while recording: its queue had data, and the levels
 * recorded with the stopped graph show it empty, not the levels of up to a
 * second before. */
static void
test_recording_stop_levels (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  /* The sink plays each buffer a second late: the queue fills. */
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "queue name=sv-queue ! fakesink sync=true ts-offset=1000000000");
  gchar *name = NULL, *path, *body, **lines, *queue_path;
  gboolean running = FALSE, stopped = FALSE, checked = FALSE;
  gint64 stopped_at = 0;
  guint i;
  WsClient client;

  ws_connect (&client, session, url, NULL);
  g_assert_cmpuint (count_messages (&client, "recordings", 300), >=, 1);
  ws_send (&client, "{\"type\":\"record-start\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&client, &name, NULL, &running));
  } while (!running);
  g_usleep (1500 * G_TIME_SPAN_MILLISECOND);
  gst_element_set_state (pipeline, GST_STATE_NULL);
  /* The stopped graph goes out 100 ms after the change. */
  g_usleep (300 * G_TIME_SPAN_MILLISECOND);
  ws_send (&client, "{\"type\":\"record-stop\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&client, &name, NULL, &running));
  } while (running);

  path = g_strconcat ("api/recordings/", name, NULL);
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  queue_path = graph_path ("sv-queue", NULL);
  lines = g_strsplit (body, "\n", -1);
  for (i = 1; lines[i] != NULL && *lines[i] != '\0' && !checked; i++) {
    JsonNode *root = parse (lines[i]);
    JsonObject *m = json_node_get_object (root);
    const gchar *type = json_object_get_string_member (m, "type");

    if (g_strcmp0 (type, "graph") == 0 && !stopped) {
      JsonArray *pipelines = json_object_get_array_member (m, "pipelines");

      if (json_array_get_length (pipelines) > 0 &&
          g_strcmp0 (json_object_get_string_member
              (json_array_get_object_element (pipelines, 0), "state"),
              "NULL") == 0) {
        stopped = TRUE;
        stopped_at = json_object_get_int_member (m, "time");
      }
    } else if (g_strcmp0 (type, "levels") == 0 && stopped) {
      JsonArray *queues = json_object_get_array_member (m, "queues");
      guint j;

      /* The levels of the stopped graph's own moment. */
      g_assert_cmpint (json_object_get_int_member (m, "time") - stopped_at,
          <, 50000);
      for (j = 0; j < json_array_get_length (queues); j++) {
        JsonObject *q = json_array_get_object_element (queues, j);
        JsonArray *levels = json_object_get_array_member (q, "levels");

        if (g_strcmp0 (json_object_get_string_member (q, "path"),
                queue_path) == 0 && json_array_get_length (levels) > 0)
          g_assert_cmpint (json_object_get_int_member
              (json_array_get_object_element (levels, 0), "buffers"), ==, 0);
      }
      checked = TRUE;
    }
    json_node_unref (root);
  }
  if (!checked)
    g_error ("no levels recorded with the stopped graph");

  ws_send (&client, "{\"type\":\"record-delete\",\"name\":\"%s\"}", name);
  g_strfreev (lines);
  g_free (queue_path);
  g_free (body);
  g_free (path);
  g_free (name);
  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* A queue not in a pipeline (just made, or never added) has no levels:
 * the graph does not show it either. */
static void
test_levels_lone_queue (void)
{
  GstElement *queue = gst_element_factory_make ("queue", "lone-queue");
  gchar *body = NULL;
  gint tries;

  /* The levels are read every 250 ms. */
  for (tries = 0; tries < 4; tries++) {
    g_usleep (250 * G_TIME_SPAN_MILLISECOND);
    g_free (body);
    get_status ("api/levels", "GET", NULL, &body, NULL);
    g_assert_null (strstr (body, "lone-queue"));
  }
  g_free (body);
  gst_object_unref (queue);
}

/* GST_CLOCK_TIME_NONE (the largest guint64) arrives as it is in watched
 * properties and in recordings: parsed and written again, json-glib would
 * make it G_MAXINT64 (and the page "9223372036.855 s" instead of "none"). */
static void
test_watched_uint64 (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("appsrc name=wu-src format=time "
      "is-live=true ! fakesink sync=false async=false");
  gint64 id = element_id ("wu-src");
  gchar *message, *name = NULL, *path, *body;
  gboolean running = FALSE;
  WsClient a, b;

  ws_connect (&a, session, url, NULL);
  ws_send (&a, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"duration\"}", id);
  message = ws_next (&a, "properties");
  g_assert_nonnull (strstr (message, "\"name\":\"duration\""));
  g_assert_nonnull (strstr (message, "\"value\":18446744073709551615"));
  g_free (message);

  /* Another page watching more of it: the first gets its one, read again,
   * still as it is. */
  ws_connect (&b, session, url, NULL);
  ws_send (&b, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"duration\"}", id);
  ws_send (&b, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"min-latency\"}", id);
  message = ws_next (&b, "properties");
  while (strstr (message, "min-latency") == NULL) {
    g_free (message);
    message = ws_next (&b, "properties");
  }
  g_free (message);
  message = ws_next (&a, "properties");
  g_assert_nonnull (strstr (message, "\"value\":18446744073709551615"));
  g_assert_null (strstr (message, "min-latency"));
  g_free (message);

  /* Recorded as it is too. */
  ws_send (&a, "{\"type\":\"record-start\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&a, &name, NULL, &running));
  } while (!running);
  count_messages (&a, "properties", 1200);
  ws_send (&a, "{\"type\":\"record-stop\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&a, &name, NULL, &running));
  } while (running);
  path = g_strconcat ("api/recordings/", name, NULL);
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  /* Every duration recorded (size's own maximum is G_MAXINT64). */
  {
    const gchar *at = body;
    gint found = 0;

    while ((at = strstr (at, "\"name\":\"duration\"")) != NULL) {
      const gchar *end = strchr (at, '}');
      gchar *entry = g_strndup (at, end ? (gsize) (end - at) : strlen (at));

      g_assert_nonnull (strstr (entry, "\"value\":18446744073709551615"));
      g_free (entry);
      found++;
      at++;
    }
    g_assert_cmpint (found, >, 0);
  }
  g_free (body);
  g_free (path);
  ws_send (&a, "{\"type\":\"record-delete\",\"name\":\"%s\"}", name);
  g_free (name);

  ws_disconnect (&a);
  ws_disconnect (&b);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* Record, stop, snapshot, download and delete, as the page does. */
static void
test_recordings (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "queue name=rc-queue ! fakesink name=rc-sink");
  gchar *name = NULL, *kind = NULL, *path, *body, *queue_path, *member;
  gboolean running = FALSE;
  JsonObject *error;
  WsClient client;

  ws_connect (&client, session, url, NULL);
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"stats\"}", element_id ("rc-sink"));
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT
      "}", pad_id ("rc-queue", "src"));
  g_assert_cmpuint (count_messages (&client, "recordings", 300), >=, 1);

  ws_send (&client, "{\"type\":\"record-start\",\"view\":"
      "{\"pins\":[\"pipeline0/rc-queue:src\"]}}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&client, &name, NULL, &running));
  } while (!running);
  ws_send (&client, "{\"type\":\"record-start\"}");
  error = next_error (&client);
  g_assert_cmpstr (json_object_get_string_member (error, "reason"), ==,
      "A recording is already running.");
  json_object_unref (error);
  count_messages (&client, "levels", 2200);
  ws_send (&client, "{\"type\":\"record-stop\"}");
  do {
    g_clear_pointer (&name, g_free);
    g_assert_true (next_recording (&client, &name, NULL, &running));
  } while (running);
  ws_send (&client, "{\"type\":\"record-stop\"}");
  error = next_error (&client);
  g_assert_cmpstr (json_object_get_string_member (error, "reason"), ==,
      "No recording is running.");
  json_object_unref (error);

  path = g_strconcat ("api/recordings/", name, NULL);
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  g_assert_true (g_str_has_prefix (body, "{\"format\":"
          "\"pipeline-monitor-recording\""));
  g_assert_nonnull (strstr (body, "\"view\":{\"pins\":"
          "[\"pipeline0/rc-queue:src\"]}"));
  g_assert_nonnull (strstr (body, "\n{\"type\":\"graph\","));
  g_assert_nonnull (strstr (body, "\n{\"type\":\"pads\","));
  g_assert_nonnull (strstr (body, "\"name\":\"stats\""));
  g_assert_true (g_str_has_suffix (body, "\"reason\":\"stopped\"}\n"));
  g_free (body);
  g_free (path);

  /* A snapshot: the state of one moment, every element's properties. */
  ws_send (&client, "{\"type\":\"snapshot\"}");
  do {
    g_clear_pointer (&kind, g_free);
    g_free (name);
    g_assert_true (next_recording (&client, &name, &kind, &running));
  } while (running || g_strcmp0 (kind, "snapshot") != 0);
  path = g_strconcat ("api/recordings/", name, NULL);
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  g_assert_nonnull (strstr (body, "\"kind\":\"snapshot\""));
  /* With the last CPU and memory sample: its Performance panel. */
  g_assert_nonnull (strstr (body, "\"type\":\"performance\""));
  queue_path = graph_path ("rc-queue", NULL);
  member = g_strdup_printf ("\"path\":\"%s\"", queue_path);
  g_assert_nonnull (strstr (body, member));
  g_free (member);
  g_free (queue_path);
  g_assert_true (g_str_has_suffix (body, "\"reason\":\"snapshot\"}\n"));
  g_free (body);
  g_free (path);

  g_assert_cmpuint (get_status ("api/recordings/other.jsonl", "GET", NULL,
          NULL, NULL), ==, SOUP_STATUS_NOT_FOUND);
  g_assert_cmpuint (get_status ("api/recordings", "GET", NULL, &body, NULL),
      ==, SOUP_STATUS_OK);
  g_free (check_message (body));
  g_free (body);

  /* Delete both (each answer lists what is left); a name that is not there
   * is an error. */
  do {
    ws_send (&client, "{\"type\":\"record-delete\",\"name\":\"%s\"}",
        name);
    g_free (name);
  } while (next_recording (&client, &name, NULL, &running));
  ws_send (&client, "{\"type\":\"record-delete\",\"name\":\"x.jsonl\"}");
  error = next_error (&client);
  g_assert_cmpstr (json_object_get_string_member (error, "command"), ==,
      "record-delete");
  json_object_unref (error);

  g_free (kind);
  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* The rules every message follows (docs/protocol.md). */
static const gchar *message_types[] = { "hello", "graph", "log", "findings",
  "levels", "pads", "pad-events", "audio", "video", "metadata", "properties", "latency",
  "performance",
  "error", "bye", "watched-pads", "recordings", NULL
};

/* Each reference to an element or pad has its path next to its id. */
static void
check_references (JsonNode * node)
{
  static const gchar *pairs[][2] = { {"element", "path"}, {"pad", "pad_path"},
  {"from", "from_path"}, {"to", "to_path"}
  };
  GList *members, *l;
  guint i;

  if (JSON_NODE_HOLDS_ARRAY (node)) {
    JsonArray *array = json_node_get_array (node);

    for (i = 0; i < json_array_get_length (array); i++)
      check_references (json_array_get_element (array, i));
    return;
  }
  if (!JSON_NODE_HOLDS_OBJECT (node))
    return;
  if (!json_object_get_boolean_member_with_default (json_node_get_object
          (node), "gone", FALSE))
    for (i = 0; i < G_N_ELEMENTS (pairs); i++)
      if (json_object_has_member (json_node_get_object (node), pairs[i][0]) &&
          !json_object_has_member (json_node_get_object (node), pairs[i][1]))
        g_error ("\"%s\" without \"%s\"", pairs[i][0], pairs[i][1]);
  members = json_object_get_members (json_node_get_object (node));
  for (l = members; l != NULL; l = l->next)
    /* Property values are the element's own data. */
    if (g_strcmp0 (l->data, "value") != 0 && g_strcmp0 (l->data,
            "default") != 0)
      check_references (json_object_get_member (json_node_get_object (node),
              l->data));
  g_list_free (members);
}

/* Checks a message; returns its type. */
static gchar *
check_message (const gchar * text)
{
  JsonNode *root = parse (text);
  JsonObject *o = json_node_get_object (root);
  gchar *type = g_strdup (json_object_get_string_member (o, "type"));

  g_assert_true (g_strv_contains (message_types, type));
  g_assert_cmpint (json_object_get_int_member (o, "protocol"), ==, 1);
  g_assert_cmpint (json_object_get_int_member (o, "time"), >,
      G_GINT64_CONSTANT (1000000000000000));
  check_references (root);
  json_node_unref (root);
  return type;
}

/* Every message and answer follows the rules, and each type shows up. */
static void
test_protocol (void)
{
  const gchar *expected[] = { "hello", "graph", "log", "findings", "levels",
    "pads", "properties", "latency", "error", NULL
  };
  const gchar *endpoints[] = { "api/hello", "api/graph", "api/log",
    "api/findings", "api/levels", "api/pads", NULL
  };
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  /* The second branch pushes into a tee without outputs: a finding. */
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "tee name=pr-tee ! queue name=pr-queue ! fakesink name=pr-sink "
      "pr-tee. ! queue name=pr-dead ! tee");
  GstElement *queue = gst_bin_get_by_name (GST_BIN (pipeline), "pr-queue");
  GHashTable *seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      NULL);
  gint64 end = g_get_monotonic_time () + 8 * G_USEC_PER_SEC;
  WsClient client;
  gchar *body, *path;
  guint i;

  post_warning (queue, "protocol");
  ws_connect (&client, session, url, NULL);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT
      "}", pad_id ("pr-queue", "src"));
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":%"
      G_GINT64_FORMAT "}", element_id ("pr-queue"));
  ws_send (&client, "{\"type\":\"measure-path\",\"from\":%"
      G_GINT64_FORMAT ",\"to\":%" G_GINT64_FORMAT "}",
      pad_id ("pr-queue", "sink"), pad_id ("pr-queue", "src"));
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"stats\"}", element_id ("pr-sink"));
  ws_send (&client, "{\"type\":\"explode\"}");

  while (g_get_monotonic_time () < end &&
      g_hash_table_size (seen) < g_strv_length ((gchar **) expected)) {
    if (!g_main_context_iteration (NULL, FALSE))
      g_usleep (1000);
    while (!g_queue_is_empty (&client.messages)) {
      gchar *message = g_queue_pop_head (&client.messages);
      gchar *type = check_message (message);

      if (g_strv_contains (expected, type))
        g_hash_table_add (seen, type);
      else
        g_free (type);
      g_free (message);
    }
  }
  for (i = 0; expected[i] != NULL; i++)
    if (!g_hash_table_contains (seen, expected[i]))
      g_error ("no \"%s\" message", expected[i]);

  for (i = 0; endpoints[i] != NULL; i++) {
    g_assert_cmpuint (get_status (endpoints[i], "GET", NULL, &body, NULL), ==,
        SOUP_STATUS_OK);
    g_free (check_message (body));
    g_free (body);
  }
  path = g_strdup_printf ("api/properties?element=%" G_GINT64_FORMAT,
      element_id ("pr-sink"));
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  g_free (check_message (body));
  g_free (body);
  g_free (path);

  ws_disconnect (&client);
  g_hash_table_unref (seen);
  gst_object_unref (queue);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* Every connection starts with hello; the same over HTTP. */
static void
test_hello (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  gchar *body, *expected;
  WsClient client;
  JsonNode *root;
  JsonObject *hello;

  ws_connect (&client, session, url, NULL);
  client.got_message = FALSE;
  g_assert_true (g_queue_get_length (&client.messages) > 0 ||
      wait_for (&client.got_message));
  root = parse (g_queue_peek_head (&client.messages));
  hello = json_node_get_object (root);
  g_assert_cmpstr (json_object_get_string_member (hello, "type"), ==,
      "hello");
  g_assert_cmpint (json_object_get_int_member (hello, "protocol"), ==, 1);
  g_assert_cmpstr (json_object_get_string_member (hello, "version"), ==,
      VERSION);
  g_assert_true (g_str_has_prefix (json_object_get_string_member (hello,
              "gstreamer"), "1."));
  g_assert_cmpint (json_object_get_int_member (hello, "pid"), >, 0);
  json_node_unref (root);
  ws_disconnect (&client);

  g_assert_cmpuint (get_status ("api/hello", "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  body = without_envelope (body, "hello");
  expected = g_strdup_printf ("{\"version\":\"%s\",", VERSION);
  g_assert_true (g_str_has_prefix (body, expected));
  g_free (expected);
  g_free (body);
  g_free (url);
  g_object_unref (session);
}

static void
test_monitor_bad_commands (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=bad-sink");
  gint64 pad = pad_id ("bad-sink", "sink");
  WsClient client;
  JsonObject *error;
  gchar *long_command;

  ws_connect (&client, session, url, NULL);
  ws_send (&client, "not json");
  ws_send (&client, "[1, 2]");
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":\"%" G_GINT64_FORMAT
      "\"}", pad);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":-1}");
  ws_send (&client, "{\"type\":\"explode\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  /* Fields of the wrong type, for every command. */
  ws_send (&client, "{\"type\":5}");
  ws_send (&client, "{\"type\":null}");
  ws_send (&client, "{\"type\":[\"monitor\"],\"pad\":%" G_GINT64_FORMAT
      "}", pad);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT
      ".5}", pad);
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":\"1\"}");
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":{}}");
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":1.5}");
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":true}");
  ws_send (&client, "{\"type\":\"measure-path\",\"from\":\"1\",\"to\":2}");
  ws_send (&client, "{\"type\":\"measure-path\",\"from\":1,\"to\":[2]}");
  ws_send (&client, "{\"type\":\"measure-\"}");
  ws_send (&client, "{\"type\":\"unmeasure-element\"}");
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":1,"
      "\"property\":5}");
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":\"1\","
      "\"property\":\"name\"}");
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":1,"
      "\"property\":\"a b\"}");
  /* Things that do not exist. */
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":999999}");
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"no-such-property\"}",
      element_id ("bad-sink"));
  ws_send (&client, "{\"type\":\"measure-path\",\"from\":999998,"
      "\"to\":999999}");
  long_command = g_strnfill (5000, ' ');
  ws_send (&client, "%s", long_command);
  g_free (long_command);
  /* Each is answered with an error, and none started anything. */
  g_assert_cmpuint (count_messages (&client, "error", 600), ==, 24);
  g_assert_cmpuint (count_messages (&client, "latency", 600), ==, 0);
  g_assert_cmpuint (count_messages (&client, "properties", 600), ==, 0);

  ws_send (&client, "not json");
  error = next_error (&client);
  g_assert_true (json_object_get_null_member (error, "command"));
  g_assert_cmpstr (json_object_get_string_member (error, "reason"), ==,
      "Not valid JSON.");
  json_object_unref (error);
  /* An empty message (found by fuzzing: it reached the JSON parser as
   * NULL, a GLib critical in the program). */
  ws_send (&client, "%s", "");
  error = next_error (&client);
  g_assert_cmpstr (json_object_get_string_member (error, "reason"), ==,
      "A command is a JSON object.");
  json_object_unref (error);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":\"x\"}");
  error = next_error (&client);
  g_assert_cmpstr (json_object_get_string_member (error, "command"), ==,
      "watch-pad");
  g_assert_cmpstr (json_object_get_string_member (error, "reason"), ==,
      "\"pad\" must be a positive whole number.");
  json_object_unref (error);

  /* Unknown pads are answered with "gone", not an error. */
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":999999999}");
  g_assert_cmpint (next_stats (&client, 999999999), ==, -1);
  g_assert_cmpint (viewers (pad), ==, 0);
  g_assert_cmpuint (count_messages (&client, "error", 300), ==, 0);

  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* The next pads entry for pad, which must not be gone. */
static JsonNode *
next_entry (WsClient * client, gint64 pad)
{
  while (TRUE) {
    gchar *message = ws_next (client, "pads");
    JsonNode *root = parse (message);
    JsonArray *pads = json_object_get_array_member (json_node_get_object
        (root), "pads");
    JsonNode *entry = NULL;
    guint i;

    for (i = 0; i < json_array_get_length (pads); i++)
      if (json_object_get_int_member (json_array_get_object_element (pads, i),
              "pad") == pad)
        entry = json_node_copy (json_array_get_element (pads, i));
    json_node_unref (root);
    g_free (message);
    if (entry != NULL)
      return entry;
  }
}

static void
test_monitor_values (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,framerate=30/1 ! fakesink name=values-sink");
  gint64 pad = pad_id ("values-sink", "sink");
  WsClient client;
  JsonNode *node = NULL;
  JsonObject *entry, *last, *window;
  gint tries;

  ws_connect (&client, session, url, NULL);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  /* Wait for a full window. */
  for (tries = 0; tries < 8; tries++) {
    g_clear_pointer (&node, json_node_unref);
    node = next_entry (&client, pad);
  }
  entry = json_node_get_object (node);

  g_assert_cmpint (json_object_get_int_member (entry, "bytes"), >, 0);
  last = json_object_get_object_member (entry, "last");
  g_assert_false (json_object_get_null_member (last, "pts"));
  /* Frame durations are rounded to whole ns. */
  g_assert_cmpint (ABS (json_object_get_int_member (last, "duration") -
          GST_SECOND / 30), <=, 1);
  /* Live, so on time within a frame or two. */
  g_assert_cmpint (ABS (json_object_get_int_member (last, "delay")), <,
      GST_SECOND);
  g_assert_cmpstr (json_object_get_string_member
      (json_object_get_object_member (entry, "segment"), "format"), ==,
      "time");
  window = json_object_get_object_member (entry, "window");
  g_assert_cmpfloat (json_object_get_double_member (window, "buffers_per_s"),
      >, 20);
  g_assert_cmpfloat (json_object_get_double_member (window, "buffers_per_s"),
      <, 40);
  g_assert_cmpint (json_object_get_int_member (window, "gap_avg"), >,
      GST_SECOND / 60);
  json_node_unref (node);

  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* Queue levels and pipeline times */

static GstPadProbeReturn
hold (GstPad * pad, GstPadProbeInfo * info, gpointer user_data)
{
  return GST_PAD_PROBE_OK;
}

/* The entry of /api/levels' "queues" whose path ends with name, or NULL. */
static JsonObject *
find_queue (JsonNode * root, const gchar * name)
{
  JsonArray *queues = json_object_get_array_member (json_node_get_object
      (root), "queues");
  guint i;

  for (i = 0; i < json_array_get_length (queues); i++) {
    JsonObject *q = json_array_get_object_element (queues, i);

    if (g_str_has_suffix (json_object_get_string_member (q, "path"), name))
      return q;
  }
  return NULL;
}

/* Polls /api/levels for up to 5 s until the queue has the given number of
 * buffers and at least one overrun. */
static JsonNode *
wait_full (const gchar * name, gint64 buffers)
{
  gint tries;

  for (tries = 0; tries < 50; tries++) {
    gchar *text;
    JsonNode *root;
    JsonObject *q;

    get_status ("api/levels", "GET", NULL, &text, NULL);
    root = parse (text);
    q = find_queue (root, name);
    if (q != NULL && json_object_get_int_member (q, "overruns") > 0 &&
        json_object_get_int_member (json_array_get_object_element
            (json_object_get_array_member (q, "levels"), 0), "buffers") ==
        buffers) {
      g_free (text);
      return root;
    }
    g_free (text);
    json_node_unref (root);
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  return NULL;
}

/* The queue entry of the element whose path ends with suffix in
 * /api/levels, or NULL; *root to unref. */
static JsonObject *
levels_entry (const gchar * suffix, JsonNode ** root)
{
  gchar *body;
  JsonArray *queues;
  guint i;

  get_status ("api/levels", "GET", NULL, &body, NULL);
  *root = parse (body);
  g_free (body);
  queues = json_object_get_array_member (json_node_get_object (*root),
      "queues");
  for (i = 0; i < json_array_get_length (queues); i++) {
    JsonObject *q = json_array_get_object_element (queues, i);

    if (g_str_has_suffix (json_object_get_string_member (q, "path"), suffix))
      return q;
  }
  return NULL;
}

/* appsrc's and appsink's own queues: levels, limits, what a limit does,
 * the counts; what this GStreamer cannot read is null (counts and
 * appsink's level before 1.28). appsrc: buffers timed 10 s ahead wait in
 * it behind a syncing sink; appsink: nobody pulls. */
/* Its streaming thread has sent a segment (on a slow machine, after the
 * level is already up). */
static gboolean
has_segment (JsonObject * q)
{
  JsonNode *segment = json_object_get_member (q, "segment");

  return segment != NULL && JSON_NODE_HOLDS_OBJECT (segment);
}

static void
test_app_levels (void)
{
  GstElement *pipeline = start_pipeline ("appsrc name=al-src format=time "
      "caps=video/x-raw,format=GRAY8,width=16,height=16,framerate=30/1 ! "
      "fakesink sync=true async=false "
      "videotestsrc is-live=true ! appsink name=al-sink max-buffers=3");
  GstElement *appsrc = gst_bin_get_by_name (GST_BIN (pipeline), "al-src");
  guint major, minor, micro, nano;
  gboolean new_counts;
  JsonObject *q, *limits, *counts;
  JsonArray *levels;
  JsonNode *root = NULL;
  gint i, tries;

  gst_version (&major, &minor, &micro, &nano);
  new_counts = major > 1 || minor >= 28;
  for (i = 0; i < 6; i++) {
    GstBuffer *b = gst_buffer_new_allocate (NULL, 256, NULL);
    GstFlowReturn ret;

    GST_BUFFER_PTS (b) = 10 * GST_SECOND + i * GST_MSECOND;
    g_signal_emit_by_name (appsrc, "push-buffer", b, &ret);
    gst_buffer_unref (b);
  }
  for (tries = 0, q = NULL; tries < 50; tries++) {
    g_clear_pointer (&root, json_node_unref);
    q = levels_entry ("/al-src", &root);
    if (q && has_segment (q) &&
        json_array_get_length (json_object_get_array_member (q,
                "levels")) == 1 && json_object_get_int_member
        (json_array_get_object_element (json_object_get_array_member (q,
                    "levels"), 0), "bytes") >= 5 * 256)
      break;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_assert_nonnull (q);
  g_assert_cmpstr (json_object_get_string_member (q, "kind"), ==, "appsrc");
  /* No block, no leaky-type: past max-bytes it only signals. */
  g_assert_cmpstr (json_object_get_string_member (q, "at_limit"), ==,
      "signals");
  g_assert_cmpstr (json_object_get_string_member
      (json_object_get_object_member (q, "segment"), "format"), ==, "time");
  limits = json_object_get_object_member (q, "limits");
  g_assert_cmpint (json_object_get_int_member (limits, "bytes"), ==, 200000);
  levels = json_object_get_array_member (q, "levels");
  g_assert_cmpint (json_object_get_int_member (json_array_get_object_element
          (levels, 0), "bytes"), >=, 5 * 256);
  counts = json_object_get_object_member (q, "counts");
  if (new_counts)
    g_assert_cmpint (json_object_get_int_member (counts, "in"), ==, 6);
  else
    g_assert_true (json_object_get_null_member (counts, "in"));

  for (tries = 0; tries < 50; tries++) {
    g_clear_pointer (&root, json_node_unref);
    q = levels_entry ("/al-sink", &root);
    if (q && has_segment (q) && (!new_counts || json_object_get_int_member
            (json_object_get_object_member (q, "counts"), "in") >= 3))
      break;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_assert_nonnull (q);
  g_assert_cmpstr (json_object_get_string_member (q, "kind"), ==, "appsink");
  /* Nobody pulls: it waits, holding up its pipeline. */
  g_assert_cmpstr (json_object_get_string_member (q, "at_limit"), ==,
      "blocks");
  g_assert_cmpstr (json_object_get_string_member
      (json_object_get_object_member (q, "segment"), "format"), ==, "time");
  /* It keeps its last sample by default. */
  g_assert_false (json_object_get_null_member (q, "last_pts"));
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
          (q, "limits"), "buffers"), ==, 3);
  levels = json_object_get_array_member (q, "levels");
  if (new_counts)
    g_assert_cmpint (json_object_get_int_member (json_array_get_object_element
            (levels, 0), "buffers"), ==, 3);
  else
    g_assert_cmpuint (json_array_get_length (levels), ==, 0);

  json_node_unref (root);
  gst_object_unref (appsrc);
  stop_pipeline (pipeline);
}

static void
test_levels (void)
{
  GstElement *pipeline = gst_parse_launch ("videotestsrc is-live=true ! "
      "queue name=lv-queue leaky=downstream max-size-buffers=5 ! "
      "fakesink async=false", NULL);
  GstElement *queue = gst_bin_get_by_name (GST_BIN (pipeline), "lv-queue");
  GstPad *src = gst_element_get_static_pad (queue, "src");
  JsonNode *root;
  JsonObject *q, *limits, *p = NULL;
  JsonArray *pipelines;
  guint i;

  /* The queue's thread waits on its first buffer (events and queries still
   * pass, so the source can negotiate); the queue fills up and then drops
   * the oldest (leaky) instead of blocking. */
  gst_pad_add_probe (src, GST_PAD_PROBE_TYPE_BLOCK |
      GST_PAD_PROBE_TYPE_BUFFER, hold, NULL, NULL);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);

  root = wait_full ("/lv-queue", 5);
  g_assert_nonnull (root);
  g_assert_cmpint (json_object_get_int_member (json_node_get_object (root),
          "protocol"), ==, 1);
  q = find_queue (root, "/lv-queue");
  g_assert_cmpstr (json_object_get_string_member (q, "kind"), ==, "queue");
  g_assert_cmpstr (json_object_get_string_member (q, "leaky"), ==,
      "downstream");
  limits = json_object_get_object_member (q, "limits");
  g_assert_cmpint (json_object_get_int_member (limits, "buffers"), ==, 5);

  pipelines = json_object_get_array_member (json_node_get_object (root),
      "pipelines");
  for (i = 0; i < json_array_get_length (pipelines); i++) {
    JsonObject *candidate = json_array_get_object_element (pipelines, i);

    if (json_object_get_int_member (candidate, "element") > 0 &&
        g_strcmp0 (json_object_get_string_member (candidate, "path"),
            GST_OBJECT_NAME (pipeline)) == 0)
      p = candidate;
  }
  g_assert_nonnull (p);
  g_assert_cmpstr (json_object_get_string_member (p, "state"), ==,
      "PLAYING");
  g_assert_nonnull (json_object_get_string_member (p, "clock"));
  g_assert_cmpint (json_object_get_int_member (p, "running_time"), >, 0);
  json_node_unref (root);

  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (src);
  gst_object_unref (queue);
  gst_object_unref (pipeline);
}

/* An element without pads that gives the pipeline its clock, as an audio
 * sink does. */
typedef GstElement PmTestClock;
typedef GstElementClass PmTestClockClass;
G_DEFINE_TYPE (PmTestClock, pm_test_clock, GST_TYPE_ELEMENT);

static GstClock *
pm_test_clock_provide (GstElement * element)
{
  return gst_system_clock_obtain ();
}

static void
pm_test_clock_class_init (PmTestClockClass * klass)
{
  klass->provide_clock = pm_test_clock_provide;
}

static void
pm_test_clock_init (PmTestClock * element)
{
  GST_OBJECT_FLAG_SET (element, GST_ELEMENT_FLAG_PROVIDE_CLOCK);
}

/* queue2 reports how full its buffer is; the clock's provider is named. */
static void
test_levels_buffering_clock (void)
{
  GstElement *pipeline = start_pipeline ("audiotestsrc is-live=true ! "
      "queue2 name=bf-queue use-buffering=true ! fakesink async=false");
  GstElement *clock = g_object_new (pm_test_clock_get_type (), "name",
      "bf-clock", NULL);
  gboolean buffering = FALSE, provider = FALSE;
  gint tries;

  gst_element_set_state (pipeline, GST_STATE_PAUSED);
  gst_bin_add (GST_BIN (pipeline), clock);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);

  for (tries = 0; tries < 50 && !(buffering && provider); tries++) {
    gchar *text;
    JsonNode *root;
    JsonObject *q;
    JsonArray *pipelines;
    guint i;

    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
    get_status ("api/levels", "GET", NULL, &text, NULL);
    root = parse (text);
    q = find_queue (root, "/bf-queue");
    if (q != NULL && json_object_has_member (q, "buffering")) {
      gint64 percent = json_object_get_int_member (q, "buffering");

      g_assert_cmpint (percent, >=, 0);
      g_assert_cmpint (percent, <=, 100);
      buffering = TRUE;
    }
    pipelines = json_object_get_array_member (json_node_get_object (root),
        "pipelines");
    for (i = 0; i < json_array_get_length (pipelines); i++) {
      JsonObject *p = json_array_get_object_element (pipelines, i);
      const gchar *path = json_object_get_string_member_with_default (p,
          "clock_provider", NULL);

      if (path != NULL && g_str_has_suffix (path, "/bf-clock"))
        provider = TRUE;
    }
    json_node_unref (root);
    g_free (text);
  }
  g_assert_true (buffering);
  g_assert_true (provider);
  stop_pipeline (pipeline);
}

/* multiqueue reports one level per sink pad, with the pad's id. */
static void
test_levels_multiqueue (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "multiqueue name=lv-mq ! fakesink async=false");
  gint64 pad = pad_id ("lv-mq", "sink_0");
  gboolean found = FALSE;
  gint tries;

  for (tries = 0; tries < 20 && !found; tries++) {
    gchar *text;
    JsonNode *root;
    JsonObject *q;

    get_status ("api/levels", "GET", NULL, &text, NULL);
    root = parse (text);
    g_free (text);
    q = find_queue (root, "/lv-mq");
    if (q != NULL) {
      JsonArray *levels = json_object_get_array_member (q, "levels");

      g_assert_cmpstr (json_object_get_string_member (q, "kind"), ==,
          "multiqueue");
      g_assert_cmpuint (json_array_get_length (levels), ==, 1);
      g_assert_cmpint (json_object_get_int_member
          (json_array_get_object_element (levels, 0), "pad"), ==, pad);
      found = TRUE;
    }
    json_node_unref (root);
    if (!found)
      g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_assert_true (found);
  stop_pipeline (pipeline);
}

/* Levels are also sent to every page, every 250 ms. */
static void
test_levels_websocket (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  WsClient client;
  gchar *message;

  ws_connect (&client, session, url, NULL);
  message = ws_next (&client, "levels");
  g_assert_nonnull (strstr (message, "\"protocol\":1"));
  g_assert_nonnull (strstr (message, "\"queues\":["));
  g_free (message);
  ws_disconnect (&client);
  g_free (url);
  g_object_unref (session);
}

/* Remote access */

/* status of GET path at port, with optional extra headers (name, value,
 * ..., NULL); *set_cookie and *location if asked. */
static guint
remote_get (guint port, const gchar * path, gchar ** set_cookie,
    gchar ** location, ...)
{
  SoupSession *session = soup_session_new ();
  gchar *url = g_strdup_printf ("http://127.0.0.1:%u%s", port, path);
  SoupMessage *msg = soup_message_new ("GET", url);
  SoupMessageHeaders *out = soup_message_get_request_headers (msg);
  GBytes *bytes;
  guint status;
  const gchar *name;
  va_list args;

  va_start (args, location);
  while ((name = va_arg (args, const gchar *)) != NULL)
    soup_message_headers_replace (out, name, va_arg (args, const gchar *));
  va_end (args);
  soup_message_add_flags (msg, SOUP_MESSAGE_NO_REDIRECT);
  bytes = soup_session_send_and_read (session, msg, NULL, NULL);
  status = soup_message_get_status (msg);
  if (set_cookie)
    *set_cookie = g_strdup (soup_message_headers_get_one
        (soup_message_get_response_headers (msg), "Set-Cookie"));
  if (location)
    *location = g_strdup (soup_message_headers_get_one
        (soup_message_get_response_headers (msg), "Location"));
  g_clear_pointer (&bytes, g_bytes_unref);
  g_object_unref (msg);
  g_object_unref (session);
  g_free (url);
  return status;
}

static guint
port_of (PmServer * server)
{
  GUri *uri = g_uri_parse (pm_server_get_url (server), G_URI_FLAGS_NONE,
      NULL);
  guint port = g_uri_get_port (uri);

  g_uri_unref (uri);
  return port;
}

/* A WebSocket to port, with an Authorization header if bearer: TRUE if it
 * opened. */
static gboolean
remote_ws (guint port, const gchar * bearer)
{
  SoupSession *session = soup_session_new ();
  gchar *url = g_strdup_printf ("ws://127.0.0.1:%u/ws", port);
  SoupMessage *msg = soup_message_new ("GET", url);
  WsClient client;
  gboolean opened;

  if (bearer != NULL)
    soup_message_headers_replace (soup_message_get_request_headers (msg),
        "Authorization", bearer);
  memset (&client, 0, sizeof (client));
  g_queue_init (&client.messages);
  soup_session_websocket_connect_async (session, msg, NULL, NULL,
      G_PRIORITY_DEFAULT, NULL, on_connected, &client);
  g_assert_true (wait_for (&client.connected));
  opened = client.conn != NULL;
  ws_disconnect (&client);
  g_object_unref (msg);
  g_object_unref (session);
  g_free (url);
  return opened;
}

/* Listening beyond this machine, with a token: nothing without it; the
 * link with ?token= sets a cookie and leaves the token out of the address;
 * the cookie or an Authorization header let a request in; a page of
 * another site never. */
static void
test_remote_token (void)
{
  PmModel *model = pm_model_new ();
  PmAccess access = { "0.0.0.0", "s3cret", FALSE, FALSE };
  PmServer *server = pm_server_new_full (model, 0, NULL, &access, NULL);
  guint port = port_of (server);
  gchar *cookie = NULL, *location = NULL, *own;

  g_assert_true (pm_server_is_remote (server));
  g_assert_cmpstr (pm_server_get_token (server), ==, "s3cret");
  g_assert_true (g_str_has_suffix (pm_server_get_url (server),
          "/?token=s3cret"));
  g_assert_cmpuint (remote_get (port, "/api/hello", NULL, NULL, NULL), ==,
      403);
  g_assert_cmpuint (remote_get (port, "/api/hello", NULL, NULL,
          "Authorization", "Bearer wrong", NULL), ==, 403);
  g_assert_cmpuint (remote_get (port, "/api/hello", NULL, NULL,
          "Authorization", "Bearer s3cret", NULL), ==, 200);
  g_assert_cmpuint (remote_get (port, "/api/hello?token=s3cret", NULL, NULL,
          NULL), ==, 200);
  g_assert_cmpuint (remote_get (port, "/?token=s3cret", &cookie, &location,
          NULL), ==, 302);
  g_assert_nonnull (strstr (cookie, "pm_token=s3cret"));
  g_assert_nonnull (strstr (cookie, "HttpOnly"));
  g_assert_nonnull (strstr (cookie, "SameSite=Strict"));
  g_assert_null (strstr (location, "token"));
  g_assert_cmpuint (remote_get (port, "/api/graph", NULL, NULL,
          "Cookie", "pm_token=s3cret", NULL), ==, 200);
  g_assert_cmpuint (remote_get (port, "/api/graph", NULL, NULL,
          "Cookie", "pm_token=s3cret", "Origin", "http://evil.example",
          NULL), ==, 403);
  own = g_strdup_printf ("http://127.0.0.1:%u", port);
  g_assert_cmpuint (remote_get (port, "/api/graph", NULL, NULL,
          "Cookie", "pm_token=s3cret", "Origin", own, NULL), ==, 200);
  /* Any name the machine is reached by: the token protects it. */
  g_assert_cmpuint (remote_get (port, "/api/hello", NULL, NULL,
          "Authorization", "Bearer s3cret", "Host", "cam.example:8765",
          NULL), ==, 200);
  g_assert_false (remote_ws (port, NULL));
  g_assert_false (remote_ws (port, "Bearer wrong"));
  g_assert_true (remote_ws (port, "Bearer s3cret"));
  pm_server_free (server);
  pm_model_free (model);
  g_free (own);
  g_free (cookie);
  g_free (location);
}

/* SRT and RTP statistics as the "transport" entries send them, for fixed
 * stats as srtsrc, srtsink and rtpjitterbuffer report them; and the totals
 * the problems use. Golden: what 0.16 sends. */
static gchar *
transport_text (PmTransportKind kind, const gchar * stats_text)
{
  GstStructure *stats = gst_structure_from_string (stats_text, NULL);
  GString *json = g_string_new (NULL);
  gpointer values;

  g_assert_nonnull (stats);
  if (kind == PM_TRANSPORT_RTP) {
    values = pm_rtp_stats_from (stats);
    pm_rtp_domain ()->write (json, values);
  } else {
    values = pm_srt_stats_from (stats, kind == PM_TRANSPORT_SRT_RECEIVE);
    pm_srt_domain ()->write (json, values);
  }
  g_free (values);
  gst_structure_free (stats);
  return g_string_free (json, FALSE);
}

static const gchar *transport_expected[] = {
      "\"kind\":\"srt-receive\",\"links\":[{\"packets\":1200,\"lost\":12,"
      "\"retransmitted\":11,\"dropped\":3,\"rtt_ms\":18.250,\"rate_mbps\""
      ":4.500,\"latency_ms\":120}],",
      "\"kind\":\"srt-send\",\"links\":[{\"packets\":900,\"lost\":4,\"ret"
      "ransmitted\":5,\"dropped\":0,\"rtt_ms\":20.000,\"rate_mbps\":3.250"
      ",\"latency_ms\":null}],",
      "\"kind\":\"rtp\",\"pushed\":5000,\"lost\":7,\"late\":2,\"duplicate"
      "s\":1,\"jitter\":350000,\"rtx_requests\":9,\"rtx_success\":8,\"rtx"
      "_rtt\":40000000,",
      "\"kind\":\"rtp\",\"pushed\":10,\"lost\":null,\"late\":null,\"dupli"
      "cates\":null,\"jitter\":null,\"rtx_requests\":null,\"rtx_success\""
      ":null,\"rtx_rtt\":null,",
      "\"kind\":\"srt-receive\",\"links\":[{\"packets\":100,\"lost\":null"
      ",\"retransmitted\":null,\"dropped\":0,\"rtt_ms\":5.000,\"rate_mbps"
      "\":null,\"latency_ms\":null},{\"packets\":200,\"lost\":null,\"retr"
      "ansmitted\":null,\"dropped\":1,\"rtt_ms\":6.000,\"rate_mbps\":null"
      ",\"latency_ms\":null}],"
};

static void
test_transport_messages (void)
{
  struct
  {
    PmTransportKind kind;
    const gchar *stats;
  } cases[] = {
    {PM_TRANSPORT_SRT_RECEIVE, "application/x-srt-statistics, "
          "packets-received=(gint64)1200, packets-received-lost=(int)12, "
          "packets-received-retransmitted=(gint64)11, "
          "packets-received-dropped=(gint64)3, rtt-ms=(double)18.25, "
          "receive-rate-mbps=(double)4.5, negotiated-latency-ms=(int)120"},
    {PM_TRANSPORT_SRT_SEND, "application/x-srt-statistics, "
          "packets-sent=(gint64)900, packets-sent-lost=(int)4, "
          "packets-retransmitted=(int)5, packets-sent-dropped=(gint64)0, "
          "rtt-ms=(double)20.0, send-rate-mbps=(double)3.25"},
    {PM_TRANSPORT_RTP, "application/x-rtp-jitterbuffer-stats, "
          "num-pushed=(guint64)5000, num-lost=(guint64)7, "
          "num-late=(guint64)2, num-duplicates=(guint64)1, "
          "avg-jitter=(guint64)350000, rtx-count=(guint64)9, "
          "rtx-success-count=(guint64)8, rtx-rtt=(guint64)40000000"},
    /* Fields missing: -1 is not sent as a count. */
    {PM_TRANSPORT_RTP, "application/x-rtp-jitterbuffer-stats, "
          "num-pushed=(guint64)10"},
  };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    gchar *json = transport_text (cases[i].kind, cases[i].stats);

    g_assert_cmpstr (json, ==, transport_expected[i]);
    g_free (json);
  }
  /* A listener: one link per caller, in "callers". */
  {
    GstStructure *stats = gst_structure_new_empty ("application/x-srt-statistics");
    GValueArray *callers;
    GValue v = G_VALUE_INIT;
    GString *json = g_string_new (NULL);

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS;
    callers = g_value_array_new (2);
    g_value_init (&v, GST_TYPE_STRUCTURE);
    for (i = 0; i < 2; i++) {
      GstStructure *link = gst_structure_new ("caller",
          "packets-received", G_TYPE_INT64, (gint64) (100 * (i + 1)),
          "packets-received-dropped", G_TYPE_INT64, (gint64) i,
          "rtt-ms", G_TYPE_DOUBLE, 5.0 + i, NULL);

      gst_value_set_structure (&v, link);
      g_value_array_append (callers, &v);
      gst_structure_free (link);
    }
    g_value_unset (&v);
    gst_structure_take_value (stats, "callers", (g_value_init (&v,
                g_value_array_get_type ()), g_value_take_boxed (&v, callers), &v));
    G_GNUC_END_IGNORE_DEPRECATIONS;
    {
      PmSrtStats *s = pm_srt_stats_from (stats, TRUE);

      pm_srt_domain ()->write (json, s);
      g_free (s);
    }
    g_assert_cmpstr (json->str, ==, transport_expected[4]);
    g_string_free (json, TRUE);
    gst_structure_free (stats);
  }
  /* A listener nobody called yet: no links. */
  {
    GstStructure *stats = gst_structure_new_empty ("application/x-srt-statistics");
    GValue v = G_VALUE_INIT;
    GString *json = g_string_new (NULL);
    PmSrtStats *s;

    G_GNUC_BEGIN_IGNORE_DEPRECATIONS;
    g_value_init (&v, g_value_array_get_type ());
    g_value_take_boxed (&v, g_value_array_new (0));
    gst_structure_take_value (stats, "callers", &v);
    G_GNUC_END_IGNORE_DEPRECATIONS;
    s = pm_srt_stats_from (stats, TRUE);
    g_assert_cmpuint (s->n_links, ==, 0);
    pm_srt_domain ()->write (json, s);
    g_assert_cmpstr (json->str, ==, "\"kind\":\"srt-receive\",\"links\":[],");
    g_free (s);
    g_string_free (json, TRUE);
    gst_structure_free (stats);
  }
}

/* The last seconds: two halves, oldest first; a third drops the oldest;
 * too much for the limit gives the newest half alone. */
static void
test_flight (void)
{
  PmFlight *f = pm_flight_new (10 * G_USEC_PER_SEC, 1000);
  GPtrArray *lines;
  gint64 since;

  g_assert_true (pm_flight_due (f, 0));
  pm_flight_add (f, "lost");
  pm_flight_begin (f, 1000);
  pm_flight_add (f, "a");
  g_assert_false (pm_flight_due (f, 5 * G_USEC_PER_SEC));
  g_assert_true (pm_flight_due (f, 1000 + 10 * G_USEC_PER_SEC));
  pm_flight_begin (f, 2000);
  pm_flight_add (f, "b");
  lines = pm_flight_lines (f, 1000, &since);
  g_assert_cmpuint (lines->len, ==, 2);
  g_assert_cmpstr (g_ptr_array_index (lines, 0), ==, "a");
  g_assert_cmpint (since, ==, 1000);
  g_ptr_array_unref (lines);
  pm_flight_begin (f, 3000);
  pm_flight_add (f, "c");
  lines = pm_flight_lines (f, 1000, &since);
  g_assert_cmpuint (lines->len, ==, 2);
  g_assert_cmpstr (g_ptr_array_index (lines, 0), ==, "b");
  g_ptr_array_unref (lines);
  lines = pm_flight_lines (f, 3, &since);
  g_assert_cmpuint (lines->len, ==, 1);
  g_assert_cmpstr (g_ptr_array_index (lines, 0), ==, "c");
  g_assert_cmpint (since, ==, 3000);
  g_ptr_array_unref (lines);
  /* A half at half the memory limit is due. */
  pm_flight_add (f, "0123456789012345678901234567890123456789012345678901234"
      "56789012345678901234567890123456789012345678901234567890123456789012"
      "3456789012345678901234567890123456789012345678901234567890123456789"
      "0123456789012345678901234567890123456789012345678901234567890123456"
      "7890123456789012345678901234567890123456789012345678901234567890123"
      "4567890123456789012345678901234567890123456789012345678901234567890"
      "1234567890123456789012345678901234567890123456789012345678901234567"
      "8901234567890123456789012345678901234567890123456789");
  g_assert_cmpuint (pm_flight_size (f), >=, 500);
  g_assert_true (pm_flight_due (f, 3001));
  pm_flight_free (f);
}

/* Which addresses are public, for the warning at start. */
static void
test_public_address (void)
{
  const gchar *public[] = { "8.8.8.8", "203.0.113.7", "2001:4860::8888",
    NULL
  };
  const gchar *not_public[] = { "127.0.0.1", "10.1.2.3", "172.17.0.1",
    "192.168.1.10", "169.254.1.1", "100.64.0.1", "100.127.255.1", "0.0.0.0",
    "::1", "fe80::1", "fd12:3456::1", "not an address", NULL
  };
  guint i;

  for (i = 0; public[i]; i++)
    g_assert_true (pm_server_address_is_public (public[i]));
  for (i = 0; not_public[i]; i++)
    g_assert_false (pm_server_address_is_public (not_public[i]));
}

/* On all addresses: the link has the address the system sends from (any
 * network can use it), and the machine's name is the second link. */
static void
test_remote_links (void)
{
  PmModel *model = pm_model_new ();
  PmAccess access = { "0.0.0.0", "t", FALSE, FALSE };
  PmServer *server = pm_server_new_full (model, 0, NULL, &access, NULL);
  GUri *uri = g_uri_parse (pm_server_get_url (server), G_URI_FLAGS_NONE,
      NULL);

  /* Machines without a default route have only the name. */
  if (pm_server_get_name_url (server) != NULL) {
    g_assert_true (g_hostname_is_ip_address (g_uri_get_host (uri)));
    g_assert_nonnull (strstr (pm_server_get_name_url (server),
            g_get_host_name ()));
    g_assert_true (g_str_has_suffix (pm_server_get_name_url (server),
            "/?token=t"));
  }
  g_uri_unref (uri);
  pm_server_free (server);
  pm_model_free (model);
}

/* Without a token given, a random one: 128 bits, different each start. */
static void
test_remote_random_token (void)
{
  PmModel *model = pm_model_new ();
  PmAccess access = { "0.0.0.0", NULL, FALSE, FALSE };
  PmServer *a = pm_server_new_full (model, 0, NULL, &access, NULL);
  PmServer *b = pm_server_new_full (model, 0, NULL, &access, NULL);
  const gchar *t = pm_server_get_token (a);
  guint i;

  g_assert_nonnull (t);
  g_assert_cmpuint (strlen (t), ==, 32);
  for (i = 0; t[i]; i++)
    g_assert_true (g_ascii_isxdigit (t[i]));
  g_assert_cmpstr (t, !=, pm_server_get_token (b));
  pm_server_free (b);
  pm_server_free (a);
  pm_model_free (model);
}

/* token=none: open to anyone who reaches the machine by its address or
 * name; another site's name pointed at it (DNS rebinding) is refused. */
static void
test_remote_no_token (void)
{
  PmModel *model = pm_model_new ();
  PmAccess access = { "0.0.0.0", NULL, TRUE, FALSE };
  PmServer *server = pm_server_new_full (model, 0, NULL, &access, NULL);
  guint port = port_of (server);
  gchar *named = g_strdup_printf ("%s:%u", g_get_host_name (), port);

  g_assert_null (pm_server_get_token (server));
  g_assert_null (strstr (pm_server_get_url (server), "token"));
  g_assert_cmpuint (remote_get (port, "/api/hello", NULL, NULL, NULL), ==,
      200);
  g_assert_cmpuint (remote_get (port, "/api/hello", NULL, NULL, "Host",
          named, NULL), ==, 200);
  g_assert_cmpuint (remote_get (port, "/api/hello", NULL, NULL, "Host",
          "evil.example:8765", NULL), ==, 403);
  g_assert_true (remote_ws (port, NULL));
  pm_server_free (server);
  pm_model_free (model);
  g_free (named);
}

/* Secrets in the live page are hidden by default: a password in a URI and
 * a property named like one, in properties and in the .dot. */
static void
test_secrets_hidden (void)
{
  GstElement *pipeline;
  gchar *path, *body;
  gint64 id;

  if (!has_elements ("souphttpsrc", NULL)) {
    g_test_skip ("souphttpsrc not installed");
    return;
  }
  /* Not started: it would try to connect. */
  pipeline = gst_parse_launch ("souphttpsrc name=sec-src "
      "location=http://bob:pa55@127.0.0.1:1/x user-pw=sekret ! "
      "fakesink name=sec-sink", NULL);
  id = element_id ("sec-src");
  path = g_strdup_printf ("api/properties?element=%" G_GINT64_FORMAT, id);
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==, 200);
  g_assert_null (strstr (body, "pa55"));
  g_assert_null (strstr (body, "sekret"));
  g_assert_nonnull (strstr (body, "http://(hidden)@127.0.0.1:1/x"));
  g_free (body);
  g_free (path);
  path = g_strdup_printf ("api/dot?pipeline=%" G_GINT64_FORMAT,
      element_id (GST_OBJECT_NAME (pipeline)));
  g_assert_cmpuint (get_status (path, "GET", NULL, &body, NULL), ==, 200);
  g_assert_null (strstr (body, "pa55"));
  g_assert_null (strstr (body, "sekret"));
  g_assert_nonnull (strstr (body, "user-pw=\\\"(hidden)\\\""));
  g_free (body);
  g_free (path);
  gst_object_unref (pipeline);
}

/* Element properties */

/* The id the page would use for an element with this name. */
static gint64
element_id (const gchar * name)
{
  gchar *graph;
  gchar *needle = g_strdup_printf ("\"name\":\"%s\"", name);
  gchar *at;
  gint64 id = 0;

  get_status ("api/graph", "GET", NULL, &graph, NULL);
  /* Elements are written as {"id":N,"name":"...",...}. */
  at = strstr (graph, needle);
  if (at != NULL) {
    while (at > graph && !g_str_has_prefix (at, "{\"id\":"))
      at--;
    id = g_ascii_strtoll (at + strlen ("{\"id\":"), NULL, 10);
  }
  g_free (needle);
  g_free (graph);
  g_assert_cmpint (id, >, 0);
  return id;
}

static JsonObject *
property (JsonNode * root, const gchar * name)
{
  JsonObject *element = json_array_get_object_element
      (json_object_get_array_member (json_node_get_object (root), "elements"),
      0);
  JsonArray *props = json_object_get_array_member (element, "properties");
  guint i;

  for (i = 0; i < json_array_get_length (props); i++) {
    JsonObject *p = json_array_get_object_element (props, i);

    if (g_strcmp0 (json_object_get_string_member (p, "name"), name) == 0)
      return p;
  }
  return NULL;
}

static JsonNode *
get_properties (gint64 id)
{
  gchar *path = g_strdup_printf ("api/properties?element=%" G_GINT64_FORMAT,
      id);
  gchar *text;
  JsonNode *root;

  g_assert_cmpuint (get_status (path, "GET", NULL, &text, NULL), ==, 200);
  root = parse (text);
  g_free (text);
  g_free (path);
  return root;
}

static void
test_properties (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "queue name=props-queue max-size-buffers=7 leaky=upstream ! "
      "fakesink name=props-sink async=false");
  JsonNode *root;
  JsonObject *p;

  root = get_properties (element_id ("props-queue"));
  p = property (root, "max-size-buffers");
  g_assert_cmpint (json_object_get_int_member (p, "value"), ==, 7);
  g_assert_cmpint (json_object_get_int_member (p, "default"), ==, 200);
  g_assert_true (json_object_get_boolean_member (p, "changed"));
  g_assert_true (json_object_has_member (p, "min"));
  p = property (root, "leaky");
  g_assert_cmpstr (json_object_get_string_member
      (json_object_get_object_member (p, "value"), "nick"), ==, "upstream");
  g_assert_cmpuint (json_array_get_length (json_object_get_array_member (p,
              "choices")), ==, 3);
  json_node_unref (root);

  /* basesink "stats" is a structure with counters. */
  root = get_properties (element_id ("props-sink"));
  p = json_object_get_object_member (property (root, "stats"), "value");
  g_assert_cmpstr (json_object_get_string_member (p, "structure"), ==,
      "application/x-gst-base-sink-stats");
  g_assert_true (json_object_has_member (json_object_get_object_member (p,
              "fields"), "rendered"));
  json_node_unref (root);

  g_assert_cmpuint (get_status ("api/properties?element=999999", "GET", NULL,
          NULL, NULL), ==, 404);
  g_assert_cmpuint (get_status ("api/properties?element=x", "GET", NULL,
          NULL, NULL), ==, 404);
  g_assert_cmpuint (get_status ("api/properties", "GET", NULL, NULL, NULL),
      ==, 404);
  stop_pipeline (pipeline);
}

/* An element whose "slow" property blocks until the test releases it. */
typedef struct
{
  GstElement parent;
} SlowElement;

typedef struct
{
  GstElementClass parent_class;
} SlowElementClass;

G_DEFINE_TYPE (SlowElement, slow_element, GST_TYPE_ELEMENT);

static GMutex slow_lock;
static GCond slow_cond;
static gboolean slow_released;

static void
slow_element_get_property (GObject * object, guint id, GValue * value,
    GParamSpec * pspec)
{
  if (id == 1) {
    g_mutex_lock (&slow_lock);
    while (!slow_released)
      g_cond_wait (&slow_cond, &slow_lock);
    g_mutex_unlock (&slow_lock);
  }
  g_value_set_int (value, id == 1 ? 1 : 7);
}

static void
slow_element_class_init (SlowElementClass * klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->get_property = slow_element_get_property;
  g_object_class_install_property (object_class, 1, g_param_spec_int ("slow",
          "slow", "blocks", 0, 10, 0, G_PARAM_READABLE));
  g_object_class_install_property (object_class, 2, g_param_spec_int ("quick",
          "quick", "answers", 0, 10, 0, G_PARAM_READABLE));
}

static void
slow_element_init (SlowElement * self)
{
}

/* A getter that blocks makes the request answer in time, says which
 * property did not answer, and the property is skipped while it blocks;
 * once the getter returns, the property is read again. */
static void
test_properties_not_answering (void)
{
  GstElement *pipeline = gst_pipeline_new ("slow-pipeline");
  GstElement *slow = g_object_new (slow_element_get_type (), "name",
      "slow-element", NULL);
  gint64 id, start;
  JsonNode *root;

  gst_bin_add (GST_BIN (pipeline), slow);
  id = element_id ("slow-element");

  start = g_get_monotonic_time ();
  root = get_properties (id);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 3 * G_USEC_PER_SEC);
  g_assert_cmpstr (json_object_get_string_member (json_array_get_object_element
          (json_object_get_array_member (json_node_get_object (root),
                  "elements"), 0), "not_answering"), ==, "slow");
  json_node_unref (root);

  root = get_properties (id);
  g_assert_true (json_object_get_boolean_member (property (root, "slow"),
          "not_answering"));
  g_assert_cmpint (json_object_get_int_member (property (root, "quick"),
          "value"), ==, 7);
  json_node_unref (root);

  g_mutex_lock (&slow_lock);
  slow_released = TRUE;
  g_cond_broadcast (&slow_cond);
  g_mutex_unlock (&slow_lock);

  for (start = 0; start < 50; start++) {
    gboolean back;

    root = get_properties (id);
    back = json_object_has_member (json_array_get_object_element
        (json_object_get_array_member (json_node_get_object (root),
                "elements"), 0), "properties") &&
        !json_object_get_boolean_member_with_default
        (property (root, "slow"), "not_answering", FALSE);
    if (back)
      g_assert_cmpint (json_object_get_int_member (property (root, "slow"),
              "value"), ==, 1);
    json_node_unref (root);
    if (back)
      break;
    g_usleep (20 * G_TIME_SPAN_MILLISECOND);
  }
  g_assert_cmpint (start, <, 50);
  gst_object_unref (pipeline);
}

/* The next "properties" entry for element: rendered count of its stats,
 * -1 if gone, or -2 when the message does not mention the element. */
static gint64
next_rendered (WsClient * client, gint64 element)
{
  gchar *message = ws_next (client, "properties");
  JsonNode *root = parse (message);
  JsonArray *elements = json_object_get_array_member (json_node_get_object
      (root), "elements");
  gint64 result = -2;
  guint i;

  for (i = 0; i < json_array_get_length (elements); i++) {
    JsonObject *e = json_array_get_object_element (elements, i);
    JsonArray *props;

    if (json_object_get_int_member (e, "element") != element)
      continue;
    if (json_object_get_boolean_member_with_default (e, "gone", FALSE)) {
      result = -1;
      break;
    }
    props = json_object_get_array_member (e, "properties");
    g_assert_cmpuint (json_array_get_length (props), ==, 1);
    result = json_object_get_int_member (json_object_get_object_member
        (json_object_get_object_member (json_array_get_object_element (props,
                    0), "value"), "fields"), "rendered");
  }
  json_node_unref (root);
  g_free (message);
  return result;
}

static void
test_watch_property (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=watch-sink async=false");
  gint64 id = element_id ("watch-sink");
  WsClient client;
  gint64 first, second;
  gint tries;

  ws_connect (&client, session, url, NULL);
  /* Ignored: bad names and ids. */
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"a b\"}", id);
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":-1,"
      "\"property\":\"stats\"}");
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"stats\"}", id);

  first = next_rendered (&client, id);
  second = next_rendered (&client, id);
  g_assert_cmpint (first, >=, 0);
  g_assert_cmpint (second, >=, first);

  /* After unwatching, the element is no longer sent (the message may still
   * come for one tick). */
  ws_send (&client, "{\"type\":\"unwatch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"stats\"}", id);
  ws_send (&client, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"sync\"}", id);
  for (tries = 0; tries < 3; tries++) {
    gchar *message = ws_next (&client, "properties");
    gboolean has_stats = strstr (message, "\"stats\"") != NULL;

    g_free (message);
    if (!has_stats)
      break;
  }
  g_assert_cmpint (tries, <, 3);

  /* An element that goes away is reported once. */
  stop_pipeline (pipeline);
  for (tries = 0; tries < 20; tries++) {
    gchar *message = ws_next (&client, "properties");
    gboolean gone = strstr (message, "\"gone\":true") != NULL;

    g_free (message);
    if (gone)
      break;
  }
  g_assert_cmpint (tries, <, 20);

  ws_disconnect (&client);
  g_free (url);
  g_object_unref (session);
}

/* Latency */

/* The next "latency" message's entry for element, or NULL. */
/* The latency messages a test read, printed when one of its checks fails:
 * which page, the server's time, when it arrived here, "all" and the
 * elements in it. */
static GString *latency_log;

static void
note_latency (WsClient * client, const gchar * message)
{
  JsonNode *root = json_from_string (message, NULL);
  JsonObject *latency;
  JsonArray *elements;
  gchar *all;
  guint i;

  if (latency_log == NULL || root == NULL) {
    if (root != NULL)
      json_node_unref (root);
    return;
  }
  latency = json_node_get_object (root);
  elements = json_object_get_array_member (latency, "elements");
  all = json_to_string (json_object_get_member (latency, "all"), FALSE);
  g_string_append_printf (latency_log, "%s time=%" G_GINT64_FORMAT
      " here=%" G_GINT64_FORMAT " all=%s elements=[", client->name ?
      client->name : "?", json_object_get_int_member (latency, "time"),
      g_get_monotonic_time () / 1000, all);
  for (i = 0; elements && i < json_array_get_length (elements); i++)
    g_string_append_printf (latency_log, "%s%" G_GINT64_FORMAT, i ? "," : "",
        json_object_get_int_member (json_array_get_object_element (elements,
                i), "element"));
  g_string_append (latency_log, "]\n");
  g_free (all);
  json_node_unref (root);
}

static void
print_latency_log (const gchar * check)
{
  g_printerr ("%s failed; latency messages read (here: ms):\n%s", check,
      latency_log ? latency_log->str : "(none)\n");
}

/* For a check that fails: the log first, then the usual assertion. */
#define LATENCY_CHECK(expr) G_STMT_START { \
  gboolean ok_ = (expr); \
  if (!ok_) \
    print_latency_log (#expr); \
  g_assert_true (ok_); \
} G_STMT_END

static JsonNode *
next_latency (WsClient * client, gint64 element, JsonNode ** all)
{
  gchar *message = ws_next (client, "latency");
  JsonNode *root = parse (message);
  JsonObject *latency = json_node_get_object (root);

  note_latency (client, message);
  JsonArray *elements = json_object_get_array_member (latency, "elements");
  JsonNode *found = NULL;
  guint i;

  for (i = 0; i < json_array_get_length (elements); i++)
    if (json_object_get_int_member (json_array_get_object_element (elements,
                i), "element") == element)
      found = json_node_copy (json_array_get_element (elements, i));
  if (all != NULL)
    *all = json_node_copy (json_object_get_member (latency, "all"));
  json_node_unref (root);
  g_free (message);
  return found;
}

/* Waits for a full window and returns its average for element, in ns. */
static gint64
measured_avg (WsClient * client, gint64 element)
{
  gint64 avg = -1;
  gint tries;

  for (tries = 0; tries < 40 && avg < 0; tries++) {
    JsonNode *node = next_latency (client, element, NULL);
    JsonObject *m;

    if (node == NULL)
      continue;
    m = json_object_get_object_member (json_node_get_object (node),
        "measured");
    if (tries >= 6 && !json_object_get_null_member (m, "avg"))
      avg = json_object_get_int_member (m, "avg");
    json_node_unref (node);
  }
  return avg;
}

/* Like measured_avg, for the path that starts at pad from. */
static gint64
path_avg (WsClient * client, gint64 from)
{
  gint64 avg = -1;
  gint tries;

  for (tries = 0; tries < 40 && avg < 0; tries++) {
    gchar *message = ws_next (client, "latency");
    JsonNode *root = parse (message);
    JsonObject *latency = json_node_get_object (root);
    JsonArray *paths = json_object_get_array_member (latency, "paths");
    guint i;

    for (i = 0; paths != NULL && i < json_array_get_length (paths); i++) {
      JsonObject *p = json_array_get_object_element (paths, i);
      JsonObject *m = json_object_get_object_member (p, "measured");

      if (json_object_get_int_member (p, "from") == from && tries >= 6 &&
          !json_object_get_null_member (m, "avg"))
        avg = json_object_get_int_member (m, "avg");
    }
    json_node_unref (root);
    g_free (message);
  }
  return avg;
}

static void
test_latency_element (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  /* identity sleeps 5 ms per 20 ms buffer: a quarter of real time, so it
   * keeps up even on a slow machine. */
  GstElement *pipeline = start_pipeline ("audiotestsrc is-live=true "
      "samplesperbuffer=960 ! audio/x-raw,rate=48000 ! "
      "identity name=lat-sleep sleep-time=5000 ! fakesink async=false");
  gint64 id = element_id ("lat-sleep");
  WsClient client;
  gint64 avg;

  ws_connect (&client, session, url, NULL);
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":%"
      G_GINT64_FORMAT "}", id);
  avg = measured_avg (&client, id);
  g_assert_cmpint (avg, >=, 4 * GST_MSECOND);
  g_assert_cmpint (avg, <, 100 * GST_MSECOND);

  /* The same from its sink pad to its src pad, as pinned pads do. */
  ws_send (&client, "{\"type\":\"measure-path\",\"from\":%"
      G_GINT64_FORMAT ",\"to\":%" G_GINT64_FORMAT "}",
      pad_id ("lat-sleep", "sink"), pad_id ("lat-sleep", "src"));
  avg = path_avg (&client, pad_id ("lat-sleep", "sink"));
  g_assert_cmpint (avg, >=, 4 * GST_MSECOND);
  g_assert_cmpint (avg, <, 100 * GST_MSECOND);
  ws_send (&client, "{\"type\":\"unmeasure-path\",\"from\":%"
      G_GINT64_FORMAT ",\"to\":%" G_GINT64_FORMAT "}",
      pad_id ("lat-sleep", "sink"), pad_id ("lat-sleep", "src"));
  stop_pipeline (pipeline);

  /* The queue holds what the late sink has not played yet (~200 ms); its
   * own pipeline, so nothing slow upstream keeps it from filling. */
  pipeline = start_pipeline ("audiotestsrc is-live=true ! "
      "queue name=lat-queue max-size-time=500000000 ! fakesink sync=true "
      "ts-offset=200000000 async=false");
  id = element_id ("lat-queue");
  ws_send (&client, "{\"type\":\"measure-element\",\"element\":%"
      G_GINT64_FORMAT "}", id);
  avg = measured_avg (&client, id);
  g_assert_cmpint (avg, >=, 120 * GST_MSECOND);
  g_assert_cmpint (avg, <, 450 * GST_MSECOND);

  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* "measure all" stops itself above its limit (120 calls/s in these tests,
 * see main; here about 360). */
static void
test_latency_all_limit (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,framerate=120/1 ! queue ! identity ! queue ! "
      "fakesink async=false");
  WsClient client;
  gboolean stopped = FALSE;
  gint tries;

  ws_connect (&client, session, url, NULL);
  ws_send (&client, "{\"type\":\"measure-all\"}");
  for (tries = 0; tries < 20 && !stopped; tries++) {
    JsonNode *all = NULL;
    JsonNode *entry = next_latency (&client, 0, &all);
    JsonObject *a = json_node_get_object (all);

    if (entry != NULL)
      json_node_unref (entry);
    stopped = !json_object_get_boolean_member (a, "on") &&
        !json_object_get_null_member (a, "stopped_rate");
    if (stopped)
      g_assert_cmpint (json_object_get_int_member (a, "stopped_rate"), >, 50);
    json_node_unref (all);
  }
  g_assert_true (stopped);

  ws_disconnect (&client);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* Independent pages */

/* Runs the main loop for ms, then drops the messages client got and
 * returns how many were of this type. */
static guint
count_messages (WsClient * client, const gchar * type, gint ms)
{
  gchar *prefix = g_strdup_printf ("{\"type\":\"%s\",", type);
  gint64 end = g_get_monotonic_time () + ms * G_TIME_SPAN_MILLISECOND;
  guint n = 0;

  while (g_get_monotonic_time () < end)
    if (!g_main_context_iteration (NULL, FALSE))
      g_usleep (1000);
  while (!g_queue_is_empty (&client->messages)) {
    gchar *message = g_queue_pop_head (&client->messages);

    if (g_str_has_prefix (message, prefix))
      n++;
    if (g_str_has_prefix (message, "{\"type\":\"latency\","))
      note_latency (client, message);
    g_free (message);
  }
  g_free (prefix);
  return n;
}

/* Whether the next "latency" message for client has element; on: its
 * "measure all" state. */
static gboolean
latency_has (WsClient * client, gint64 element, gboolean * on)
{
  JsonNode *all = NULL;
  JsonNode *entry = next_latency (client, element, &all);
  gboolean found = entry != NULL;

  if (on != NULL)
    *on = json_object_get_boolean_member (json_node_get_object (all), "on");
  if (entry != NULL)
    json_node_unref (entry);
  json_node_unref (all);
  return found;
}

/* Each page gets only the latency it measures. */
static void
test_pages_latency (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  /* 5 buffers/s through three elements (with the capsfilter): far below
   * the "measure all" limit of 120 calls/s used in these tests (see main),
   * also when a slow machine catches up in bursts (72/s seen). */
  GstElement *pipeline = start_pipeline ("audiotestsrc is-live=true "
      "samplesperbuffer=9600 ! audio/x-raw,rate=48000 ! identity name=pg-a ! "
      "identity name=pg-b ! fakesink async=false");
  gint64 a = element_id ("pg-a");
  gint64 b = element_id ("pg-b");
  WsClient one, two;
  gboolean on;
  gint tries;

  latency_log = g_string_new (NULL);
  g_string_append_printf (latency_log, "a=%" G_GINT64_FORMAT " b=%"
      G_GINT64_FORMAT "\n", a, b);
  ws_connect (&one, session, url, NULL);
  ws_connect (&two, session, url, NULL);
  one.name = "one";
  two.name = "two";

  /* One measures a, two nothing: two gets no latency at all. */
  ws_send (&one, "{\"type\":\"measure-element\",\"element\":%"
      G_GINT64_FORMAT "}", a);
  LATENCY_CHECK (latency_has (&one, a, NULL));
  LATENCY_CHECK (count_messages (&two, "latency", 1500) == 0);

  /* Two measures b: each gets only its own. */
  ws_send (&two, "{\"type\":\"measure-element\",\"element\":%"
      G_GINT64_FORMAT "}", b);
  count_messages (&one, "latency", 600);
  count_messages (&two, "latency", 0);
  LATENCY_CHECK (latency_has (&two, b, NULL));
  LATENCY_CHECK (!latency_has (&two, a, NULL));
  LATENCY_CHECK (latency_has (&one, a, NULL));
  LATENCY_CHECK (!latency_has (&one, b, NULL));

  /* Both measure a; one stops: two still gets it, one gets an empty
   * message, then nothing. */
  ws_send (&two, "{\"type\":\"measure-element\",\"element\":%"
      G_GINT64_FORMAT "}", a);
  ws_send (&one, "{\"type\":\"unmeasure-element\",\"element\":%"
      G_GINT64_FORMAT "}", a);
  for (tries = 0; tries < 5 && latency_has (&one, a, NULL); tries++);
  LATENCY_CHECK (tries < 5);
  LATENCY_CHECK (count_messages (&one, "latency", 1500) == 0);
  count_messages (&two, "latency", 0);
  for (tries = 0; tries < 5 && !latency_has (&two, a, NULL); tries++);
  LATENCY_CHECK (tries < 5);

  /* Measure all in one: one sees it on and gets every element; two keeps
   * only its own, with measure all off. */
  ws_send (&one, "{\"type\":\"measure-all\"}");
  count_messages (&one, "latency", 600);
  for (tries = 0; tries < 5 && !latency_has (&one, b, &on); tries++);
  LATENCY_CHECK (tries < 5);
  LATENCY_CHECK (on);
  count_messages (&two, "latency", 0);
  latency_has (&two, b, &on);
  LATENCY_CHECK (!on);

  ws_disconnect (&one);
  ws_disconnect (&two);
  stop_pipeline (pipeline);
  g_string_free (latency_log, TRUE);
  latency_log = NULL;
  g_free (url);
  g_object_unref (session);
}

/* The "measure all" safety stop is reported only to the page that had it
 * on (limit 50 buffers/s in this test, see main). */
static void
test_pages_all_stopped (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,framerate=60/1 ! queue ! identity name=pg-stop ! queue ! "
      "fakesink async=false");
  gint64 id = element_id ("pg-stop");
  WsClient one, two;
  gboolean stopped = FALSE;
  gint tries;

  ws_connect (&one, session, url, NULL);
  ws_connect (&two, session, url, NULL);
  ws_send (&two, "{\"type\":\"measure-element\",\"element\":%"
      G_GINT64_FORMAT "}", id);
  ws_send (&one, "{\"type\":\"measure-all\"}");
  for (tries = 0; tries < 20 && !stopped; tries++) {
    JsonNode *all = NULL;
    JsonNode *entry = next_latency (&one, 0, &all);

    stopped = !json_object_get_null_member (json_node_get_object (all),
        "stopped_rate");
    if (entry != NULL)
      json_node_unref (entry);
    json_node_unref (all);
  }
  g_assert_true (stopped);

  count_messages (&two, "latency", 0);
  for (tries = 0; tries < 3; tries++) {
    JsonNode *all = NULL;
    JsonNode *entry = next_latency (&two, id, &all);

    g_assert_nonnull (entry);
    g_assert_true (json_object_get_null_member (json_node_get_object (all),
            "stopped_rate"));
    json_node_unref (entry);
    json_node_unref (all);
  }

  ws_disconnect (&one);
  ws_disconnect (&two);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* The names of the properties in the next "properties" message for
 * element, joined with commas. */
static gchar *
next_property_names (WsClient * client, gint64 element)
{
  GString *names = g_string_new (NULL);

  while (names->len == 0) {
    gchar *message = ws_next (client, "properties");
    JsonNode *root = parse (message);
    JsonArray *elements = json_object_get_array_member (json_node_get_object
        (root), "elements");
    guint i, j;

    for (i = 0; i < json_array_get_length (elements); i++) {
      JsonObject *e = json_array_get_object_element (elements, i);
      JsonArray *props;

      if (json_object_get_int_member (e, "element") != element ||
          !json_object_has_member (e, "properties"))
        continue;
      props = json_object_get_array_member (e, "properties");
      for (j = 0; j < json_array_get_length (props); j++)
        g_string_append_printf (names, "%s%s", names->len ? "," : "",
            json_object_get_string_member (json_array_get_object_element
                (props, j), "name"));
    }
    json_node_unref (root);
    g_free (message);
  }
  return g_string_free (names, FALSE);
}

/* Each page gets only the properties it watches. */
static void
test_pages_properties (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=pg-sink async=false");
  gint64 id = element_id ("pg-sink");
  WsClient one, two;
  gchar *names;

  ws_connect (&one, session, url, NULL);
  ws_connect (&two, session, url, NULL);
  ws_send (&one, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"stats\"}", id);
  ws_send (&two, "{\"type\":\"watch-property\",\"element\":%"
      G_GINT64_FORMAT ",\"property\":\"sync\"}", id);
  count_messages (&one, "properties", 600);
  count_messages (&two, "properties", 0);

  names = next_property_names (&one, id);
  g_assert_cmpstr (names, ==, "stats");
  g_free (names);
  names = next_property_names (&two, id);
  g_assert_cmpstr (names, ==, "sync");
  g_free (names);

  ws_disconnect (&one);
  ws_disconnect (&two);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* A pad pinned in two pages keeps its stats for the other when one
 * unpins it. */
static void
test_pages_pads (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=pg-pad async=false");
  gint64 pad = pad_id ("pg-pad", "sink");
  WsClient one, two;

  ws_connect (&one, session, url, NULL);
  ws_connect (&two, session, url, NULL);
  ws_send (&one, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  ws_send (&two, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}", pad);
  g_assert_cmpint (next_stats (&one, pad), >=, 0);
  g_assert_cmpint (next_stats (&two, pad), >=, 0);

  ws_send (&one, "{\"type\":\"unwatch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  count_messages (&one, "pads", 600);
  g_assert_cmpuint (count_messages (&one, "pads", 1500), ==, 0);
  count_messages (&two, "pads", 0);
  g_assert_cmpint (next_stats (&two, pad), >=, 0);

  ws_disconnect (&one);
  ws_disconnect (&two);
  stop_pipeline (pipeline);
  g_free (url);
  g_object_unref (session);
}

/* Findings */

/* Polls /api/findings for up to timeout_s until one has this id; returns
 * a copy of it, or NULL. */
static JsonNode *
wait_finding (const gchar * id, gint timeout_s)
{
  gint64 end = g_get_monotonic_time () + timeout_s * G_USEC_PER_SEC;

  while (g_get_monotonic_time () < end) {
    gchar *text;
    JsonNode *root, *found = NULL;
    JsonArray *list;
    guint i;

    get_status ("api/findings", "GET", NULL, &text, NULL);
    root = parse (text);
    g_free (text);
    list = json_object_get_array_member (json_node_get_object (root),
        "findings");
    for (i = 0; i < json_array_get_length (list); i++)
      if (g_strcmp0 (json_object_get_string_member
              (json_array_get_object_element (list, i), "id"), id) == 0)
        found = json_node_copy (json_array_get_element (list, i));
    json_node_unref (root);
    if (found != NULL)
      return found;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  return NULL;
}

/* Whether the finding with this id is gone within timeout_s. */
static gboolean
finding_gone (const gchar * id, gint timeout_s)
{
  gint64 end = g_get_monotonic_time () + timeout_s * G_USEC_PER_SEC;

  while (g_get_monotonic_time () < end) {
    gchar *text;
    JsonNode *root;
    JsonArray *list;
    gboolean present = FALSE;
    guint i;

    get_status ("api/findings", "GET", NULL, &text, NULL);
    root = parse (text);
    g_free (text);
    list = json_object_get_array_member (json_node_get_object (root),
        "findings");
    for (i = 0; i < json_array_get_length (list); i++)
      present |= g_strcmp0 (json_object_get_string_member
          (json_array_get_object_element (list, i), "id"), id) == 0;
    json_node_unref (root);
    if (!present)
      return TRUE;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  return FALSE;
}

static gint64
find_pad_thread (JsonObject * element, const gchar * name, const gchar * pad)
{
  JsonArray *list = json_object_get_array_member (element, "pads");
  guint i;

  if (g_strcmp0 (json_object_get_string_member (element, "name"), name) == 0)
    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *p = json_array_get_object_element (list, i);
      if (g_strcmp0 (json_object_get_string_member (p, "name"), pad) == 0)
        return json_object_get_int_member_with_default (p, "thread", 0);
    }
  list = json_object_get_array_member (element, "children");
  for (i = 0; i < json_array_get_length (list); i++) {
    gint64 id = find_pad_thread (json_array_get_object_element (list, i), name,
        pad);
    if (id > 0)
      return id;
  }
  return 0;
}

/* The "thread" of element:pad in the graph (0 if none yet), and in *name
 * and *task the thread's name and kind from the graph's "threads". */
static gint64
pad_thread (const gchar * element, const gchar * pad, gchar ** name,
    gboolean * task)
{
  gchar *graph;
  JsonNode *root;
  JsonObject *top;
  JsonArray *list;
  JsonArray *pipelines;
  gint64 id = 0;
  guint i;

  *name = NULL;
  *task = FALSE;
  get_status ("api/graph", "GET", NULL, &graph, NULL);
  root = parse (graph);
  top = json_node_get_object (root);
  pipelines = json_object_get_array_member (top, "pipelines");
  for (i = 0; i < json_array_get_length (pipelines) && id == 0; i++)
    id = find_pad_thread (json_array_get_object_element (pipelines, i),
        element, pad);
  list = json_object_get_array_member (top, "threads");
  for (i = 0; i < json_array_get_length (list); i++) {
    JsonObject *t = json_array_get_object_element (list, i);

    /* Each as docs/protocol.md has it; a task listed is still running. */
    g_assert_cmpint (json_object_get_int_member (t, "id"), >, 0);
    g_assert_cmpint (json_object_get_int_member (t, "os"), >, 0);
    g_assert_nonnull (json_object_get_string_member (t, "name"));
    if (json_object_get_boolean_member (t, "task"))
      g_assert_true (json_object_get_boolean_member (t, "alive"));
    if (json_object_get_int_member (t, "id") == id) {
      *name = g_strdup (json_object_get_string_member (t, "name"));
      *task = json_object_get_boolean_member (t, "task");
    }
  }
  json_node_unref (root);
  g_free (graph);
  return id;
}

/* How many threads the graph shows for element:pad: 2 with "threads", 1
 * with "thread" alone, 0 if none. */
static guint
count_pad_threads (JsonObject * element, const gchar * name,
    const gchar * pad)
{
  JsonArray *list = json_object_get_array_member (element, "pads");
  guint i, n;

  if (g_strcmp0 (json_object_get_string_member (element, "name"), name) == 0)
    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *p = json_array_get_object_element (list, i);

      if (g_strcmp0 (json_object_get_string_member (p, "name"), pad) != 0)
        continue;
      if (json_object_has_member (p, "threads"))
        return json_array_get_length (json_object_get_array_member (p,
                "threads"));
      return json_object_has_member (p, "thread") ? 1 : 0;
    }
  list = json_object_get_array_member (element, "children");
  for (i = 0; i < json_array_get_length (list); i++)
    if ((n = count_pad_threads (json_array_get_object_element (list, i),
                name, pad)) > 0)
      return n;
  return 0;
}

static guint
pad_threads_now (const gchar * element, const gchar * pad)
{
  gchar *graph;
  JsonNode *root;
  JsonArray *pipelines;
  guint i, n = 0;

  get_status ("api/graph", "GET", NULL, &graph, NULL);
  root = parse (graph);
  pipelines = json_object_get_array_member (json_node_get_object (root),
      "pipelines");
  for (i = 0; i < json_array_get_length (pipelines) && n == 0; i++)
    n = count_pad_threads (json_array_get_object_element (pipelines, i),
        element, pad);
  json_node_unref (root);
  g_free (graph);
  return n;
}

/* A funnel fed by two queues shows both threads on its output, however
 * they take turns; when one branch stops, its thread goes from the pad at
 * once. (A syncing sink would hold the funnel's lock between pushes, and
 * on Linux one queue could wait for it for seconds.) */
static void
test_funnel_threads (void)
{
  GstElement *pipeline = start_pipeline ("funnel name=tf ! fakesink "
      "sync=false videotestsrc is-live=true name=tf-a ! queue name=tf-qa ! "
      "tf. videotestsrc is-live=true name=tf-b ! queue name=tf-qb ! tf.");
  GstElement *src = gst_bin_get_by_name (GST_BIN (pipeline), "tf-b");
  GstElement *queue = gst_bin_get_by_name (GST_BIN (pipeline), "tf-qb");
  gint tries;

  for (tries = 0; tries < 100 && pad_threads_now ("tf", "src") != 2; tries++)
    g_usleep (50 * G_TIME_SPAN_MILLISECOND);
  g_assert_cmpuint (pad_threads_now ("tf", "src"), ==, 2);
  /* Both still shown after a while of taking turns. */
  g_usleep (2 * G_USEC_PER_SEC);
  g_assert_cmpuint (pad_threads_now ("tf", "src"), ==, 2);

  gst_element_set_locked_state (src, TRUE);
  gst_element_set_locked_state (queue, TRUE);
  gst_element_set_state (src, GST_STATE_NULL);
  gst_element_set_state (queue, GST_STATE_NULL);
  g_assert_cmpuint (pad_threads_now ("tf", "src"), ==, 1);

  gst_object_unref (src);
  gst_object_unref (queue);
  stop_pipeline (pipeline);
}

/* Threads: each task thread named after its pad, the pads it pushes out of
 * served by it, a queue starting a new one; a thread that is not a task
 * (here the test's, pushing into an identity as an application can)
 * listed as such. */
static void
test_threads (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true "
      "name=th-src ! queue name=th-q ! fakesink "
      "identity name=th-id ! fakesink async=false");
  GstElement *identity = gst_bin_get_by_name (GST_BIN (pipeline), "th-id");
  GstPad *sink = gst_element_get_static_pad (identity, "sink");
  GstSegment segment;
  gint64 src = 0, q = 0, other = 0;
  gchar *src_name = NULL, *q_name = NULL, *other_name = NULL;
  gboolean src_task, q_task, other_task = TRUE;
  gint tries;

  gst_segment_init (&segment, GST_FORMAT_TIME);
  gst_pad_send_event (sink, gst_event_new_stream_start ("th"));
  gst_pad_send_event (sink, gst_event_new_segment (&segment));
  for (tries = 0; tries < 100 && (src == 0 || q == 0 || other == 0);
      tries++) {
    GstBuffer *buffer = gst_buffer_new_allocate (NULL, 16, NULL);

    GST_BUFFER_PTS (buffer) = tries * GST_MSECOND;
    gst_pad_chain (sink, buffer);
    g_usleep (50 * G_TIME_SPAN_MILLISECOND);
    g_clear_pointer (&src_name, g_free);
    g_clear_pointer (&q_name, g_free);
    g_clear_pointer (&other_name, g_free);
    src = pad_thread ("th-src", "src", &src_name, &src_task);
    q = pad_thread ("th-q", "src", &q_name, &q_task);
    other = pad_thread ("th-id", "src", &other_name, &other_task);
  }
  g_assert_cmpint (src, >, 0);
  g_assert_cmpint (q, >, 0);
  g_assert_cmpint (other, >, 0);
  g_assert_cmpint (src, !=, q);
  g_assert_cmpint (other, !=, src);
  g_assert_cmpint (other, !=, q);
  g_assert_cmpstr (src_name, ==, "th-src:src");
  g_assert_cmpstr (q_name, ==, "th-q:src");
  g_assert_true (src_task && q_task);
  g_assert_false (other_task);
  g_assert_nonnull (other_name);

  g_free (src_name);
  g_free (q_name);
  g_free (other_name);
  gst_object_unref (sink);
  gst_object_unref (identity);
  stop_pipeline (pipeline);
}

/* A number, or null where the protocol allows it. */
static void
assert_number (JsonObject * o, const gchar * name, gboolean nullable)
{
  JsonNode *n = json_object_get_member (o, name);

  g_assert_nonnull (n);
  if (nullable && json_node_is_null (n))
    return;
  g_assert_true (JSON_NODE_HOLDS_VALUE (n));
  g_assert_true (json_node_get_value_type (n) == G_TYPE_INT64 ||
      json_node_get_value_type (n) == G_TYPE_DOUBLE);
  g_assert_cmpfloat (json_node_get_double (n), >=, 0);
}

/* "performance" as docs/protocol.md has it: cores, process {cpu, memory,
 * threads}, threads [{os, name, cpu, id and task together}]. */
static void
check_performance_shape (JsonObject * m)
{
  JsonObject *process = json_object_get_object_member (m, "process");
  JsonArray *threads = json_object_get_array_member (m, "threads");
  guint i, mains = 0;

  g_assert_cmpint (json_object_get_int_member (m, "cores"), >=, 1);
  g_assert_nonnull (process);
  assert_number (process, "cpu", TRUE);
  assert_number (process, "memory", FALSE);
  g_assert_cmpint (json_object_get_int_member (process, "threads"), ==,
      json_array_get_length (threads));
  for (i = 0; i < json_array_get_length (threads); i++) {
    JsonObject *t = json_array_get_object_element (threads, i);

    g_assert_cmpint (json_object_get_int_member (t, "os"), >, 0);
    g_assert_nonnull (json_object_get_string_member (t, "name"));
    assert_number (t, "cpu", TRUE);
    g_assert_cmpint (json_object_has_member (t, "id"), ==,
        json_object_has_member (t, "task"));
    if (json_object_has_member (t, "id"))
      g_assert_cmpint (json_object_get_int_member (t, "id"), >, 0);
    if (json_object_has_member (t, "main")) {
      g_assert_true (json_object_get_boolean_member (t, "main"));
      mains++;
    }
    /* Busiest first, those without a value yet last. */
    if (i > 0) {
      JsonObject *before = json_array_get_object_element (threads, i - 1);

      if (!json_object_get_null_member (t, "cpu"))
        g_assert_cmpfloat (json_object_get_double_member (before, "cpu"),
            >=, json_object_get_double_member (t, "cpu"));
    }
  }
  /* The program's main thread, exactly once. */
  g_assert_cmpuint (mains, ==, 1);
}

/* "performance" once a second: every thread with its share of a core; a
 * streaming thread the graph knows with its id and task name. A source
 * making noise as fast as it can keeps its thread busy. */
static void
test_performance (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc pattern=snow "
      "name=pf-src ! video/x-raw,width=1280,height=720 ! fakesink sync=false");
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  WsClient client;
  gdouble cpu = -1;
  gint tries;

  ws_connect (&client, session, url, NULL);
  for (tries = 0; tries < 6 && cpu < 0.3; tries++) {
    gchar *message = ws_next (&client, "performance");
    JsonNode *root = parse (message);
    JsonObject *m = json_node_get_object (root);
    JsonArray *threads = json_object_get_array_member (m, "threads");
    guint i;

    check_performance_shape (m);
    g_assert_cmpuint (json_array_get_length (threads), >=, 2);
    g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
            (m, "process"), "memory"), >, 1000000);
    for (i = 0; i < json_array_get_length (threads); i++) {
      JsonObject *t = json_array_get_object_element (threads, i);

      if (g_strcmp0 (json_object_get_string_member (t, "name"),
              "pf-src:src") == 0 && json_object_has_member (t, "id") &&
          json_object_get_boolean_member (t, "task") &&
          !json_object_get_null_member (t, "cpu"))
        cpu = json_object_get_double_member (t, "cpu");
    }
    json_node_unref (root);
    g_free (message);
  }
  g_assert_cmpfloat (cpu, >=, 0.3);
  ws_disconnect (&client);
  g_free (url);
  g_object_unref (session);
  stop_pipeline (pipeline);
}

/* The lowest share of a core the thread named name had in samples
 * "performance" messages, one a second (the rule wants every sample busy,
 * not the average). */
static gdouble
lowest_cpu (const gchar * name, gint samples)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  gdouble lowest = G_MAXDOUBLE;
  WsClient client;
  gint n, seen = 0;

  ws_connect (&client, session, url, NULL);
  for (n = 0; n < samples; n++) {
    gchar *message = ws_next (&client, "performance");
    JsonNode *root = parse (message);
    JsonArray *threads = json_object_get_array_member (json_node_get_object
        (root), "threads");
    guint i;

    for (i = 0; i < json_array_get_length (threads); i++) {
      JsonObject *t = json_array_get_object_element (threads, i);

      if (g_strcmp0 (json_object_get_string_member (t, "name"), name) == 0 &&
          !json_object_get_null_member (t, "cpu")) {
        lowest = MIN (lowest, json_object_get_double_member (t, "cpu"));
        seen++;
      }
    }
    json_node_unref (root);
    g_free (message);
  }
  ws_disconnect (&client);
  g_free (url);
  g_object_unref (session);
  return seen ? lowest : 0;
}

/* A sink that syncs to the clock asks for more frames of noise than any
 * machine makes (1000 a second): the source's thread stays at a whole core,
 * and after PM_BUSY_SECONDS it is a finding, naming the thread and the
 * elements it runs in the order data passes, at the first of them. (The
 * same without sync is quiet: see check-quiet.) On a machine too busy to
 * give that thread a whole core it cannot be shown: skipped, saying so. */
/* Any busy-thread finding now (its id is at the element it names
 * first), or NULL; *last: the findings read. */
static JsonNode *
busy_finding (gchar ** last)
{
  JsonNode *found = NULL;
  JsonNode *root;
  JsonArray *list;
  guint i;

  g_free (*last);
  get_status ("api/findings", "GET", NULL, last, NULL);
  root = parse (*last);
  list = json_object_get_array_member (json_node_get_object (root),
      "findings");
  for (i = 0; i < json_array_get_length (list) && found == NULL; i++)
    if (g_str_has_prefix (json_object_get_string_member
            (json_array_get_object_element (list, i), "id"), "busy:"))
      found = json_node_copy (json_array_get_element (list, i));
  json_node_unref (root);
  return found;
}

static void
test_busy_thread (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc pattern=snow "
      "name=bt-src ! video/x-raw,width=1280,height=720,framerate=1000/1 ! "
      "queue name=bt-q ! fakesink sync=true");
  gint64 end = g_get_monotonic_time () + 25 * G_USEC_PER_SEC;
  JsonNode *found = NULL;
  gchar *last = NULL;
  gdouble lowest = 1;

  while ((found = busy_finding (&last)) == NULL &&
      g_get_monotonic_time () < end)
    g_usleep (200 * G_TIME_SPAN_MILLISECOND);
  /* Not yet: a slow machine may have given the thread less than a core now
   * and then. If it has a whole core for longer than the rule needs (8 s
   * against PM_BUSY_SECONDS), the finding must be there after. */
  if (found == NULL) {
    lowest = lowest_cpu ("bt-src:src", 8);
    found = busy_finding (&last);
  }

  if (found != NULL) {
    JsonObject *f = json_node_get_object (found);
    const gchar *text = json_object_get_string_member (f, "text");

    g_assert_cmpstr (json_object_get_string_member (f, "severity"), ==,
        "warning");
    if (!g_str_has_prefix (text, "thread bt-src:src uses ") ||
        !g_regex_match_simple (" of a core; it runs bt-src, capsfilter[0-9]+, "
            "bt-q$", text, 0, 0) ||
        !g_str_has_suffix (json_object_get_string_member (f, "path"),
            "/bt-src"))
      g_error ("unexpected busy-thread finding: %s", last);
    json_node_unref (found);
  } else {
    /* Short of a whole core, samples go above and below the threshold. */
    if (lowest >= 0.98)
      g_error ("bt-src:src at %.0f %% of a core or more, but not reported; "
          "findings: %s", lowest * 100, last);
    else {
      gchar *why = g_strdup_printf ("bt-src:src got as little as %.0f %% of "
          "a core on this machine, too uneven to show", lowest * 100);

      g_test_skip (why);
      g_free (why);
    }
  }
  g_free (last);
  stop_pipeline (pipeline);
}

/* Elements taken out of the pipeline while something still holds them
 * are reported at the pipeline after the grace time (2 s here); once let
 * go and freed, the finding goes. Taken out and freed at once: nothing. */
static void
test_leftovers (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=lo-sink");
  GstElement *kept = gst_element_factory_make ("queue", "lo-kept");
  GstElement *freed = gst_element_factory_make ("queue", "lo-freed");
  gchar *id = g_strdup_printf ("leftovers:%s", GST_OBJECT_NAME (pipeline));
  JsonNode *found;
  JsonObject *f;

  gst_bin_add_many (GST_BIN (pipeline), kept, freed, NULL);
  gst_object_ref (kept);
  gst_bin_remove_many (GST_BIN (pipeline), kept, freed, NULL);
  found = wait_finding (id, 10);
  g_assert_nonnull (found);
  f = json_node_get_object (found);
  g_assert_cmpstr (json_object_get_string_member (f, "severity"), ==, "info");
  g_assert_true (g_str_has_prefix (json_object_get_string_member (f, "text"),
          "1 element taken out of "));
  g_assert_nonnull (strstr (json_object_get_string_member (f, "text"),
          "is still alive: lo-kept (removed "));
  g_assert_null (strstr (json_object_get_string_member (f, "text"),
          "lo-freed"));
  g_assert_nonnull (strstr (json_object_get_string_member (f, "hint"),
          "lo-kept still has 1)"));
  json_node_unref (found);

  gst_object_unref (kept);
  g_assert_true (finding_gone (id, 5));
  g_free (id);
  stop_pipeline (pipeline);
}

/* GET /api/dot?pipeline=<id>: GStreamer's .dot of the pipeline; 404 for
 * an unknown id or an element that is not a bin. */
static void
test_dot (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc ! "
      "queue name=dot-queue ! fakesink name=dot-sink");
  gchar *path = g_strdup_printf ("api/dot?pipeline=%" G_GINT64_FORMAT,
      element_id (GST_OBJECT_NAME (pipeline)));
  gchar *body = NULL, *type = NULL;

  g_assert_cmpuint (get_status (path, "GET", NULL, &body, &type), ==, 200);
  g_assert_cmpstr (type, ==, "text/vnd.graphviz");
  g_assert_true (g_str_has_prefix (body, "digraph"));
  g_assert_nonnull (strstr (body, "dot-queue"));
  g_assert_nonnull (strstr (body, "dot-sink"));
  g_free (body);
  g_free (type);

  /* Named <name>_<STATE>_<YYYYMMDD-HHMMSS>.dot. */
  {
    SoupSession *session = soup_session_new ();
    gchar *url = server_url (path);
    SoupMessage *msg = soup_message_new ("GET", url);
    GBytes *bytes = soup_session_send_and_read (session, msg, NULL, NULL);
    const gchar *disposition = soup_message_headers_get_one
        (soup_message_get_response_headers (msg), "Content-Disposition");
    gchar *want = g_strdup_printf ("^attachment; filename=\"%s_PLAYING_"
        "[0-9]{8}-[0-9]{6}\\.dot\"$", GST_OBJECT_NAME (pipeline));

    g_assert_nonnull (disposition);
    g_assert_true (g_regex_match_simple (want, disposition, 0, 0));
    g_free (want);
    g_bytes_unref (bytes);
    g_object_unref (msg);
    g_free (url);
    g_object_unref (session);
  }
  g_free (path);

  path = g_strdup_printf ("api/dot?pipeline=%" G_GINT64_FORMAT,
      element_id ("dot-queue"));
  g_assert_cmpuint (get_status (path, "GET", NULL, NULL, NULL), ==, 404);
  g_free (path);
  g_assert_cmpuint (get_status ("api/dot?pipeline=999999", "GET", NULL, NULL,
          NULL), ==, 404);
  g_assert_cmpuint (get_status ("api/dot?pipeline=x", "GET", NULL, NULL,
          NULL), ==, 404);
  g_assert_cmpuint (get_status ("api/dot", "GET", NULL, NULL, NULL), ==, 404);
  stop_pipeline (pipeline);
}

/* A tee without outputs: the queue's pushes fail with not-linked. */
static void
test_findings_flow (void)
{
  GstElement *pipeline = start_pipeline ("videotestsrc ! "
      "queue name=flow-queue ! tee name=flow-tee");
  gchar *pad_path = graph_path ("flow-queue", "src");
  gchar *path = graph_path ("flow-queue", NULL);
  gchar *id = g_strdup_printf ("flow:%s", pad_path);
  JsonNode *node = wait_finding (id, 5);
  JsonObject *f;

  g_assert_nonnull (node);
  f = json_node_get_object (node);
  /* Its place by id and by path. */
  g_assert_cmpstr (json_object_get_string_member (f, "path"), ==, path);
  g_assert_cmpstr (json_object_get_string_member (f, "pad_path"), ==,
      pad_path);
  g_assert_cmpint (json_object_get_int_member (f, "pad"), ==,
      pad_id ("flow-queue", "src"));
  g_free (path);
  g_free (pad_path);
  g_assert_cmpstr (json_object_get_string_member (f, "severity"), ==,
      "warning");
  g_assert_nonnull (strstr (json_object_get_string_member (f, "text"),
          "not-linked"));
  g_assert_cmpint (json_object_get_int_member (f, "count"), >=, 1);
  json_node_unref (node);
  stop_pipeline (pipeline);
  g_free (id);
}

static void
push_ahead (GstElement * appsrc, gint n, gsize size)
{
  gint i;

  for (i = 0; i < n; i++) {
    GstBuffer *b = gst_buffer_new_allocate (NULL, size, NULL);
    GstFlowReturn ret;

    GST_BUFFER_PTS (b) = 10 * GST_SECOND + i * GST_MSECOND;
    g_signal_emit_by_name (appsrc, "push-buffer", b, &ret);
    gst_buffer_unref (b);
  }
}

static void
expect_app_finding (const gchar * kind, const gchar * element,
    gint timeout_s, const gchar * text)
{
  gchar *id = element_finding (kind, element);
  JsonNode *node = wait_finding (id, timeout_s);

  g_assert_nonnull (node);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), text));
  json_node_unref (node);
  g_free (id);
}

/* appsink -> program -> appsrc, found from the data: buffers pushed with
 * the memory they were pulled with link the two (and, the appsink seeked to
 * 5 s and appsrc keeping its own segment, the segment lost on the way);
 * copies link nothing. */
static void
test_app_link (void)
{
  GstElement *camera = gst_parse_launch ("videotestsrc ! "
      "video/x-raw,width=16,height=16,framerate=30/1 ! appsink name=al-out "
      "max-buffers=100", NULL);
  GstElement *display = start_pipeline ("appsrc name=al-in format=time ! "
      "fakesink sync=false async=false appsrc name=al-copy format=time ! "
      "fakesink sync=false async=false");
  GstElement *out = gst_bin_get_by_name (GST_BIN (camera), "al-out");
  GstElement *in = gst_bin_get_by_name (GST_BIN (display), "al-in");
  GstElement *copy = gst_bin_get_by_name (GST_BIN (display), "al-copy");
  JsonObject *q = NULL, *f;
  JsonArray *fed = NULL;
  JsonNode *root = NULL;
  gint i;

  gst_element_set_state (camera, GST_STATE_PAUSED);
  g_assert_cmpint (gst_element_get_state (camera, NULL, NULL, 5 * GST_SECOND),
      ==, GST_STATE_CHANGE_SUCCESS);
  g_assert_true (gst_element_seek_simple (camera, GST_FORMAT_TIME,
          GST_SEEK_FLAG_FLUSH, 5 * GST_SECOND));
  gst_element_get_state (camera, NULL, NULL, 5 * GST_SECOND);
  gst_element_set_state (camera, GST_STATE_PLAYING);
  /* Marks go on about every 100 ms: some of these buffers carry one. */
  for (i = 0; i < 12; i++) {
    GstSample *sample = NULL;
    GstBuffer *buffer;
    GstFlowReturn ret;

    g_usleep (60 * G_TIME_SPAN_MILLISECOND);
    g_signal_emit_by_name (out, "pull-sample", &sample);
    g_assert_nonnull (sample);
    buffer = gst_sample_get_buffer (sample);
    g_signal_emit_by_name (in, "push-buffer", buffer, &ret);
    buffer = gst_buffer_copy_deep (buffer);
    g_signal_emit_by_name (copy, "push-buffer", buffer, &ret);
    gst_buffer_unref (buffer);
    gst_sample_unref (sample);
  }

  for (i = 0; i < 50 && fed == NULL; i++) {
    g_clear_pointer (&root, json_node_unref);
    q = levels_entry ("/al-in", &root);
    if (q && json_object_has_member (q, "fed_by"))
      fed = json_object_get_array_member (q, "fed_by");
    else
      g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_assert_nonnull (fed);
  g_assert_cmpuint (json_array_get_length (fed), ==, 1);
  f = json_array_get_object_element (fed, 0);
  g_assert_true (g_str_has_suffix (json_object_get_string_member (f, "path"),
          "/al-out"));
  g_assert_cmpint (json_object_get_int_member (f, "samples"), >=, 1);
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
          (f, "in_segment"), "start"), ==, 5 * GST_SECOND);
  g_assert_cmpint (json_object_get_int_member (json_object_get_object_member
          (f, "out_segment"), "start"), ==, 0);
  json_node_unref (root);

  q = levels_entry ("/al-copy", &root);
  g_assert_nonnull (q);
  g_assert_false (json_object_has_member (q, "fed_by"));
  /* Its last PTS out, for comparing by hand (on 64-bit systems). */
  if (GLIB_SIZEOF_VOID_P == 8)
    g_assert_false (json_object_get_null_member (q, "last_out_pts"));
  json_node_unref (root);

  expect_app_finding ("app-segment", "al-in", 5,
      "al-out's buffers in a segment from 0:00:00.000, not the one they "
      "arrived in (from 0:00:05.000)");

  gst_object_unref (out);
  gst_object_unref (in);
  gst_object_unref (copy);
  stop_pipeline (display);
  stop_pipeline (camera);
}

/* The fed_by entry of the appsrc whose path ends with src for the appsink
 * whose path ends with sink, waiting for it (and, if shared, until it is
 * known to be: only once every branch got the buffer); the last seen, or
 * NULL if none comes. */
static JsonObject *
wait_fed_by (const gchar * src, const gchar * sink, gboolean shared,
    JsonNode ** root)
{
  JsonObject *seen = NULL;

  gint tries;
  guint i;

  for (tries = 0; tries < 30; tries++) {
    JsonObject *q;
    JsonArray *fed;

    g_clear_pointer (root, json_node_unref);
    q = levels_entry (src, root);
    fed = q && json_object_has_member (q, "fed_by") ?
        json_object_get_array_member (q, "fed_by") : NULL;
    for (i = 0; fed && i < json_array_get_length (fed); i++) {
      JsonObject *f = json_array_get_object_element (fed, i);

      if (g_str_has_suffix (json_object_get_string_member (f, "path"),
              sink)) {
        seen = f;
        if (!shared || json_object_get_boolean_member (f, "shared"))
          return f;
      }
    }
    seen = NULL;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  /* The last answer, for the failure message. */
  {
    JsonObject *q = levels_entry (src, root);
    JsonArray *fed = q && json_object_has_member (q, "fed_by") ?
        json_object_get_array_member (q, "fed_by") : NULL;

    for (i = 0; fed && i < json_array_get_length (fed); i++) {
      JsonObject *f = json_array_get_object_element (fed, i);

      if (g_str_has_suffix (json_object_get_string_member (f, "path"), sink))
        seen = f;
    }
  }
  return seen;
}

/* One camera teed into two appsinks; the program reads only one, and
 * pushes each sample into two appsrcs. Both appsrcs are fed by both
 * appsinks' data, flagged as shared: which one was read is not known. */
static void
test_app_link_shared (void)
{
  GstElement *camera = start_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,width=16,height=16,framerate=30/1 ! tee name=t "
      "t. ! queue ! appsink name=ls-x max-buffers=1 drop=true "
      "t. ! queue ! appsink name=ls-y max-buffers=100");
  GstElement *display = start_pipeline ("appsrc name=ls-a format=time ! "
      "fakesink sync=false async=false appsrc name=ls-b format=time ! "
      "fakesink sync=false async=false");
  GstElement *y = gst_bin_get_by_name (GST_BIN (camera), "ls-y");
  GstElement *a = gst_bin_get_by_name (GST_BIN (display), "ls-a");
  GstElement *b = gst_bin_get_by_name (GST_BIN (display), "ls-b");
  const gchar *srcs[] = { "/ls-a", "/ls-b" }, *sinks[] = { "/ls-x", "/ls-y" };
  JsonNode *root = NULL;
  gint i, j;

  for (i = 0; i < 20; i++) {
    GstSample *sample = NULL;
    GstFlowReturn ret;

    g_signal_emit_by_name (y, "pull-sample", &sample);
    g_assert_nonnull (sample);
    g_signal_emit_by_name (a, "push-buffer", gst_sample_get_buffer (sample),
        &ret);
    g_signal_emit_by_name (b, "push-buffer", gst_sample_get_buffer (sample),
        &ret);
    gst_sample_unref (sample);
  }
  for (i = 0; i < 2; i++)
    for (j = 0; j < 2; j++) {
      JsonObject *f = wait_fed_by (srcs[i], sinks[j], TRUE, &root);

      if (f == NULL || !json_object_get_boolean_member (f, "shared"))
        g_error ("%s fed by %s: %s", srcs[i], sinks[j], f ?
            json_to_string (json_node_init_object (json_node_alloc (), f),
                FALSE) : "not found");
    }
  g_clear_pointer (&root, json_node_unref);

  gst_object_unref (y);
  gst_object_unref (a);
  gst_object_unref (b);
  stop_pipeline (display);
  stop_pipeline (camera);
}

/* appsrc and appsink: a segment in bytes for video, no latency room, an
 * appsrc queue past its limit, an appsink nobody pulls (its level can be
 * read since 1.28). A correctly set appsrc has none of the first two. */
static void
test_findings_apps (void)
{
  GstElement *pipeline = start_pipeline ("appsrc name=ag-src format=time "
      "max-bytes=1000 ! fakesink sync=true async=false "
      "appsrc name=ab-src is-live=true "
      "caps=video/x-raw,format=GRAY8,width=16,height=16,framerate=30/1 ! "
      "fakesink name=ab-sink sync=true async=false "
      "videotestsrc is-live=true ! appsink name=af-sink max-buffers=3");
  GstElement *grows = gst_bin_get_by_name (GST_BIN (pipeline), "ag-src");
  GstElement *bytes = gst_bin_get_by_name (GST_BIN (pipeline), "ab-src");
  guint major, minor, micro, nano;
  gchar *id;

  gst_version (&major, &minor, &micro, &nano);
  push_ahead (grows, 6, 256);
  push_ahead (bytes, 1, 256);
  expect_app_finding ("app-bytes", "ab-src", 5,
      "sends a segment in bytes with video/x-raw");
  expect_app_finding ("app-latency", "ab-src", 5,
      "ab-sink has no room for its processing deadline");
  expect_app_finding ("app-grows", "ag-src", 10,
      "has held more than its max-bytes");
  if (major > 1 || minor >= 28) {
    expect_app_finding ("app-full", "af-sink", 10,
        "has been at its max-buffers");
  } else {
    /* appsink's level cannot be read before 1.28: never reported, past the
     * 5 s it would take. */
    id = element_finding ("app-full", "af-sink");
    g_assert_null (wait_finding (id, 6));
    g_free (id);
  }
  id = element_finding ("app-bytes", "ag-src");
  g_assert_null (wait_finding (id, 1));
  g_free (id);
  id = element_finding ("app-latency", "ag-src");
  g_assert_null (wait_finding (id, 1));
  g_free (id);

  gst_object_unref (grows);
  gst_object_unref (bytes);
  stop_pipeline (pipeline);
}

/* A sink that never gets data keeps the pipeline from PAUSED. */
static void
test_findings_stuck (void)
{
  GstElement *pipeline = gst_parse_launch ("appsrc name=stuck-src ! "
      "fakesink name=stuck-sink", NULL);
  gchar *id;
  JsonNode *node;

  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  id = element_finding ("stuck", GST_OBJECT_NAME (pipeline));
  node = wait_finding (id, 8);
  g_assert_nonnull (node);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), "has not reached"));
  json_node_unref (node);
  g_free (id);

  /* And the sink that got no data, with no source reaching it. */
  id = pad_finding ("starved", "stuck-sink", "sink");
  node = wait_finding (id, 3);
  g_assert_nonnull (node);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "hint"), "No pad before it"));
  json_node_unref (node);

  /* Data comes: the pipeline reaches PLAYING and both findings go. */
  {
    GstElement *src = gst_bin_get_by_name (GST_BIN (pipeline), "stuck-src");
    GstBuffer *buffer = gst_buffer_new_allocate (NULL, 16, NULL);
    GstFlowReturn ret;
    gchar *stuck = element_finding ("stuck", GST_OBJECT_NAME (pipeline));

    g_signal_emit_by_name (src, "push-buffer", buffer, &ret);
    g_assert_cmpint (ret, ==, GST_FLOW_OK);
    g_assert_cmpint (gst_element_get_state (pipeline, NULL, NULL,
            5 * GST_SECOND), ==, GST_STATE_CHANGE_SUCCESS);
    g_assert_true (finding_gone (stuck, 5));
    g_assert_true (finding_gone (id, 5));
    gst_buffer_unref (buffer);
    gst_object_unref (src);
    g_free (stuck);
  }
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (pipeline);
  g_free (id);
}

/* Starts a pipeline without waiting for its state: the checks look at
 * pipelines that fail or hang. */
static GstElement *
run_pipeline (const gchar * description)
{
  GError *error = NULL;
  GstElement *pipeline = gst_parse_launch (description, &error);

  g_assert_no_error (error);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  return pipeline;
}

static gchar *
pad_finding (const gchar * kind, const gchar * element, const gchar * pad)
{
  gchar *path = graph_path (element, pad);
  gchar *id = g_strdup_printf ("%s:%s", kind, path);

  g_free (path);
  return id;
}

static gchar *
element_finding (const gchar * kind, const gchar * element)
{
  gchar *path = graph_path (element, NULL);
  gchar *id = g_strdup_printf ("%s:%s", kind, path);

  g_free (path);
  return id;
}

/* Expects the finding within timeout_s; returns it for more checks. */
static JsonObject *
expect_finding (const gchar * id, gint timeout_s, JsonNode ** node)
{
  *node = wait_finding (id, timeout_s);
  if (*node == NULL)
    g_error ("no finding %s", id);
  return json_node_get_object (*node);
}

/* The source cannot agree on a format: its error is turned into a finding
 * at its src pad, with what each side can handle. */
static void
test_check_not_negotiated (void)
{
  /* Linked first, the impossible caps set afterwards: negotiation fails
   * when the source starts. */
  GstElement *pipeline = gst_parse_launch ("videotestsrc name=nn-src ! "
      "capsfilter name=nn-filter ! fakesink", NULL);
  GstElement *filter = gst_bin_get_by_name (GST_BIN (pipeline), "nn-filter");
  GstCaps *audio = gst_caps_from_string ("audio/x-raw");
  gchar *id;
  JsonNode *node;
  JsonObject *f, *caps;

  g_object_set (filter, "caps", audio, NULL);
  gst_caps_unref (audio);
  gst_object_unref (filter);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  id = pad_finding ("flow", "nn-src", "src");
  f = expect_finding (id, 5, &node);

  g_assert_cmpstr (json_object_get_string_member (f, "severity"), ==,
      "error");
  caps = json_object_get_object_member (f, "caps");
  g_assert_nonnull (caps);
  g_assert_false (json_object_get_boolean_member (caps, "common"));
  g_assert_true (g_str_has_prefix (json_object_get_string_member (caps,
              "upstream"), "video/x-raw"));
  json_node_unref (node);
  stop_pipeline (pipeline);
  g_free (id);
}

static void
test_check_failed_link (void)
{
  GstElement *pipeline = gst_pipeline_new ("fl-pipeline");
  GstElement *src = gst_element_factory_make ("videotestsrc", "fl-src");
  GstElement *conv = gst_element_factory_make ("audioconvert", "fl-conv");
  JsonNode *node;
  JsonObject *f, *caps;
  GstPad *src_pad, *sink_pad;


  /* As a pad-added handler would do it; gst_element_link checks the
   * formats itself and never tries. */
  gst_bin_add_many (GST_BIN (pipeline), src, conv, NULL);
  src_pad = gst_element_get_static_pad (src, "src");
  sink_pad = gst_element_get_static_pad (conv, "sink");
  g_assert_cmpint (gst_pad_link (src_pad, sink_pad), ==,
      GST_PAD_LINK_NOFORMAT);
  gst_object_unref (src_pad);
  gst_object_unref (sink_pad);
  /* The previous test ends with an error: findings can be held 5 s. */
  f = expect_finding ("link:fl-pipeline/fl-src:src>fl-pipeline/fl-conv:sink",
      8, &node);
  caps = json_object_get_object_member (f, "caps");
  g_assert_true (g_str_has_prefix (json_object_get_string_member (caps,
              "upstream"), "video/x-raw"));
  g_assert_true (g_str_has_prefix (json_object_get_string_member (caps,
              "downstream"), "audio/x-raw"));
  json_node_unref (node);
  gst_object_unref (pipeline);
}



/* A link refused for another reason than formats: both sides are shown,
 * and here they do share a format. */
static void
test_check_link_was_linked (void)
{
  GstElement *pipeline = gst_parse_launch ("videotestsrc name=wl-src ! "
      "fakesink name=wl-a", NULL);
  GstElement *src = gst_bin_get_by_name (GST_BIN (pipeline), "wl-src");
  GstElement *other = gst_element_factory_make ("fakesink", "wl-b");
  GstPad *src_pad, *sink_pad;
  JsonNode *node;
  JsonObject *f;
  gchar *src_path, *sink_path, *id;

  gst_bin_add (GST_BIN (pipeline), other);
  src_pad = gst_element_get_static_pad (src, "src");
  sink_pad = gst_element_get_static_pad (other, "sink");
  g_assert_cmpint (gst_pad_link (src_pad, sink_pad), ==,
      GST_PAD_LINK_WAS_LINKED);
  src_path = graph_path ("wl-src", "src");
  sink_path = graph_path ("wl-b", "sink");
  id = g_strdup_printf ("link:%s>%s", src_path, sink_path);
  f = expect_finding (id, 8, &node);
  g_free (id);
  g_free (src_path);
  g_free (sink_path);
  g_assert_nonnull (strstr (json_object_get_string_member (f, "text"),
          gst_pad_link_get_name (GST_PAD_LINK_WAS_LINKED)));
  g_assert_true (json_object_get_boolean_member (json_object_get_object_member
          (f, "caps"), "common"));
  json_node_unref (node);
  gst_object_unref (src_pad);
  gst_object_unref (sink_pad);
  gst_object_unref (src);
  gst_object_unref (pipeline);
}

/* Whether element:pad in the graph has a flow result. */
static gboolean
has_flow (JsonObject * element, const gchar * name, const gchar * pad)
{
  JsonArray *list = json_object_get_array_member (element, "pads");
  guint i;

  if (g_strcmp0 (json_object_get_string_member (element, "name"), name) == 0)
    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *p = json_array_get_object_element (list, i);
      if (g_strcmp0 (json_object_get_string_member (p, "name"), pad) == 0)
        return json_object_has_member (p, "flow");
    }
  list = json_object_get_array_member (element, "children");
  for (i = 0; i < json_array_get_length (list); i++)
    if (has_flow (json_array_get_object_element (list, i), name, pad))
      return TRUE;
  return FALSE;
}

/* Runs a pipeline whose element "file" gets location, until it ends. */
static GstElement *
run_to_end (const gchar * description, const gchar * location)
{
  GstElement *pipeline = gst_parse_launch (description, NULL);
  GstElement *file = gst_bin_get_by_name (GST_BIN (pipeline), "file");
  GstBus *bus = gst_element_get_bus (pipeline);
  GstMessage *message;

  g_object_set (file, "location", location, NULL);
  gst_object_unref (file);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  message = gst_bus_timed_pop_filtered (bus, 10 * GST_SECOND,
      GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
  g_assert_nonnull (message);
  g_assert_cmpint (GST_MESSAGE_TYPE (message), ==, GST_MESSAGE_EOS);
  gst_message_unref (message);
  gst_object_unref (bus);
  return pipeline;
}

/* A demuxer pulling a file reaches its end: data did not stop there. */
static void
test_check_pull_end (void)
{
  gchar *dir = g_dir_make_tmp ("pm-pull-XXXXXX", NULL);
  gchar *path = g_build_filename (dir, "clip.mp4", NULL);
  GstElement *pipeline;
  gchar *body;
  JsonNode *root;
  JsonArray *pipelines;
  guint i;
  gboolean flow = FALSE;

  stop_pipeline (run_to_end ("videotestsrc num-buffers=5 ! jpegenc ! qtmux ! "
          "filesink name=file", path));
  pipeline = run_to_end ("filesrc name=file ! qtdemux name=pe-demux ! "
      "fakesink", path);

  g_assert_cmpuint (get_status ("api/graph", "GET", NULL, &body, NULL), ==,
      SOUP_STATUS_OK);
  root = parse (body);
  pipelines = json_object_get_array_member (json_node_get_object (root),
      "pipelines");
  g_assert_cmpuint (json_array_get_length (pipelines), >, 0);
  for (i = 0; i < json_array_get_length (pipelines); i++)
    flow |= has_flow (json_array_get_object_element (pipelines, i),
        "pe-demux", "sink");
  g_assert_false (flow);

  json_node_unref (root);
  g_free (body);
  stop_pipeline (pipeline);
  g_unlink (path);
  g_rmdir (dir);
  g_free (path);
  g_free (dir);
}

static void
test_check_missing_plugin (void)
{
  /* Pushed, so decodebin takes the caps as they are and looks for a
   * decoder (pulled, its typefinder would fail on the bytes first). */
  GstElement *pipeline = run_pipeline ("fakesrc can-activate-pull=false "
      "num-buffers=1 sizetype=fixed sizemax=16 ! "
      "capsfilter caps=application/x-pm-unknown ! decodebin name=mp-dec ! "
      "fakesink");
  gchar *id = element_finding ("missing", "mp-dec");
  JsonNode *node;
  JsonObject *f = expect_finding (id, 5, &node);

  g_assert_nonnull (strstr (json_object_get_string_member (f, "text"),
          "missing"));
  json_node_unref (node);
  stop_pipeline (pipeline);
  g_free (id);
}

/* Tee branches without queues, not live: the first sink prerolls and
 * holds the tee's thread, the second never gets data. The push into the
 * first sink is where it is blocked. */
static void
test_check_blocked (void)
{
  GstElement *pipeline = run_pipeline ("videotestsrc ! tee name=bt ! "
      "fakesink name=bt-a bt. ! fakesink name=bt-b");
  gchar *id = pad_finding ("blocked", "bt", "src_0");
  JsonNode *node;
  JsonObject *f = expect_finding (id, 8, &node);

  g_assert_nonnull (strstr (json_object_get_string_member (f, "text"),
          "bt:src_0 → "));
  g_assert_nonnull (strstr (json_object_get_string_member (f, "hint"),
          "has not returned"));
  g_assert_nonnull (strstr (json_object_get_string_member (f, "hint"),
          "is in PAUSED"));
  json_node_unref (node);
  stop_pipeline (pipeline);
  g_free (id);
}

/* Timed subtitles without a queue: subparse holds the file's block while
 * it gives each subtitle at its time. Its thread works, it is not held:
 * no blocked flow. */
static void
test_not_blocked_while_giving (void)
{
  GString *srt = g_string_new (NULL);
  gchar *path, *pipeline_text, *findings;
  GstElement *pipeline;
  gint fd, i;

  for (i = 0; i < 40; i++)
    g_string_append_printf (srt, "%d\n00:00:%02d,%03d --> 00:00:%02d,%03d\n"
        "Line %d\n\n", i + 1, i / 2, i % 2 * 500, i / 2, i % 2 * 500 + 400,
        i + 1);
  fd = g_file_open_tmp ("pm-subs-XXXXXX.srt", &path, NULL);
  g_assert_cmpint (fd, >=, 0);
  g_close (fd, NULL);
  g_assert_true (g_file_set_contents (path, srt->str, -1, NULL));
  pipeline_text = g_strdup_printf ("filesrc location=\"%s\" ! subparse ! "
      "fakesink name=nb-sink sync=true", path);
  pipeline = run_pipeline (pipeline_text);
  /* Longer than the 3 s of blocked. */
  g_usleep (5 * G_USEC_PER_SEC);
  get_status ("api/findings", "GET", NULL, &findings, NULL);
  g_assert_null (strstr (findings, "Data flow blocked"));
  g_assert_nonnull (strstr (findings, "\"findings\""));
  g_free (findings);
  stop_pipeline (pipeline);
  g_remove (path);
  g_free (path);
  g_free (pipeline_text);
  g_string_free (srt, TRUE);
}

/* An element's preroll in the graph, waiting up to 5 s for it to be
 * expected (NULL: none). */
static void
expect_preroll (const gchar * name, const gchar * expected)
{
  gchar *needle = g_strdup_printf ("\"name\":\"%s\"", name);
  gchar *want = g_strdup_printf ("\"preroll\":\"%s\"", expected);
  gint64 end = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  gchar *found = NULL;

  while (g_get_monotonic_time () < end) {
    gchar *graph, *at, *pads;

    get_status ("api/graph", "GET", NULL, &graph, NULL);
    at = strstr (graph, needle);
    pads = at ? strstr (at, "\"pads\"") : NULL;
    g_free (found);
    found = NULL;
    if (pads != NULL) {
      *pads = '\0';
      at = strstr (at, "\"preroll\":\"");
      found = at ? g_strndup (at, strchr (at + 11, '"') - at + 1) : NULL;
    }
    g_free (graph);
    if (g_strcmp0 (found, want) == 0)
      break;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_assert_cmpstr (found, ==, want);
  g_free (found);
  g_free (needle);
  g_free (want);
}

static GstElement *
pause_pipeline (const gchar * description)
{
  GstElement *pipeline = gst_parse_launch (description, NULL);

  gst_element_set_state (pipeline, GST_STATE_PAUSED);
  return pipeline;
}

/* Sinks and bins with sinks, from their own async messages. */
static void
test_check_preroll (void)
{
  GstElement *tee = run_pipeline ("videotestsrc ! tee name=pr-tee ! "
      "fakesink name=pr-a pr-tee. ! fakesink name=pr-b");
  GstElement *no_wait = run_pipeline ("videotestsrc ! "
      "fakesink name=pr-nowait async=false");
  GstElement *bin = run_pipeline ("( name=pr-bin fakesink name=pr-inner ) "
      "videotestsrc ! pr-inner.");
  GstElement *live = pause_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=pr-live");
  GstElement *eos = pause_pipeline ("fakesrc num-buffers=0 ! "
      "fakesink name=pr-eos");
  gchar *name = gst_element_get_name (tee);
  gchar *id = element_finding ("stuck", name);
  JsonNode *node;
  JsonObject *f;

  expect_preroll ("pr-a", "done");
  expect_preroll ("pr-b", "waiting");
  expect_preroll ("pr-nowait", "no-wait");
  expect_preroll ("pr-bin", "done");
  expect_preroll ("pr-inner", "done");
  /* Live: the sink waits in PAUSED, the source sends from PLAYING. */
  expect_preroll ("pr-live", "waiting");
  gst_element_set_state (live, GST_STATE_PLAYING);
  expect_preroll ("pr-live", "done");
  expect_preroll ("pr-eos", "eos");

  f = expect_finding (id, 8, &node);
  g_assert_nonnull (strstr (json_object_get_string_member (f, "hint"),
          "Prerolled: pr-a. Waiting for preroll: pr-b."));
  json_node_unref (node);

  stop_pipeline (tee);
  stop_pipeline (no_wait);
  stop_pipeline (bin);
  stop_pipeline (live);
  stop_pipeline (eos);
  g_free (name);
  g_free (id);
}

/* Healthy pipelines that look like problems to a guess must give no
 * finding at all. */
static void
test_check_quiet (void)
{
  const gchar *pipelines[] = {
    /* A tee with a queue on each branch. */
    "videotestsrc name=q1-src ! tee name=q1-tee ! queue ! fakesink "
        "q1-tee. ! queue ! fakesink",
    /* No queues, but sinks that neither preroll nor sync: nothing waits.
     * (sync=false alone still prerolls and does hang.) */
    "videotestsrc is-live=true name=q2-src ! tee name=q2-tee ! "
        "fakesink sync=false async=false q2-tee. ! "
        "fakesink sync=false async=false",
    /* An aggregator with its own thread. */
    "videotestsrc name=q3-a ! compositor name=q3-mix ! fakesink "
        "videotestsrc name=q3-b ! q3-mix.",
    /* A leaky queue that is not full. */
    "videotestsrc is-live=true name=q4-src ! "
        "queue name=q4-leaky leaky=downstream ! fakesink",
    /* Not live: full queues are the usual pace, not a stall. */
    "videotestsrc name=q5-src ! tee name=q5-tee ! queue name=q5-a ! "
        "fakesink sync=true q5-tee. ! queue name=q5-b ! fakesink sync=true",
  };
  GstElement *running[G_N_ELEMENTS (pipelines)];
  gchar *text;
  guint i;

  for (i = 0; i < G_N_ELEMENTS (pipelines); i++)
    running[i] = run_pipeline (pipelines[i]);
  /* Longer than the 3 s of stuck and blocked, the 5 s of full. */
  g_usleep (6 * G_USEC_PER_SEC);
  get_status ("api/findings", "GET", NULL, &text, NULL);
  for (i = 0; i < G_N_ELEMENTS (pipelines); i++) {
    gchar *mark = g_strdup_printf ("/q%u-", i + 1);

    if (strstr (text, mark) != NULL)
      g_error ("finding for a healthy pipeline: %s", text);
    g_free (mark);
    stop_pipeline (running[i]);
  }
  g_free (text);
}

/* A leaky queue whose output is blocked keeps dropping. */
static void
test_check_leaky (void)
{
  GstElement *pipeline = gst_parse_launch ("videotestsrc is-live=true ! "
      "queue name=lk-queue leaky=downstream max-size-buffers=3 ! "
      "fakesink async=false", NULL);
  GstElement *queue = gst_bin_get_by_name (GST_BIN (pipeline), "lk-queue");
  GstPad *src = gst_element_get_static_pad (queue, "src");
  gchar *id;
  JsonNode *node;

  gst_pad_add_probe (src, GST_PAD_PROBE_TYPE_BLOCK |
      GST_PAD_PROBE_TYPE_BUFFER, hold, NULL, NULL);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  id = element_finding ("dropping", "lk-queue");
  expect_finding (id, 6, &node);
  json_node_unref (node);
  g_free (id);
  /* Full, but leaky: dropping is the finding, not "full". */
  g_usleep (5 * G_USEC_PER_SEC);
  id = element_finding ("full", "lk-queue");
  g_assert_null (wait_finding (id, 1));
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (src);
  gst_object_unref (queue);
  gst_object_unref (pipeline);
  g_free (id);
}

/* A queue whose output is blocked stays full. */
static void
test_check_full_queue (void)
{
  GstElement *pipeline = gst_parse_launch ("videotestsrc is-live=true ! "
      "queue name=fq-queue max-size-buffers=3 ! fakesink async=false",
      NULL);
  GstElement *queue = gst_bin_get_by_name (GST_BIN (pipeline), "fq-queue");
  GstPad *src = gst_element_get_static_pad (queue, "src");
  gchar *id;
  JsonNode *node;

  gst_pad_add_probe (src, GST_PAD_PROBE_TYPE_BLOCK |
      GST_PAD_PROBE_TYPE_BUFFER, hold, NULL, NULL);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  id = element_finding ("full", "fq-queue");
  expect_finding (id, 9, &node);
  json_node_unref (node);
  gst_element_set_state (pipeline, GST_STATE_NULL);
  gst_object_unref (src);
  gst_object_unref (queue);
  gst_object_unref (pipeline);
  g_free (id);
}

/* identity makes buffers late; the sink drops those too late. */
static void
test_check_late_sink (void)
{
  GstElement *pipeline = run_pipeline ("videotestsrc is-live=true ! "
      "identity sleep-time=60000 ! fakesink name=late-sink sync=true "
      "max-lateness=1000000");
  gchar *id = element_finding ("late", "late-sink");
  JsonNode *node;

  expect_finding (id, 10, &node);
  json_node_unref (node);
  stop_pipeline (pipeline);
  g_free (id);
}

/* The entry of /api/levels' "sinks" whose path ends with name, or NULL. */
static JsonObject *
find_sink (JsonNode * root, const gchar * name)
{
  JsonArray *sinks = json_object_get_array_member (json_node_get_object
      (root), "sinks");
  guint i;

  for (i = 0; i < json_array_get_length (sinks); i++) {
    JsonObject *s = json_array_get_object_element (sinks, i);

    if (g_str_has_suffix (json_object_get_string_member (s, "path"), name))
      return s;
  }
  return NULL;
}

static JsonObject *
margin_of (JsonNode * root, const gchar * name)
{
  JsonObject *s = find_sink (root, name);

  return s && JSON_NODE_HOLDS_OBJECT (json_object_get_member (s, "margin")) ?
      json_object_get_object_member (s, "margin") : NULL;
}

/* Each sink against the pipeline clock: one on time (through a queue its
 * buffers arrive about a frame before their time: 200 ms at 5 fps, room
 * also on slow machines), one
 * fed too slowly (after, all late, and "behind", its drops in that one
 * problem), one not syncing (not timed, its settings as they are), one
 * pulling its data (not timed). */
static void
test_sinks (void)
{
  gchar *dir = g_dir_make_tmp ("pm-sinks-XXXXXX", NULL);
  gchar *file = g_build_filename (dir, "data", NULL);
  gchar *description, *escaped, *text = NULL;
  GstElement *pipeline;
  JsonNode *root = NULL, *node;
  JsonObject *ok, *slow, *free_sink, *pulled;
  gchar *id, *ok_id, *late_id;
  gint tries;

  g_assert_true (g_file_set_contents (file, "0123456789", -1, NULL));
  /* Windows paths have backslashes: escapes in a description. */
  escaped = g_strescape (file, NULL);
  description = g_strdup_printf ("videotestsrc is-live=true ! "
      "video/x-raw,framerate=5/1 ! queue ! fakesink name=sk-ok sync=true "
      "videotestsrc is-live=true ! identity sleep-time=60000 ! "
      "fakesink name=sk-slow sync=true max-lateness=1000000 "
      "videotestsrc num-buffers=50 ! fakesink name=sk-free sync=false "
      "ts-offset=300000000 "
      "filesrc location=\"%s\" ! fakesink name=sk-pull sync=true "
      "can-activate-pull=true can-activate-push=false", escaped);
  pipeline = run_pipeline (description);
  g_free (description);
  g_free (escaped);

  for (tries = 0; tries < 100; tries++) {
    g_free (text);
    get_status ("api/levels", "GET", NULL, &text, NULL);
    g_clear_pointer (&root, json_node_unref);
    root = parse (text);
    if (margin_of (root, "/sk-ok") && margin_of (root, "/sk-slow") &&
        json_object_get_int_member (margin_of (root, "/sk-slow"), "late") > 0
        && json_object_get_int_member (margin_of (root, "/sk-ok"), "avg") > 0
        /* A slow machine may be late once while starting. */
        && json_object_get_int_member (margin_of (root, "/sk-ok"), "late") == 0)
      break;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  /* What was seen, when it fails. */
  g_test_message ("levels: %s", text);
  g_free (text);
  ok = margin_of (root, "/sk-ok");
  slow = margin_of (root, "/sk-slow");
  g_assert_nonnull (ok);
  g_assert_nonnull (slow);
  g_assert_cmpint (json_object_get_int_member (ok, "avg"), >, 0);
  g_assert_cmpint (json_object_get_int_member (ok, "late"), ==, 0);
  g_assert_cmpint (json_object_get_int_member (ok, "buffers"), >, 0);
  g_assert_cmpint (json_object_get_int_member (slow, "avg"), <, 0);
  g_assert_cmpint (json_object_get_int_member (slow, "late"), ==,
      json_object_get_int_member (slow, "buffers"));

  free_sink = find_sink (root, "/sk-free");
  g_assert_nonnull (free_sink);
  g_assert_false (json_object_get_boolean_member (free_sink, "sync"));
  g_assert_true (JSON_NODE_HOLDS_NULL (json_object_get_member (free_sink,
              "margin")));
  g_assert_cmpint (json_object_get_int_member (free_sink, "ts_offset"), ==,
      300000000);
  g_assert_cmpint (json_object_get_int_member (free_sink, "max_lateness"),
      ==, -1);
  g_assert_false (json_object_get_boolean_member (free_sink, "pulls"));
  pulled = find_sink (root, "/sk-pull");
  g_assert_nonnull (pulled);
  g_assert_true (json_object_get_boolean_member (pulled, "pulls"));
  g_assert_true (JSON_NODE_HOLDS_NULL (json_object_get_member (pulled,
              "margin")));
  json_node_unref (root);

  id = element_finding ("behind", "sk-slow");
  expect_finding (id, 10, &node);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), "after their time, and "
          "dropped "));
  json_node_unref (node);
  /* Its drops are in "behind", not a second problem. */
  late_id = element_finding ("late", "sk-slow");
  g_assert_null (wait_finding (late_id, 1));
  ok_id = element_finding ("behind", "sk-ok");
  g_assert_null (wait_finding (ok_id, 1));
  stop_pipeline (pipeline);
  g_unlink (file);
  g_rmdir (dir);
  g_free (file);
  g_free (dir);
  g_free (late_id);
  g_free (ok_id);
  g_free (id);
}

/* A sink's margin over a second after the start (slow machines are late
 * at first): the levels, and *m in them. */
static JsonNode *
read_margin (const gchar * name, JsonObject ** m, gint64 buffers)
{
  JsonNode *root = NULL;
  gchar *text = NULL;
  gint tries;

  for (tries = 0; tries < 100; tries++) {
    g_free (text);
    get_status ("api/levels", "GET", NULL, &text, NULL);
    g_clear_pointer (&root, json_node_unref);
    root = parse (text);
    *m = margin_of (root, name);
    if (*m && json_object_get_int_member (*m, "buffers") >= buffers)
      break;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_test_message ("levels: %s", text);
  g_free (text);
  return root;
}

static JsonNode *
settled_margin (const gchar * name, JsonObject ** m)
{
  json_node_unref (read_margin (name, m, 5));
  g_usleep (2 * G_USEC_PER_SEC);
  return read_margin (name, m, 1);
}

/* Pad offsets move a stream's time: a sink behind +300 ms of offsets (on
 * the queue's pad and its own) shows each buffer 300 ms later, and its
 * buffers are not late for it. */
static void
test_sinks_pad_offset (void)
{
  GstElement *pipeline = gst_parse_launch ("videotestsrc is-live=true ! "
      "video/x-raw,framerate=10/1 ! queue name=po-queue ! "
      "fakesink name=po-sink sync=true", NULL);
  GstElement *queue = gst_bin_get_by_name (GST_BIN (pipeline), "po-queue");
  GstElement *sink = gst_bin_get_by_name (GST_BIN (pipeline), "po-sink");
  GstPad *src = gst_element_get_static_pad (queue, "src");
  GstPad *in = gst_element_get_static_pad (sink, "sink");
  JsonNode *root;
  JsonObject *m = NULL;

  gst_pad_set_offset (src, 200 * GST_MSECOND);
  gst_pad_set_offset (in, 100 * GST_MSECOND);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  /* Through the queue, about a frame (100 ms) before their time. Without
   * the offsets every buffer would be 200 ms late, in every second; a busy
   * machine can make one second late: one of three seconds is enough. */
  {
    gboolean early = FALSE;
    gint i;

    root = settled_margin ("/po-sink", &m);
    for (i = 0; i < 3 && !early; i++) {
      if (i > 0) {
        json_node_unref (root);
        g_usleep (G_USEC_PER_SEC);
        root = read_margin ("/po-sink", &m, 1);
      }
      g_assert_nonnull (m);
      early = json_object_get_int_member (m, "avg") > 0 &&
          json_object_get_int_member (m, "late") <
          json_object_get_int_member (m, "buffers") / 2;
    }
    g_assert_true (early);
    json_node_unref (root);
  }
  stop_pipeline (pipeline);
  gst_object_unref (in);
  gst_object_unref (sink);
  gst_object_unref (src);
  gst_object_unref (queue);
}

/* Packets of one frame share its time: the sink shows them together, so
 * those after the first are not late; each frame is timed once. */
static void
test_sinks_same_time (void)
{
  GstElement *pipeline;
  JsonNode *root;
  JsonObject *m = NULL;

  if (!has_elements ("rtpvrawpay", NULL)) {
    g_test_skip ("rtpvrawpay not installed");
    return;
  }
  pipeline = run_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,format=I420,width=320,height=240,framerate=10/1 ! "
      "rtpvrawpay mtu=1400 ! fakesink name=ls-sink sync=true");
  /* About 10 frames a second, each about 85 packets: timed per frame
   * (the window is a little over a second); timed per packet, hundreds,
   * nearly all late. A busy machine can make one second late: one of
   * three seconds is enough. */
  {
    gboolean on_time = FALSE;
    gint i;

    root = settled_margin ("/ls-sink", &m);
    for (i = 0; i < 3 && !on_time; i++) {
      if (i > 0) {
        json_node_unref (root);
        g_usleep (G_USEC_PER_SEC);
        root = read_margin ("/ls-sink", &m, 1);
      }
      g_assert_nonnull (m);
      g_assert_cmpint (json_object_get_int_member (m, "buffers"), <=, 30);
      on_time = json_object_get_int_member (m, "late") <
          json_object_get_int_member (m, "buffers") / 2 &&
          json_object_get_int_member (m, "avg") > 0;
    }
    g_assert_true (on_time);
    json_node_unref (root);
  }
  stop_pipeline (pipeline);
}

/* Buffer lists into a sink: each buffer of a list is timed (three with
 * their own times per list here). */
static void
test_sinks_lists (void)
{
  GstElement *pipeline = gst_parse_launch ("appsrc name=al-src is-live=true "
      "format=time caps=video/x-raw,format=GRAY8,width=8,height=8,"
      "framerate=30/1 ! fakesink name=al-sink sync=true", NULL);
  GstElement *src = gst_bin_get_by_name (GST_BIN (pipeline), "al-src");
  JsonNode *root = NULL;
  JsonObject *m = NULL;
  gchar *text = NULL;
  gint tries;

  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  for (tries = 0; tries < 100; tries++) {
    GstClock *clock = gst_element_get_clock (pipeline);
    GstFlowReturn ret;

    if (clock) {
      GstClockTime now = gst_clock_get_time (clock) -
          gst_element_get_base_time (pipeline);
      GstBufferList *list = gst_buffer_list_new ();
      gint i;

      for (i = 0; i < 3; i++) {
        GstBuffer *b = gst_buffer_new_allocate (NULL, 64, NULL);

        GST_BUFFER_PTS (b) = now + (50 + i * 10) * GST_MSECOND;
        GST_BUFFER_DURATION (b) = 10 * GST_MSECOND;
        gst_buffer_list_add (list, b);
      }
      g_signal_emit_by_name (src, "push-buffer-list", list, &ret);
      gst_buffer_list_unref (list);
      gst_object_unref (clock);
    }
    g_free (text);
    get_status ("api/levels", "GET", NULL, &text, NULL);
    g_clear_pointer (&root, json_node_unref);
    root = parse (text);
    m = margin_of (root, "/al-sink");
    if (m && json_object_get_int_member (m, "buffers") >= 15)
      break;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_test_message ("levels: %s", text);
  g_free (text);
  /* About ten lists a second: more than ten buffers timed. */
  g_assert_nonnull (m);
  g_assert_cmpint (json_object_get_int_member (m, "buffers"), >=, 15);
  json_node_unref (root);
  stop_pipeline (pipeline);
  gst_object_unref (src);
}

/* videoconvert skips frames the sink says are late (QoS): its totals in
 * "qos" and the problem, though the sink itself drops nothing. */
static void
test_qos (void)
{
  GstElement *pipeline = run_pipeline ("videotestsrc is-live=true ! "
      "videoconvert name=qs-conv ! identity sleep-time=50000 ! "
      "fakesink name=qs-sink sync=true qos=true");
  JsonObject *q = NULL;
  JsonNode *root = NULL, *node;
  gchar *id, *text = NULL;
  gint tries;
  guint i;

  for (tries = 0; tries < 100 && q == NULL; tries++) {
    JsonArray *list;

    g_free (text);
    get_status ("api/levels", "GET", NULL, &text, NULL);
    g_clear_pointer (&root, json_node_unref);
    root = parse (text);
    list = json_object_get_array_member (json_node_get_object (root), "qos");
    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *e = json_array_get_object_element (list, i);

      if (g_str_has_suffix (json_object_get_string_member (e, "path"),
              "/qs-conv") && json_object_get_int_member (e, "dropped") > 0)
        q = e;
      /* A sink's drops are its own counts, not here. */
      g_assert_false (g_str_has_suffix (json_object_get_string_member (e,
                  "path"), "/qs-sink"));
    }
    if (q == NULL)
      g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_test_message ("levels: %s", text);
  g_free (text);
  g_assert_nonnull (q);
  g_assert_cmpint (json_object_get_int_member (q, "processed"), >, 0);
  json_node_unref (root);

  id = element_finding ("qos", "qs-conv");
  expect_finding (id, 10, &node);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), " buffers in the last 10 s"));
  json_node_unref (node);
  stop_pipeline (pipeline);
  g_free (id);
}

/* The entry of /api/levels' "transport" whose path ends with name, polled
 * until ready (it accepts it) or 10 s; NULL then. The levels text is
 * logged. */
static JsonNode *
wait_transport (const gchar * name, gboolean (*ready) (JsonObject * t))
{
  gchar *text = NULL;
  gint tries;

  for (tries = 0; tries < 100; tries++) {
    JsonNode *root;
    JsonArray *list;
    guint i;

    g_free (text);
    get_status ("api/levels", "GET", NULL, &text, NULL);
    root = parse (text);
    list = json_object_get_array_member (json_node_get_object (root),
        "transport");
    for (i = 0; i < json_array_get_length (list); i++) {
      JsonObject *t = json_array_get_object_element (list, i);

      if (g_str_has_suffix (json_object_get_string_member (t, "path"), name)
          && ready (t)) {
        JsonNode *found = json_node_copy (json_array_get_element (list, i));

        json_node_unref (root);
        g_free (text);
        return found;
      }
    }
    json_node_unref (root);
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_test_message ("levels: %s", text);
  g_free (text);
  return NULL;
}

/* A loss can be counted before the first packet is passed on (within the
 * jitter buffer's latency): both. */
static gboolean
some_lost (JsonObject * t)
{
  return json_object_get_int_member (t, "lost") > 0 &&
      json_object_get_int_member (t, "pushed") > 0;
}

static gboolean
some_packets (JsonObject * t)
{
  JsonArray *links = json_object_get_array_member (t, "links");

  return json_array_get_length (links) > 0 &&
      json_object_get_int_member (json_array_get_object_element (links, 0),
      "packets") > 0;
}

static gboolean
has_elements (const gchar * first, ...)
{
  va_list args;
  const gchar *name;
  gboolean all = TRUE;

  va_start (args, first);
  for (name = first; name; name = va_arg (args, const gchar *)) {
    GstElementFactory *f = gst_element_factory_find (name);

    all &= f != NULL;
    gst_clear_object (&f);
  }
  va_end (args);
  return all;
}

/* A jitter buffer missing packets (netsim drops 10 %): its own counts in
 * "transport", and the problem. */
static void
test_rtp_lost (void)
{
  GstElement *pipeline;
  JsonNode *node;
  gchar *id;

  if (!has_elements ("netsim", "rtpvrawpay", NULL)) {
    g_test_skip ("netsim or rtpvrawpay not installed");
    return;
  }
  pipeline = run_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,width=64,height=48 ! rtpvrawpay ! "
      "netsim drop-probability=0.1 ! rtpjitterbuffer name=tr-jb latency=50 ! "
      "fakesink");
  node = wait_transport ("/tr-jb", some_lost);
  g_assert_nonnull (node);
  g_assert_cmpstr (json_object_get_string_member (json_node_get_object (node),
          "kind"), ==, "rtp");
  g_assert_cmpint (json_object_get_int_member (json_node_get_object (node),
          "pushed"), >, 0);
  json_node_unref (node);
  id = element_finding ("rtp-lost", "tr-jb");
  expect_finding (id, 10, &node);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), " packets in the last 10 s"));
  json_node_unref (node);
  stop_pipeline (pipeline);
  g_free (id);
}

/* A real SRT connection in this program: each side's counts, the sender
 * (a listener) per caller. */
static void
test_srt (void)
{
  GstElement *sender, *receiver;
  JsonNode *node;
  JsonObject *link;
  gchar *description;
  guint port = 20000 + g_random_int_range (0, 20000);

  if (!has_elements ("srtsrc", "srtsink", NULL)) {
    g_test_skip ("SRT elements not installed");
    return;
  }
  description = g_strdup_printf ("videotestsrc is-live=true ! "
      "video/x-raw,width=64,height=48 ! rtpvrawpay ! "
      "srtsink name=tr-out uri=srt://:%u", port);
  sender = run_pipeline (description);
  g_free (description);
  description = g_strdup_printf ("srtsrc name=tr-in uri=srt://127.0.0.1:%u ! "
      "fakesink", port);
  receiver = run_pipeline (description);
  g_free (description);

  node = wait_transport ("/tr-in", some_packets);
  g_assert_nonnull (node);
  g_assert_cmpstr (json_object_get_string_member (json_node_get_object (node),
          "kind"), ==, "srt-receive");
  link = json_array_get_object_element (json_object_get_array_member
      (json_node_get_object (node), "links"), 0);
  g_assert_cmpint (json_object_get_int_member (link, "latency_ms"), >, 0);
  g_assert_cmpint (json_object_get_int_member (link, "dropped"), ==, 0);
  json_node_unref (node);
  node = wait_transport ("/tr-out", some_packets);
  g_assert_nonnull (node);
  g_assert_cmpstr (json_object_get_string_member (json_node_get_object (node),
          "kind"), ==, "srt-send");
  json_node_unref (node);
  stop_pipeline (receiver);
  stop_pipeline (sender);
}

/* Two webrtcbins in one pipeline, connected directly: the offer and the
 * answer and the ICE candidates handed over by hand (no signalling server).
 * The descriptions go through as they are (boxed), so no WebRTC library is
 * needed here. */
static void
wr_ice (GstElement * self, guint mline, gchar * candidate, gpointer other)
{
  g_signal_emit_by_name (other, "add-ice-candidate", mline, candidate);
}

static void
wr_answer (GstPromise * promise, gpointer pipeline)
{
  GstElement *send = gst_bin_get_by_name (pipeline, "wr-send");
  GstElement *recv = gst_bin_get_by_name (pipeline, "wr-recv");
  gpointer answer = g_value_get_boxed (gst_structure_get_value
      (gst_promise_get_reply (promise), "answer"));

  g_signal_emit_by_name (recv, "set-local-description", answer, NULL);
  g_signal_emit_by_name (send, "set-remote-description", answer, NULL);
  gst_promise_unref (promise);
  gst_object_unref (send);
  gst_object_unref (recv);
}

static void
wr_offer (GstPromise * promise, gpointer pipeline)
{
  GstElement *send = gst_bin_get_by_name (pipeline, "wr-send");
  GstElement *recv = gst_bin_get_by_name (pipeline, "wr-recv");
  gpointer offer = g_value_get_boxed (gst_structure_get_value
      (gst_promise_get_reply (promise), "offer"));

  g_signal_emit_by_name (send, "set-local-description", offer, NULL);
  g_signal_emit_by_name (recv, "set-remote-description", offer, NULL);
  g_signal_emit_by_name (recv, "create-answer", NULL,
      gst_promise_new_with_change_func (wr_answer, pipeline, NULL));
  gst_promise_unref (promise);
  gst_object_unref (send);
  gst_object_unref (recv);
}

static void
wr_negotiate (GstElement * send, gpointer pipeline)
{
  g_signal_emit_by_name (send, "create-offer", NULL,
      gst_promise_new_with_change_func (wr_offer, pipeline, NULL));
}

/* Received video decoded: after loss it asks for keyframes. */
static void
wr_pad (GstElement * recv, GstPad * pad, gpointer pipeline)
{
  GstElement *bin;

  if (GST_PAD_DIRECTION (pad) != GST_PAD_SRC)
    return;
  bin = gst_parse_bin_from_description ("queue ! rtpvp8depay "
      "request-keyframe=true wait-for-keyframe=true ! vp8dec ! "
      "fakesink sync=true", TRUE, NULL);
  gst_bin_add (pipeline, bin);
  gst_element_sync_state_with_parent (bin);
  gst_pad_link (pad, bin->sinkpads->data);
}

static GstElement *
wr_netsim (GstElement * send, GObject * transport, gpointer data)
{
  return gst_parse_bin_from_description ("netsim drop-probability=0.1",
      TRUE, NULL);
}

/* libnice's threads, closing their sockets when the pipeline stops, warn
 * that poll failed (macOS): not this test's concern. While it stops,
 * that one warning is dropped; any other is kept (and fails the test). */
static void
wr_shutdown_warning (const gchar * domain, GLogLevelFlags level,
    const gchar * message, gpointer other)
{
  if (message && strstr (message, "poll(2) failed due to: Bad file "
          "descriptor"))
    return;
  g_log_default_handler (domain, level, message, NULL);
  g_atomic_int_set ((gint *) other, TRUE);
}

/* libnice also tries UPnP port mapping, which may find its port taken on
 * a busy machine and warn (gupnp-context, gupnp-context-manager): not this
 * test's concern (still printed). */
static gboolean
wr_not_upnp (const gchar * domain, GLogLevelFlags level,
    const gchar * message, gpointer data)
{
  return domain == NULL || !g_str_has_prefix (domain, "gupnp");
}

/* A WebRTC connection losing 10 % on the way: its entry (connected, with
 * its streams); the sender hears of the loss from the receiver, the
 * receiver keeps asking for keyframes. */
static void
test_webrtc_problems (void)
{
  GstElement *pipeline, *send, *recv;
  GError *error = NULL;
  gchar *loss, *keyframes, *levels;
  JsonNode *node;
  gint64 end;
  gint other = FALSE;

  if (!has_elements ("webrtcbin", "nicesrc", "vp8enc", "vp8dec", "netsim",
          NULL)) {
    g_test_skip ("webrtcbin, libnice, VP8 or netsim not installed");
    return;
  }
  g_test_log_set_fatal_handler (wr_not_upnp, NULL);
  pipeline = gst_parse_launch ("webrtcbin name=wr-send "
      "bundle-policy=max-bundle webrtcbin name=wr-recv "
      "bundle-policy=max-bundle videotestsrc is-live=true ! "
      "video/x-raw,width=320,height=180 ! vp8enc deadline=1 ! rtpvp8pay ! "
      "application/x-rtp,media=video,encoding-name=VP8,payload=96 ! wr-send.",
      &error);
  g_assert_no_error (error);
  send = gst_bin_get_by_name (GST_BIN (pipeline), "wr-send");
  recv = gst_bin_get_by_name (GST_BIN (pipeline), "wr-recv");
  g_signal_connect (send, "request-aux-sender", G_CALLBACK (wr_netsim), NULL);
  g_signal_connect (send, "on-negotiation-needed", G_CALLBACK (wr_negotiate),
      pipeline);
  g_signal_connect (send, "on-ice-candidate", G_CALLBACK (wr_ice), recv);
  g_signal_connect (recv, "on-ice-candidate", G_CALLBACK (wr_ice), send);
  g_signal_connect (recv, "pad-added", G_CALLBACK (wr_pad), pipeline);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);

  /* Connected, with a stream each way. */
  end = g_get_monotonic_time () + 20 * G_USEC_PER_SEC;
  do {
    g_usleep (250 * G_TIME_SPAN_MILLISECOND);
    get_status ("api/levels", "GET", NULL, &levels, NULL);
    if (strstr (levels, "\"kind\":\"webrtc\",\"connection\":\"connected\"") &&
        strstr (levels, "\"direction\":\"send\",\"codec\":\"VP8\"") &&
        strstr (levels, "\"direction\":\"receive\",\"codec\":\"VP8\""))
      break;
    g_clear_pointer (&levels, g_free);
  } while (g_get_monotonic_time () < end);
  g_assert_nonnull (levels);
  g_free (levels);

  /* Its session descriptions as SDP, the ICE password hidden. */
  {
    gchar *path = g_strdup_printf ("api/properties?element=%" G_GINT64_FORMAT,
        element_id ("wr-recv"));
    gchar *props = NULL;

    g_assert_cmpuint (get_status (path, "GET", NULL, &props, NULL), ==,
        SOUP_STATUS_OK);
    g_assert_nonnull (strstr (props, "\"type\":\"GstWebRTCSessionDescription\","
            "\"sdp_type\":\"answer\",\"sdp\":\"v=0"));
    g_assert_nonnull (strstr (props, "a=rtpmap:96 VP8/90000"));
    g_assert_nonnull (strstr (props, "a=ice-pwd:(hidden)"));
    g_free (props);
    g_free (path);
  }

  loss = element_finding ("webrtc-loss", "wr-send");
  /* The far end reports every few seconds; under a sanitizer far fewer
   * packets go through in that time. */
#ifdef PM_SANITIZED
  expect_finding (loss, 90, &node);
#else
  expect_finding (loss, 30, &node);
#endif
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), "the far end lost"));
  json_node_unref (node);
  keyframes = element_finding ("webrtc-keyframes", "wr-recv");
  expect_finding (keyframes, 30, &node);
  json_node_unref (node);

  gst_object_unref (send);
  gst_object_unref (recv);
  {
    GLogLevelFlags fatal = g_log_set_always_fatal (G_LOG_FATAL_MASK);
    guint id = g_log_set_handler ("GLib", G_LOG_LEVEL_WARNING,
        wr_shutdown_warning, &other);

    stop_pipeline (pipeline);
    g_log_remove_handler ("GLib", id);
    g_log_set_always_fatal (fatal);
    g_assert_false (g_atomic_int_get (&other));
  }
  g_test_log_set_fatal_handler (NULL, NULL);
  g_free (loss);
  g_free (keyframes);
}

/* A source that sends nothing is reported; a funnel nothing goes into yet
 * (as inside a webrtcbin that only receives) is no source. */
static void
test_check_silent_source (void)
{
  GstElement *pipeline = run_pipeline ("appsrc name=sl-src is-live=true ! "
      "fakesink async=false funnel name=sl-funnel ! fakesink async=false");
  gchar *id = element_finding ("silent", "sl-src");
  gchar *funnel = element_finding ("silent", "sl-funnel");
  gchar *findings;
  JsonNode *node;

  expect_finding (id, 9, &node);
  json_node_unref (node);
  get_status ("api/findings", "GET", NULL, &findings, NULL);
  g_assert_null (strstr (findings, funnel));
  g_free (findings);
  stop_pipeline (pipeline);
  g_free (funnel);
  g_free (id);
}

/* Sources whose data stopped after flowing (stalled-after, 5 s): a live
 * source that stops sending; a live one that ends its stream while the
 * pipeline plays on. Not: a source that is not live ending its stream (a
 * file's end), and a subtitle stream quiet between lines. All at once, to
 * wait only once. */
static void
test_check_stalled (void)
{
  GstElement *pipeline = run_pipeline (
      "appsrc name=st-stops is-live=true format=time "
      "caps=video/x-raw,format=GRAY8,width=16,height=16,framerate=30/1 ! "
      "fakesink async=false "
      "appsrc name=st-ends is-live=true format=time "
      "caps=video/x-raw,format=GRAY8,width=16,height=16,framerate=30/1 ! "
      "fakesink async=false "
      "appsrc name=st-file format=time "
      "caps=video/x-raw,format=GRAY8,width=16,height=16,framerate=30/1 ! "
      "fakesink async=false "
      "appsrc name=st-text is-live=true format=time "
      "caps=text/x-raw,format=utf8 ! fakesink async=false");
  const gchar *names[] = { "st-stops", "st-ends", "st-file", "st-text" };
  gchar *stops = element_finding ("stalled", "st-stops");
  gchar *ends = element_finding ("stalled", "st-ends");
  gchar *file = element_finding ("stalled", "st-file");
  gchar *text = element_finding ("stalled", "st-text");
  gchar *findings;
  JsonNode *node;
  guint i, n;

  for (i = 0; i < G_N_ELEMENTS (names); i++) {
    GstElement *src = gst_bin_get_by_name (GST_BIN (pipeline), names[i]);

    for (n = 0; n < 10; n++) {
      GstBuffer *b = gst_buffer_new_allocate (NULL, i == 3 ? 4 : 256, NULL);
      GstFlowReturn ret;

      gst_buffer_memset (b, 0, 0, gst_buffer_get_size (b));
      GST_BUFFER_PTS (b) = n * GST_SECOND / 30;
      GST_BUFFER_DURATION (b) = GST_SECOND / 30;
      g_signal_emit_by_name (src, "push-buffer", b, &ret);
      gst_buffer_unref (b);
    }
    if (i == 1 || i == 2) {
      GstFlowReturn ret;

      g_signal_emit_by_name (src, "end-of-stream", &ret);
    }
    gst_object_unref (src);
  }

  g_assert_true (expect_finding (stops, 12, &node) != NULL);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), "stopped sending data"));
  g_assert_cmpstr (json_object_get_string_member (json_node_get_object
          (node), "severity"), ==, "warning");
  json_node_unref (node);
  g_assert_true (expect_finding (ends, 5, &node) != NULL);
  g_assert_nonnull (strstr (json_object_get_string_member
          (json_node_get_object (node), "text"), "ended its stream"));
  json_node_unref (node);
  get_status ("api/findings", "GET", NULL, &findings, NULL);
  g_assert_null (strstr (findings, file));
  g_assert_null (strstr (findings, text));
  g_free (findings);
  stop_pipeline (pipeline);
  g_free (stops);
  g_free (ends);
  g_free (file);
  g_free (text);
}

/* Data still moving upstream while a sink gets none: the element nearest
 * the sink that gets data but gives none is named (identity set to drop
 * everything); not a valve closed on purpose, nor an output-selector's
 * output it switched away from. */
static void
test_check_stalled_sink (void)
{
  GstElement *pipeline = run_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,width=16,height=16,framerate=30/1 ! tee name=ss-split "
      "ss-split. ! queue ! identity name=ss-stuck ! fakesink name=ss-sink "
      "async=false ss-split. ! queue ! valve name=ss-valve ! fakesink "
      "async=false ss-split. ! queue ! output-selector name=ss-route "
      "ss-route.src_0 ! fakesink async=false "
      "ss-route.src_1 ! fakesink async=false");
  GstElement *stuck = gst_bin_get_by_name (GST_BIN (pipeline), "ss-stuck");
  GstElement *valve = gst_bin_get_by_name (GST_BIN (pipeline), "ss-valve");
  GstElement *route = gst_bin_get_by_name (GST_BIN (pipeline), "ss-route");
  GstPad *first = gst_element_get_static_pad (route, "src_0");
  GstPad *second = gst_element_get_static_pad (route, "src_1");
  gchar *id = element_finding ("stalled", "ss-stuck");
  gchar *closed = element_finding ("stalled", "ss-valve");
  gchar *switched = element_finding ("stalled", "ss-route");
  gchar *findings;
  JsonNode *node;
  const gchar *text;

  g_object_set (route, "active-pad", second, NULL);
  g_usleep (G_USEC_PER_SEC);
  g_object_set (stuck, "drop-probability", 1.0, NULL);
  g_object_set (valve, "drop", TRUE, NULL);
  g_object_set (route, "active-pad", first, NULL);
  expect_finding (id, 12, &node);
  text = json_object_get_string_member (json_node_get_object (node), "text");
  g_assert_true (g_str_has_prefix (text, "No video at pipeline"));
  g_assert_nonnull (strstr (text, "/ss-sink for "));
  g_assert_nonnull (strstr (text, "/ss-stuck gets data but has sent nothing"));
  json_node_unref (node);
  get_status ("api/findings", "GET", NULL, &findings, NULL);
  g_assert_null (strstr (findings, closed));
  g_assert_null (strstr (findings, switched));
  g_free (findings);
  /* Flowing again: gone. */
  g_object_set (stuck, "drop-probability", 0.0, NULL);
  g_assert_true (finding_gone (id, 5));
  gst_object_unref (stuck);
  gst_object_unref (valve);
  gst_object_unref (first);
  gst_object_unref (second);
  gst_object_unref (route);
  stop_pipeline (pipeline);
  g_free (id);
  g_free (closed);
  g_free (switched);
}

/* Sources whose pads get no caps are not silent while data goes through:
 * filesrc (its template is ANY) pulled from or pushing, and an appsrc with
 * no caps pushing buffer lists. All at once, to wait only once. */
static void
test_sources_not_silent (void)
{
  /* 8 s of 8 kHz mono 16-bit audio. */
  const guint32 rate = 8000, bytes = 8 * rate * 2;
  guint8 header[44] = "RIFF....WAVEfmt ";
  guint8 *data = g_malloc0 (sizeof header + bytes);
  gchar *dir = g_dir_make_tmp ("pm-pull-XXXXXX", NULL);
  gchar *file = g_build_filename (dir, "tone.wav", NULL);
  const gchar *names[] = { "ls-src", "pl-src", "ps-src" };
  GstElement *pipelines[G_N_ELEMENTS (names)] = { NULL };
  gboolean wav = gst_registry_check_feature_version (gst_registry_get (),
      "wavparse", 1, 0, 0);
  GstBufferList *list = gst_buffer_list_new ();
  GstElement *src;
  GstFlowReturn ret;
  guint i;

  pipelines[0] = run_pipeline ("appsrc name=ls-src is-live=true ! "
      "fakesink async=false");
  src = gst_bin_get_by_name (GST_BIN (pipelines[0]), "ls-src");
  gst_buffer_list_add (list, gst_buffer_new_allocate (NULL, 16, NULL));
  gst_buffer_list_add (list, gst_buffer_new_allocate (NULL, 16, NULL));
  g_signal_emit_by_name (src, "push-buffer-list", list, &ret);
  g_assert_cmpint (ret, ==, GST_FLOW_OK);
  gst_buffer_list_unref (list);
  gst_object_unref (src);

  if (wav) {
    GST_WRITE_UINT32_LE (header + 4, 36 + bytes);
    GST_WRITE_UINT32_LE (header + 16, 16);
    GST_WRITE_UINT16_LE (header + 20, 1);
    GST_WRITE_UINT16_LE (header + 22, 1);
    GST_WRITE_UINT32_LE (header + 24, rate);
    GST_WRITE_UINT32_LE (header + 28, rate * 2);
    GST_WRITE_UINT16_LE (header + 32, 2);
    GST_WRITE_UINT16_LE (header + 34, 16);
    memcpy (header + 36, "data", 4);
    GST_WRITE_UINT32_LE (header + 40, bytes);
    memcpy (data, header, sizeof header);
    g_assert_true (g_file_set_contents (file, (gchar *) data,
            sizeof header + bytes, NULL));
    /* In GStreamer descriptions a backslash escapes: Windows paths use
     * "/". wavparse pulls from filesrc; after a queue, filesrc pushes. */
    g_strdelimit (file, "\\", '/');
    for (i = 1; i < G_N_ELEMENTS (names); i++) {
      gchar *description = g_strdup_printf ("filesrc name=%s "
          "location=\"%s\" ! %swavparse ! fakesink sync=true", names[i],
          file, i == 2 ? "queue ! " : "");

      pipelines[i] = run_pipeline (description);
      g_free (description);
    }
  }

  /* Silent is reported after 5 s in PLAYING, checked once a second. */
  g_usleep (6 * G_USEC_PER_SEC);
  for (i = 0; i < G_N_ELEMENTS (names); i++) {
    gchar *id;
    JsonNode *node;

    if (pipelines[i] == NULL)
      continue;
    id = element_finding ("silent", names[i]);
    node = wait_finding (id, 1);
    if (node != NULL)
      g_error ("%s: reported as silent while data goes through", names[i]);
    g_free (id);
  }
  for (i = 0; i < G_N_ELEMENTS (names); i++)
    if (pipelines[i] != NULL)
      stop_pipeline (pipelines[i]);
  if (!wav)
    g_test_message ("no wavparse: filesrc not checked");
  g_remove (file);
  g_rmdir (dir);
  g_free (file);
  g_free (dir);
  g_free (data);
}

/* Polls /api/findings until it contains every one of texts, up to
 * timeout_s. */
static gboolean
findings_contain (const gchar * const *texts, gint timeout_s)
{
  gint64 end = g_get_monotonic_time () + timeout_s * G_USEC_PER_SEC;

  while (g_get_monotonic_time () < end) {
    gchar *text;
    gboolean all = TRUE;
    guint i;

    get_status ("api/findings", "GET", NULL, &text, NULL);
    for (i = 0; texts[i] != NULL; i++)
      all = all && strstr (text, texts[i]) != NULL;
    g_free (text);
    if (all)
      return TRUE;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  return FALSE;
}

/* As gst-launch does it: the capsfilter made for decodebin's output is
 * removed when the link fails, decodebin's pad when the pipeline stops.
 * The failed link, with both sides' caps, stays reported through both. */
static void
test_check_link_after_error (void)
{
  const gchar *texts[] = { "le-dec:src_0 could not link to",
    "no common format", "\"common\":false", "rate=(int)8000", NULL
  };
  GstElement *next;
  gchar *text = NULL;
  gint i;
  /* Audio: on macOS a JPEG decoder sets up GL, which warns without an
   * NSApplication. */
  GstElement *pipeline = run_pipeline ("audiotestsrc is-live=true ! "
      "wavenc ! decodebin name=le-dec ! audio/x-raw,rate=8000 ! fakesink");

  g_assert_true (findings_contain (texts, 8));
  gst_element_set_state (pipeline, GST_STATE_NULL);
  g_usleep (G_USEC_PER_SEC);
  g_assert_true (findings_contain (texts, 1));
  gst_object_unref (pipeline);

  /* A pipeline starting makes them current again, before the 5 s. */
  next = run_pipeline ("fakesrc ! fakesink");
  for (i = 0; i < 30; i++) {
    g_free (text);
    get_status ("api/findings", "GET", NULL, &text, NULL);
    if (strstr (text, "le-dec") == NULL)
      break;
    g_usleep (100 * G_TIME_SPAN_MILLISECOND);
  }
  g_assert_null (strstr (text, "le-dec"));
  g_free (text);
  stop_pipeline (next);
}

/* A watched pad that goes away is reported once, then dropped. */
static void
test_monitor_pad_gone (void)
{
  SoupSession *session = soup_session_new ();
  gchar *url = server_url ("ws");
  GstElement *pipeline = start_pipeline ("videotestsrc is-live=true ! "
      "fakesink name=gone-sink");
  gint64 pad = pad_id ("gone-sink", "sink");
  WsClient client;
  gint64 result = 0;
  guint i;

  ws_connect (&client, session, url, NULL);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT "}",
      pad);
  g_assert_cmpint (next_stats (&client, pad), >=, 0);

  stop_pipeline (pipeline);
  /* The stopped pipeline's last stats can come first. */
  for (i = 0; i < 3 && (result = next_stats (&client, pad)) >= 0; i++);
  g_assert_cmpint (result, ==, -1);
  g_assert_true (wait_viewers (pad, 0));

  ws_disconnect (&client);
  g_free (url);
  g_object_unref (session);
}

/* GL on macOS warns that no application loop runs; the test does not need
 * one. */
static gboolean
not_gl_warning (const gchar * domain, GLogLevelFlags level,
    const gchar * message, gpointer data)
{
  return g_strcmp0 (domain, "GStreamer-GL") != 0;
}

static void
quiet_log (const gchar * domain, GLogLevelFlags level, const gchar * message,
    gpointer data)
{
}

/* GPU frames are read too: one goes black, one freezes, and a pinned pad
 * has its picture. Skipped without the source element or a GPU device (a
 * CI runner without a display). */
static void
check_gpu_frames (const gchar * source, const gchar * memory)
{
  SoupSession *session;
  GstElementFactory *factory = gst_element_factory_find (source);
  GError *error = NULL;
  GstElement *pipeline;
  gchar *url, *id, *desc;
  WsClient client;
  JsonNode *node;
  guint i, quiet;

  if (factory == NULL) {
    g_test_skip_printf ("no %s", source);
    return;
  }
  gst_object_unref (factory);
  g_test_log_set_fatal_handler (not_gl_warning, NULL);
  quiet = g_log_set_handler ("GStreamer-GL", G_LOG_LEVEL_WARNING |
      G_LOG_FLAG_FATAL, quiet_log, NULL);
  /* Some sources take a new pattern only when they start: the frozen one
   * switches from a moving source to a still one. */
  desc = g_strdup_printf ("%s is-live=true pattern=black ! "
      "video/x-raw(%s),format=RGBA,width=160,height=90,framerate=30/1 ! "
      "fakesink name=gpu-screen1 sync=true input-selector name=gpu-sel ! "
      "fakesink name=gpu-screen2 sync=true %s is-live=true pattern=snow ! "
      "video/x-raw(%s),format=RGBA,width=160,height=90,framerate=30/1 ! "
      "gpu-sel.sink_0 %s is-live=true pattern=white ! video/x-raw(%s),"
      "format=RGBA,width=160,height=90,framerate=30/1 ! gpu-sel.sink_1",
      source, memory, source, memory, source, memory);
  pipeline = gst_parse_launch (desc, &error);
  g_free (desc);
  g_assert_no_error (error);
  if (gst_element_set_state (pipeline, GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE || gst_element_get_state (pipeline, NULL,
          NULL, 5 * GST_SECOND) != GST_STATE_CHANGE_SUCCESS) {
    stop_pipeline (pipeline);
    g_test_log_set_fatal_handler (NULL, NULL);
    g_log_remove_handler ("GStreamer-GL", quiet);
    g_test_skip_printf ("%s does not play here (no GPU device)", source);
    return;
  }

  session = soup_session_new ();
  url = server_url ("ws");
  ws_connect (&client, session, url, NULL);
  ws_send (&client, "{\"type\":\"watch-pad\",\"pad\":%" G_GINT64_FORMAT
      "}", pad_id ("gpu-screen1", "sink"));
  g_assert_cmpuint (count_messages (&client, "video", 3000), >=, 1);
  ws_disconnect (&client);

  /* Frozen needs a moving picture before (5 s). */
  g_usleep (5 * G_USEC_PER_SEC);
  {
    GstElement *sel = gst_bin_get_by_name (GST_BIN (pipeline), "gpu-sel");
    GstPad *still = gst_element_get_static_pad (sel, "sink_1");

    g_object_set (sel, "active-pad", still, NULL);
    gst_object_unref (still);
    gst_object_unref (sel);
  }
  for (i = 0; i < 2; i++) {
    id = element_finding (i ? "frozen" : "black", i ? "gpu-screen2" :
        "gpu-screen1");
    expect_finding (id, 15, &node);
    json_node_unref (node);
    g_free (id);
  }
  stop_pipeline (pipeline);
  g_test_log_set_fatal_handler (NULL, NULL);
  g_log_remove_handler ("GStreamer-GL", quiet);
  g_object_unref (session);
  g_free (url);
}

static void
test_check_gl_frames (void)
{
#ifdef G_OS_WIN32
  /* GL without a display fails inside GStreamer there (a GError set
   * twice); Windows sinks use D3D11/12, tested below. */
  g_test_skip ("GL on Windows");
#else
  check_gpu_frames ("gltestsrc", "memory:GLMemory");
#endif
}

static void
test_check_d3d11_frames (void)
{
  check_gpu_frames ("d3d11testsrc", "memory:D3D11Memory");
}

static void
test_check_d3d12_frames (void)
{
  check_gpu_frames ("d3d12testsrc", "memory:D3D12Memory");
}

/* Three pictures and three sounds at once: one goes black, one freezes, one
 * stalls; one sound goes silent, one stalls. Each problem is at its own
 * sink (or the element that holds the data back), none at the others.
 * main shortens the times (frozen 3 s, black 2 s, silence 3 s). */
static void
test_check_many_streams (void)
{
  GString *desc = g_string_new (NULL);
  GstElement *pipeline, *e;
  const gchar *found[][2] = {
    {"black", "ms-screen1"}, {"frozen", "ms-screen2"}, {"stalled", "ms-g3"},
    {"silence", "ms-speaker2"}, {"stalled", "ms-h3"}
  };
  const gchar *kinds[] = { "frozen", "black", "silence", "stalled" };
  const gchar *quiet[] = { "ms-screen3", "ms-speaker1", "ms-speaker3",
    "ms-g1", "ms-g2", "ms-h1", "ms-h2"
  };
  gchar *findings;
  JsonNode *node;
  guint i, k;

  for (i = 1; i <= 3; i++)
    g_string_append_printf (desc, "videotestsrc name=ms-v%u is-live=true "
        "pattern=ball ! video/x-raw,format=%s,width=160,height=90,"
        "framerate=30/1 ! identity name=ms-g%u ! fakesink name=ms-screen%u "
        "sync=true audiotestsrc name=ms-a%u is-live=true freq=%u "
        "volume=0.3 ! audio/x-raw,format=%s,rate=48000,channels=2 ! "
        "identity name=ms-h%u ! fakesink name=ms-speaker%u sync=true ", i,
        i == 2 ? "BGRx" : "I420", i, i, i, 220 * i,
        i == 2 ? "F32LE" : "S16LE", i, i);
  pipeline = run_pipeline (desc->str);
  g_string_free (desc, TRUE);

  g_usleep (G_USEC_PER_SEC);
  e = gst_bin_get_by_name (GST_BIN (pipeline), "ms-v1");
  g_object_set (e, "pattern", 2, NULL);
  gst_object_unref (e);
  e = gst_bin_get_by_name (GST_BIN (pipeline), "ms-a2");
  g_object_set (e, "volume", 0.0, NULL);
  gst_object_unref (e);
  for (i = 0; i < 2; i++) {
    e = gst_bin_get_by_name (GST_BIN (pipeline), i ? "ms-h3" : "ms-g3");
    g_object_set (e, "drop-probability", 1.0f, NULL);
    gst_object_unref (e);
  }
  /* Frozen needs a moving picture before (5 s). */
  g_usleep (5 * G_USEC_PER_SEC);
  e = gst_bin_get_by_name (GST_BIN (pipeline), "ms-v2");
  g_object_set (e, "pattern", 0, NULL);
  gst_object_unref (e);

  for (i = 0; i < G_N_ELEMENTS (found); i++) {
    gchar *id = element_finding (found[i][0], found[i][1]);

    expect_finding (id, 15, &node);
    json_node_unref (node);
    g_free (id);
  }
  get_status ("api/findings", "GET", NULL, &findings, NULL);
  for (i = 0; i < G_N_ELEMENTS (quiet); i++)
    for (k = 0; k < G_N_ELEMENTS (kinds); k++) {
      gchar *id = element_finding (kinds[k], quiet[i]);

      if (strstr (findings, id))
        g_error ("%s found, not expected: %s", id, findings);
      g_free (id);
    }
  for (k = 0; k < G_N_ELEMENTS (kinds); k++) {
    gchar *id = element_finding (kinds[k], "ms-screen2");

    if (k != 0 && strstr (findings, id))
      g_error ("%s found, not expected", id);
    g_free (id);
  }
  g_free (findings);
  stop_pipeline (pipeline);
}

static void
run_fast (GstElement * identity, GstBuffer * buffer, gpointer data)
{
  GST_BUFFER_PTS (buffer) = (GstClockTime) (GST_BUFFER_PTS (buffer) * 1.01);
}

/* Four sounds, each wrong in one way: one channel silent, clipping,
 * dropouts, timestamps 1 % fast. Each is reported at its own sink. */
static void
test_check_sound (void)
{
  const gchar *tone = "audiotestsrc is-live=true volume=0.3 ! "
      "audio/x-raw,format=S16LE,rate=48000,channels=2 ! ";
  gchar *desc = g_strdup_printf ("%saudiopanorama method=simple "
      "panorama=-1 ! fakesink name=snd-channel sync=true "
      "%saudioamplify amplification=5 ! fakesink name=snd-clip sync=true "
      "%sidentity drop-probability=0.05 ! fakesink name=snd-drop sync=true "
      "%sidentity name=snd-fast signal-handoffs=true ! "
      "fakesink name=snd-drift sync=true", tone, tone, tone, tone);
  GstElement *pipeline = gst_parse_launch (desc, NULL);
  GstElement *fast = gst_bin_get_by_name (GST_BIN (pipeline), "snd-fast");
  const gchar *found[][3] = {
    {"channel-silent", "snd-channel", "The right channel is silent"},
    {"clipping", "snd-clip", "cut off at full scale"},
    {"dropouts", "snd-drop", "Audio dropouts at"},
    {"drift", "snd-drift", "1.0 % faster than its samples"},
  };
  JsonNode *node;
  guint i;

  g_signal_connect (fast, "handoff", G_CALLBACK (run_fast), NULL);
  gst_object_unref (fast);
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  for (i = 0; i < G_N_ELEMENTS (found); i++) {
    gchar *id = element_finding (found[i][0], found[i][1]);
    JsonObject *f = expect_finding (id, 25, &node);

    if (!strstr (json_object_get_string_member (f, "text"), found[i][2]))
      g_error ("%s: %s", id, json_object_get_string_member (f, "text"));
    json_node_unref (node);
    g_free (id);
  }
  stop_pipeline (pipeline);
  g_free (desc);
}

/* 5.1 with LFE and RR empty: RR is reported (its pair RL has sound), the
 * LFE is not (a single channel, often quiet on purpose); the problem names
 * the channel and lists it in "channels". */
static void
test_check_surround (void)
{
  GstElement *pipeline;
  JsonNode *node;
  JsonObject *f;
  JsonArray *channels;
  gchar *id;

  if (!has_elements ("audiomixmatrix", NULL)) {
    g_test_skip ("no audiomixmatrix");
    return;
  }
  pipeline = run_pipeline ("audiotestsrc is-live=true volume=0.3 ! "
      "audio/x-raw,format=S16LE,rate=48000,channels=2 ! audiomixmatrix "
      "in-channels=2 out-channels=6 channel-mask=0x3f matrix=\"<<(double)1,"
      "(double)0>,<(double)0,(double)1>,<(double)0.5,(double)0.5>,"
      "<(double)0,(double)0>,<(double)1,(double)0>,<(double)0,(double)0>>"
      "\" ! fakesink name=snd-surround sync=true");
  id = element_finding ("channel-silent", "snd-surround");
  f = expect_finding (id, 25, &node);
  g_assert_nonnull (strstr (json_object_get_string_member (f, "text"),
          "Channel RR is silent at "));
  channels = json_object_get_array_member (f, "channels");
  g_assert_cmpuint (json_array_get_length (channels), ==, 1);
  g_assert_cmpint (json_array_get_int_element (channels, 0), ==, 5);
  json_node_unref (node);
  g_free (id);
  stop_pipeline (pipeline);
}

/* Audio for appsrcs, 48 kHz S16 in 10 ms buffers, until stopped: per
 * channel a 440 Hz tone, silence, a full-scale square (clipping), or a
 * tone with pauses (1 s on, 0.5 s off, as in speech). */
typedef struct
{
  GstElement *src;
  guint channels;
  gboolean silent[256], clip[256], pausing[256];
} Feed;

typedef struct
{
  Feed *feeds;
  guint n;
  gint stop;
} Feeder;

/* An appsrc named name, with caps for these positions (NULL: none). */
static void
feed_setup (Feed * f, GstElement * pipeline, const gchar * name,
    guint channels, const GstAudioChannelPosition * positions)
{
  GstAudioInfo info;
  GstCaps *caps;

  f->src = gst_bin_get_by_name (GST_BIN (pipeline), name);
  f->channels = channels;
  gst_audio_info_set_format (&info, GST_AUDIO_FORMAT_S16, 48000, channels,
      positions);
  caps = gst_audio_info_to_caps (&info);
  g_object_set (f->src, "caps", caps, NULL);
  gst_caps_unref (caps);
}

static gpointer
feed_run (gpointer data)
{
  Feeder *feeder = data;
  const guint block = 480;
  guint64 sample = 0;

  while (!g_atomic_int_get (&feeder->stop)) {
    guint k;

    for (k = 0; k < feeder->n; k++) {
      Feed *f = &feeder->feeds[k];
      GstBuffer *b = gst_buffer_new_allocate (NULL, block * f->channels * 2,
          NULL);
      GstFlowReturn ret = GST_FLOW_OK;
      GstMapInfo m;
      guint i, c;

      gst_buffer_map (b, &m, GST_MAP_WRITE);
      for (i = 0; i < block; i++) {
        gdouble sine = sin (2 * G_PI * 440.0 * (sample + i) / 48000);

        for (c = 0; c < f->channels; c++)
          ((gint16 *) m.data)[i * f->channels + c] = f->silent[c] ||
              (f->pausing[c] && (sample + i) % 72000 >= 48000) ? 0 :
              f->clip[c] ? (sine > 0 ? G_MAXINT16 : G_MININT16) :
              (gint16) (9000 * sine);
      }
      gst_buffer_unmap (b, &m);
      GST_BUFFER_DURATION (b) = 10 * GST_MSECOND;
      /* The signal (no libgstapp needed) does not take the buffer. */
      g_signal_emit_by_name (f->src, "push-buffer", b, &ret);
      gst_buffer_unref (b);
    }
    sample += block;
    g_usleep (10000);
  }
  return NULL;
}

static void
feeder_stop (Feeder * feeder, GThread * thread)
{
  guint k;

  g_atomic_int_set (&feeder->stop, 1);
  g_thread_join (thread);
  for (k = 0; k < feeder->n; k++)
    gst_object_unref (feeder->feeds[k].src);
}

/* A sink's problem of this kind: its text has text, and channels (from 0,
 * -1 ends). */
static void
expect_channels (const gchar * kind, const gchar * sink, const gchar * text,
    const gint * channels)
{
  gchar *id = element_finding (kind, sink);
  JsonNode *node;
  JsonObject *f = expect_finding (id, 25, &node);
  JsonArray *list = json_object_get_array_member (f, "channels");
  guint n = 0;

  if (!strstr (json_object_get_string_member (f, "text"), text))
    g_error ("%s: %s", id, json_object_get_string_member (f, "text"));
  while (channels[n] >= 0) {
    g_assert_cmpint (json_array_get_int_element (list, n), ==, channels[n]);
    n++;
  }
  g_assert_cmpuint (json_array_get_length (list), ==, n);
  json_node_unref (node);
  g_free (id);
}

/* Each layout's problems, from real streams: 7.1 with SR silent; eight
 * channels without positions, 2 and 7 silent (one problem names both, 1
 * pausing);
 * 5.1 with FR and C clipping (the problem names them); 3.1 with FR, C and
 * LFE silent (only FR: C and LFE are alone); 22.2 with BFL silent; and
 * silences that are not problems: the LFE of 2.1, channel 5 of 5 and the
 * RC of 6.1, alone. */
static void
test_check_layouts (void)
{
#define P(x) GST_AUDIO_CHANNEL_POSITION_##x
  const GstAudioChannelPosition p71[] = { P (FRONT_LEFT), P (FRONT_RIGHT),
    P (FRONT_CENTER), P (LFE1), P (REAR_LEFT), P (REAR_RIGHT), P (SIDE_LEFT),
    P (SIDE_RIGHT)
  };
  const GstAudioChannelPosition p51[] = { P (FRONT_LEFT), P (FRONT_RIGHT),
    P (FRONT_CENTER), P (LFE1), P (REAR_LEFT), P (REAR_RIGHT)
  };
  const GstAudioChannelPosition p21[] = { P (FRONT_LEFT), P (FRONT_RIGHT),
    P (LFE1)
  };
  const GstAudioChannelPosition p31[] = { P (FRONT_LEFT), P (FRONT_RIGHT),
    P (FRONT_CENTER), P (LFE1)
  };
  const GstAudioChannelPosition p61[] = { P (FRONT_LEFT), P (FRONT_RIGHT),
    P (FRONT_CENTER), P (LFE1), P (REAR_CENTER), P (SIDE_LEFT),
    P (SIDE_RIGHT)
  };
  const GstAudioChannelPosition p222[] = { P (FRONT_LEFT), P (FRONT_RIGHT),
    P (FRONT_CENTER), P (LFE1), P (REAR_LEFT), P (REAR_RIGHT),
    P (FRONT_LEFT_OF_CENTER), P (FRONT_RIGHT_OF_CENTER), P (REAR_CENTER),
    P (LFE2), P (SIDE_LEFT), P (SIDE_RIGHT), P (TOP_FRONT_LEFT),
    P (TOP_FRONT_RIGHT), P (TOP_FRONT_CENTER), P (TOP_CENTER),
    P (TOP_REAR_LEFT), P (TOP_REAR_RIGHT), P (TOP_SIDE_LEFT),
    P (TOP_SIDE_RIGHT), P (TOP_REAR_CENTER), P (BOTTOM_FRONT_CENTER),
    P (BOTTOM_FRONT_LEFT), P (BOTTOM_FRONT_RIGHT)
  };
#undef P
  const gchar *names[] = { "lay-71", "lay-8", "lay-51", "lay-31", "lay-222",
    "lay-21", "lay-5", "lay-61"
  };
  GString *desc = g_string_new (NULL);
  Feed feeds[8] = { 0 };
  Feeder feeder = { feeds, 8, 0 };
  GstElement *pipeline;
  GThread *thread;
  gchar *findings;
  guint k;

  for (k = 0; k < G_N_ELEMENTS (names); k++)
    g_string_append_printf (desc, "appsrc name=%s-src is-live=true "
        "format=time do-timestamp=true ! queue ! fakesink name=%s "
        "sync=true ", names[k], names[k]);
  pipeline = gst_parse_launch (desc->str, NULL);
  g_string_free (desc, TRUE);
  feed_setup (&feeds[0], pipeline, "lay-71-src", 8, p71);
  feeds[0].silent[7] = TRUE;
  feed_setup (&feeds[1], pipeline, "lay-8-src", 8, NULL);
  feeds[1].silent[1] = feeds[1].silent[6] = TRUE;
  /* Its pair pausing: still has sound. */
  feeds[1].pausing[0] = TRUE;
  feed_setup (&feeds[2], pipeline, "lay-51-src", 6, p51);
  feeds[2].clip[1] = feeds[2].clip[2] = TRUE;
  feed_setup (&feeds[3], pipeline, "lay-31-src", 4, p31);
  feeds[3].silent[1] = feeds[3].silent[2] = feeds[3].silent[3] = TRUE;
  feed_setup (&feeds[4], pipeline, "lay-222-src", 24, p222);
  feeds[4].silent[22] = TRUE;
  feed_setup (&feeds[5], pipeline, "lay-21-src", 3, p21);
  feeds[5].silent[2] = TRUE;
  feed_setup (&feeds[6], pipeline, "lay-5-src", 5, NULL);
  feeds[6].silent[4] = TRUE;
  feed_setup (&feeds[7], pipeline, "lay-61-src", 7, p61);
  feeds[7].silent[4] = TRUE;
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  thread = g_thread_new ("feed-layouts", feed_run, &feeder);

  expect_channels ("channel-silent", "lay-71", "Channel SR is silent at ",
      (const gint[]) { 7, -1 });
  expect_channels ("channel-silent", "lay-8", "Channels 2, 7 are silent at ",
      (const gint[]) { 1, 6, -1 });
  expect_channels ("clipping", "lay-51", " on FR, C: the sound is cut off",
      (const gint[]) { 1, 2, -1 });
  expect_channels ("channel-silent", "lay-31", "Channel FR is silent at ",
      (const gint[]) { 1, -1 });
  expect_channels ("channel-silent", "lay-222", "Channel BFL is silent at ",
      (const gint[]) { 22, -1 });
  /* Alone and silent: not a problem. */
  get_status ("api/findings", "GET", NULL, &findings, NULL);
  for (k = 5; k < 8; k++) {
    gchar *id = element_finding ("channel-silent", names[k]);

    g_assert_null (strstr (findings, id));
    g_free (id);
  }
  g_free (findings);
  feeder_stop (&feeder, thread);
  stop_pipeline (pipeline);
}

/* The most channels, 256: channel 100 silent while 99 has sound is
 * reported, as channel 100 only. */
static void
test_check_many_channels (void)
{
  GstElement *pipeline = gst_parse_launch ("appsrc name=many-src "
      "is-live=true format=time do-timestamp=true ! queue ! "
      "fakesink name=snd-many sync=true", NULL);
  Feed feed = { 0 };
  Feeder feeder = { &feed, 1, 0 };
  GThread *thread;

  feed_setup (&feed, pipeline, "many-src", 256, NULL);
  feed.silent[99] = TRUE;
  gst_element_set_state (pipeline, GST_STATE_PLAYING);
  thread = g_thread_new ("feed-many", feed_run, &feeder);
  expect_channels ("channel-silent", "snd-many", "Channel 100 is silent at ",
      (const gint[]) { 99, -1 });
  feeder_stop (&feeder, thread);
  stop_pipeline (pipeline);
}

/* A sink a few ms late is not behind; 35 ms late it is, and after
 * GStreamer's "no room for the processing deadline" warning the hint says
 * to add a queue. Buffers made late by a negative ts-offset past the
 * pipeline's latency (asked once it plays). */
static void
test_check_behind_threshold (void)
{
  GstElement *pipeline = run_pipeline ("videotestsrc is-live=true ! "
      "video/x-raw,width=64,height=36,framerate=30/1 ! tee name=bt-tee "
      "bt-tee. ! queue ! fakesink name=bt-5ms sync=true "
      "bt-tee. ! queue ! fakesink name=bt-25ms sync=true");
  GstElement *late = gst_bin_get_by_name (GST_BIN (pipeline), "bt-25ms");
  GstElement *little = gst_bin_get_by_name (GST_BIN (pipeline), "bt-5ms");
  GstQuery *query = gst_query_new_latency ();
  GstClockTime latency = 0;
  GError *error = g_error_new_literal (GST_CORE_ERROR, GST_CORE_ERROR_CLOCK,
      "Pipeline construction is invalid, please add queues.");
  gchar *id = element_finding ("behind", "bt-25ms");
  gchar *quiet = element_finding ("behind", "bt-5ms");
  gchar *findings;
  JsonNode *node;
  JsonObject *f;

  g_assert_cmpint (gst_element_get_state (pipeline, NULL, NULL,
          5 * GST_SECOND), ==, GST_STATE_CHANGE_SUCCESS);
  g_assert_true (gst_element_query (pipeline, query));
  gst_query_parse_latency (query, NULL, &latency, NULL);
  gst_query_unref (query);
  g_object_set (little, "ts-offset", -(gint64) (latency + 5 * GST_MSECOND),
      NULL);
  g_object_set (late, "ts-offset", -(gint64) (latency + 35 * GST_MSECOND),
      NULL);
  gst_element_post_message (late, gst_message_new_warning (GST_OBJECT (late),
          error, "Not enough buffering available for the processing deadline "
          "of 0:00:00.020000000, add enough queues to buffer "
          "0:00:00.020000000 additional data."));
  g_error_free (error);
  f = expect_finding (id, 20, &node);
  g_assert_nonnull (strstr (json_object_get_string_member (f, "hint"),
          "Add a queue before it"));
  json_node_unref (node);
  /* The one meant 5 ms late: quiet when it is under the threshold here (a
   * busy machine adds its own delay; then there is nothing to check). */
  {
    JsonObject *m = NULL;
    JsonNode *levels = read_margin ("/bt-5ms", &m, 1);

    get_status ("api/findings", "GET", NULL, &findings, NULL);
    if (m != NULL && -json_object_get_int_member (m, "avg") <
        15 * GST_MSECOND)
      g_assert_null (strstr (findings, quiet));
    else
      g_test_message ("bt-5ms is late by more on this machine: not checked");
    g_free (findings);
    json_node_unref (levels);
  }
  gst_object_unref (late);
  gst_object_unref (little);
  stop_pipeline (pipeline);
  g_free (id);
  g_free (quiet);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  /* Read when the tracer starts its server, in gst_init. */
  g_setenv ("PM_MEASURE_ALL_LIMIT", "120", TRUE);
  g_setenv ("PM_LEFTOVER_GRACE_MS", "2000", TRUE);
  /* Shorter times for the picture and sound problems. */
  {
    const gchar *tracers = g_getenv ("GST_TRACERS");
    gchar **parts = g_strsplit (tracers ? tracers : "", "pipeline-monitor(",
        2);

    if (parts[0] && parts[1]) {
      gchar *more = g_strdup_printf ("%spipeline-monitor(frozen-after=3s,"
          "black-after=2s,silence-after=3s,%s", parts[0], parts[1]);

      g_setenv ("GST_TRACERS", more, TRUE);
      g_free (more);
    }
    g_strfreev (parts);
  }
  gst_init (&argc, &argv);

  g_test_add_func ("/server/url", test_url);
  g_test_add_func ("/server/http", test_http);
  g_test_add_func ("/server/ui-files", test_ui_files);
  g_test_add_func ("/server/ui-dir", test_ui_dir);
  g_test_add_func ("/server/remote-token", test_remote_token);
  g_test_add_func ("/server/remote-random-token", test_remote_random_token);
  g_test_add_func ("/server/public-address", test_public_address);
  g_test_add_func ("/server/flight", test_flight);
  g_test_add_func ("/server/transport-messages", test_transport_messages);
  g_test_add_func ("/server/pad-log", test_pad_log);
  g_test_add_func ("/server/pad-log-kinds", test_pad_log_kinds);
  g_test_add_func ("/server/pad-events", test_pad_events);
  g_test_add_func ("/server/pad-events-secret", test_pad_events_secret);
  g_test_add_func ("/server/recording-pad-events", test_recording_pad_events);
  g_test_add_func ("/server/recording-media", test_recording_media);
  g_test_add_func ("/server/remote-links", test_remote_links);
  g_test_add_func ("/server/remote-no-token", test_remote_no_token);
  g_test_add_func ("/server/secrets-hidden", test_secrets_hidden);
  g_test_add_func ("/server/host-check", test_host_check);
  g_test_add_func ("/server/websocket", test_websocket);
  g_test_add_func ("/server/websocket-log", test_websocket_log);
  g_test_add_func ("/server/monitor", test_monitor);
  g_test_add_func ("/server/monitor-values", test_monitor_values);
  g_test_add_func ("/recorder/secrets", test_recorder_secrets);
  g_test_add_func ("/recorder/files", test_recorder_files);
  g_test_add_func ("/recorder/limits", test_recorder_limits);
  g_test_add_func ("/recorder/no-folder", test_recorder_no_folder);
  g_test_add_func ("/recorder/broken-files", test_recorder_broken_files);
  g_test_add_func ("/recorder/many-files", test_recorder_many_files);
#ifdef G_OS_UNIX
  g_test_add_func ("/recorder/private", test_recorder_private);
  g_test_add_func ("/recorder/read-only", test_recorder_read_only);
  g_test_add_func ("/recorder/disk-full", test_recorder_disk_full);
#endif
  g_test_add_func ("/server/hello", test_hello);
  g_test_add_func ("/server/recordings", test_recordings);
  g_test_add_func ("/server/recording-graph-first",
      test_recording_graph_first);
  g_test_add_func ("/server/recording-stop-levels",
      test_recording_stop_levels);
  g_test_add_func ("/server/levels-lone-queue", test_levels_lone_queue);
  g_test_add_func ("/server/protocol", test_protocol);
  g_test_add_func ("/server/monitor-bad-commands", test_monitor_bad_commands);
  g_test_add_func ("/server/invalid-utf8", test_invalid_utf8);
  g_test_add_func ("/server/monitor-pad-gone", test_monitor_pad_gone);
  g_test_add_func ("/server/levels", test_levels);
  g_test_add_func ("/server/sinks", test_sinks);
  g_test_add_func ("/server/qos", test_qos);
  g_test_add_func ("/server/sinks-pad-offset", test_sinks_pad_offset);
  g_test_add_func ("/server/sinks-same-time", test_sinks_same_time);
  g_test_add_func ("/server/sinks-lists", test_sinks_lists);
  g_test_add_func ("/server/rtp-lost", test_rtp_lost);
  g_test_add_func ("/server/srt", test_srt);
  g_test_add_func ("/server/app-levels", test_app_levels);
  g_test_add_func ("/server/findings-apps", test_findings_apps);
  g_test_add_func ("/server/app-link", test_app_link);
  g_test_add_func ("/server/watched-uint64", test_watched_uint64);
  g_test_add_func ("/server/app-link-shared", test_app_link_shared);
  g_test_add_func ("/server/levels-multiqueue", test_levels_multiqueue);
  g_test_add_func ("/server/levels-buffering-clock",
      test_levels_buffering_clock);
  g_test_add_func ("/server/levels-websocket", test_levels_websocket);
  g_test_add_func ("/server/properties", test_properties);
  g_test_add_func ("/server/properties-not-answering",
      test_properties_not_answering);
  g_test_add_func ("/server/watch-property", test_watch_property);
  g_test_add_func ("/server/audio-levels", test_audio_levels);
  g_test_add_func ("/server/counts-burst", test_counts_burst);
  g_test_add_func ("/server/video-pictures", test_video_pictures);
  g_test_add_func ("/server/metadata-messages", test_metadata_messages);
  g_test_add_func ("/server/webrtc-entry", test_webrtc_entry);
  g_test_add_func ("/server/webrtc-problems", test_webrtc_problems);
  g_test_add_func ("/server/metadata-without-caps",
      test_metadata_without_caps);
  g_test_add_func ("/server/pages-latency", test_pages_latency);
  g_test_add_func ("/server/pages-all-stopped", test_pages_all_stopped);
  g_test_add_func ("/server/pages-properties", test_pages_properties);
  g_test_add_func ("/server/pages-pads", test_pages_pads);
  g_test_add_func ("/server/latency-element", test_latency_element);
  g_test_add_func ("/server/latency-all-limit", test_latency_all_limit);
  g_test_add_func ("/server/findings-flow", test_findings_flow);
  g_test_add_func ("/server/findings-stuck", test_findings_stuck);
  g_test_add_func ("/server/dot", test_dot);
  g_test_add_func ("/server/threads", test_threads);
  g_test_add_func ("/server/funnel-threads", test_funnel_threads);
  g_test_add_func ("/server/performance", test_performance);
  g_test_add_func ("/server/busy-thread", test_busy_thread);
  g_test_add_func ("/server/leftovers", test_leftovers);
  g_test_add_func ("/server/check-not-negotiated",
      test_check_not_negotiated);
  g_test_add_func ("/server/check-failed-link", test_check_failed_link);
  g_test_add_func ("/server/check-blocked", test_check_blocked);
  g_test_add_func ("/server/not-blocked-while-giving",
      test_not_blocked_while_giving);
  g_test_add_func ("/server/check-quiet", test_check_quiet);
  g_test_add_func ("/server/check-preroll", test_check_preroll);
  g_test_add_func ("/server/check-link-after-error",
      test_check_link_after_error);
  g_test_add_func ("/server/check-pull-end", test_check_pull_end);
  g_test_add_func ("/server/check-link-was-linked",
      test_check_link_was_linked);
  g_test_add_func ("/server/check-missing-plugin",
      test_check_missing_plugin);
  g_test_add_func ("/server/check-leaky", test_check_leaky);
  g_test_add_func ("/server/check-full-queue", test_check_full_queue);
  g_test_add_func ("/server/check-late-sink", test_check_late_sink);
  g_test_add_func ("/server/check-silent-source", test_check_silent_source);
  g_test_add_func ("/server/check-stalled", test_check_stalled);
  g_test_add_func ("/server/check-stalled-sink", test_check_stalled_sink);
  g_test_add_func ("/server/check-many-streams", test_check_many_streams);
  g_test_add_func ("/server/check-gl-frames", test_check_gl_frames);
  g_test_add_func ("/server/check-d3d11-frames", test_check_d3d11_frames);
  g_test_add_func ("/server/check-d3d12-frames", test_check_d3d12_frames);
  g_test_add_func ("/server/check-sound", test_check_sound);
  g_test_add_func ("/server/check-surround", test_check_surround);
  g_test_add_func ("/server/check-many-channels", test_check_many_channels);
  g_test_add_func ("/server/check-layouts", test_check_layouts);
  g_test_add_func ("/server/check-behind-threshold",
      test_check_behind_threshold);
  g_test_add_func ("/server/sources-not-silent", test_sources_not_silent);
  g_test_add_func ("/server/origin-check", test_origin_check);
  g_test_add_func ("/server/port-fallback", test_port_fallback);
  g_test_add_func ("/server/no-free-port", test_no_free_port);
  g_test_add_func ("/server/shutdown-with-client", test_shutdown_with_client);

  return g_test_run ();
}
