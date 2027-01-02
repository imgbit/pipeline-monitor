/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* pipeline-monitor status: what the page shows, as text, for people and
 * for AI assistants that run commands. From running programs (the
 * tracer's HTTP API) or from a recording. */

#include "pmstatus.h"
#include "pmjson.h"
#include "pmfindings.h"

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef G_OS_UNIX
#include <unistd.h>
#endif
#ifdef G_OS_WIN32
#include <windows.h>
#endif

#define FIRST_PORT 8765
#define PORTS 10
/* One program's state: the latest message of each type. */
typedef struct
{
  gchar *source;
  JsonNode *hello, *graph, *levels, *findings, *perf;
  /* Recordings only: the last values of the pads watched while recording. */
  JsonNode *pads;
  /* The last graph with pipelines, and its time (recordings: from the
   * start, µs). */
  JsonNode *seen_graph;
  gint64 seen_at;
  /* Recordings only: the last properties of each element. */
  GHashTable *props;
  /* Log entries by id, as last seen; events and queries at watched pads
   * by "pad/id". */
  GHashTable *log, *events;
  gint64 started, at, length;
  gchar *end;
  gboolean recording;
  /* Followed over the WebSocket: from and to in the program's time (µs),
   * how long it was asked for (0: --pad until stopped, shown each second),
   * the pad watched. */
  gboolean followed;
  gint64 from, to, window_ms, pad;
  SoupWebsocketConnection *conn;
  /* Problem id -> its last version; queue element id -> Highest; sink
   * element id -> its worst margin (gint64 ns); QoS element id -> its
   * dropped total when first seen; SRT and RTP element id -> its
   * "transport" entry when first seen. */
  GHashTable *seen, *highest, *worst, *qos_from, *transport_from;
  /* The pad's "audio" entries, and its newest "video" entry without its
   * pixels. */
  GPtrArray *audio;
  JsonNode *video;
  /* Its newest "metadata" entry. */
  JsonNode *metadata;
  /* A recording's newest "audio", "video" and "metadata" messages. */
  JsonNode *rec_audio, *rec_video, *rec_metadata;
} Status;

typedef struct
{
  gdouble fill;
  const gchar *limit;
} Highest;

static void
status_free (Status * s)
{
  g_free (s->source);
  g_clear_pointer (&s->hello, json_node_unref);
  g_clear_pointer (&s->graph, json_node_unref);
  g_clear_pointer (&s->seen_graph, json_node_unref);
  g_clear_pointer (&s->levels, json_node_unref);
  g_clear_pointer (&s->findings, json_node_unref);
  g_clear_pointer (&s->perf, json_node_unref);
  g_clear_pointer (&s->pads, json_node_unref);
  g_clear_pointer (&s->props, g_hash_table_unref);
  g_hash_table_unref (s->log);
  g_hash_table_unref (s->events);
  g_free (s->end);
  g_clear_object (&s->conn);
  g_clear_pointer (&s->seen, g_hash_table_unref);
  g_clear_pointer (&s->highest, g_hash_table_unref);
  g_clear_pointer (&s->worst, g_hash_table_unref);
  g_clear_pointer (&s->qos_from, g_hash_table_unref);
  g_clear_pointer (&s->transport_from, g_hash_table_unref);
  g_clear_pointer (&s->audio, g_ptr_array_unref);
  g_clear_pointer (&s->video, json_node_unref);
  g_clear_pointer (&s->metadata, json_node_unref);
  g_clear_pointer (&s->rec_audio, json_node_unref);
  g_clear_pointer (&s->rec_video, json_node_unref);
  g_clear_pointer (&s->rec_metadata, json_node_unref);
  g_free (s);
}

static Status *
status_new (const gchar * source)
{
  Status *s = g_new0 (Status, 1);

  s->source = g_strdup (source);
  s->log = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      (GDestroyNotify) json_node_unref);
  s->props = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      (GDestroyNotify) json_node_unref);
  s->events = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      (GDestroyNotify) json_node_unref);
  return s;
}

/* JSON text of a node, with numbers too big for json-glib as they were. */
static gchar *
node_text (JsonNode * node, gboolean pretty)
{
  gchar *text = json_to_string (node, pretty);
  gchar *restored = pm_json_restore_big (text);

  g_free (text);
  return restored;
}

static JsonObject *
obj (JsonNode * node)
{
  return node && JSON_NODE_HOLDS_OBJECT (node) ? json_node_get_object (node)
      : NULL;
}

static const gchar *
str (JsonObject * o, const gchar * key)
{
  JsonNode *n = o ? json_object_get_member (o, key) : NULL;

  return n && JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) ==
      G_TYPE_STRING ? json_node_get_string (n) : NULL;
}

static gboolean
has_number (JsonObject * o, const gchar * key)
{
  JsonNode *n = o ? json_object_get_member (o, key) : NULL;

  return n && JSON_NODE_HOLDS_VALUE (n) && json_node_get_value_type (n) !=
      G_TYPE_STRING && json_node_get_value_type (n) != G_TYPE_BOOLEAN;
}

static gdouble
num (JsonObject * o, const gchar * key)
{
  return has_number (o, key) ? json_object_get_double_member (o, key) : 0;
}

static gint64
inum (JsonObject * o, const gchar * key)
{
  return has_number (o, key) ? json_object_get_int_member (o, key) : 0;
}

static JsonArray *
arr (JsonObject * o, const gchar * key)
{
  JsonNode *n = o ? json_object_get_member (o, key) : NULL;

  return n && JSON_NODE_HOLDS_ARRAY (n) ? json_node_get_array (n) : NULL;
}

static JsonObject *
child_obj (JsonObject * o, const gchar * key)
{
  return obj (o ? json_object_get_member (o, key) : NULL);
}

/* The entry for the watched pad in a message's list, or NULL. */
static JsonNode *
entry_for (JsonObject * m, const gchar * list, gint64 pad)
{
  JsonArray *a = arr (m, list);
  guint i;

  for (i = 0; a && i < json_array_get_length (a); i++)
    if (inum (json_array_get_object_element (a, i), "pad") == pad)
      return json_array_get_element (a, i);
  return NULL;
}

static gdouble queue_fill (JsonObject * q, const gchar ** limit);

/* --ignore: problems left out, as if the program had not found them. */
static PmIgnore *ignore;

static void
drop_ignored (JsonObject * m)
{
  JsonArray *list = arr (m, "findings");
  guint i;

  for (i = list ? json_array_get_length (list) : 0; ignore && i > 0; i--) {
    JsonObject *f = json_array_get_object_element (list, i - 1);

    if (f && str (f, "id") && pm_ignore_matches (ignore, str (f, "id"),
            str (f, "path")))
      json_array_remove_element (list, i - 1);
  }
}

/* Keeps one message: the latest of its type; log entries merged by id.
 * Followed (--for, --pad): also every problem seen, each queue's highest
 * fill, and the watched pad's audio and picture. */
static void
keep (Status * s, JsonNode * node)
{
  JsonObject *m = obj (node);
  const gchar *type = str (m, "type");
  JsonNode **slot = NULL;

  if (type == NULL)
    return;
  if (g_str_equal (type, "findings"))
    drop_ignored (m);
  if (s->followed) {
    if (s->from == 0)
      s->from = inum (m, "time");
    s->to = MAX (s->to, inum (m, "time"));
  }
  if (s->followed && g_str_equal (type, "findings")) {
    JsonArray *list = arr (m, "findings");
    guint i;

    for (i = 0; list && i < json_array_get_length (list); i++) {
      JsonNode *f = json_array_get_element (list, i);

      if (str (obj (f), "id"))
        g_hash_table_replace (s->seen, g_strdup (str (obj (f), "id")),
            json_node_ref (f));
    }
  } else if (s->followed && g_str_equal (type, "levels")) {
    JsonArray *queues = arr (m, "queues");
    guint i;

    for (i = 0; queues && i < json_array_get_length (queues); i++) {
      JsonObject *q = json_array_get_object_element (queues, i);
      gint64 id = inum (q, "element");
      Highest *h = g_hash_table_lookup (s->highest, &id);
      const gchar *limit;
      gdouble fill = queue_fill (q, &limit);

      if (h == NULL) {
        gint64 *key = g_new (gint64, 1);

        *key = id;
        h = g_new0 (Highest, 1);
        g_hash_table_insert (s->highest, key, h);
      }
      if (limit && fill >= h->fill) {
        h->fill = fill;
        h->limit = limit;
      }
    }
    queues = arr (m, "sinks");
    for (i = 0; queues && i < json_array_get_length (queues); i++) {
      JsonObject *sink = json_array_get_object_element (queues, i);
      JsonObject *margin = child_obj (sink, "margin");
      gint64 id = inum (sink, "element");
      gint64 *w = g_hash_table_lookup (s->worst, &id);

      if (margin == NULL)
        continue;
      if (w == NULL) {
        gint64 *key = g_new (gint64, 1);

        *key = id;
        w = g_new (gint64, 1);
        *w = inum (margin, "min");
        g_hash_table_insert (s->worst, key, w);
      }
      *w = MIN (*w, inum (margin, "min"));
    }
    queues = arr (m, "qos");
    for (i = 0; queues && i < json_array_get_length (queues); i++) {
      JsonObject *q = json_array_get_object_element (queues, i);
      gint64 id = inum (q, "element");

      if (!g_hash_table_contains (s->qos_from, &id)) {
        gint64 *key = g_new (gint64, 1), *from = g_new (gint64, 1);

        *key = id;
        *from = inum (q, "dropped");
        g_hash_table_insert (s->qos_from, key, from);
      }
    }
    queues = arr (m, "transport");
    for (i = 0; queues && i < json_array_get_length (queues); i++) {
      JsonNode *t = json_array_get_element (queues, i);
      gint64 id = inum (obj (t), "element");

      if (!g_hash_table_contains (s->transport_from, &id)) {
        gint64 *key = g_new (gint64, 1);

        *key = id;
        g_hash_table_insert (s->transport_from, key, json_node_copy (t));
      }
    }
  } else if (s->pad > 0 && g_str_equal (type, "audio")) {
    JsonNode *e = entry_for (m, "audio", s->pad);

    if (e)
      g_ptr_array_add (s->audio, json_node_copy (e));
    return;
  } else if (s->pad > 0 && g_str_equal (type, "video")) {
    JsonNode *e = entry_for (m, "video", s->pad);
    JsonObject *picture;

    if (e) {
      g_clear_pointer (&s->video, json_node_unref);
      s->video = json_node_copy (e);
      picture = child_obj (obj (s->video), "picture");
      if (picture)
        json_object_remove_member (picture, "rgb");
    }
    return;
  } else if (s->pad > 0 && g_str_equal (type, "metadata")) {
    JsonNode *e = entry_for (m, "metadata", s->pad);

    if (e) {
      g_clear_pointer (&s->metadata, json_node_unref);
      s->metadata = json_node_copy (e);
    }
    return;
  } else if (g_str_equal (type, "bye")) {
    g_free (s->end);
    s->end = g_strdup ("the program ended");
    return;
  }
  if (g_str_equal (type, "hello"))
    slot = &s->hello;
  else if (g_str_equal (type, "graph"))
    slot = &s->graph;
  else if (g_str_equal (type, "levels"))
    slot = &s->levels;
  else if (g_str_equal (type, "findings"))
    slot = &s->findings;
  else if (g_str_equal (type, "performance"))
    slot = &s->perf;
  else if (g_str_equal (type, "pads"))
    slot = &s->pads;
  else if (s->recording && g_str_equal (type, "audio"))
    slot = &s->rec_audio;
  else if (s->recording && g_str_equal (type, "video"))
    slot = &s->rec_video;
  else if (s->recording && g_str_equal (type, "metadata"))
    slot = &s->rec_metadata;
  if (slot != NULL) {
    g_clear_pointer (slot, json_node_unref);
    *slot = json_node_ref (node);
    if (slot == &s->graph && arr (m, "pipelines") &&
        json_array_get_length (arr (m, "pipelines"))) {
      g_clear_pointer (&s->seen_graph, json_node_unref);
      s->seen_graph = json_node_ref (node);
      s->seen_at = inum (m, "time") - s->started;
    }
  } else if (g_str_equal (type, "log")) {
    JsonArray *entries = arr (m, "entries");
    guint i;

    for (i = 0; entries && i < json_array_get_length (entries); i++) {
      JsonNode *e = json_array_get_element (entries, i);
      gint64 *id = g_new (gint64, 1);

      *id = inum (obj (e), "id");
      g_hash_table_replace (s->log, id, json_node_ref (e));
    }
  } else if (g_str_equal (type, "properties")) {
    JsonArray *elements = arr (m, "elements");
    guint i;

    for (i = 0; elements && i < json_array_get_length (elements); i++) {
      JsonNode *e = json_array_get_element (elements, i);
      gint64 *id = g_new (gint64, 1);

      *id = inum (obj (e), "element");
      g_hash_table_replace (s->props, id, json_node_ref (e));
    }
  } else if (g_str_equal (type, "pad-events")) {
    JsonArray *pads = arr (m, "pads");
    guint i, j;

    for (i = 0; pads && i < json_array_get_length (pads); i++) {
      JsonObject *p = obj (json_array_get_element (pads, i));
      JsonArray *entries = arr (p, "entries");

      for (j = 0; entries && j < json_array_get_length (entries); j++) {
        JsonNode *e = json_array_get_element (entries, j);

        g_hash_table_replace (s->events, g_strdup_printf ("%" G_GINT64_FORMAT
                "/%" G_GINT64_FORMAT, inum (p, "pad"), inum (obj (e), "id")),
            json_node_ref (e));
      }
    }
  } else if (g_str_equal (type, "end")) {
    g_free (s->end);
    s->end = g_strdup (str (m, "reason"));
  }
}

/* Running programs */

static SoupSession *
session_get (void)
{
  static SoupSession *session;

  if (session == NULL)
    session = soup_session_new_with_options ("timeout", 3, NULL);
  return session;
}

/* The token of a program on another machine (from --url ...?token=),
 * sent with every request; NULL for none. */
static gchar *token;
/* A program answered "forbidden": it wants a token (or another one). */
static gboolean refused;

static SoupMessage *
request (const gchar * url)
{
  SoupMessage *msg = soup_message_new ("GET", url);

  if (msg != NULL && token != NULL) {
    gchar *bearer = g_strconcat ("Bearer ", token, NULL);

    soup_message_headers_replace (soup_message_get_request_headers (msg),
        "Authorization", bearer);
    g_free (bearer);
  }
  return msg;
}

/* GET base + path as JSON, or NULL (404, refused, not JSON). */
static JsonNode *
fetch (const gchar * base, const gchar * path)
{
  gchar *url = g_strconcat (base, path, NULL);
  SoupMessage *msg = request (url);
  GBytes *body = NULL;
  JsonNode *node = NULL;

  g_free (url);
  if (msg == NULL)
    return NULL;
  body = soup_session_send_and_read (session_get (), msg, NULL, NULL);
  if (soup_message_get_status (msg) == SOUP_STATUS_FORBIDDEN)
    refused = TRUE;
  if (body != NULL && soup_message_get_status (msg) == SOUP_STATUS_OK) {
    gsize size;
    const gchar *data = g_bytes_get_data (body, &size);

    gchar *text = g_strndup (data, size);
    gchar *safe = pm_json_protect_big (text);

    node = json_from_string (safe, NULL);
    g_free (safe);
    g_free (text);
  }
  g_clear_pointer (&body, g_bytes_unref);
  g_object_unref (msg);
  return node;
}

/* A program's state from its tracer at base ("http://host:port/"); NULL
 * if nothing answers there, or it is a viewer (pipeline-monitor). */
static Status *
read_program (const gchar * base)
{
  JsonNode *hello = fetch (base, "api/hello");
  Status *s;
  JsonNode *n;
  const gchar *paths[] = { "api/graph", "api/levels", "api/findings",
    "api/log", "api/performance", NULL
  };
  guint i;

  if (hello == NULL || !obj (hello) ||
      json_object_get_boolean_member_with_default (obj (hello), "viewer",
          FALSE)) {
    g_clear_pointer (&hello, json_node_unref);
    return NULL;
  }
  s = status_new (base);
  keep (s, hello);
  json_node_unref (hello);
  for (i = 0; paths[i] != NULL; i++) {
    n = fetch (base, paths[i]);
    if (n != NULL) {
      keep (s, n);
      json_node_unref (n);
    }
  }
  return s;
}

/* Following programs over their WebSockets: every message kept, for
 * window_ms (0: until stopped, tick called each second), or until every
 * program has ended. */

typedef void (*Tick) (GPtrArray * programs, gpointer data);

typedef struct
{
  GMainLoop *loop;
  guint open, connecting, timer;
  GCancellable *cancel;
  Tick tick;
  GPtrArray *programs;
  gpointer data;
} Follow;

typedef struct
{
  Follow *f;
  Status *s;
} Connecting;

static void
follow_closed (Follow * f)
{
  if (f->open > 0 && --f->open == 0)
    g_main_loop_quit (f->loop);
}

static void
on_follow_message (SoupWebsocketConnection * conn, gint kind, GBytes * bytes,
    Status * s)
{
  gsize size;
  const gchar *data = g_bytes_get_data (bytes, &size);
  gchar *text = g_strndup (data, size);
  gchar *safe = pm_json_protect_big (text);
  JsonNode *root = json_from_string (safe, NULL);

  if (root)
    keep (s, root);
  g_clear_pointer (&root, json_node_unref);
  g_free (safe);
  g_free (text);
}

static void
on_follow_closed (SoupWebsocketConnection * conn, Follow * f)
{
  follow_closed (f);
}

static void
on_follow_connected (GObject * source, GAsyncResult * result, gpointer data)
{
  Connecting *c = data;
  Follow *f = c->f;
  Status *s = c->s;

  g_free (c);
  f->connecting--;
  s->conn = soup_session_websocket_connect_finish (SOUP_SESSION (source),
      result, NULL);
  if (s->conn == NULL) {
    g_free (s->end);
    s->end = g_strdup ("could not connect");
    follow_closed (f);
    return;
  }
  g_signal_connect (s->conn, "message", G_CALLBACK (on_follow_message), s);
  g_signal_connect (s->conn, "closed", G_CALLBACK (on_follow_closed), f);
  if (s->pad > 0) {
    gchar *command = g_strdup_printf ("{\"type\":\"watch-pad\",\"pad\":%"
        G_GINT64_FORMAT "}", s->pad);

    soup_websocket_connection_send_text (s->conn, command);
    g_free (command);
  }
}

static gboolean
follow_tick (gpointer data)
{
  Follow *f = data;

  f->tick (f->programs, f->data);
  return G_SOURCE_CONTINUE;
}

static gboolean
follow_done (gpointer data)
{
  Follow *f = data;

  f->timer = 0;
  g_main_loop_quit (f->loop);
  return G_SOURCE_REMOVE;
}

static void
follow (GPtrArray * programs, gint64 window_ms, Tick tick, gpointer data)
{
  Follow f = { g_main_loop_new (NULL, FALSE), 0, 0, 0, g_cancellable_new (),
    tick, programs, data
  };
  guint i;

  for (i = 0; i < programs->len; i++) {
    Status *s = g_ptr_array_index (programs, i);
    gchar *url = g_strconcat (g_str_has_prefix (s->source, "https") ? "wss" :
        "ws", strchr (s->source, ':'), "ws", NULL);
    SoupMessage *msg = request (url);
    Connecting *c;

    g_free (url);
    s->followed = TRUE;
    s->window_ms = window_ms;
    s->seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
        (GDestroyNotify) json_node_unref);
    s->highest = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
        g_free);
    s->worst = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
        g_free);
    s->qos_from = g_hash_table_new_full (g_int64_hash, g_int64_equal,
        g_free, g_free);
    s->transport_from = g_hash_table_new_full (g_int64_hash, g_int64_equal,
        g_free, (GDestroyNotify) json_node_unref);
    s->audio = g_ptr_array_new_with_free_func ((GDestroyNotify)
        json_node_unref);
    if (msg == NULL)
      continue;
    /* What it had before is replaced by what the connection sends. */
    g_hash_table_remove_all (s->log);
    c = g_new (Connecting, 1);
    c->f = &f;
    c->s = s;
    f.open++;
    f.connecting++;
    soup_session_websocket_connect_async (session_get (), msg, NULL, NULL,
        G_PRIORITY_DEFAULT, f.cancel, on_follow_connected, c);
    g_object_unref (msg);
  }
  if (f.open > 0) {
    f.timer = window_ms > 0 ? g_timeout_add (window_ms, follow_done, &f) :
        g_timeout_add (1000, follow_tick, &f);
    g_main_loop_run (f.loop);
    if (f.timer)
      g_source_remove (f.timer);
  }
  /* Connections still being made finish before f goes away. */
  g_cancellable_cancel (f.cancel);
  while (f.connecting > 0)
    g_main_context_iteration (NULL, TRUE);
  g_object_unref (f.cancel);
  for (i = 0; i < programs->len; i++) {
    Status *s = g_ptr_array_index (programs, i);

    if (s->conn) {
      g_signal_handlers_disconnect_by_data (s->conn, &f);
      g_signal_handlers_disconnect_by_data (s->conn, s);
      soup_websocket_connection_close (s->conn, SOUP_WEBSOCKET_CLOSE_NORMAL,
          NULL);
    }
  }
  g_main_loop_unref (f.loop);
}

/* Recordings */

/* "12.5", "1:02.5", "1:00:02.5" in seconds; -1 if not a time. */
static gdouble
parse_time (const gchar * text)
{
  gchar **parts = g_strsplit (text, ":", 3);
  guint n = g_strv_length (parts), i;
  gdouble total = 0;

  for (i = 0; i < n; i++) {
    gchar *end;
    gdouble v = g_ascii_strtod (parts[i], &end);

    if (*parts[i] == '\0' || *end != '\0' || v < 0 || (i < n - 1 &&
            v != (gdouble) (gint64) v)) {
      g_strfreev (parts);
      return -1;
    }
    total = total * 60 + v;
  }
  g_strfreev (parts);
  return n ? total : -1;
}

static Status *
read_recording (const gchar * file, gdouble at_s, GError ** error)
{
  GFile *f = g_file_new_for_commandline_arg (file);
  GFileInputStream *in = g_file_read (f, NULL, error);
  GDataInputStream *data;
  JsonParser *parser;
  Status *s;
  gchar *line;
  gboolean first = TRUE;

  g_object_unref (f);
  if (in == NULL)
    return NULL;
  data = g_data_input_stream_new (G_INPUT_STREAM (in));
  parser = json_parser_new ();
  s = status_new (file);
  s->recording = TRUE;
  while ((line = g_data_input_stream_read_line_utf8 (data, NULL, NULL,
              error)) != NULL) {
    JsonObject *m;
    gint64 time;

    gchar *safe = pm_json_protect_big (line);

    g_free (line);
    if (!json_parser_load_from_data (parser, safe, -1, NULL)) {
      g_free (safe);
      continue;
    }
    g_free (safe);
    m = obj (json_parser_get_root (parser));
    if (first) {
      first = FALSE;
      if (g_strcmp0 (str (m, "format"), "pipeline-monitor-recording") != 0) {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
            "not a pipeline-monitor recording");
        break;
      }
      s->started = inum (m, "started");
      if (json_object_has_member (m, "hello")) {
        JsonNode *hello = json_node_copy (json_object_get_member (m,
                "hello"));

        json_object_set_string_member (json_node_get_object (hello), "type",
            "hello");
        keep (s, hello);
        json_node_unref (hello);
      }
      continue;
    }
    time = inum (m, "time");
    if (time > s->started)
      s->length = time - s->started;
    if (at_s >= 0 && time > s->started + (gint64) (at_s * G_USEC_PER_SEC))
      continue;
    s->at = MAX (s->at, time - s->started);
    keep (s, json_parser_get_root (parser));
  }
  g_object_unref (parser);
  g_object_unref (data);
  g_object_unref (in);
  if (error && *error) {
    status_free (s);
    return NULL;
  }
  return s;
}

/* Text */

/* H:MM:SS.mmm from ns. */
static gchar *
clock_text (gint64 ns)
{
  gint64 ms = ns / 1000000;

  return g_strdup_printf ("%" G_GINT64_FORMAT ":%02d:%02d.%03d",
      ms / 3600000, (gint) (ms / 60000 % 60), (gint) (ms / 1000 % 60),
      (gint) (ms % 1000));
}

static gchar *
span_text (gdouble ns)
{
  if (ns >= 1e9)
    return g_strdup_printf ("%.3g s", ns / 1e9);
  if (ns >= 1e6)
    return g_strdup_printf ("%.3g ms", ns / 1e6);
  if (ns >= 1e3)
    return g_strdup_printf ("%.3g us", ns / 1e3);
  return g_strdup_printf ("%.0f ns", ns);
}

/* The local time of a µs wall-clock stamp: HH:MM:SS. */
static gchar *
wall_text (gint64 us)
{
  GDateTime *t = g_date_time_new_from_unix_local (us / G_USEC_PER_SEC);
  gchar *text = t ? g_date_time_format (t, "%H:%M:%S") : g_strdup ("?");

  if (t)
    g_date_time_unref (t);
  return text;
}

static void
count_elements (JsonObject * e, guint * n)
{
  JsonArray *children = arr (e, "children");
  guint i;

  for (i = 0; children && i < json_array_get_length (children); i++) {
    (*n)++;
    count_elements (json_array_get_object_element (children, i), n);
  }
}

/* How full a queue is (the nearest limit), with that limit's name. */
static gdouble
queue_fill (JsonObject * q, const gchar ** limit)
{
  static const gchar *keys[] = { "buffers", "bytes", "time" };
  JsonObject *limits = child_obj (q, "limits");
  JsonArray *levels = arr (q, "levels");
  gdouble fill = 0;
  guint i, k;

  *limit = NULL;
  for (i = 0; levels && i < json_array_get_length (levels); i++) {
    JsonObject *level = json_array_get_object_element (levels, i);

    for (k = 0; k < G_N_ELEMENTS (keys); k++) {
      gdouble max = num (limits, keys[k]);

      if (max > 0 && has_number (level, keys[k]) &&
          num (level, keys[k]) / max >= fill) {
        fill = num (level, keys[k]) / max;
        *limit = keys[k];
      }
    }
  }
  if (fill == 0)
    *limit = NULL;
  return fill;
}

static gint
compare_fill (gconstpointer a, gconstpointer b)
{
  const gchar *la, *lb;
  gdouble fa = queue_fill (*(JsonObject **) a, &la);
  gdouble fb = queue_fill (*(JsonObject **) b, &lb);

  return fa < fb ? 1 : fa > fb ? -1 : 0;
}

static const gchar *
short_name (const gchar * path)
{
  const gchar *slash = path ? strrchr (path, '/') : NULL;

  return slash ? slash + 1 : path ? path : "?";
}

static gboolean
in_pipeline (const gchar * path, const gchar * pipeline)
{
  gsize n = strlen (pipeline);

  return path && strncmp (path, pipeline, n) == 0 && path[n] == '/';
}

static void
print_header (Status * s)
{
  JsonObject *h = obj (s->hello);
  const gchar *program = str (h, "program");

  if (s->recording) {
    gchar *at = clock_text (s->at * 1000), *len = clock_text (s->length *
        1000);
    GDateTime *t = g_date_time_new_from_unix_local (s->started /
        G_USEC_PER_SEC);
    gchar *when = t ? g_date_time_format (t, "%Y-%m-%d %H:%M:%S") : NULL;

    g_print ("Recording %s\n  of %s (pid %" G_GINT64_FORMAT "), started %s; "
        "at %s of %s%s%s\n", s->source, program ? program : "a program",
        inum (h, "pid"), when ? when : "?", at, len, s->end ? "; ended: " :
        "", s->end ? s->end : "");
    if (t)
      g_date_time_unref (t);
    g_free (when);
    g_free (at);
    g_free (len);
  } else {
    g_print ("%s (pid %" G_GINT64_FORMAT ") at %s\n", program ? program :
        "a program", inum (h, "pid"), s->source);
  }
  g_print ("  GStreamer %s, pipeline-monitor %s\n", str (h, "gstreamer") ?
      str (h, "gstreamer") : "?", str (h, "version") ? str (h, "version") :
      "?");
  /* A pad says it in its own line. */
  if (s->followed && s->window_ms > 0 && s->pad == 0) {
    if (s->end)
      g_print ("  followed for %.1f s, until %s\n", (s->to - s->from) /
          1e6, s->end);
    else
      g_print ("  followed for %.1f s\n", s->window_ms / 1000.0);
  }
}

/* " during the 2.0 s" when followed for a time; "" otherwise. */
static gchar *
during_text (Status * s)
{
  if (!s->followed || s->window_ms <= 0)
    return g_strdup ("");
  return g_strdup_printf (" during the %.1f s", (s->end ? s->to - s->from :
          s->window_ms * 1000) / 1e6);
}

/* Followed: the highest fill a queue had, or NULL. */
static Highest *
highest_of (Status * s, gint64 id)
{
  Highest *h = s->followed && s->highest ? g_hash_table_lookup (s->highest,
      &id) : NULL;

  return h && h->limit ? h : NULL;
}

static void
print_pipelines (Status * s)
{
  JsonArray *pipelines = arr (obj (s->graph), "pipelines");
  JsonArray *times = arr (obj (s->levels), "pipelines");
  JsonArray *queues = arr (obj (s->levels), "queues");
  guint i, j;

  if ((!pipelines || json_array_get_length (pipelines) == 0) &&
      s->recording && s->seen_graph) {
    gchar *at = clock_text (s->seen_at * 1000);

    g_print ("No pipelines at this time; as last seen, at %s:\n", at);
    g_free (at);
    pipelines = arr (obj (s->seen_graph), "pipelines");
  }
  if (!pipelines || json_array_get_length (pipelines) == 0) {
    g_print ("No pipelines\n");
    return;
  }
  for (i = 0; i < json_array_get_length (pipelines); i++) {
    JsonObject *p = json_array_get_object_element (pipelines, i);
    JsonObject *t = NULL;
    const gchar *path = str (p, "path");
    GPtrArray *full = g_ptr_array_new ();
    guint n = 0;
    GString *line = g_string_new (NULL);

    for (j = 0; times && j < json_array_get_length (times); j++)
      if (inum (json_array_get_object_element (times, j), "element") ==
          inum (p, "id"))
        t = json_array_get_object_element (times, j);
    g_string_append_printf (line, "%s  %s", path, str (p, "state") ?
        str (p, "state") : "?");
    if (str (p, "pending"))
      g_string_append_printf (line, " -> %s", str (p, "pending"));
    if (t) {
      JsonObject *latency = child_obj (t, "latency");

      if (latency && json_object_get_boolean_member_with_default (latency,
              "live", FALSE))
        g_string_append (line, "  live");
      if (has_number (t, "running_time")) {
        gchar *rt = clock_text (inum (t, "running_time"));

        g_string_append_printf (line, "  running %s", rt);
        g_free (rt);
      }
      if (latency && has_number (latency, "min")) {
        gchar *min = span_text (num (latency, "min"));

        g_string_append_printf (line, "  latency %s", min);
        g_free (min);
      }
      if (str (t, "clock"))
        g_string_append_printf (line, "  clock %s", str (t, "clock"));
    }
    g_print ("%s\n", line->str);
    g_string_free (line, TRUE);

    count_elements (p, &n);
    g_print ("  %u element%s", n, n == 1 ? "" : "s");
    for (j = 0; queues && j < json_array_get_length (queues); j++) {
      JsonObject *q = json_array_get_object_element (queues, j);

      if (in_pipeline (str (q, "path"), path))
        g_ptr_array_add (full, q);
    }
    g_ptr_array_sort (full, compare_fill);
    if (full->len) {
      g_print ("; queues, fullest first:");
      for (j = 0; j < full->len && j < 3; j++) {
        JsonObject *q = g_ptr_array_index (full, j);
        const gchar *limit;
        gdouble fill = queue_fill (q, &limit);

        Highest *h = highest_of (s, inum (q, "element"));

        g_print ("%s %s %.0f %%%s%s", j ? "," : "",
            short_name (str (q, "path")), fill * 100, limit ? " " : "",
            limit ? limit : "");
        if (h && (gint) (h->fill * 100 + 0.5) != (gint) (fill * 100 + 0.5))
          g_print (" (highest %.0f %% %s)", h->fill * 100, h->limit);
      }
      if (full->len > 3)
        g_print (" (%u more)", full->len - 3);
    }
    g_print ("\n");
    g_ptr_array_unref (full);
  }
}

/* "28.6 ms early" / "1.2 s late": a margin (positive: before its time). */
static gchar *
early_late (gint64 margin)
{
  gchar *span = span_text (ABS ((gdouble) margin));
  gchar *text = g_strdup_printf ("%s %s", span, margin >= 0 ? "early" :
      "late");

  g_free (span);
  return text;
}

/* Each sink: when its buffers arrive against their time on the pipeline
 * clock (since 0.15). */
static void
print_sinks (Status * s)
{
  JsonArray *sinks = arr (obj (s->levels), "sinks");
  GString *line = g_string_new (NULL);
  guint i;

  for (i = 0; sinks && i < json_array_get_length (sinks); i++) {
    JsonObject *sink = json_array_get_object_element (sinks, i);
    JsonObject *m = child_obj (sink, "margin");

    g_string_append_printf (line, "%s %s", line->len ? "," : "",
        short_name (str (sink, "path")));
    if (json_object_get_boolean_member_with_default (sink, "pulls", FALSE)) {
      g_string_append (line, " not timed (pulls its data)");
    } else if (!json_object_get_boolean_member_with_default (sink, "sync",
            TRUE)) {
      g_string_append (line, " not timed (sync off)");
    } else if (m) {
      gchar *t = early_late (inum (m, "avg"));

      g_string_append_printf (line, " %s", t);
      if (inum (m, "late"))
        g_string_append_printf (line, " (%" G_GINT64_FORMAT " of %"
            G_GINT64_FORMAT " late)", inum (m, "late"), inum (m, "buffers"));
      g_free (t);
    } else {
      g_string_append (line, " not measured");
    }
    if (inum (sink, "dropped"))
      g_string_append_printf (line, ", dropped %" G_GINT64_FORMAT,
          inum (sink, "dropped"));
  }
  if (line->len)
    g_print ("Sinks, buffers against their time:%s\n", line->str);
  g_string_free (line, TRUE);
}

/* How far apart video and audio sinks play the A/V sync test signal (with
 * the tracer's sync-test=on, since 0.23). */
static void
print_sync (Status * s)
{
  JsonArray *pairs = arr (obj (s->levels), "sync");
  GString *line = g_string_new (NULL);
  guint i;

  for (i = 0; pairs && i < json_array_get_length (pairs); i++) {
    JsonObject *p = json_array_get_object_element (pairs, i);
    const gchar *status = str (p, "status");

    g_string_append_printf (line, "%s %s + %s: ", line->len ? ";" : "",
        short_name (str (p, "video")), short_name (str (p, "audio")));
    if (g_strcmp0 (status, "measured") == 0) {
      /* The average of the last pairs (the single ones jump by a frame
       * through a camera). */
      gint64 offset = json_object_has_member (p, "mean") ? inum (p, "mean") :
          inum (p, "offset");
      gchar *span = span_text (ABS ((gdouble) offset));

      if (ABS (offset) < GST_MSECOND)
        g_string_append (line, "in sync");
      else
        g_string_append_printf (line, "audio %s %s", span,
            offset > 0 ? "late" : "early");
      if (g_strcmp0 (str (p, "basis"), "timestamps") == 0)
        g_string_append (line, " in the timestamps");
      g_free (span);
    } else {
      g_string_append (line, g_strcmp0 (status, "unpaired") == 0 ?
          "can't pair flash and beep" : "no test signal");
    }
  }
  if (line->len)
    g_print ("A/V sync, test signal:%s\n", line->str);
  g_string_free (line, TRUE);
}

/* What an element dropped, from its QoS messages (since 0.15). */
static void
print_qos (Status * s, gint64 id)
{
  JsonArray *list = arr (obj (s->levels), "qos");
  guint i;

  for (i = 0; list && i < json_array_get_length (list); i++) {
    JsonObject *q = json_array_get_object_element (list, i);

    gint64 *from = s->qos_from ? g_hash_table_lookup (s->qos_from, &id) :
        NULL;

    if (inum (q, "element") != id)
      continue;
    if (from) {
      gchar *during = during_text (s);

      /* Totals that went down were reset (a flush): not counted. */
      g_print ("QoS: dropped %" G_GINT64_FORMAT " buffers%s\n",
          MAX (inum (q, "dropped") - *from, 0), during);
      g_free (during);
    }
    if (has_number (q, "processed"))
      g_print ("QoS: dropped %" G_GINT64_FORMAT " of %" G_GINT64_FORMAT
          " buffers\n", inum (q, "dropped"), inum (q, "dropped") +
          inum (q, "processed"));
    else
      g_print ("QoS: dropped %" G_GINT64_FORMAT " buffers\n",
          inum (q, "dropped"));
  }
}

/* A total of an SRT entry, summed over its links. */
static gint64
links_total (JsonObject * t, const gchar * key)
{
  JsonArray *links = arr (t, "links");
  gint64 sum = 0;
  guint i;

  for (i = 0; links && i < json_array_get_length (links); i++)
    sum += inum (json_array_get_object_element (links, i), key);
  return sum;
}

/* A webrtcbin (since 0.17): state, route, a line per stream. */
static void
print_webrtc (JsonObject * t)
{
  JsonObject *route = child_obj (t, "route");
  JsonArray *streams = arr (t, "streams");
  guint i;

  g_print ("WebRTC: %s · ICE %s · DTLS %s\n", str (t, "connection") ?
      str (t, "connection") : "?", str (t, "ice") ? str (t, "ice") : "?",
      str (t, "dtls") ? str (t, "dtls") : "?");
  if (route && str (route, "local"))
    g_print ("  route %s <-> %s, %s\n", str (route, "local"),
        str (route, "remote") ? str (route, "remote") : "?",
        str (route, "protocol") ? str (route, "protocol") : "?");
  if (has_number (t, "rtt_ms"))
    g_print ("  round trip %.1f ms\n", num (t, "rtt_ms"));
  for (i = 0; streams && i < json_array_get_length (streams); i++) {
    JsonObject *st = json_array_get_object_element (streams, i);
    gboolean send = g_strcmp0 (str (st, "direction"), "send") == 0;
    GString *line = g_string_new (NULL);

    g_string_append_printf (line, "  %s %s: %s", str (st, "media"),
        send ? "sent" : "received", str (st, "codec") ? str (st, "codec") :
        "?");
    if (has_number (st, "packets"))
      g_string_append_printf (line, " · %" G_GINT64_FORMAT " packets",
          inum (st, "packets"));
    if (has_number (st, "bitrate"))
      g_string_append_printf (line, " · %" G_GINT64_FORMAT " kbit/s",
          inum (st, "bitrate") / 1000);
    if (send && has_number (st, "fraction_lost"))
      g_string_append_printf (line, " · lost %.1f %%",
          num (st, "fraction_lost") * 100);
    else if (!send && has_number (st, "lost"))
      g_string_append_printf (line, " · lost %" G_GINT64_FORMAT,
          inum (st, "lost"));
    if (has_number (st, "jitter_ms"))
      g_string_append_printf (line, " · jitter %.1f ms",
          num (st, "jitter_ms"));
    if (inum (st, "nack") > 0)
      g_string_append_printf (line, " · NACK %" G_GINT64_FORMAT,
          inum (st, "nack"));
    if (inum (st, "pli") + inum (st, "fir") > 0)
      g_string_append_printf (line, " · keyframe requests %" G_GINT64_FORMAT,
          inum (st, "pli") + inum (st, "fir"));
    g_print ("%s\n", line->str);
    g_string_free (line, TRUE);
  }
}

/* An SRT element's or a jitter buffer's own counts (since 0.15). */
static void
print_transport (Status * s, gint64 id)
{
  JsonArray *list = arr (obj (s->levels), "transport");
  guint i, j;

  for (i = 0; list && i < json_array_get_length (list); i++) {
    JsonObject *t = json_array_get_object_element (list, i);
    JsonNode *first = s->transport_from ?
        g_hash_table_lookup (s->transport_from, &id) : NULL;
    gchar *during = during_text (s);

    if (inum (t, "element") != id) {
      g_free (during);
      continue;
    }
    if (g_strcmp0 (str (t, "kind"), "webrtc") == 0) {
      print_webrtc (t);
    } else if (g_strcmp0 (str (t, "kind"), "rtp") == 0) {
      gchar *jitter = span_text (num (t, "jitter"));

      g_print ("RTP: pushed %" G_GINT64_FORMAT " · lost %" G_GINT64_FORMAT
          " · late %" G_GINT64_FORMAT " · duplicates %" G_GINT64_FORMAT
          " · jitter %s\n", inum (t, "pushed"), inum (t, "lost"),
          inum (t, "late"), inum (t, "duplicates"), jitter);
      if (inum (t, "rtx_requests"))
        g_print ("  retransmission: %" G_GINT64_FORMAT " of %"
            G_GINT64_FORMAT " came\n", inum (t, "rtx_success"),
            inum (t, "rtx_requests"));
      if (first)
        g_print ("  lost %" G_GINT64_FORMAT ", late %" G_GINT64_FORMAT "%s\n",
            MAX (inum (t, "lost") - inum (obj (first), "lost"), 0),
            MAX (inum (t, "late") - inum (obj (first), "late"), 0), during);
      g_free (jitter);
    } else {
      JsonArray *links = arr (t, "links");
      gboolean receive = g_strcmp0 (str (t, "kind"), "srt-receive") == 0;

      g_print ("SRT, %s:%s\n", receive ? "receiving" : "sending",
          links && json_array_get_length (links) ? "" : " no connection yet");
      for (j = 0; links && j < json_array_get_length (links); j++) {
        JsonObject *l = json_array_get_object_element (links, j);

        g_print ("  packets %" G_GINT64_FORMAT " · lost %" G_GINT64_FORMAT
            " · retransmitted %" G_GINT64_FORMAT " · dropped %"
            G_GINT64_FORMAT " · RTT %g ms · %g Mbit/s · latency %"
            G_GINT64_FORMAT " ms\n", inum (l, "packets"), inum (l, "lost"),
            inum (l, "retransmitted"), inum (l, "dropped"),
            num (l, "rtt_ms"), num (l, "rate_mbps"), inum (l, "latency_ms"));
      }
      if (first)
        g_print ("  dropped %" G_GINT64_FORMAT "%s\n",
            MAX (links_total (t, "dropped") - links_total (obj (first),
                    "dropped"), 0), during);
    }
    g_free (during);
  }
}

/* One sink's timing, for --element. */
static void
print_sink (Status * s, gint64 id)
{
  JsonArray *sinks = arr (obj (s->levels), "sinks");
  guint i;

  for (i = 0; sinks && i < json_array_get_length (sinks); i++) {
    JsonObject *sink = json_array_get_object_element (sinks, i);
    JsonObject *m = child_obj (sink, "margin");
    gint64 *w = s->worst ? g_hash_table_lookup (s->worst, &id) : NULL;

    if (inum (sink, "element") != id)
      continue;
    g_print ("Timing (against the pipeline clock)\n");
    if (json_object_get_boolean_member_with_default (sink, "pulls", FALSE)) {
      g_print ("  not timed: it pulls its data\n");
    } else if (!json_object_get_boolean_member_with_default (sink, "sync",
            TRUE)) {
      g_print ("  not timed: sync is off, shown as they come\n");
    } else if (m) {
      gchar *avg = early_late (inum (m, "avg")), *min =
          early_late (inum (m, "min"));

      g_print ("  buffers arrive avg %s · %s %s; %" G_GINT64_FORMAT " of %"
          G_GINT64_FORMAT " late in the last second\n", avg,
          inum (m, "min") >= 0 ? "min" : "max", min,
          inum (m, "late"), inum (m, "buffers"));
      g_free (avg);
      g_free (min);
    } else {
      g_print ("  not measured yet (no clock or no buffers)\n");
    }
    if (w) {
      gchar *during = during_text (s), *t = early_late (*w);

      g_print ("  %s%s: %s\n", *w >= 0 ? "min" : "max", during, t);
      g_free (during);
      g_free (t);
    }
    g_print ("  rendered %" G_GINT64_FORMAT ", dropped %" G_GINT64_FORMAT
        "\n", inum (sink, "rendered"), inum (sink, "dropped"));
    if (inum (sink, "ts_offset")) {
      gchar *t = span_text (ABS ((gdouble) inum (sink, "ts_offset")));

      g_print ("  ts-offset %s%s: shown that much %s\n",
          inum (sink, "ts_offset") < 0 ? "-" : "", t,
          inum (sink, "ts_offset") > 0 ? "later" : "earlier");
      g_free (t);
    }
    if (inum (sink, "render_delay")) {
      gchar *t = span_text (num (sink, "render_delay"));

      g_print ("  render-delay %s\n", t);
      g_free (t);
    }
    if (inum (sink, "max_lateness") >= 0) {
      gchar *t = span_text (num (sink, "max_lateness"));

      g_print ("  max-lateness %s: drops buffers later than this\n", t);
      g_free (t);
    }
  }
}

static void
print_performance (Status * s)
{
  JsonObject *p = child_obj (obj (s->perf), "process");

  if (p == NULL)
    return;
  g_print ("Process: CPU %.0f %% of a core, memory %.1f MiB, %"
      G_GINT64_FORMAT " threads\n", num (p, "cpu") * 100,
      num (p, "memory") / 1048576, inum (p, "threads"));
}

static gint
severity_rank (const gchar * severity)
{
  return g_strcmp0 (severity, "error") == 0 ? 0 :
      g_strcmp0 (severity, "warning") == 0 ? 1 : 2;
}

static gboolean
in_list (JsonArray * list, const gchar * id)
{
  guint i;

  for (i = 0; list && i < json_array_get_length (list); i++)
    if (g_strcmp0 (str (json_array_get_object_element (list, i), "id"),
            id) == 0)
      return TRUE;
  return FALSE;
}

static gint
compare_severity (gconstpointer a, gconstpointer b)
{
  return severity_rank (str (obj (*(JsonNode **) a), "severity")) -
      severity_rank (str (obj (*(JsonNode **) b), "severity"));
}

/* The problems there now, then (followed) those seen and gone by the end;
 * each list most severe first. */
static GPtrArray *
problems (Status * s, guint * now)
{
  JsonArray *list = arr (obj (s->findings), "findings");
  GPtrArray *all = g_ptr_array_new ();
  GHashTableIter iter;
  gpointer value;
  guint i;

  for (i = 0; list && i < json_array_get_length (list); i++)
    g_ptr_array_add (all, json_array_get_element (list, i));
  *now = all->len;
  if (s->followed && s->seen) {
    GPtrArray *gone = g_ptr_array_new ();

    g_hash_table_iter_init (&iter, s->seen);
    while (g_hash_table_iter_next (&iter, NULL, &value))
      if (!in_list (list, str (obj (value), "id")))
        g_ptr_array_add (gone, value);
    g_ptr_array_sort (gone, compare_severity);
    for (i = 0; i < gone->len; i++)
      g_ptr_array_add (all, g_ptr_array_index (gone, i));
    g_ptr_array_unref (gone);
  }
  return all;
}

/* Problems, at path_filter only if set; returns how many are errors. */
static guint
print_problems (Status * s, const gchar * path_filter, const gchar * indent)
{
  guint now;
  GPtrArray *list = problems (s, &now);
  guint i, shown = 0, errors = 0;

  for (i = 0; i < list->len; i++) {
    JsonObject *f = obj (g_ptr_array_index (list, i));

    if (path_filter && g_strcmp0 (str (f, "path"), path_filter) != 0)
      continue;
    if (shown++ == 0)
      g_print ("%sProblems\n", indent);
    if (severity_rank (str (f, "severity")) == 0)
      errors++;
    g_print ("%s  %-8s %s", indent, str (f, "severity"), str (f, "text"));
    if (inum (f, "count") > 1)
      g_print (" (%" G_GINT64_FORMAT " times)", inum (f, "count"));
    if (i >= now)
      g_print (" (seen, gone by the end)");
    g_print ("\n");
    if (str (f, "hint") && *str (f, "hint"))
      g_print ("%s           %s\n", indent, str (f, "hint"));
    if (child_obj (f, "caps")) {
      JsonObject *caps = child_obj (f, "caps");

      g_print ("%s           upstream offers: %s\n%s           downstream "
          "accepts: %s\n", indent, str (caps, "upstream") &&
          *str (caps, "upstream") ? str (caps, "upstream") : "?", indent,
          str (caps, "downstream") && *str (caps, "downstream") ?
          str (caps, "downstream") : "?");
      if (!json_object_get_boolean_member_with_default (caps, "common", TRUE))
        g_print ("%s           The two sides have no format in common.\n",
            indent);
    }
  }
  if (shown == 0 && path_filter == NULL) {
    gchar *during = during_text (s);

    g_print ("%sProblems: none found%s\n", indent, during);
    g_free (during);
  }
  g_ptr_array_unref (list);
  return errors;
}

static GPtrArray *log_entries (Status * s, const gchar * path_filter);

/* Errors among the problems; followed, also those gone by the end and the
 * errors logged meanwhile. */
static guint
count_errors (Status * s)
{
  guint now;
  GPtrArray *list = problems (s, &now);
  guint i, errors = 0;

  for (i = 0; i < list->len; i++)
    if (severity_rank (str (obj (g_ptr_array_index (list, i)),
                "severity")) == 0)
      errors++;
  g_ptr_array_unref (list);
  if (s->followed) {
    list = log_entries (s, NULL);
    for (i = 0; i < list->len; i++)
      if (g_strcmp0 (str (obj (g_ptr_array_index (list, i)), "level"),
              "error") == 0)
        errors++;
    g_ptr_array_unref (list);
  }
  return errors;
}

static gint
compare_entries (gconstpointer a, gconstpointer b)
{
  gint64 la = inum (obj (*(JsonNode **) a), "last");
  gint64 lb = inum (obj (*(JsonNode **) b), "last");

  return la < lb ? -1 : la > lb;
}

/* Log entries, oldest first, at path_filter only if set. */
static GPtrArray *
log_entries (Status * s, const gchar * path_filter)
{
  GPtrArray *entries = g_ptr_array_new ();
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, s->log);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    if ((!path_filter || g_strcmp0 (str (obj (value), "path"),
                path_filter) == 0) && (!s->followed ||
            inum (obj (value), "last") >= s->from))
      g_ptr_array_add (entries, value);
  g_ptr_array_sort (entries, compare_entries);
  return entries;
}

static void
print_entry (JsonObject * e, const gchar * indent)
{
  gchar *when = wall_text (inum (e, "last"));
  const gchar *debug = str (e, "debug");

  g_print ("%s%s %-7s %s: %s", indent, when, str (e, "level"),
      str (e, "path") ? str (e, "path") : "?", str (e, "text"));
  if (inum (e, "count") > 1)
    g_print (" (%" G_GINT64_FORMAT " times)", inum (e, "count"));
  g_print ("\n");
  if (debug && *debug) {
    /* GStreamer's debug part: the source line, then the details. */
    const gchar *nl = strchr (debug, '\n');

    g_print ("%s    %s\n", indent, nl ? nl + 1 : debug);
  }
  g_free (when);
}

static void
print_log_summary (Status * s)
{
  GPtrArray *entries = log_entries (s, NULL);
  guint i, errors = 0, warnings = 0;

  for (i = 0; i < entries->len; i++) {
    if (g_strcmp0 (str (obj (g_ptr_array_index (entries, i)), "level"),
            "error") == 0)
      errors++;
    else
      warnings++;
  }
  gchar *during = during_text (s);

  if (entries->len == 0) {
    g_print ("Log: no errors or warnings%s\n", during);
  } else {
    JsonObject *last = obj (g_ptr_array_index (entries, entries->len - 1));

    g_print ("Log%s: %u error%s, %u warning%s; the last (--log for all):\n",
        during, errors, errors == 1 ? "" : "s", warnings, warnings == 1 ? "" :
        "s");
    print_entry (last, "  ");
  }
  g_free (during);
  g_ptr_array_unref (entries);
}

static void
print_log (Status * s, gint n)
{
  GPtrArray *entries = log_entries (s, NULL);
  guint i;
  gchar *during = during_text (s);

  if (entries->len == 0)
    g_print ("Log: no errors or warnings%s\n", during);
  g_free (during);
  for (i = n > 0 && entries->len > (guint) n ? entries->len - n : 0;
      i < entries->len; i++)
    print_entry (obj (g_ptr_array_index (entries, i)), "");
  g_ptr_array_unref (entries);
}

/* Graph: element and pad indexes, links. */

typedef struct
{
  GHashTable *pads;             /* id -> JsonObject pad */
  GHashTable *owner;            /* pad id -> JsonObject element */
  GHashTable *peer;             /* src pad id -> sink pad id, and back */
} Index;

static void
index_element (Index * x, JsonObject * e)
{
  JsonArray *pads = arr (e, "pads"), *children = arr (e, "children");
  guint i;

  for (i = 0; pads && i < json_array_get_length (pads); i++) {
    JsonObject *p = json_array_get_object_element (pads, i);
    gint64 *id = g_new (gint64, 1);

    *id = inum (p, "id");
    g_hash_table_insert (x->pads, id, p);
    g_hash_table_insert (x->owner, id, e);
  }
  for (i = 0; children && i < json_array_get_length (children); i++)
    index_element (x, json_array_get_object_element (children, i));
}

static void
index_build (Index * x, Status * s)
{
  JsonArray *pipelines = arr (obj (s->graph), "pipelines");
  JsonArray *links = arr (obj (s->graph), "links");
  guint i;

  x->pads = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, NULL);
  x->owner = g_hash_table_new (g_int64_hash, g_int64_equal);
  x->peer = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      g_free);
  for (i = 0; pipelines && i < json_array_get_length (pipelines); i++)
    index_element (x, json_array_get_object_element (pipelines, i));
  for (i = 0; links && i < json_array_get_length (links); i++) {
    JsonObject *l = json_array_get_object_element (links, i);
    gint64 *a = g_new (gint64, 1), *b = g_new (gint64, 1);
    gint64 *c = g_new (gint64, 1), *d = g_new (gint64, 1);

    *a = *d = inum (l, "src");
    *b = *c = inum (l, "sink");
    g_hash_table_insert (x->peer, a, b);
    g_hash_table_insert (x->peer, c, d);
  }
}

static void
index_clear (Index * x)
{
  g_hash_table_unref (x->pads);
  g_hash_table_unref (x->owner);
  g_hash_table_unref (x->peer);
}

/* "element:pad" of the pad linked to this one, or NULL. */
static gchar *
peer_name (Index * x, JsonObject * pad)
{
  gint64 id = inum (pad, "id");
  gint64 *peer = g_hash_table_lookup (x->peer, &id);
  JsonObject *p, *e;

  if (peer == NULL)
    return NULL;
  p = g_hash_table_lookup (x->pads, peer);
  e = g_hash_table_lookup (x->owner, peer);
  return g_strdup_printf ("%s:%s", e ? str (e, "name") : "?",
      p ? str (p, "name") : "?");
}

static void
print_pad (Index * x, JsonObject * pad, const gchar * indent)
{
  gchar *peer = peer_name (x, pad);
  gboolean src = g_strcmp0 (str (pad, "direction"), "src") == 0;

  g_print ("%s%s %s%s", indent, str (pad, "name"), peer ? (src ? "-> " :
          "<- ") : "", peer ? peer : "(not linked)");
  if (g_strcmp0 (str (pad, "presence"), "always") != 0 && str (pad,
          "presence"))
    g_print (" [%s]", str (pad, "presence"));
  if (str (pad, "caps"))
    g_print ("\n%s    %s", indent, str (pad, "caps"));
  g_print ("\n");
  g_free (peer);
}

static void
print_tree (Index * x, JsonObject * e, gint depth)
{
  JsonArray *pads = arr (e, "pads"), *children = arr (e, "children");
  gchar *indent = g_strnfill (depth * 2, ' ');
  gchar *pad_indent = g_strnfill (depth * 2 + 4, ' ');
  guint i;

  g_print ("%s%s (%s) %s%s%s\n", indent, str (e, "name"), str (e,
          "factory") ? str (e, "factory") : str (e, "type"), str (e,
          "state") ? str (e, "state") : "", str (e, "pending") ? " -> " : "",
      str (e, "pending") ? str (e, "pending") : "");
  for (i = 0; pads && i < json_array_get_length (pads); i++) {
    JsonObject *pad = json_array_get_object_element (pads, i);

    /* Each link once, from its src side; unlinked pads both ways. */
    if (g_strcmp0 (str (pad, "direction"), "src") == 0 ||
        !g_hash_table_contains (x->peer, &(gint64) {
            inum (pad, "id")}))
      print_pad (x, pad, pad_indent);
  }
  for (i = 0; children && i < json_array_get_length (children); i++)
    print_tree (x, json_array_get_object_element (children, i), depth + 1);
  g_free (indent);
  g_free (pad_indent);
}

static void
print_graph (Status * s)
{
  JsonArray *pipelines = arr (obj (s->graph), "pipelines");
  Index x;
  guint i;

  index_build (&x, s);
  for (i = 0; pipelines && i < json_array_get_length (pipelines); i++)
    print_tree (&x, json_array_get_object_element (pipelines, i), 0);
  index_clear (&x);
}

/* Elements whose name or path is name, or whose path ends with /name. */
static void
find_elements (JsonObject * e, const gchar * name, GPtrArray * found)
{
  JsonArray *children = arr (e, "children");
  const gchar *path = str (e, "path");
  guint i;

  if (g_strcmp0 (str (e, "name"), name) == 0 || g_strcmp0 (path, name) == 0
      || (path && g_str_has_suffix (path, name) &&
          path[strlen (path) - strlen (name) - 1] == '/' &&
          strchr (name, '/') != NULL))
    g_ptr_array_add (found, e);
  for (i = 0; children && i < json_array_get_length (children); i++)
    find_elements (json_array_get_object_element (children, i), name, found);
}

static gchar *
value_text (JsonNode * v)
{
  JsonObject *o = obj (v);

  if (o) {
    if (str (o, "nick"))
      return g_strdup (str (o, "nick"));
    if (str (o, "caps"))
      return g_strdup (str (o, "caps"));
    if (str (o, "object"))
      return g_strdup (str (o, "object"));
    if (json_object_has_member (o, "object"))
      return g_strdup ("none");
  }
  if (v && JSON_NODE_HOLDS_NULL (v))
    return g_strdup ("none");
  if (v && JSON_NODE_HOLDS_VALUE (v) && json_node_get_value_type (v) ==
      G_TYPE_STRING)
    return g_strdup (pm_json_big_digits (json_node_get_string (v)) ?
        pm_json_big_digits (json_node_get_string (v)) :
        json_node_get_string (v));
  return v ? node_text (v, FALSE) : g_strdup ("?");
}

static void
print_properties (JsonObject * element_props)
{
  JsonArray *props = arr (element_props, "properties");
  guint i, shown = 0;

  for (i = 0; props && i < json_array_get_length (props); i++) {
    JsonObject *p = json_array_get_object_element (props, i);
    gchar *value;

    if (!json_object_get_boolean_member_with_default (p, "changed", FALSE))
      continue;
    if (shown++ == 0)
      g_print ("Properties changed from their defaults\n");
    value = value_text (json_object_get_member (p, "value"));
    g_print ("  %s = %s\n", str (p, "name"), value);
    g_free (value);
  }
  if (props && shown == 0)
    g_print ("Properties: all at their defaults\n");
}

static gchar *
amount_text (const gchar * key, gdouble v)
{
  /* Plain ASCII: the terminal may not take UTF-8. */
  if (g_str_equal (key, "bytes"))
    return v >= 1e6 ? g_strdup_printf ("%.1f MB", v / 1e6) : v >= 1e3 ?
        g_strdup_printf ("%.1f kB", v / 1e3) : g_strdup_printf ("%.0f bytes",
        v);
  if (g_str_equal (key, "time"))
    return span_text (v);
  return g_strdup_printf ("%.0f", v);
}

static void
print_queue (Status * s, gint64 id)
{
  JsonArray *queues = arr (obj (s->levels), "queues");
  static const gchar *keys[] = { "buffers", "bytes", "time" };
  guint i, j, k;

  for (i = 0; queues && i < json_array_get_length (queues); i++) {
    JsonObject *q = json_array_get_object_element (queues, i);
    JsonObject *limits = child_obj (q, "limits");
    JsonArray *levels = arr (q, "levels");
    JsonObject *counts = child_obj (q, "counts");

    if (inum (q, "element") != id)
      continue;
    g_print ("Queue (%s)\n", str (q, "kind"));
    if (!levels || json_array_get_length (levels) == 0)
      g_print ("  level: not available\n");
    for (j = 0; levels && j < json_array_get_length (levels); j++) {
      JsonObject *level = json_array_get_object_element (levels, j);

      g_print ("  ");
      if (has_number (level, "pad"))
        g_print ("%s: ", short_name (str (level, "pad_path")));
      for (k = 0; k < G_N_ELEMENTS (keys); k++) {
        gdouble max = num (limits, keys[k]);

        gchar *v = !has_number (level, keys[k]) ? g_strdup ("?") :
            amount_text (keys[k], num (level, keys[k]));
        gchar *m = max > 0 ? amount_text (keys[k], max) : g_strdup ("no limit");

        g_print ("%s%s %s / %s", k ? ", " : "", keys[k], v, m);
        g_free (v);
        g_free (m);
      }
      g_print ("\n");
    }
    if (highest_of (s, id)) {
      gchar *during = during_text (s);

      g_print ("  highest%s: %.0f %% (%s)\n", during,
          highest_of (s, id)->fill * 100, highest_of (s, id)->limit);
      g_free (during);
    }
    if (str (q, "at_limit")) {
      const gchar *a = str (q, "at_limit");

      g_print ("  at a limit: %s\n", g_str_equal (a, "drops") ? "drops" :
          g_str_equal (a, "signals") ? "only signals enough-data, and keeps "
          "queueing" : g_strcmp0 (str (q, "kind"), "appsink") == 0 ?
          "waits for the program to pull, holding up the pipeline" :
          "the program's push waits");
    }
    if (counts && has_number (counts, "in"))
      g_print ("  in %" G_GINT64_FORMAT ", out %" G_GINT64_FORMAT
          ", dropped %" G_GINT64_FORMAT "\n", inum (counts, "in"),
          inum (counts, "out"), inum (counts, "dropped"));
    if (has_number (q, "overruns"))
      g_print ("  overruns %" G_GINT64_FORMAT ", underruns %"
          G_GINT64_FORMAT "\n", inum (q, "overruns"), inum (q, "underruns"));
    if (str (q, "leaky") && g_strcmp0 (str (q, "leaky"), "no") != 0 &&
        g_strcmp0 (str (q, "leaky"), "none") != 0)
      g_print ("  leaky: %s\n", str (q, "leaky"));
    if (json_object_has_member (q, "segment")) {
      JsonObject *seg = child_obj (q, "segment");

      if (seg) {
        gboolean time = g_strcmp0 (str (seg, "format"), "time") == 0;
        gchar *start = time ? clock_text (inum (seg, "start")) :
            g_strdup_printf ("%" G_GINT64_FORMAT, inum (seg, "start"));
        gchar *base = time ? clock_text (inum (seg, "base")) :
            g_strdup_printf ("%" G_GINT64_FORMAT, inum (seg, "base"));

        g_print ("  segment %s: %s, from %s, base %s, rate %g\n",
            g_strcmp0 (str (q, "kind"), "appsrc") == 0 ? "sent" : "received",
            str (seg, "format"), start, base, num (seg, "rate"));
        g_free (start);
        g_free (base);
      }
      else
        g_print ("  segment: none yet\n");
    }
  }
}

#define LINK_FRESH_US (5 * G_USEC_PER_SEC)

/* The levels message's time: "now" for the links' ages. */
static gint64
levels_time (Status * s)
{
  return inum (obj (s->levels), "time");
}

/* appsink -> appsrc links found from the data (seen in the last 5 s; an
 * older one only when there is no newer). */
static void
print_links (Status * s, gint64 id, const gchar * kind)
{
  JsonArray *queues = arr (obj (s->levels), "queues");
  gint64 now = levels_time (s);
  guint i, j, shown = 0;

  if (g_strcmp0 (kind, "appsink") == 0) {
    for (i = 0; queues && i < json_array_get_length (queues); i++) {
      JsonObject *q = json_array_get_object_element (queues, i);
      JsonArray *fed = arr (q, "fed_by");

      for (j = 0; fed && j < json_array_get_length (fed); j++) {
        JsonObject *f = json_array_get_object_element (fed, j);

        if (inum (f, "element") == id && now - inum (f, "last") <=
            LINK_FRESH_US) {
          g_print ("%s %s (detected from the data)\n", shown++ ? "     " :
              "Feeds", str (q, "path"));
        }
      }
    }
    if (!shown)
      g_print ("Feeds: no appsrc seen sending its buffers on\n");
    return;
  }
  for (i = 0; queues && i < json_array_get_length (queues); i++) {
    JsonObject *q = json_array_get_object_element (queues, i);
    JsonArray *fed = arr (q, "fed_by");
    gint64 newest = 0;

    if (inum (q, "element") != id)
      continue;
    for (j = 0; fed && j < json_array_get_length (fed); j++)
      newest = MAX (newest, inum (json_array_get_object_element (fed, j),
              "last"));
    for (j = 0; fed && j < json_array_get_length (fed); j++) {
      JsonObject *f = json_array_get_object_element (fed, j);
      JsonObject *in = child_obj (f, "in_segment");
      JsonObject *out = child_obj (f, "out_segment");
      gint64 age = now - inum (f, "last");
      gchar *in_pts = clock_text (inum (f, "in_pts"));
      gchar *out_pts = clock_text (inum (f, "out_pts"));
      gchar *in_start = in ? clock_text (inum (in, "start")) : NULL;
      gchar *out_start = out ? clock_text (inum (out, "start")) : NULL;
      gchar *delay = span_text (num (f, "delay"));

      if (age > LINK_FRESH_US && newest - inum (f, "last") > 0)
        goto next;
      g_print ("Fed by %s (detected from the data, seen %.1f s ago)\n"
          "  PTS %s into the appsink, %s out of appsrc; %s between\n"
          "  segment from %s into the appsink, from %s out of appsrc\n",
          str (f, "path") ? str (f, "path") : "an appsink now gone",
          MAX (age, 0) / 1e6, in_pts, out_pts, delay,
          in_start ? in_start : "none", out_start ? out_start : "none");
      if (json_object_get_boolean_member_with_default (f, "shared", FALSE))
        g_print ("  the same buffers also went into another appsink: which "
            "one the program read them from is not known\n");
      shown++;
    next:
      g_free (in_pts);
      g_free (out_pts);
      g_free (in_start);
      g_free (out_start);
      g_free (delay);
    }
  }
  if (!shown)
    g_print ("Fed by: no appsink's buffers seen leaving it (the data may be "
        "copied, or come from elsewhere)\n");
}

static gint
print_element (Status * s, const gchar * name)
{
  JsonArray *pipelines = arr (obj (s->graph), "pipelines");
  GPtrArray *found = g_ptr_array_new ();
  JsonObject *e;
  JsonArray *pads;
  JsonNode *props = NULL;
  GPtrArray *entries;
  Index x;
  guint i;

  for (i = 0; pipelines && i < json_array_get_length (pipelines); i++)
    find_elements (json_array_get_object_element (pipelines, i), name, found);
  if (found->len != 1) {
    if (found->len == 0)
      g_printerr ("pipeline-monitor: no element %s in %s\n", name,
          s->source);
    else {
      g_printerr ("pipeline-monitor: %u elements named %s; give the path:\n",
          found->len, name);
      for (i = 0; i < found->len; i++)
        g_printerr ("  %s\n", str (g_ptr_array_index (found, i), "path"));
    }
    g_ptr_array_unref (found);
    return 2;
  }
  e = g_ptr_array_index (found, 0);
  g_ptr_array_unref (found);
  index_build (&x, s);
  g_print ("%s (%s, %s) %s\n", str (e, "path"), str (e, "factory") ?
      str (e, "factory") : "?", str (e, "type"), str (e, "state"));
  pads = arr (e, "pads");
  if (pads && json_array_get_length (pads))
    g_print ("Pads\n");
  for (i = 0; pads && i < json_array_get_length (pads); i++) {
    JsonObject *pad = json_array_get_object_element (pads, i);

    print_pad (&x, pad, "  ");
  }
  index_clear (&x);
  print_queue (s, inum (e, "id"));
  print_sink (s, inum (e, "id"));
  print_qos (s, inum (e, "id"));
  print_transport (s, inum (e, "id"));
  if (g_strcmp0 (str (e, "factory"), "appsrc") == 0 ||
      g_strcmp0 (str (e, "factory"), "appsink") == 0)
    print_links (s, inum (e, "id"), str (e, "factory"));
  if (s->recording) {
    gint64 id = inum (e, "id");
    JsonNode *n = g_hash_table_lookup (s->props, &id);

    props = n ? json_node_ref (n) : NULL;
  } else {
    gchar *path = g_strdup_printf ("api/properties?element=%" G_GINT64_FORMAT,
        inum (e, "id"));
    JsonNode *answer = fetch (s->source, path);
    JsonArray *elements = arr (obj (answer), "elements");

    if (elements && json_array_get_length (elements))
      props = json_node_ref (json_array_get_element (elements, 0));
    g_clear_pointer (&answer, json_node_unref);
    g_free (path);
  }
  if (props) {
    JsonObject *reported = child_obj (obj (props), "reported");

    if (reported) {
      gchar *min = span_text (num (reported, "min"));
      gchar *max = has_number (reported, "max") ? span_text (num (reported,
              "max")) : g_strdup ("none");

      g_print ("Latency it reports: %s, min %s, max %s\n",
          json_object_get_boolean_member_with_default (reported, "live",
              FALSE) ? "live" : "not live", min, max);
      g_free (min);
      g_free (max);
    }
    print_properties (obj (props));
    json_node_unref (props);
  } else if (s->recording) {
    g_print ("Properties: not in the recording\n");
  }
  print_problems (s, str (e, "path"), "");
  entries = log_entries (s, str (e, "path"));
  if (entries->len)
    g_print ("Log\n");
  for (i = 0; i < entries->len; i++)
    print_entry (obj (g_ptr_array_index (entries, i)), "  ");
  g_ptr_array_unref (entries);
  return 0;
}


/* One pad */

static void
find_pads (JsonObject * e, const gchar * name, GPtrArray * found)
{
  JsonArray *pads = arr (e, "pads"), *children = arr (e, "children");
  guint i;

  for (i = 0; pads && i < json_array_get_length (pads); i++) {
    JsonObject *p = json_array_get_object_element (pads, i);
    const gchar *path = str (p, "path");
    gchar *short_path = g_strdup_printf ("%s:%s", str (e, "name"),
        str (p, "name"));

    if (g_strcmp0 (path, name) == 0 || g_strcmp0 (short_path, name) == 0 ||
        (path && strchr (name, '/') && g_str_has_suffix (path, name) &&
            path[strlen (path) - strlen (name) - 1] == '/'))
      g_ptr_array_add (found, p);
    g_free (short_path);
  }
  for (i = 0; children && i < json_array_get_length (children); i++)
    find_pads (json_array_get_object_element (children, i), name, found);
}

/* KiB, MiB…, with a plain space: GLib puts a no-break space there. */
static gchar *
size_text (guint64 bytes)
{
  gchar *text = g_format_size_full (bytes, G_FORMAT_SIZE_IEC_UNITS);
  gchar **parts = g_strsplit (text, "\u00a0", -1);

  g_free (text);
  text = g_strjoinv (" ", parts);
  g_strfreev (parts);
  return text;
}

static void
print_flow (JsonObject * p)
{
  JsonObject *win = child_obj (p, "window"), *last = child_obj (p, "last");

  if (win) {
    gchar *bytes = size_text ((guint64) num (win, "bytes_per_s"));

    g_print ("Flow: %.1f buffers/s, %s/s", num (win, "buffers_per_s"), bytes);
    if (has_number (win, "gap_avg")) {
      gchar *a = span_text (num (win, "gap_min"));
      gchar *b = span_text (num (win, "gap_avg"));
      gchar *c = span_text (num (win, "gap_max"));

      g_print ("; gaps %s / %s / %s (min / avg / max)", a, b, c);
      g_free (a);
      g_free (b);
      g_free (c);
    }
    g_print ("\n");
    g_free (bytes);
  }
  if (last) {
    gchar *size = size_text (inum (last, "size"));

    g_print ("Last buffer: ");
    if (has_number (last, "pts")) {
      gchar *pts = clock_text (inum (last, "pts"));

      g_print ("PTS %s, ", pts);
      g_free (pts);
    }
    g_print ("%s", size);
    if (has_number (last, "delay")) {
      gint64 delay = inum (last, "delay");
      gchar *d = span_text (ABS (delay));

      g_print (", %s %s", d, delay >= 0 ? "late" : "early");
      g_free (d);
    }
    g_print ("\n");
    g_free (size);
  } else {
    g_print ("Last buffer: none yet\n");
  }
}

/* All "audio" entries of the watch as one, like a recording holds them:
 * the newest format and counts, every window's peak and RMS in the lists.
 * NULL if none came; the reason alone if the pad has no levels. */
static JsonNode *
merge_audio (GPtrArray * audio)
{
  JsonNode *newest = NULL, *merged;
  JsonArray *levels;
  guint i, c;

  for (i = 0; i < audio->len; i++) {
    JsonObject *a = obj (g_ptr_array_index (audio, i));

    if (str (a, "unavailable"))
      return json_node_copy (g_ptr_array_index (audio, i));
    if (arr (a, "levels"))
      newest = g_ptr_array_index (audio, i);
    else if (newest == NULL && str (a, "format"))
      newest = g_ptr_array_index (audio, i);
  }
  if (newest == NULL)
    return NULL;
  merged = json_node_copy (newest);
  levels = arr (obj (merged), "levels");
  for (c = 0; levels && c < json_array_get_length (levels); c++) {
    JsonObject *out = json_array_get_object_element (levels, c);
    JsonArray *peaks = json_array_new (), *rms = json_array_new ();
    gint64 clipped = 0;

    for (i = 0; i < audio->len; i++) {
      JsonArray *l = arr (obj (g_ptr_array_index (audio, i)), "levels");
      JsonObject *one;
      guint k;

      if (l == NULL || c >= json_array_get_length (l))
        continue;
      one = json_array_get_object_element (l, c);
      for (k = 0; k < json_array_get_length (arr (one, "peak")); k++) {
        json_array_add_element (peaks, json_node_copy
            (json_array_get_element (arr (one, "peak"), k)));
        json_array_add_element (rms, json_node_copy
            (json_array_get_element (arr (one, "rms"), k)));
      }
      clipped += inum (one, "clipped");
    }
    json_object_set_array_member (out, "peak", peaks);
    json_object_set_array_member (out, "rms", rms);
    json_object_set_int_member (out, "clipped", clipped);
  }
  return merged;
}

/* Levels over the whole watch: the highest peak, the RMS of all windows. */
static void
print_audio (JsonNode * merged)
{
  JsonObject *a = obj (merged);
  JsonArray *positions, *levels;
  guint c, shown, channels;

  if (a == NULL)
    return;
  if (str (a, "unavailable")) {
    g_print ("Audio: %s\n", str (a, "unavailable"));
    return;
  }
  positions = arr (a, "positions");
  shown = inum (a, "shown");
  channels = inum (a, "channels");
  g_print ("Audio: %s, %g kHz, %u channel%s", str (a, "format"),
      num (a, "rate") / 1000, channels, channels == 1 ? "" : "s");
  if (channels > shown) {
    g_print (" (");
    for (c = 0; c < shown; c++)
      g_print ("%s%s", c ? " " : "",
          json_array_get_string_element (positions, c));
    g_print (" measured)");
  }
  g_print ("\n");
  levels = arr (a, "levels");
  if (levels == NULL) {
    g_print ("  no samples while watching\n");
    return;
  }
  for (c = 0; c < shown && c < json_array_get_length (levels); c++) {
    JsonObject *l = json_array_get_object_element (levels, c);
    JsonArray *p = arr (l, "peak"), *r = arr (l, "rms");
    gdouble peak = -INFINITY, power = 0;
    guint k, n = json_array_get_length (r);

    for (k = 0; k < n; k++) {
      JsonNode *pv = json_array_get_element (p, k);
      JsonNode *rv = json_array_get_element (r, k);

      if (!JSON_NODE_HOLDS_NULL (pv))
        peak = MAX (peak, json_node_get_double (pv));
      if (!JSON_NODE_HOLDS_NULL (rv))
        power += pow (10, json_node_get_double (rv) / 10);
    }
    g_print ("  %-4s ", json_array_get_string_element (positions, c));
    if (isinf (peak))
      g_print ("no signal");
    else
      /* + 0.0 and the rounding: no "-0.0" for a peak just under 0 dB. */
      g_print ("peak %.1f dBFS, RMS %.1f dBFS", peak > -0.05 ? 0.0 : peak,
          10 * log10 (power / n) > -0.05 ? 0.0 : 10 * log10 (power / n));
    g_print (", clipped %" G_GINT64_FORMAT, inum (l, "clipped_total"));
    if (has_number (l, "silent_for")) {
      gchar *t = span_text (num (l, "silent_for"));

      g_print (", silent for %s%s", t,
          json_object_get_boolean_member_with_default (l, "digital_silence",
              FALSE) ? " (digital silence: every sample 0)" : "");
      g_free (t);
    }
    g_print ("\n");
  }
}

static void
print_picture (JsonNode * video)
{
  JsonObject *v = obj (video), *p;

  if (v == NULL)
    return;
  if (str (v, "unavailable")) {
    g_print ("Picture: %s\n", str (v, "unavailable"));
    return;
  }
  g_print ("Picture: %" G_GINT64_FORMAT "x%" G_GINT64_FORMAT " %s",
      inum (v, "width"), inum (v, "height"), str (v, "format"));
  p = child_obj (v, "picture");
  if (p == NULL) {
    g_print (", no frame while watching\n");
    return;
  }
  g_print ("; brightness avg %.0f %%, max %.0f %%%s", num (p,
          "brightness_avg") * 100, num (p, "brightness_max") * 100,
      json_object_get_boolean_member_with_default (p, "black", FALSE) ?
      " (black)" : "");
  if (num (p, "unchanged_for") >= 1.5e9) {
    gchar *t = span_text (num (p, "unchanged_for"));

    g_print ("; unchanged for %s", t);
    g_free (t);
  } else {
    g_print ("; changing");
  }
  g_print ("\n");
}

/* What the pad's buffers carried: one line per kind, its newest fields and
 * how often. */
static void
print_metadata (JsonNode * metadata)
{
  JsonArray *items = arr (obj (metadata), "items");
  guint i;

  if (items == NULL || json_array_get_length (items) == 0)
    return;
  g_print ("Metadata:\n");
  for (i = 0; i < json_array_get_length (items); i++) {
    JsonObject *item = json_array_get_object_element (items, i);
    JsonObject *fields = child_obj (item, "fields");
    GList *keys = fields ? json_object_get_members (fields) : NULL, *k;
    GString *line = g_string_new (NULL);
    gdouble ago = num (item, "seen_ago");
    /* A stream that is metadata: every buffer is one, its rate says how
     * often. */
    static const gchar *streams[] = { "klv", "id3", "onvif",
      "captions-stream", "subtitles", NULL
    };
    gboolean stream = g_strv_contains (streams, str (item, "kind"));
    const gchar *per_second = fields ? str (fields, "rate") : NULL;

    if (per_second && !g_str_has_suffix (per_second, "/s"))
      per_second = NULL;

    /* Kinds in a column; a longer one still has a space after it. */
    g_string_append_printf (line, "  %-13s ", str (item, "kind"));
    for (k = keys; k; k = k->next) {
      JsonNode *v = json_object_get_member (fields, k->data);

      /* "timecode 01:02:03:04", not "timecode timecode …". */
      gboolean named = g_strcmp0 (k->data, str (item, "kind")) != 0;

      if (stream && g_strcmp0 (k->data, "rate") == 0)
        continue;

      g_string_append_printf (line, "%s%s%s%s", k == keys ? "" : ", ",
          named ? (const gchar *) k->data : "", named ? " " : "",
          !JSON_NODE_HOLDS_NULL (v) ? json_node_get_string (v) :
          g_str_equal (k->data, "decoded") ? "not available" : "none");
    }
    g_list_free (keys);
    if (ago > 1.5e9 || inum (item, "recent") == 0) {
      gchar *t = span_text (ago);

      if (stream)
        g_string_append_printf (line, "  (none for %s)", t);
      else if (inum (item, "count") == 1)
        g_string_append_printf (line, "  (once, %s ago)", t);
      else
        g_string_append_printf (line, "  (last %s ago, in %" G_GINT64_FORMAT
            " buffers)", t, inum (item, "count"));
      g_free (t);
    } else if (stream) {
      if (per_second)
        g_string_append_printf (line, "  (%.*s a second)",
            (gint) strlen (per_second) - 2, per_second);
      else
        g_string_append_printf (line, "  (%" G_GINT64_FORMAT " so far)",
            inum (item, "count"));
    } else if (inum (item, "recent") == inum (item, "recent_of")) {
      g_string_append (line, "  (in every buffer)");
    } else {
      g_string_append_printf (line, "  (in %" G_GINT64_FORMAT " of the last %"
          G_GINT64_FORMAT " buffers)", inum (item, "recent"), inum (item,
              "recent_of"));
    }
    g_print ("%s\n", line->str);
    g_string_free (line, TRUE);
  }
}

/* The pad called name (element:pad or its path), or NULL, said why. */
static JsonObject *
find_one_pad (Status * s, const gchar * name)
{
  JsonArray *pipelines = arr (obj (s->graph), "pipelines");
  GPtrArray *found = g_ptr_array_new ();
  JsonObject *p;
  guint i;

  /* A recording that ended after its pipelines: as last seen. */
  if (s->recording && s->seen_graph && (pipelines == NULL ||
          json_array_get_length (pipelines) == 0))
    pipelines = arr (obj (s->seen_graph), "pipelines");

  for (i = 0; pipelines && i < json_array_get_length (pipelines); i++)
    find_pads (json_array_get_object_element (pipelines, i), name, found);
  if (found->len != 1) {
    if (found->len == 0)
      g_printerr ("pipeline-monitor: no pad %s in %s (give element:pad or "
          "its path)\n", name, s->source);
    else {
      g_printerr ("pipeline-monitor: %u pads named %s; give the path:\n",
          found->len, name);
      for (i = 0; i < found->len; i++)
        g_printerr ("  %s\n", str (g_ptr_array_index (found, i), "path"));
    }
    g_ptr_array_unref (found);
    return NULL;
  }
  p = g_ptr_array_index (found, 0);
  g_ptr_array_unref (found);
  return p;
}

static gint
print_one_pad (Status * s, const gchar * name, gboolean json)
{
  JsonObject *p = find_one_pad (s, name);
  gint64 id;
  Index x;

  if (p == NULL)
    return 2;
  id = inum (p, "id");

  if (s->recording) {
    JsonNode *e = s->pads ? entry_for (obj (s->pads), "pads", id) : NULL;

    if (json) {
      if (e) {
        gchar *text = node_text (e, FALSE);

        g_print ("%s\n", text);
        g_free (text);
      }
      return 0;
    }
    g_print ("%s\n", str (p, "path"));
    index_build (&x, s);
    print_pad (&x, p, "  ");
    index_clear (&x);
    if (e && !json_object_get_boolean_member_with_default (obj (e), "gone",
            FALSE))
      print_flow (obj (e));
    else
      g_print ("Flow: the pad was not watched while recording\n");
    {
      JsonNode *audio = s->rec_audio ? entry_for (obj (s->rec_audio),
          "audio", id) : NULL;
      JsonNode *video = s->rec_video ? entry_for (obj (s->rec_video),
          "video", id) : NULL;
      JsonNode *meta = s->rec_metadata ? entry_for (obj (s->rec_metadata),
          "metadata", id) : NULL;
      const gchar *caps = str (p, "caps");

      if (audio)
        print_audio (audio);
      else if (caps && g_str_has_prefix (caps, "audio/x-raw"))
        g_print ("Audio levels: not in this recording\n");
      if (video)
        print_picture (video);
      else if (caps && g_str_has_prefix (caps, "video/x-raw"))
        g_print ("Pictures: not in this recording (record-pictures=on "
            "keeps them)\n");
      print_metadata (meta);
    }
    return 0;
  } else {
    JsonNode *e = s->pads ? entry_for (obj (s->pads), "pads", id) : NULL;
    JsonNode *merged = merge_audio (s->audio);
    gint code = 0;

    if (s->conn == NULL) {
      g_printerr ("pipeline-monitor: could not watch %s at %s\n", name,
          s->source);
      g_clear_pointer (&merged, json_node_unref);
      return 3;
    }
    if (json) {
      gchar *text;

      if (e) {
        text = node_text (e, FALSE);
        g_print ("{\"type\":\"pads\",\"pads\":[%s]}\n", text);
        g_free (text);
      }
      if (merged) {
        text = node_text (merged, FALSE);
        g_print ("{\"type\":\"audio\",\"audio\":[%s]}\n", text);
        g_free (text);
      }
      if (s->video) {
        text = node_text (s->video, FALSE);
        g_print ("{\"type\":\"video\",\"video\":[%s]}\n", text);
        g_free (text);
      }
      if (s->metadata) {
        text = node_text (s->metadata, FALSE);
        g_print ("{\"type\":\"metadata\",\"metadata\":[%s]}\n", text);
        g_free (text);
      }
    } else {
      if (s->window_ms > 0)
        g_print ("%s, watched for %.1f s\n", str (p, "path"),
            s->window_ms / 1000.0);
      else
        g_print ("%s, the last second (until Ctrl+C)\n", str (p, "path"));
      index_build (&x, s);
      print_pad (&x, p, "  ");
      index_clear (&x);
      if (e && json_object_get_boolean_member_with_default (obj (e), "gone",
              FALSE)) {
        g_print ("The pad is gone\n");
        code = 3;
      } else if (e) {
        print_flow (obj (e));
      } else {
        g_print ("Flow: no values while watching\n");
      }
      print_audio (merged);
      print_picture (s->video);
      print_metadata (s->metadata);
    }
    g_clear_pointer (&merged, json_node_unref);
    return code;
  }
}

/* Caps or a structure in short: without the types of values, at most 100
 * letters; how many structures when there are more. */
static gchar *
short_structure (const gchar * text)
{
  static GRegex *types;
  gchar **parts, *plain, *out;
  guint n;

  if (text == NULL)
    return g_strdup ("");
  if (g_once_init_enter (&types))
    g_once_init_leave (&types, g_regex_new ("\\((string|int|fraction|"
            "boolean|uint|double|guint64|gint64|GstFormat|bitmask)\\)", 0, 0,
            NULL));
  parts = g_strsplit (text, "; ", -1);
  n = g_strv_length (parts);
  /* An event's or query's own name says nothing the line does not. */
  if (g_str_has_prefix (parts[0], "GstEvent") ||
      g_str_has_prefix (parts[0], "GstQuery")) {
    const gchar *comma = strchr (parts[0], ',');

    memmove (parts[0], comma ? comma + 2 : "", strlen (comma ? comma + 2 :
            "") + 1);
  }
  g_strchomp (parts[0]);
  if (g_str_has_suffix (parts[0], ";"))
    parts[0][strlen (parts[0]) - 1] = '\0';
  plain = g_regex_replace_literal (types, parts[0], -1, 0, "", 0, NULL);
  if (g_utf8_strlen (plain, -1) > 100) {
    gchar *cut = g_utf8_substring (plain, 0, 99);

    g_free (plain);
    plain = g_strconcat (cut, "…", NULL);
    g_free (cut);
  }
  out = n > 1 ? g_strdup_printf ("%s … (%u structures)", plain, n) :
      g_strdup (plain);
  g_free (plain);
  g_strfreev (parts);
  return out;
}

/* An event or query at a pad, in short. */
static gchar *
event_detail (JsonObject * e)
{
  JsonObject *i = child_obj (e, "info");
  const gchar *type = str (e, "type");
  gboolean query = g_strcmp0 (str (e, "what"), "query") == 0;

  if (g_strcmp0 (type, "segment") == 0 && i) {
    gchar *start = span_text (num (i, "start")), *stop = has_number (i,
        "stop") ? span_text (num (i, "stop")) : g_strdup ("∞");
    gchar *text = g_strdup_printf ("%s, %s – %s", str (i, "format"), start,
        stop);

    g_free (start);
    g_free (stop);
    return text;
  }
  if (g_strcmp0 (type, "seek") == 0 && i) {
    gchar *start = has_number (i, "start") ? span_text (num (i, "start")) :
        g_strdup ("?");
    gchar *text = g_strdup_printf ("to %s", start);

    g_free (start);
    return text;
  }
  if (g_strcmp0 (type, "qos") == 0 && i && has_number (i, "diff")) {
    gdouble diff = num (i, "diff");
    gchar *span = span_text (fabs (diff));
    gchar *text = g_strdup_printf ("%s, %s %s", str (i, "type"), span,
        diff > 0 ? "late" : "early");

    g_free (span);
    return text;
  }
  if (query && g_strcmp0 (type, "latency") == 0 && i &&
      json_object_has_member (i, "live")) {
    gchar *min = span_text (num (i, "min")), *max = has_number (i, "max") ?
        span_text (num (i, "max")) : g_strdup ("∞");
    gchar *text = g_strdup_printf ("%s, %s – %s",
        json_object_get_boolean_member_with_default (i, "live", FALSE) ?
        "live" : "not live", min, max);

    g_free (min);
    g_free (max);
    return text;
  }
  return short_structure (str (e, "text"));
}

/* What was on the pad before it was watched, then by the time shown (a
 * repeat moves to its latest). */
static gint
older_entry_first (gconstpointer a, gconstpointer b)
{
  JsonObject *x = obj (*(JsonNode **) a), *y = obj (*(JsonNode **) b);
  gboolean sx = json_object_get_boolean_member_with_default (x, "sticky",
      FALSE);
  gboolean sy = json_object_get_boolean_member_with_default (y, "sticky",
      FALSE);
  gint64 tx = inum (x, "last"), ty = inum (y, "last");

  if (sx != sy)
    return sx ? -1 : 1;
  if (tx != ty)
    return tx < ty ? -1 : 1;
  return inum (x, "id") < inum (y, "id") ? -1 : 1;
}

/* The events and queries seen at the pad (id), oldest first; the last
 * max of them (0: all). */
static void
print_events (Status * s, gint64 pad, gboolean json, guint max)
{
  GPtrArray *list = g_ptr_array_new ();
  gchar *prefix = g_strdup_printf ("%" G_GINT64_FORMAT "/", pad);
  GHashTableIter iter;
  gpointer key, value;
  guint i;

  g_hash_table_iter_init (&iter, s->events);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (g_str_has_prefix (key, prefix))
      g_ptr_array_add (list, value);
  g_ptr_array_sort (list, older_entry_first);
  if (json) {
    g_print ("{\"type\":\"pad-events\",\"pads\":[{\"pad\":%" G_GINT64_FORMAT
        ",\"entries\":[", pad);
    for (i = 0; i < list->len; i++) {
      gchar *text = node_text (g_ptr_array_index (list, i), FALSE);

      g_print ("%s%s", i ? "," : "", text);
      g_free (text);
    }
    g_print ("]}]}\n");
  } else if (list->len == 0) {
    g_print ("Events and queries: none seen\n");
  } else {
    g_print ("Events and queries%s:\n", max && list->len > max ?
        " (the last ones)" : "");
    for (i = max && list->len > max ? list->len - max : 0; i < list->len;
        i++) {
      JsonObject *e = obj (g_ptr_array_index (list, i));
      gboolean query = g_strcmp0 (str (e, "what"), "query") == 0;
      gboolean refused = query && json_object_has_member (e, "ok") &&
          !json_object_get_boolean_member (e, "ok");
      gint64 at = inum (e, "last");
      gchar *day = wall_text (at);
      gchar *when = json_object_get_boolean_member_with_default (e, "sticky",
          FALSE) ? g_strdup ("before    ") : g_strdup_printf ("%s.%d", day,
          (gint) (at % G_USEC_PER_SEC / 100000));
      gchar *detail = event_detail (e);
      gchar *count = inum (e, "count") > 1 ? g_strdup_printf (" ×%"
          G_GINT64_FORMAT, inum (e, "count")) : g_strdup ("");

      g_print ("  %s %s %s%s%s%s%s%s\n", when, g_strcmp0 (str (e, "dir"),
              "up") == 0 ? "↑" : "↓", str (e, "type"), query ? " query" : "",
          refused ? " refused" : "", *detail ? ": " : "", detail, count);
      g_free (count);
      g_free (detail);
      g_free (when);
      g_free (day);
    }
  }
  g_ptr_array_unref (list);
  g_free (prefix);
}

static void
print_json (Status * s)
{
  JsonNode *nodes[] = { s->hello, s->graph, s->levels, s->findings, s->perf };
  GPtrArray *entries = log_entries (s, NULL);
  JsonBuilder *b = json_builder_new ();
  JsonNode *log;
  gchar *text;
  guint i;

  for (i = 0; i < G_N_ELEMENTS (nodes); i++) {
    if (nodes[i] == NULL)
      continue;
    text = node_text (nodes[i], FALSE);
    g_print ("%s\n", text);
    g_free (text);
  }
  json_builder_begin_object (b);
  json_builder_set_member_name (b, "type");
  json_builder_add_string_value (b, "log");
  json_builder_set_member_name (b, "entries");
  json_builder_begin_array (b);
  for (i = 0; i < entries->len; i++)
    json_builder_add_value (b, json_node_copy (g_ptr_array_index (entries,
                i)));
  json_builder_end_array (b);
  json_builder_end_object (b);
  log = json_builder_get_root (b);
  text = node_text (log, FALSE);
  g_print ("%s\n", text);
  g_free (text);
  json_node_unref (log);
  g_object_unref (b);
  g_ptr_array_unref (entries);
}

typedef struct
{
  gboolean graph, json, watch, events;
  gint log;
  gint64 for_ms;
  gchar *element, *pad, *url, *at;
} Options;

/* One program or recording, as asked; the exit code it gives. */
static gint
show (Status * s, Options * o)
{
  gint errors = count_errors (s);

  if (o->pad && o->events) {
    JsonObject *p = find_one_pad (s, o->pad);

    if (p == NULL)
      return 2;
    if (!o->json) {
      print_header (s);
      g_print ("%s%s\n", str (p, "path"), s->recording ? "" : s->window_ms >
          0 ? ", watched" : " (until Ctrl+C)");
    }
    /* Until stopped the screen shows the newest. */
    print_events (s, inum (p, "id"), o->json, !s->recording &&
        s->window_ms == 0 ? 30 : 0);
    return errors ? 1 : 0;
  }
  if (o->pad) {
    gint code;

    if (!o->json)
      print_header (s);
    code = print_one_pad (s, o->pad, o->json);
    return code ? code : errors ? 1 : 0;
  }
  if (o->json) {
    print_json (s);
    return errors ? 1 : 0;
  }
  print_header (s);
  if (o->element)
    return print_element (s, o->element) ? 2 : errors ? 1 : 0;
  if (o->graph) {
    print_graph (s);
    return errors ? 1 : 0;
  }
  if (o->log >= 0) {
    print_log (s, o->log);
    return errors ? 1 : 0;
  }
  print_pipelines (s);
  print_sinks (s);
  print_sync (s);
  print_performance (s);
  print_problems (s, NULL, "");
  print_log_summary (s);
  return errors ? 1 : 0;
}

/* The programs found (in port order), each a Status. */
static GPtrArray *
find_programs (const gchar * url)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      status_free);
  gint port;

  if (url) {
    /* http://host:port/?token=...: the address, and the token kept for
     * every request. */
    gchar *plain = g_strdup (url), *mark = strstr (plain, "?token=");
    gchar *base;
    Status *s;

    if (mark != NULL) {
      g_free (token);
      token = g_strdup (mark + strlen ("?token="));
      *mark = '\0';
    }
    base = g_str_has_suffix (plain, "/") ? g_strdup (plain) :
        g_strconcat (plain, "/", NULL);
    g_free (plain);
    s = read_program (base);

    if (s)
      g_ptr_array_add (found, s);
    g_free (base);
    return found;
  }
  for (port = FIRST_PORT; port < FIRST_PORT + PORTS; port++) {
    gchar *base = g_strdup_printf ("http://127.0.0.1:%d/", port);
    Status *s = read_program (base);

    if (s)
      g_ptr_array_add (found, s);
    g_free (base);
  }
  return found;
}

/* --pad until stopped: each program's pad, over the last second. */
static void
show_pads (GPtrArray * programs, gpointer data)
{
  Options *o = data;
  guint i;

#ifdef G_OS_UNIX
  if (isatty (1) && !o->json)
    g_print ("\033[H\033[2J");
#endif
  for (i = 0; i < programs->len; i++) {
    Status *s = g_ptr_array_index (programs, i);

    if (i > 0 && !o->json)
      g_print ("\n");
    show (s, o);
    g_ptr_array_set_size (s->audio, 0);
  }
  fflush (stdout);
}

static gint
show_programs (Options * o)
{
  GPtrArray *programs = find_programs (o->url);
  gint code = 0;
  guint i;

  if (programs->len == 0) {
    if (o->url && refused)
      g_printerr ("pipeline-monitor: the program at %s needs its token: give "
          "the address it printed, with ?token=...\n", o->url);
    else if (o->url)
      g_printerr ("pipeline-monitor: no program with the tracer answers at "
          "%s\n", o->url);
    else
      g_printerr ("pipeline-monitor: no program with the tracer found on "
          "ports %d-%d (run it with GST_TRACERS=pipeline-monitor, or give "
          "--url)\n", FIRST_PORT, FIRST_PORT + PORTS - 1);
    g_ptr_array_unref (programs);
    return 3;
  }
  if (o->pad || o->for_ms > 0) {
    /* The pad's id from the graph read now, then followed. */
    for (i = 0; o->pad && i < programs->len;) {
      Status *s = g_ptr_array_index (programs, i);
      JsonObject *p = find_one_pad (s, o->pad);

      if (p) {
        s->pad = inum (p, "id");
        i++;
      } else {
        code = 2;
        g_ptr_array_remove_index (programs, i);
      }
    }
    if (programs->len == 0) {
      g_ptr_array_unref (programs);
      return code;
    }
    follow (programs, o->for_ms, show_pads, o);
    if (o->for_ms == 0) {
      g_printerr ("pipeline-monitor: the program ended\n");
      g_ptr_array_unref (programs);
      return 3;
    }
    for (i = 0; i < programs->len;) {
      Status *s = g_ptr_array_index (programs, i);

      if (s->conn) {
        i++;
        continue;
      }
      g_printerr ("pipeline-monitor: could not follow the program at %s\n",
          s->source);
      code = MAX (code, 3);
      g_ptr_array_remove_index (programs, i);
    }
  }
  for (i = 0; i < programs->len; i++) {
    gint c;

    if (i > 0 && !o->json)
      g_print ("\n");
    c = show (g_ptr_array_index (programs, i), o);
    code = MAX (code, c);
  }
  g_ptr_array_unref (programs);
  return code;
}

/* UTF-8 as it is: g_print would turn what a non-UTF-8 locale cannot show
 * into "?", and assistants' shells often run in the C locale. A Windows
 * console shows its own code page, so it gets the text as UTF-16; a pipe or
 * a file still gets UTF-8. */
static void
write_utf8 (FILE * stream, const gchar * text)
{
#ifdef G_OS_WIN32
  HANDLE handle = GetStdHandle (stream == stderr ? STD_ERROR_HANDLE :
      STD_OUTPUT_HANDLE);
  DWORD mode;

  if (handle != INVALID_HANDLE_VALUE && GetConsoleMode (handle, &mode)) {
    glong n = 0;
    gunichar2 *wide = g_utf8_to_utf16 (text, -1, NULL, &n, NULL);

    if (wide != NULL) {
      DWORD written;

      fflush (stream);
      WriteConsoleW (handle, wide, (DWORD) n, &written, NULL);
      g_free (wide);
      return;
    }
  }
#endif
  fputs (text, stream);
}

static void
print_utf8 (const gchar * text)
{
  write_utf8 (stdout, text);
}

static void
printerr_utf8 (const gchar * text)
{
  write_utf8 (stderr, text);
}

static const gchar *usage =
    "[FILE.jsonl]\n\n"
    "What pipeline-monitor sees, as text: every running program with the\n"
    "tracer (ports 8765-8774, or --url), or a recording.\n\n"
    "Exit code: 0, or 1 when an error was found; 2 wrong use; 3 nothing to\n"
    "read.";

gint
pm_status_main (gint argc, gchar ** argv)
{
  Options o = { 0, };
  gchar *log_text = NULL, *for_text = NULL, *ignore_text = NULL;
  gboolean log_flag = FALSE;
  GOptionEntry entries[] = {
    {"graph", 0, 0, G_OPTION_ARG_NONE, &o.graph,
        "Every element, its pads, links and caps", NULL},
    {"element", 0, 0, G_OPTION_ARG_STRING, &o.element,
          "One element (name or path): pads, queue, changed properties, "
          "problems, log", "NAME"},
    {"pad", 0, 0, G_OPTION_ARG_STRING, &o.pad,
          "One pad (element:pad or its path): its flow, audio levels or "
          "what the picture shows, and the metadata its buffers carry, "
          "each second until Ctrl+C (or --for)",
        "PAD"},
    {"events", 0, 0, G_OPTION_ARG_NONE, &o.events,
          "With --pad: the events and queries that passed it (since it was "
          "watched)", NULL},
    {"log", 0, 0, G_OPTION_ARG_NONE, &log_flag,
        "The errors and warnings logged", NULL},
    {"last", 0, 0, G_OPTION_ARG_STRING, &log_text,
        "With --log, only the last N entries", "N"},
    {"for", 0, 0, G_OPTION_ARG_STRING, &for_text,
          "Follow the program this long (5, 1:30), then print what happened "
          "meanwhile: problems seen, errors and warnings, the highest queue "
          "fill", "SECONDS"},
    {"watch", 0, 0, G_OPTION_ARG_NONE, &o.watch,
        "Again every second, until Ctrl+C", NULL},
    {"json", 0, 0, G_OPTION_ARG_NONE, &o.json,
        "The plugin's own messages, one JSON object per line", NULL},
    {"url", 0, 0, G_OPTION_ARG_STRING, &o.url,
        "A program at this address (e.g. http://127.0.0.1:8765/)", "URL"},
    {"at", 0, 0, G_OPTION_ARG_STRING, &o.at,
        "In a recording: the state at this time from its start (12.5, "
        "1:02.5)", "TIME"},
    {"ignore", 0, 0, G_OPTION_ARG_STRING, &ignore_text,
          "Leave out these problems, also from the exit code: a kind, or a "
          "kind at an element (frozen:display), joined by +", "PROBLEMS"},
    {NULL, 0, 0, 0, NULL, NULL, NULL}
  };
  GOptionContext *context = g_option_context_new (usage);
  GError *error = NULL;
  gint code;

  g_set_print_handler (print_utf8);
  g_set_printerr_handler (printerr_utf8);
  /* The name in --help. */
  g_set_prgname ("pipeline-monitor status");
  g_option_context_add_main_entries (context, entries, NULL);
  if (!g_option_context_parse (context, &argc, &argv, &error)) {
    g_printerr ("pipeline-monitor: %s\n", error->message);
    g_error_free (error);
    g_option_context_free (context);
    return 2;
  }
  g_option_context_free (context);
  o.log = -1;
  if (log_flag)
    o.log = log_text ? atoi (log_text) : 0;
  if (ignore_text) {
    gchar *bad;

    ignore = pm_ignore_new (ignore_text, &bad);
    if (bad != NULL) {
      g_printerr ("pipeline-monitor: --ignore: cannot read %s (KIND or "
          "KIND:ELEMENT, joined by +; KIND a kind of problem, as a "
          "problem's id begins: frozen, clipping…)\n", bad);
      g_free (bad);
      return 2;
    }
  }
  if (for_text) {
    gdouble seconds = parse_time (for_text);

    if (seconds <= 0) {
      g_printerr ("pipeline-monitor: --for takes a time such as 5 or "
          "1:30\n");
      return 2;
    }
    o.for_ms = MAX ((gint64) (seconds * 1000), 1);
  }
  if (argc > 2 || (argc == 2 && (o.url || o.watch || for_text)) ||
      (o.at && argc != 2) || (log_text && !log_flag) ||
      (log_text && atoi (log_text) <= 0) || (for_text && o.watch) ||
      (o.pad && (o.element || o.graph || log_flag)) || (o.events && !o.pad)) {
    g_printerr ("pipeline-monitor: see pipeline-monitor status --help\n");
    return 2;
  }

  if (argc == 2) {
    gdouble at = o.at ? parse_time (o.at) : -1;
    Status *s;

    if (o.at && at < 0) {
      g_printerr ("pipeline-monitor: --at takes a time such as 12.5 or "
          "1:02.5\n");
      return 2;
    }
    if (g_str_has_suffix (argv[1], ".dot")) {
      g_printerr ("pipeline-monitor: status reads recordings; to see a .dot "
          "file, use pipeline-monitor open %s\n", argv[1]);
      return 2;
    }
    s = read_recording (argv[1], at, &error);
    if (s == NULL) {
      g_printerr ("pipeline-monitor: cannot read %s: %s\n", argv[1],
          error->message);
      g_error_free (error);
      return 3;
    }
    code = show (s, &o);
    status_free (s);
    return code;
  }

  if (!o.watch || o.pad)
    return show_programs (&o);
  /* Until Ctrl+C: no exit code to give. */
  for (;;) {
#ifdef G_OS_UNIX
    if (isatty (1))
      g_print ("\033[H\033[2J");
#endif
    show_programs (&o);
    fflush (stdout);
    g_usleep (G_USEC_PER_SEC);
  }
}
