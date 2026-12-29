/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* rand_s (secure random numbers) on Windows: before any header. */
#ifdef _WIN32
#define _CRT_RAND_S
#endif
#include "pmaddons.h"
#include "pmserver.h"
#include "pmfindings.h"
#include "pmjson.h"
#include "pmlatency.h"
#include "pmperf.h"
#include "pmlevels.h"
#include "pmprops.h"
#include "pmmonitor.h"
#include "pmpadlog.h"
#include "pmrecorder.h"
#include "pmflight.h"
#include "pmui.h"

#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <glib/gstdio.h>
#include <string.h>
#ifdef G_OS_WIN32
#include <stdlib.h>
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <sys/random.h>
#include <crt_externs.h>
#endif

#define PORT_ATTEMPTS 10
/* One timer (see tick): samples every TICK_US; a reported change goes out
 * at most CHANGE_US after it, with the samples of its moment. */
#define TICK_US (250 * G_TIME_SPAN_MILLISECOND)
/* Audio levels and pictures, while pads are watched. */
#define AUDIO_TICK_MS 50
#define CHANGE_US (100 * G_TIME_SPAN_MILLISECOND)
#define MAX_COMMAND_SIZE 65536
/* record=problems: what is kept after a problem, the least time between
 * two saves, and the most memory the last seconds take. */
/* After a problem the recorder goes on this long, and again after each
 * new one (one incident, one file), up to half its span after the first:
 * memory holds at least one span, so the file keeps half a span before. */
#define FLIGHT_AFTER_US (10 * G_USEC_PER_SEC)
/* A problem gone this long counts again when it comes back. */
#define FLIGHT_REARM_US (10 * G_USEC_PER_SEC)
#define FLIGHT_MAX_BYTES (64 * 1024 * 1024)
#define UI_RESOURCE_PATH "/pipeline-monitor/ui/"

struct _PmServer
{
  PmModel *model;
  PmMonitor *monitor;
  PmLatency *latency;
  PmPerf *perf;
  PmFindings *findings;
  gchar *ui_dir;
  guint requested_port;
  guint port;
  gchar *url;
  /* Where it listens (NULL: 127.0.0.1); beyond localhost (remote), every
   * request needs token, unless it is NULL there (token=none). */
  gchar *address;
  gboolean remote;
  gchar *token;
  /* Listening on all addresses: the link with the machine's name, besides
   * the one with its address. The address, when it is a public one. */
  gchar *name_url;
  gchar *public_address;
  /* Secrets in properties, the log and problems shown as they are. */
  gboolean show_secrets;

  GThread *thread;
  GMainContext *context;
  GMainLoop *loop;

  GMutex lock;
  GCond cond;
  gboolean started;
  /* A page has connected at least once (for wait=true). */
  gboolean had_page;
  /* "bye" was sent: the program is ending. */
  gint bye_sent;
  GError *error;

  /* Server thread only */
  SoupServer *soup;
  GPtrArray *clients;
  gchar *last_graph;
  guint64 log_sent;
  /* Queue levels and pipeline times, sampled every TICK_US even without
   * clients. */
  gchar *last_levels;
  /* The body of the last "performance" message, NULL before the first. */
  gchar *last_perf;
  /* The findings last sent, to send them again only when they change. */
  gchar *last_findings;
  /* Until then the findings are not updated (monotonic µs). */
  gint64 findings_held_until;
  guint64 ticks;
  /* Watched properties: client -> set of "<element id>\n<property>". */
  GHashTable *watches;

  /* Recordings. tapping: a recording (not a snapshot) is running and gets
   * what is sent; state_thread reads all properties when one starts. */
  PmRecorder *recorder;
  gboolean tapping;
  GThread *state_thread;
  /* Set while state_thread reads; elements whose properties the running
   * recording already has (they are read once, also when added later). */
  gint state_busy;
  GHashTable *recorded;
  /* Recordings keep watched pads' pictures (record-pictures=on). */
  gint record_pictures;
  /* Whether a recording was running at the last update to the pages. */
  gboolean was_running;
  /* record=problems: the last seconds (NULL when off), and a save due at
   * flight_save_at (monotonic µs; 0: none) for flight_reason. Problems
   * already saved (or seen while saving or recording) by id, with since
   * when they are gone (0: still there); saves so far, their bytes, and
   * the most per run.
   * flight_thread reads properties for a new half. */
  PmFlight *flight;
  guint64 flight_bytes;
  gint64 flight_save_at, flight_first_at, flight_span;
  gchar *flight_reason;
  /* Its kind, for the file's name ("stalled", "error"...). */
  gchar *flight_label;
  /* The last view a page sent (its pins and charts, JSON), kept when it
   * closes: the recordings made without a page get it. */
  gchar *view;
  GHashTable *flight_seen;
  guint flight_saved, flight_max;
  guint64 flight_saved_bytes, flight_size;
  gboolean flight_full;
  GThread *flight_thread;
  gint flight_busy;
  /* Serving recordings only (the pipeline-monitor command), and the file it
   * was given, if any. */
  gboolean viewer;
  /* pin=: pads the page pins when they appear (paths), or NULL. */
  gchar **pins;
  gchar *opened;

  /* A change was reported and not sent yet; it is due at change_due. */
  gint update_scheduled;
  /* tick_lock guards tick, next_sample and change_due. */
  GMutex tick_lock;
  GSource *tick;
  GSource *audio_tick;
  gint64 next_sample;
  gint64 change_due;
  /* Set by pm_server_hold_findings, taken by the next flush; and by
   * pm_server_release_findings, taken by the next update. */
  gint hold_findings;
  gint release_findings;
};

static gboolean
host_allowed (PmServer * self, const gchar * host)
{
  gchar *ip = g_strdup_printf ("127.0.0.1:%u", self->port);
  gchar *name = g_strdup_printf ("localhost:%u", self->port);
  gboolean allowed = host != NULL && (g_ascii_strcasecmp (host, ip) == 0 ||
      g_ascii_strcasecmp (host, name) == 0);

  g_free (ip);
  g_free (name);
  return allowed;
}

/* Same length and bytes, in a time that does not depend on where they
 * differ. */
static gboolean
same_secret (const gchar * a, const gchar * b)
{
  gsize n = strlen (b), i;
  guint diff = strlen (a) != n;

  for (i = 0; i < n; i++)
    diff |= (guint) (a[i % (strlen (a) + 1)] ^ b[i]);
  return diff == 0;
}

/* The token=... of the request's query, or NULL (free it). */
static gchar *
query_token (SoupServerMessage * msg)
{
  const gchar *query = g_uri_get_query (soup_server_message_get_uri (msg));
  GHashTable *form = query ? soup_form_decode (query) : NULL;
  gchar *token = form ? g_strdup (g_hash_table_lookup (form, "token")) : NULL;

  g_clear_pointer (&form, g_hash_table_unref);
  return token;
}

/* The token from the cookie, the Authorization header or the query. */
static gboolean
token_given (PmServer * self, SoupServerMessage * msg, gboolean * by_query)
{
  SoupMessageHeaders *headers = soup_server_message_get_request_headers (msg);
  const gchar *auth = soup_message_headers_get_one (headers, "Authorization");
  const gchar *cookies = soup_message_headers_get_list (headers, "Cookie");
  gchar *token;
  gboolean given = FALSE;

  *by_query = FALSE;
  if (auth && g_str_has_prefix (auth, "Bearer ") &&
      same_secret (auth + strlen ("Bearer "), self->token))
    return TRUE;
  if (cookies) {
    gchar **parts = g_strsplit (cookies, ";", -1);

    for (guint i = 0; parts[i] && !given; i++) {
      gchar *part = g_strstrip (parts[i]);

      given = g_str_has_prefix (part, "pm_token=") &&
          same_secret (part + strlen ("pm_token="), self->token);
    }
    g_strfreev (parts);
    if (given)
      return TRUE;
  }
  token = query_token (msg);
  given = token != NULL && same_secret (token, self->token);
  *by_query = given;
  g_free (token);
  return given;
}

/* Remote without a token: Host must name this machine (an address, or its
 * name), so that another site's name pointed at it (DNS rebinding) is
 * refused. */
static gboolean
host_is_this_machine (const gchar * host)
{
  gchar *name = g_strdup (host);
  gchar *colon = name[0] == '[' ? strchr (name, ']') : strrchr (name, ':');
  const gchar *self_name = g_get_host_name ();
  gchar *local = g_strconcat (self_name, ".local", NULL);
  gboolean ok;

  if (name[0] == '[') {
    if (colon)
      *colon = '\0';
    memmove (name, name + 1, strlen (name));
  } else if (colon) {
    *colon = '\0';
  }
  ok = g_hostname_is_ip_address (name) ||
      g_ascii_strcasecmp (name, "localhost") == 0 ||
      g_ascii_strcasecmp (name, self_name) == 0 ||
      g_ascii_strcasecmp (name, local) == 0;
  g_free (local);
  g_free (name);
  return ok;
}

/* Only pages served by this server may talk to it: a browser's Origin
 * must be the page's own. Non-browser clients send no Origin. Local: the
 * Host check stops DNS rebinding. Remote: the token does, or (with
 * token=none) Host must name this machine. */
static gboolean
request_allowed (PmServer * self, SoupServerMessage * msg,
    gboolean * by_query)
{
  SoupMessageHeaders *headers = soup_server_message_get_request_headers (msg);
  const gchar *origin = soup_message_headers_get_one (headers, "Origin");
  const gchar *host = soup_message_headers_get_one (headers, "Host");

  *by_query = FALSE;
  if (!self->remote) {
    if (!host_allowed (self, host))
      return FALSE;
    if (origin == NULL)
      return TRUE;
    return g_str_has_prefix (origin, "http://")
        && host_allowed (self, origin + strlen ("http://"));
  }
  if (host == NULL)
    return FALSE;
  if (origin != NULL && !(g_str_has_prefix (origin, "http://") &&
          g_ascii_strcasecmp (origin + strlen ("http://"), host) == 0))
    return FALSE;
  if (self->token == NULL)
    return host_is_this_machine (host);
  return token_given (self, msg, by_query);
}

static gboolean
check_request (PmServer * self, SoupServerMessage * msg)
{
  const gchar *method = soup_server_message_get_method (msg);
  gboolean by_query;

  if (!request_allowed (self, msg, &by_query)) {
    soup_server_message_set_status (msg, SOUP_STATUS_FORBIDDEN, NULL);
    return FALSE;
  }
  /* The link with ?token= opens the page once: the token goes into a
   * cookie, and out of the address bar and the history. */
  if (by_query && strcmp (method, "GET") == 0 &&
      strcmp (g_uri_get_path (soup_server_message_get_uri (msg)), "/") == 0) {
    SoupMessageHeaders *out = soup_server_message_get_response_headers (msg);
    gchar *cookie = g_strdup_printf ("pm_token=%s; Path=/; HttpOnly; "
        "SameSite=Strict; Max-Age=31536000", self->token);

    soup_message_headers_append (out, "Set-Cookie", cookie);
    soup_server_message_set_redirect (msg, SOUP_STATUS_FOUND, "/");
    g_free (cookie);
    return FALSE;
  }
  if (strcmp (method, "GET") != 0 && strcmp (method, "HEAD") != 0) {
    soup_server_message_set_status (msg, SOUP_STATUS_METHOD_NOT_ALLOWED, NULL);
    return FALSE;
  }
  return TRUE;
}

static void
set_response (SoupServerMessage * msg, const gchar * content_type,
    GBytes * body)
{
  gsize size;
  gconstpointer data = g_bytes_get_data (body, &size);

  soup_message_headers_replace (soup_server_message_get_response_headers (msg),
      "Cache-Control", "no-cache");
  soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
  soup_server_message_set_response (msg, content_type, SOUP_MEMORY_COPY, data,
      size);
}

static const gchar *
content_type_for (const gchar * path)
{
  if (g_str_has_suffix (path, ".html"))
    return "text/html; charset=utf-8";
  if (g_str_has_suffix (path, ".js"))
    return "text/javascript; charset=utf-8";
  if (g_str_has_suffix (path, ".css"))
    return "text/css; charset=utf-8";
  if (g_str_has_suffix (path, ".svg"))
    return "image/svg+xml";
  if (g_str_has_suffix (path, ".json"))
    return "application/json";
  return NULL;
}

/* Plain relative paths only: no "..", no hidden files, no empty parts. */
static gboolean
ui_path_valid (const gchar * path)
{
  gchar **parts = g_strsplit (path, "/", -1);
  gboolean valid = TRUE;
  guint i;

  for (i = 0; parts[i] != NULL && valid; i++) {
    const gchar *c;

    valid = parts[i][0] != '\0' && parts[i][0] != '.';
    for (c = parts[i]; *c != '\0' && valid; c++)
      valid = g_ascii_isalnum (*c) || *c == '.' || *c == '-' || *c == '_';
  }
  g_strfreev (parts);
  return valid;
}

static GBytes *
load_ui_file (PmServer * self, const gchar * path)
{
  gchar *contents, *filename, *resource;
  gsize size;
  GBytes *bytes = NULL;

  if (self->ui_dir != NULL) {
    filename = g_build_filename (self->ui_dir, path, NULL);
    if (g_file_get_contents (filename, &contents, &size, NULL))
      bytes = g_bytes_new_take (contents, size);
    g_free (filename);
    return bytes;
  }

  if (pm_ui_get_resource () == NULL)
    return NULL;
  resource = g_strconcat (UI_RESOURCE_PATH, path, NULL);
  bytes = g_resource_lookup_data (pm_ui_get_resource (), resource,
      G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
  g_free (resource);
  return bytes;
}

static void
handle_ui (SoupServer * soup, SoupServerMessage * msg, const char *path,
    GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;
  const gchar *file = strcmp (path, "/") == 0 ? "index.html" : path + 1;
  const gchar *content_type = content_type_for (file);
  GBytes *body;

  if (!check_request (self, msg))
    return;
  if (content_type == NULL || !ui_path_valid (file)
      || (body = load_ui_file (self, file)) == NULL) {
    soup_server_message_set_status (msg, SOUP_STATUS_NOT_FOUND, NULL);
    return;
  }
  set_response (msg, content_type, body);
  g_bytes_unref (body);
}

static void
set_json_response (SoupServerMessage * msg, gchar * json)
{
  soup_message_headers_replace (soup_server_message_get_response_headers (msg),
      "Cache-Control", "no-store");
  soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
  soup_server_message_set_response (msg, "application/json", SOUP_MEMORY_TAKE,
      json, strlen (json));
}

/* Messages that can hold secrets: property values, and texts with URIs
 * (an answer to a URI query is the element's location). */
static gboolean
may_hold_secrets (const gchar * text)
{
  return g_str_has_prefix (text, "{\"type\":\"properties\"") ||
      g_str_has_prefix (text, "{\"type\":\"log\"") ||
      g_str_has_prefix (text, "{\"type\":\"findings\"") ||
      g_str_has_prefix (text, "{\"type\":\"pad-events\"");
}

/* text as it may be shown: secrets hidden unless secrets=show. Takes it. */
static gchar *
shown (PmServer * self, gchar * text)
{
  gchar *hidden;

  if (self == NULL || self->show_secrets || !may_hold_secrets (text))
    return text;
  hidden = pm_recorder_hide_secrets (text);
  g_free (text);
  return hidden;
}

/* Sends message (type, body) as the answer; takes body. */
static void
set_message_response (SoupServerMessage * msg, const gchar * type,
    gchar * body)
{
  set_json_response (msg, pm_json_message (type, body));
  g_free (body);
}

/* The same, with secrets hidden unless secrets=show. */
static void
set_shown_response (PmServer * self, SoupServerMessage * msg,
    const gchar * type, gchar * body)
{
  set_json_response (msg, shown (self, pm_json_message (type, body)));
  g_free (body);
}

/* The process's own arguments (argv), or NULL: GLib does not know the
 * name when the program did not set it (a Python script). */
static gchar **
own_arguments (void)
{
#if defined(__APPLE__)
  return g_strdupv (*_NSGetArgv ());
#elif defined(G_OS_UNIX)
  gchar *text = NULL;
  gsize len = 0;
  GPtrArray *args;
  gsize i;

  if (!g_file_get_contents ("/proc/self/cmdline", &text, &len, NULL))
    return NULL;
  args = g_ptr_array_new ();
  for (i = 0; i < len; i += strlen (text + i) + 1)
    g_ptr_array_add (args, g_strdup (text + i));
  g_ptr_array_add (args, NULL);
  g_free (text);
  return (gchar **) g_ptr_array_free (args, FALSE);
#else
  return NULL;
#endif
}

/* The program's name, without a folder (it may hold the user's name): the
 * one GLib knows, else the process's; for an interpreter (python3 x.py)
 * the script's, without its extension. NULL if none (to free). */
static gchar *
program_name (void)
{
  const gchar *known = g_get_prgname ();
  gchar **args;
  gchar *name = NULL;

  if (known != NULL && *known != '\0' && *known != '<')
    return g_path_get_basename (known);
  args = own_arguments ();
  if (args != NULL && args[0] != NULL) {
    gchar *first = g_path_get_basename (args[0]);
    guint i = 1;

    /* An interpreter's options come before the script. */
    if (g_str_has_prefix (first, "python") || g_str_has_prefix (first,
            "Python")) {
      while (args[i] != NULL && args[i][0] == '-')
        i++;
      if (args[i] != NULL) {
        gchar *dot;

        g_free (first);
        first = g_path_get_basename (args[i]);
        if ((dot = strrchr (first, '.')) != NULL && dot != first)
          *dot = '\0';
      }
    }
    name = first;
  }
  g_strfreev (args);
  return name;
}

/* {"version","gstreamer","program","pid"[,"viewer"]}: what the page talks
 * to. */
static gchar *
hello_body (PmServer * self)
{
  guint major, minor, micro, nano;
  GString *json = g_string_new ("{\"version\":");
  gchar *program;

  gst_version (&major, &minor, &micro, &nano);
  pm_json_append_string (json, VERSION);
  g_string_append_printf (json, ",\"gstreamer\":\"%u.%u.%u\",\"program\":",
      major, minor, micro);
  program = program_name ();
  pm_json_append_string (json, program);
  g_free (program);
  g_string_append_printf (json, ",\"pid\":%d%s", (gint) getpid (),
      self->viewer ? ",\"viewer\":true" : "");
  if (self->pins != NULL && self->pins[0] != NULL) {
    guint i;

    g_string_append (json, ",\"pin\":[");
    for (i = 0; self->pins[i] != NULL; i++) {
      if (i > 0)
        g_string_append_c (json, ',');
      pm_json_append_string (json, self->pins[i]);
    }
    g_string_append_c (json, ']');
  }
  if (!self->viewer) {
    gchar *providers = pm_addons_json ();

    g_string_append_printf (json, ",\"providers\":%s", providers);
    g_free (providers);
  }
  g_string_append_c (json, '}');
  return g_string_free (json, FALSE);
}

static void
handle_hello (SoupServer * soup, SoupServerMessage * msg, const char *path,
    GHashTable * query, gpointer user_data)
{
  if (check_request (user_data, msg))
    set_message_response (msg, "hello", hello_body (user_data));
}

static void
handle_graph (SoupServer * soup, SoupServerMessage * msg, const char *path,
    GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;

  if (check_request (self, msg))
    set_message_response (msg, "graph", pm_model_to_json (self->model));
}

static void
handle_watched_pads (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;

  if (check_request (self, msg))
    set_message_response (msg, "watched-pads",
        pm_monitor_list_json (self->monitor));
}

static void
handle_levels (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;

  if (check_request (self, msg))
    set_message_response (msg, "levels", self->last_levels ?
        g_strdup (self->last_levels) : pm_levels_to_json (self->model));
}

/* How long a request waits for an element's property getters. */
#define PROPERTIES_TIMEOUT_US (300 * G_TIME_SPAN_MILLISECOND)

/* GET /api/opened: the file the pipeline-monitor command was given. */
static void
handle_opened (SoupServer * soup, SoupServerMessage * msg, const char *path,
    GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;
  GMappedFile *mapped;
  GBytes *bytes;

  if (!check_request (self, msg))
    return;
  mapped = self->opened ? g_mapped_file_new (self->opened, FALSE, NULL) :
      NULL;
  if (mapped == NULL) {
    soup_server_message_set_status (msg, SOUP_STATUS_NOT_FOUND, NULL);
    return;
  }
  bytes = g_mapped_file_get_bytes (mapped);
  set_response (msg, "application/jsonl", bytes);
  {
    /* Its name for the page (a .dot file is shown by it); safe characters
     * only. */
    gchar *base = g_path_get_basename (self->opened), *c, *value;

    for (c = base; *c != '\0'; c++)
      if (!g_ascii_isalnum (*c) && !strchr ("._-", *c))
        *c = '_';
    value = g_strdup_printf ("inline; filename=\"%s\"", base);
    soup_message_headers_replace (soup_server_message_get_response_headers
        (msg), "Content-Disposition", value);
    g_free (value);
    g_free (base);
  }
  g_bytes_unref (bytes);
  g_mapped_file_unref (mapped);
}

/* GET /api/recordings: the list; GET /api/recordings/<name>: the file. */
static void
handle_recordings (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;
  const gchar *prefix = "/api/recordings/";
  gchar *file, *disposition;
  GMappedFile *mapped;
  GBytes *bytes;

  if (!check_request (self, msg))
    return;
  if (g_strcmp0 (path, "/api/recordings") == 0) {
    set_message_response (msg, "recordings",
        pm_recorder_list_json (self->recorder));
    return;
  }
  file = g_str_has_prefix (path, prefix) ?
      pm_recorder_path (self->recorder, path + strlen (prefix)) : NULL;
  mapped = file ? g_mapped_file_new (file, FALSE, NULL) : NULL;
  g_free (file);
  if (mapped == NULL) {
    soup_server_message_set_status (msg, SOUP_STATUS_NOT_FOUND, NULL);
    return;
  }
  bytes = g_mapped_file_get_bytes (mapped);
  set_response (msg, "application/jsonl", bytes);
  disposition = g_strdup_printf ("attachment; filename=\"%s\"",
      path + strlen (prefix));
  soup_message_headers_replace (soup_server_message_get_response_headers
      (msg), "Content-Disposition", disposition);
  g_free (disposition);
  g_bytes_unref (bytes);
  g_mapped_file_unref (mapped);
}

/* GET /api/dot?pipeline=<id>: GStreamer's own .dot of a pipeline (or any
 * bin), all details, as a download named <name>_<STATE>_<local time>.dot. */
static void
handle_dot (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;
  const gchar *id = query ? g_hash_table_lookup (query, "pipeline") : NULL;
  guint64 bin_id = 0;
  GstElement *bin = NULL;
  gchar *dot, *name, *stamp, *disposition;
  GDateTime *now;
  GstState state;
  GBytes *bytes;
  const gchar *c;
  GString *safe;

  if (!check_request (self, msg))
    return;
  if (id != NULL)
    g_ascii_string_to_unsigned (id, 10, 1, G_MAXUINT64, &bin_id, NULL);
  if (bin_id != 0)
    bin = pm_model_get_element (self->model, bin_id);
  if (bin == NULL || !GST_IS_BIN (bin)) {
    if (bin != NULL)
      gst_object_unref (bin);
    soup_server_message_set_status (msg, SOUP_STATUS_NOT_FOUND, NULL);
    return;
  }
  dot = gst_debug_bin_to_dot_data (GST_BIN (bin), GST_DEBUG_GRAPH_SHOW_ALL);
  if (!self->show_secrets) {
    gchar *hidden = pm_recorder_hide_secrets_text (dot);

    g_free (dot);
    dot = hidden;
  }
  bytes = g_bytes_new_take (dot, strlen (dot));
  set_response (msg, "text/vnd.graphviz", bytes);
  /* Element names may hold any character: the file name keeps safe ones. */
  name = gst_element_get_name (bin);
  safe = g_string_new (NULL);
  for (c = name; *c != '\0'; c++)
    g_string_append_c (safe, g_ascii_isalnum (*c) || *c == '-' ||
        *c == '_' ? *c : '_');
  GST_OBJECT_LOCK (bin);
  state = GST_STATE (bin);
  GST_OBJECT_UNLOCK (bin);
  now = g_date_time_new_now_local ();
  stamp = g_date_time_format (now, "%Y%m%d-%H%M%S");
  disposition = g_strdup_printf ("attachment; filename=\"%s_%s_%s.dot\"",
      safe->str, gst_element_state_get_name (state), stamp);
  g_free (stamp);
  g_date_time_unref (now);
  soup_message_headers_replace (soup_server_message_get_response_headers
      (msg), "Content-Disposition", disposition);
  g_free (disposition);
  g_string_free (safe, TRUE);
  g_free (name);
  g_bytes_unref (bytes);
  gst_object_unref (bin);
}

/* GET /api/properties?element=<id>: all readable properties of an element. */
static void
handle_properties (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;
  const gchar *id = query ? g_hash_table_lookup (query, "element") : NULL;
  guint64 element_id = 0;
  GstElement *element = NULL;

  if (!check_request (self, msg))
    return;
  if (id != NULL)
    g_ascii_string_to_unsigned (id, 10, 1, G_MAXUINT64, &element_id, NULL);
  if (element_id != 0)
    element = pm_model_get_element (self->model, element_id);
  if (element == NULL) {
    soup_server_message_set_status (msg, SOUP_STATUS_NOT_FOUND, NULL);
    return;
  }
  {
    gchar *props = pm_props_read (element, NULL, PROPERTIES_TIMEOUT_US);
    GString *json = g_string_new (NULL);
    gboolean live;
    GstClockTime min, max;

    /* As in a "properties" message, with the latency the element reports,
     * for its details. */
    gchar *element_path = pm_model_path (self->model, element_id);

    g_string_append_printf (json, "{\"elements\":[{\"element\":%"
        G_GUINT64_FORMAT ",", element_id);
    pm_json_append_member_string (json, "path", element_path);
    g_free (element_path);
    g_string_append_len (json, props + 1, strlen (props) - 2);
    if (pm_latency_reported (element, &live, &min, &max)) {
      g_string_append_printf (json, ",\"reported\":{\"live\":%s,\"min\":%"
          G_GUINT64_FORMAT, live ? "true" : "false", min);
      if (GST_CLOCK_TIME_IS_VALID (max))
        g_string_append_printf (json, ",\"max\":%" G_GUINT64_FORMAT, max);
      else
        g_string_append (json, ",\"max\":null");
      g_string_append_c (json, '}');
    }
    g_string_append (json, "}]}");
    g_free (props);
    set_shown_response (self, msg, "properties", g_string_free (json,
            FALSE));
  }
  gst_object_unref (element);
}

static void
handle_findings (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;

  if (check_request (self, msg))
    set_shown_response (self, msg, "findings", g_strdup (self->last_findings
            ? self->last_findings : "{\"findings\":[]}"));
}

/* GET /api/performance: the last CPU and memory sample (once a second). */
static void
handle_performance (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;

  if (!check_request (self, msg))
    return;
  if (self->last_perf == NULL) {
    soup_server_message_set_status (msg, SOUP_STATUS_NOT_FOUND, NULL);
    return;
  }
  set_message_response (msg, "performance", g_strdup (self->last_perf));
}

static void
handle_log (SoupServer * soup, SoupServerMessage * msg, const char *path,
    GHashTable * query, gpointer user_data)
{
  PmServer *self = user_data;

  if (check_request (self, msg))
    set_shown_response (self, msg, "log", pm_model_log_to_json (self->model,
            0, NULL));
}

/* Runs before the WebSocket handshake; setting a status rejects it. */
static void
handle_ws_request (SoupServer * soup, SoupServerMessage * msg,
    const char *path, GHashTable * query, gpointer user_data)
{
  check_request (user_data, msg);
}


/* To a page, secrets hidden unless secrets=show (the server is kept on the
 * connection). */
static void
send_text (SoupWebsocketConnection * conn, const gchar * text)
{
  PmServer *self = g_object_get_data (G_OBJECT (conn), "pm-server");
  gchar *out;

  if (soup_websocket_connection_get_state (conn) != SOUP_WEBSOCKET_STATE_OPEN)
    return;
  out = shown (self, g_strdup (text));
  soup_websocket_connection_send_text (conn, out);
  g_free (out);
}

static void
on_ws_message (SoupWebsocketConnection * conn, gint type, GBytes * message,
    PmServer * self);

static void
forget_client (PmServer * self, SoupWebsocketConnection * conn)
{
  g_signal_handlers_disconnect_by_data (conn, self);
  pm_monitor_remove_client (self->monitor, conn);
  pm_latency_remove_client (self->latency, conn);
  g_hash_table_remove (self->watches, conn);
}

/* Property names are made of letters, digits, '-' and '_'. */
static gboolean
valid_property_name (const gchar * name)
{
  const gchar *p;

  if (name == NULL || *name == '\0' || strlen (name) > 128)
    return FALSE;
  for (p = name; *p != '\0'; p++)
    if (!g_ascii_isalnum (*p) && *p != '-' && *p != '_')
      return FALSE;
  return TRUE;
}

static void
watch_property (PmServer * self, SoupWebsocketConnection * conn,
    gint64 element, const gchar * property, gboolean watch)
{
  GHashTable *set = g_hash_table_lookup (self->watches, conn);
  gchar *key = g_strdup_printf ("%" G_GINT64_FORMAT "\n%s", element,
      property);

  if (watch) {
    if (set == NULL) {
      set = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
      g_hash_table_insert (self->watches, conn, set);
    }
    g_hash_table_add (set, key);
  } else {
    if (set != NULL)
      g_hash_table_remove (set, key);
    g_free (key);
  }
}

static void
on_ws_closed (SoupWebsocketConnection * conn, PmServer * self)
{
  forget_client (self, conn);
  if (g_ptr_array_remove (self->clients, conn))
    g_object_unref (conn);
}

static void start_audio_tick (PmServer * self);

static void
send_stats (SoupWebsocketConnection * conn, const gchar * stats)
{
  gchar *text = pm_json_message ("pads", stats);

  send_text (conn, text);
  g_free (text);
}

/* A member that is a string, or NULL. */
static const gchar *
string_member (JsonObject * object, const gchar * name)
{
  JsonNode *node = json_object_get_member (object, name);

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
      json_node_get_value_type (node) != G_TYPE_STRING)
    return NULL;
  return json_node_get_string (node);
}

/* A member that is a positive whole number (an id), or 0. */
static gint64
id_member (JsonObject * object, const gchar * name)
{
  JsonNode *node = json_object_get_member (object, name);

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
      json_node_get_value_type (node) != G_TYPE_INT64)
    return 0;
  return MAX (json_node_get_int (node), 0);
}

/* Answers a command that failed: {"type":"error","command","reason"}. */
static void
send_error (SoupWebsocketConnection * conn, const gchar * command,
    const gchar * reason)
{
  GString *body = g_string_new ("{\"command\":");
  gchar *text;

  pm_json_append_string (body, command);
  g_string_append (body, ",\"reason\":");
  pm_json_append_string (body, reason);
  g_string_append_c (body, '}');
  text = pm_json_message ("error", body->str);
  send_text (conn, text);
  g_free (text);
  g_string_free (body, TRUE);
}

#define NOT_AN_ID(name) "\"" name "\" must be a positive whole number."

/* Whether the element with this id exists (and, with property, has it). */
static const gchar *
check_element (PmServer * self, gint64 id, const gchar * property)
{
  GstElement *element = pm_model_get_element (self->model, id);
  const gchar *reason = NULL;

  if (element == NULL)
    return "No element with this id.";
  if (property != NULL &&
      !g_object_class_find_property (G_OBJECT_GET_CLASS (element), property))
    reason = "The element has no such property.";
  gst_object_unref (element);
  return reason;
}

static gboolean
pad_exists (PmServer * self, gint64 id)
{
  GstPad *pad = pm_model_get_pad (self->model, id);

  if (pad == NULL)
    return FALSE;
  gst_object_unref (pad);
  return TRUE;
}

static gboolean start_recording (PmServer * self, const gchar * kind,
    const gchar * view, GError ** error);
static void send_recordings (PmServer * self, SoupWebsocketConnection * conn);
static void send_to_all (PmServer * self, const gchar * text);

/* Runs one command; returns why it failed (to free), or NULL. Stopping
 * something whose element or pad is gone succeeds: it is only forgotten. */
static gchar *
run_command (PmServer * self, SoupWebsocketConnection * conn,
    const gchar * command, JsonObject * object)
{
  gboolean on = !g_str_has_prefix (command, "un");
  const gchar *verb = on ? command : command + 2;

  /* {"type":"measure-all"} */
  if (g_strcmp0 (verb, "measure-all") == 0) {
    pm_latency_measure_all (self->latency, conn, on);
    return NULL;
  }

  /* {"type":"measure-element","element":12} */
  if (g_strcmp0 (verb, "measure-element") == 0) {
    gint64 element = id_member (object, "element");
    const gchar *reason;

    if (element == 0)
      return g_strdup (NOT_AN_ID ("element"));
    if (on && (reason = check_element (self, element, NULL)))
      return g_strdup (reason);
    pm_latency_measure_element (self->latency, conn, element, on);
    return NULL;
  }

  /* {"type":"measure-path","from":3,"to":9} */
  if (g_strcmp0 (verb, "measure-path") == 0) {
    gint64 from = id_member (object, "from");
    gint64 to = id_member (object, "to");

    if (from == 0 || to == 0)
      return g_strdup ("\"from\" and \"to\" must be positive whole "
          "numbers.");
    if (on && (!pad_exists (self, from) || !pad_exists (self, to)))
      return g_strdup ("No pad with this id.");
    pm_latency_measure_path (self->latency, conn, from, to, on);
    return NULL;
  }

  /* {"type":"watch-property","element":12,"property":"stats"} */
  if (g_strcmp0 (verb, "watch-property") == 0) {
    gint64 element = id_member (object, "element");
    const gchar *property = string_member (object, "property");
    const gchar *reason;

    if (element == 0)
      return g_strdup (NOT_AN_ID ("element"));
    if (!valid_property_name (property))
      return g_strdup ("\"property\" must be a name of letters, digits, - "
          "and _.");
    if (on && (reason = check_element (self, element, property)))
      return g_strdup (reason);
    watch_property (self, conn, element, property, on);
    return NULL;
  }

  /* {"type":"watch-pad","pad":12}: a pad that does not exist is answered
   * with "gone" in "pads". */
  if (g_strcmp0 (verb, "watch-pad") == 0) {
    gint64 pad = id_member (object, "pad");

    if (pad == 0)
      return g_strdup (NOT_AN_ID ("pad"));
    if (!on) {
      pm_monitor_remove (self->monitor, conn, pad);
    } else if (pm_monitor_add (self->monitor, conn, pad)) {
      start_audio_tick (self);
    } else {
      gchar *gone = g_strdup_printf ("{\"pads\":[{\"pad\":%" G_GINT64_FORMAT
          ",\"gone\":true}]}", pad);

      send_stats (conn, gone);
      g_free (gone);
    }
    return NULL;
  }

  /* {"type":"view","view":{...}}: the page's pins and charts, for the
   * recordings made without it. A recording running gets it as a "view"
   * message. */
  if (g_strcmp0 (command, "view") == 0) {
    JsonNode *view = json_object_get_member (object, "view");
    gchar *text;

    if (view == NULL || !JSON_NODE_HOLDS_OBJECT (view))
      return g_strdup ("\"view\" must be an object.");
    /* Its size is kept down by MAX_COMMAND_SIZE. */
    text = json_to_string (view, FALSE);
    if (g_strcmp0 (text, self->view) != 0) {
      if (pm_recorder_running (self->recorder)) {
        gchar *body = g_strdup_printf ("{\"view\":%s}", text);
        gchar *message = pm_json_message ("view", body);

        pm_recorder_write (self->recorder, message);
        g_free (message);
        g_free (body);
      }
      g_free (self->view);
      self->view = text;
    } else {
      g_free (text);
    }
    return NULL;
  }

  /* {"type":"record-start","view":{...}}, {"type":"snapshot",...} */
  if (g_strcmp0 (command, "record-start") == 0 ||
      g_strcmp0 (command, "snapshot") == 0) {
    JsonNode *view = json_object_get_member (object, "view");
    gchar *text = NULL, *reason = NULL;
    GError *error = NULL;

    if (view != NULL && !JSON_NODE_HOLDS_OBJECT (view) &&
        !JSON_NODE_HOLDS_NULL (view))
      return g_strdup ("\"view\" must be an object.");
    if (view != NULL && JSON_NODE_HOLDS_OBJECT (view))
      text = json_to_string (view, FALSE);
    if (!start_recording (self, command[0] == 'r' ? "recording" : "snapshot",
            text, &error)) {
      reason = g_strdup (error->message);
      g_error_free (error);
    }
    g_free (text);
    send_recordings (self, NULL);
    return reason;
  }

  if (g_strcmp0 (command, "record-stop") == 0) {
    if (!self->tapping || !pm_recorder_running (self->recorder))
      return g_strdup ("No recording is running.");
    self->tapping = FALSE;
    pm_recorder_stop (self->recorder, "stopped");
    send_recordings (self, NULL);
    return NULL;
  }

  /* {"type":"record-delete","name":"pipeline-monitor-...jsonl"} */
  if (g_strcmp0 (command, "record-delete") == 0) {
    if (!pm_recorder_delete (self->recorder, string_member (object, "name")))
      return g_strdup ("No recording with this name, or it is running.");
    send_recordings (self, NULL);
    return NULL;
  }

  return g_strdup ("Unknown command.");
}

/* Commands from the page, {"type":"watch-pad","pad":12} and so on; one that
 * fails is answered with an error. */
static void
on_ws_message (SoupWebsocketConnection * conn, gint type, GBytes * message,
    PmServer * self)
{
  JsonParser *parser;
  JsonNode *root;
  const gchar *command;
  gchar *reason;
  gsize size;
  const gchar *data = g_bytes_get_data (message, &size);

  if (type != SOUP_WEBSOCKET_DATA_TEXT) {
    send_error (conn, NULL, "Commands are JSON text, not binary.");
    return;
  }
  if (size > MAX_COMMAND_SIZE) {
    send_error (conn, NULL, "Commands are at most 64 KiB.");
    return;
  }
  /* An empty message has no data at all; the parser must not get NULL
   * (it then reads an empty document: not a command object). */
  if (data == NULL)
    data = "";

  parser = json_parser_new ();
  if (!json_parser_load_from_data (parser, data, size, NULL)) {
    send_error (conn, NULL, "Not valid JSON.");
  } else if ((root = json_parser_get_root (parser)) == NULL ||
      !JSON_NODE_HOLDS_OBJECT (root)) {
    send_error (conn, NULL, "A command is a JSON object.");
  } else if ((command = string_member (json_node_get_object (root),
              "type")) == NULL) {
    send_error (conn, NULL, "\"type\" is missing or not a string.");
  } else if ((reason = run_command (self, conn, command,
              json_node_get_object (root))) != NULL) {
    send_error (conn, command, reason);
    g_free (reason);
  }
  g_object_unref (parser);
}

static void
add_name (GHashTable * by_element, gint64 id, const gchar * name)
{
  GPtrArray *names = g_hash_table_lookup (by_element, &id);

  if (names == NULL) {
    gint64 *key = g_new (gint64, 1);

    *key = id;
    names = g_ptr_array_new_with_free_func (g_free);
    g_hash_table_insert (by_element, key, names);
  }
  if (!g_ptr_array_find_with_equal_func (names, name, g_str_equal, NULL))
    g_ptr_array_add (names, g_strdup (name));
}


/* Sends one page the properties it watches, and only those; results:
 * element id -> pm_props_read result (parsed), or NULL if the element is
 * gone (its watches are then dropped). */
/* The JSON text of an element's properties named in names (no NULL at
 * its end): results' text when it read exactly these, or read again. The
 * text is passed on as it is: parsed and written again, json-glib would
 * turn integers above G_MAXINT64 (GST_CLOCK_TIME_NONE) into G_MAXINT64. */
static gchar *
watched_values (PmServer * self, gint64 id, GPtrArray * names,
    GHashTable * results, GHashTable * by_element)
{
  GPtrArray *all = g_hash_table_lookup (by_element, &id);
  GstElement *element;
  gchar *read;

  /* by_element's lists end with NULL. */
  if (all == NULL || names->len == all->len - 1)
    return g_strdup (g_hash_table_lookup (results, &id));
  element = pm_model_get_element (self->model, id);
  if (element == NULL)
    return g_strdup (g_hash_table_lookup (results, &id));
  g_ptr_array_add (names, NULL);
  read = pm_props_read (element, (const gchar * const *) names->pdata,
      PROPERTIES_TIMEOUT_US);
  g_ptr_array_remove_index (names, names->len - 1);
  gst_object_unref (element);
  return read;
}

static void
send_watched (PmServer * self, SoupWebsocketConnection * conn,
    GHashTable * set, GHashTable * results, GHashTable * by_element)
{
  GHashTable *mine = g_hash_table_new_full (g_int64_hash, g_int64_equal,
      g_free, (GDestroyNotify) g_ptr_array_unref);
  GString *json = g_string_new ("{\"elements\":[");
  GHashTableIter iter;
  gpointer key, value;

  g_hash_table_iter_init (&iter, set);
  while (g_hash_table_iter_next (&iter, &key, NULL)) {
    gchar **parts = g_strsplit (key, "\n", 2);
    gint64 id = g_ascii_strtoll (parts[0], NULL, 10);
    gpointer result;

    if (g_hash_table_lookup_extended (results, &id, NULL, &result)) {
      add_name (mine, id, parts[1]);
      if (result == NULL)
        g_hash_table_iter_remove (&iter);
    }
    g_strfreev (parts);
  }

  g_hash_table_iter_init (&iter, mine);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    gint64 id = *(gint64 *) key;
    const gchar *result = g_hash_table_lookup (results, &id);

    if (json->str[json->len - 1] != '[')
      g_string_append_c (json, ',');
    if (result == NULL) {
      g_string_append_printf (json, "{\"element\":%" G_GINT64_FORMAT
          ",\"gone\":true}", id);
    } else {
      gchar *values = watched_values (self, id, value, results, by_element);
      gchar *path = pm_model_path (self->model, id);

      /* {"element":12,"path":"...","properties":[...]} */
      g_string_append_printf (json, "{\"element\":%" G_GINT64_FORMAT ",", id);
      pm_json_append_member_string (json, "path", path);
      g_string_append (json, values + 1);
      g_free (path);
      g_free (values);
    }
  }
  g_string_append (json, "]}");
  if (g_hash_table_size (mine) > 0) {
    gchar *text = pm_json_message ("properties", json->str);

    send_text (conn, text);
    g_free (text);
  }
  g_string_free (json, TRUE);
  g_hash_table_unref (mine);
}

static void
result_free (gchar * text)
{
  g_free (text);
}

/* Adds a message to the running recording; it may end at its limit. */
static void
record (PmServer * self, const gchar * text)
{
  if (self->tapping && !pm_recorder_write (self->recorder, text))
    self->tapping = FALSE;
  if (self->flight != NULL)
    pm_flight_add (self->flight, text);
}

/* Elements in their pipeline, and pipelines: one not in a bin yet (made by
 * gst_parse_launch, say) would be kept under the wrong path, so it waits
 * for the next round. */
static gboolean
placed_element (GstElement * element, gboolean top_level)
{
  return !top_level || GST_IS_PIPELINE (element);
}

typedef struct
{
  PmRecorder *recorder;
  PmFlight *flight;
  GPtrArray *elements;
  gboolean snapshot;
  gint *busy;
} PmStateJob;

/* Reads the properties of the job's elements for a recording and writes
 * them as one "properties" message; ends a snapshot after it. */
static gpointer
read_state (gpointer user_data)
{
  PmStateJob *job = user_data;
  GPtrArray *elements = job->elements;
  GString *json = g_string_new ("{\"elements\":[");
  gchar *text;
  guint i;

  pm_pad_log_ignore_this_thread ();
  for (i = 0; i < elements->len; i++) {
    PmElementRef *ref = g_ptr_array_index (elements, i);
    gchar *props = pm_props_read (ref->element, NULL, PROPERTIES_TIMEOUT_US);

    if (i > 0)
      g_string_append_c (json, ',');
    g_string_append_printf (json, "{\"element\":%" G_GUINT64_FORMAT ",",
        ref->id);
    pm_json_append_member_string (json, "path", ref->path);
    g_string_append (json, props + 1);
    g_free (props);
  }
  g_string_append (json, "]}");
  text = pm_json_message ("properties", json->str);
  if (job->flight != NULL)
    pm_flight_add (job->flight, text);
  else
    pm_recorder_write (job->recorder, text);
  if (job->snapshot)
    pm_recorder_stop (job->recorder, "snapshot");
  g_free (text);
  g_string_free (json, TRUE);
  g_ptr_array_unref (elements);
  g_atomic_int_set (job->busy, 0);
  g_free (job);
  return NULL;
}

/* Reads, on state_thread, the properties of the elements the recording
 * does not have yet. */
static void
read_new_elements (PmServer * self, gboolean snapshot)
{
  GPtrArray *all = pm_model_find_elements (self->model, placed_element);
  GPtrArray *fresh = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_element_ref_free);
  PmStateJob *job;
  guint i;

  for (i = 0; i < all->len; i++) {
    PmElementRef *ref = g_ptr_array_index (all, i);

    if (g_hash_table_add (self->recorded, GSIZE_TO_POINTER (ref->id)))
      g_ptr_array_add (fresh, g_ptr_array_steal_index_fast (all, i--));
  }
  g_ptr_array_unref (all);
  if (fresh->len == 0 && !snapshot) {
    g_ptr_array_unref (fresh);
    return;
  }
  if (self->state_thread != NULL)
    g_clear_pointer (&self->state_thread, g_thread_join);
  job = g_new0 (PmStateJob, 1);
  job->recorder = self->recorder;
  job->elements = fresh;
  job->snapshot = snapshot;
  job->busy = &self->state_busy;
  g_atomic_int_set (&self->state_busy, 1);
  self->state_thread = g_thread_new ("pm-record-state", read_state, job);
}

/* The whole state as it is now, as messages: graph, the whole log,
 * findings, levels and the last CPU and memory sample. */
static GPtrArray *
state_messages (PmServer * self)
{
  GPtrArray *out = g_ptr_array_new_with_free_func (g_free);
  gchar *parts[4];
  const gchar *types[] = { "graph", "log", "findings", "levels" };
  guint i;

  parts[0] = pm_model_to_json (self->model);
  parts[1] = pm_model_log_to_json (self->model, 0, NULL);
  parts[2] = g_strdup (self->last_findings ? self->last_findings :
      "{\"findings\":[]}");
  parts[3] = self->last_levels ? g_strdup (self->last_levels) :
      pm_levels_to_json (self->model);
  for (i = 0; i < G_N_ELEMENTS (parts); i++) {
    g_ptr_array_add (out, pm_json_message (types[i], parts[i]));
    g_free (parts[i]);
  }
  if (self->last_perf != NULL)
    g_ptr_array_add (out, pm_json_message ("performance", self->last_perf));
  return out;
}

/* Starts a recording ("recording" or "snapshot") with the state as it is
 * now: graph, the whole log, findings, levels, and every element's
 * properties (read on another thread). view: the page's, or NULL. */
static gboolean
start_recording (PmServer * self, const gchar * kind, const gchar * view,
    GError ** error)
{
  gchar *hello = hello_body (self);
  gchar *program;
  GPtrArray *state;
  guint i;

  if (self->state_thread != NULL)
    g_clear_pointer (&self->state_thread, g_thread_join);
  program = program_name ();
  if (!pm_recorder_start (self->recorder, kind, program, hello, view,
          error)) {
    g_free (program);
    g_free (hello);
    return FALSE;
  }
  g_free (program);
  g_free (hello);
  state = state_messages (self);
  for (i = 0; i < state->len; i++)
    pm_recorder_write (self->recorder, g_ptr_array_index (state, i));
  g_ptr_array_unref (state);
  pm_monitor_events_rewind (self->monitor);
  self->tapping = g_strcmp0 (kind, "recording") == 0;
  g_hash_table_remove_all (self->recorded);
  read_new_elements (self, !self->tapping);
  return TRUE;
}

/* The recordings in the folder, to one page or (conn NULL) to all. */
static void
send_recordings (PmServer * self, SoupWebsocketConnection * conn)
{
  gchar *list = pm_recorder_list_json (self->recorder);
  gchar *text = pm_json_message ("recordings", list);

  /* The pages hear when it ends, also if that is before the next tick. */
  self->was_running = pm_recorder_running (self->recorder);
  if (conn != NULL)
    send_text (conn, text);
  else
    send_to_all (self, text);
  g_free (text);
  g_free (list);
}

/* The properties any page watches, for a recording. */
static void
record_properties (PmServer * self, GHashTable * by_element,
    GHashTable * results)
{
  GString *json = g_string_new ("{\"elements\":[");
  GHashTableIter iter;
  gpointer key, value;
  gchar *text;

  g_hash_table_iter_init (&iter, by_element);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    const gchar *values = g_hash_table_lookup (results, key);
    gchar *path;

    /* Read for exactly these names: as read. */
    if (values == NULL)
      continue;
    path = pm_model_path (self->model, *(gint64 *) key);
    if (json->str[json->len - 1] != '[')
      g_string_append_c (json, ',');
    g_string_append_printf (json, "{\"element\":%" G_GINT64_FORMAT ",",
        *(gint64 *) key);
    pm_json_append_member_string (json, "path", path);
    g_string_append (json, values + 1);
    g_free (path);
  }
  g_string_append (json, "]}");
  if (json->str[json->len - 3] != '[') {
    text = pm_json_message ("properties", json->str);
    record (self, text);
    g_free (text);
  }
  g_string_free (json, TRUE);
}

/* Reads the watched properties, once per element however many pages watch
 * it, and sends each page {"type":"properties","elements":[...]} with its
 * elements; an element that is gone is reported once, then dropped. */
static void
send_properties (PmServer * self, gboolean to_recording)
{
  GHashTable *by_element = g_hash_table_new_full (g_int64_hash,
      g_int64_equal, g_free, (GDestroyNotify) g_ptr_array_unref);
  GHashTable *results = g_hash_table_new_full (g_int64_hash, g_int64_equal,
      NULL, (GDestroyNotify) result_free);
  GHashTableIter iter, inner;
  gpointer key, value;

  g_hash_table_iter_init (&iter, self->watches);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    g_hash_table_iter_init (&inner, value);
    while (g_hash_table_iter_next (&inner, &key, NULL)) {
      gchar **parts = g_strsplit (key, "\n", 2);

      add_name (by_element, g_ascii_strtoll (parts[0], NULL, 10), parts[1]);
      g_strfreev (parts);
    }
  }

  g_hash_table_iter_init (&iter, by_element);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    GPtrArray *names = value;
    GstElement *element = pm_model_get_element (self->model,
        *(gint64 *) key);
    gchar *read;

    if (element == NULL) {
      g_hash_table_insert (results, key, NULL);
      continue;
    }
    g_ptr_array_add (names, NULL);
    read = pm_props_read (element, (const gchar * const *) names->pdata,
        PROPERTIES_TIMEOUT_US);
    g_hash_table_insert (results, key, read);
    gst_object_unref (element);
  }

  g_hash_table_iter_init (&iter, self->watches);
  while (g_hash_table_iter_next (&iter, &key, &value))
    send_watched (self, key, value, results, by_element);
  if (to_recording)
    record_properties (self, by_element, results);
  g_hash_table_unref (results);
  g_hash_table_unref (by_element);
}

/* After an error the findings are kept as they were for a while: the
 * program usually stops its pipeline right after, and the pads and states
 * the findings are about go away. */
#define FINDINGS_HELD_US (5 * G_USEC_PER_SEC)

static void
send_findings (PmServer * self)
{
  gchar *findings, *text;

  if (g_atomic_int_compare_and_exchange (&self->release_findings, 1, 0))
    self->findings_held_until = 0;
  if (g_get_monotonic_time () < self->findings_held_until)
    return;
  findings = pm_findings_tick (self->findings, PM_STUCK_AFTER_US);

  if (g_strcmp0 (findings, self->last_findings) == 0) {
    g_free (findings);
    return;
  }
  text = pm_json_message ("findings", findings);
  send_to_all (self, text);
  record (self, text);
  g_free (text);
  g_free (self->last_findings);
  self->last_findings = findings;
}

static gboolean send_changes (PmServer * self);

/* Kinds of problem that mean data is not moving save the last seconds; of
 * the others only errors do. */
static gboolean
flight_worth (const gchar * id, const gchar * severity)
{
  const gchar *colon = id ? strchr (id, ':') : NULL;

  if (g_strcmp0 (severity, "error") == 0)
    return TRUE;
  return colon != NULL && pm_finding_kind_stops (id, colon - id);
}

/* A problem (key: its id) to save the last seconds for, FLIGHT_AFTER_US
 * from now; again only after it was gone for FLIGHT_REARM_US;
 * flight_max saves and flight_size bytes in a run. A problem met while a
 * save is due goes into that one and moves it later; while a page records
 * it has it already. */
static void
flight_problem (PmServer * self, const gchar * key, const gchar * reason)
{
  gint64 now = g_get_monotonic_time ();
  gint64 *gone = g_hash_table_lookup (self->flight_seen, key);

  if (gone != NULL && (*gone == 0 || now - *gone < FLIGHT_REARM_US)) {
    *gone = 0;
    return;
  }
  if (self->flight_save_at == 0 && !self->tapping) {
    if (self->flight_saved >= self->flight_max ||
        self->flight_saved_bytes >= self->flight_size) {
      if (!self->flight_full)
        g_printerr ("pipeline-monitor: problem recordings: limit reached "
            "(%u, %" G_GUINT64_FORMAT " MB: record-problems-max, "
            "record-problems-size), no more in this run\n",
            self->flight_saved, self->flight_saved_bytes / (1024 * 1024));
      self->flight_full = TRUE;
      return;
    }
    self->flight_save_at = now + MIN (FLIGHT_AFTER_US, self->flight_span / 2);
    self->flight_first_at = now;
    /* At most 200 letters, cut at a whole one: the header must be UTF-8. */
    self->flight_reason = g_utf8_substring (reason, 0, MIN (200,
            g_utf8_strlen (reason, -1)));
    g_free (self->flight_label);
    self->flight_label = g_str_has_prefix (key, "log:") ? g_strdup ("error") :
        g_strndup (key, strcspn (key, ":"));
  } else if (self->flight_save_at != 0) {
    self->flight_save_at = MAX (self->flight_save_at, MIN (now +
            FLIGHT_AFTER_US, self->flight_first_at + self->flight_span / 2));
  }
  g_hash_table_insert (self->flight_seen, g_strdup (key), g_new0 (gint64,
          1));
}

/* Problems no longer in the list (it is whole each time) are gone from
 * now on; log entries stay listed. */
static void
flight_gone (PmServer * self, GHashTable * listed)
{
  GHashTableIter iter;
  gpointer key, value;
  gint64 now = g_get_monotonic_time ();

  g_hash_table_iter_init (&iter, self->flight_seen);
  while (g_hash_table_iter_next (&iter, &key, &value))
    if (!g_str_has_prefix (key, "log:") && *(gint64 *) value == 0 &&
        !g_hash_table_contains (listed, key))
      *(gint64 *) value = now;
}

/* The problems and errors in findings or log entries (member: the array
 * in body) that save the last seconds. */
static void
flight_check (PmServer * self, const gchar * body, const gchar * member)
{
  JsonNode *root;
  JsonArray *items;
  GHashTable *listed;
  guint i;

  if (self->flight == NULL || body == NULL)
    return;
  root = json_from_string (body, NULL);
  if (root == NULL || !JSON_NODE_HOLDS_OBJECT (root) ||
      !json_object_has_member (json_node_get_object (root), member)) {
    g_clear_pointer (&root, json_node_unref);
    return;
  }
  items = json_object_get_array_member (json_node_get_object (root), member);
  listed = g_hash_table_new (g_str_hash, g_str_equal);
  for (i = 0; items != NULL && i < json_array_get_length (items); i++) {
    JsonObject *o = json_array_get_object_element (items, i);
    const gchar *text, *path;
    gchar *key, *reason;

    if (o == NULL)
      continue;
    text = json_object_get_string_member_with_default (o, "text", "");
    if (g_strcmp0 (member, "findings") == 0) {
      const gchar *id = json_object_get_string_member_with_default (o, "id",
          NULL);

      if (id == NULL || !flight_worth (id, json_object_get_string_member_with_default
              (o, "severity", NULL)))
        continue;
      g_hash_table_add (listed, (gpointer) id);
      flight_problem (self, id, text);
      continue;
    }
    if (g_strcmp0 (json_object_get_string_member_with_default (o, "level",
                NULL), "error") != 0)
      continue;
    path = json_object_get_string_member_with_default (o, "path", NULL);
    key = g_strdup_printf ("log:%" G_GINT64_FORMAT,
        json_object_get_int_member_with_default (o, "id", 0));
    reason = path ? g_strdup_printf ("%s: %s", path, text) : g_strdup (text);
    flight_problem (self, key, reason);
    g_free (reason);
    g_free (key);
  }
  if (g_strcmp0 (member, "findings") == 0)
    flight_gone (self, listed);
  g_hash_table_unref (listed);
  json_node_unref (root);
}

/* Writes the last seconds as a recording of kind "problem". */
static void
flight_save (PmServer * self)
{
  GError *error = NULL;
  gint64 since;
  GPtrArray *lines = pm_flight_lines (self->flight, self->flight_bytes,
      &since);
  gchar *hello = hello_body (self);
  gchar *program = program_name ();
  gchar *path = pm_recorder_save (self->recorder, "problem", program,
      self->flight_label, hello, self->view, self->flight_reason, since,
      lines, &error);
  gchar *reason = pm_recorder_hide_secrets_text (self->flight_reason);

  if (path != NULL) {
    GStatBuf st;

    self->flight_saved++;
    if (g_stat (path, &st) == 0)
      self->flight_saved_bytes += st.st_size;
    g_printerr ("pipeline-monitor: saved %d s around \"%s\": %s\n",
        (gint) ((g_get_real_time () - since) / G_USEC_PER_SEC), reason, path);
  } else {
    g_printerr ("pipeline-monitor: cannot save the last seconds: %s\n",
        error->message);
    g_error_free (error);
  }
  self->flight_save_at = 0;
  g_clear_pointer (&self->flight_reason, g_free);
  send_recordings (self, NULL);
  g_free (reason);
  g_free (path);
  g_free (program);
  g_free (hello);
  g_ptr_array_unref (lines);
}

/* Once a second: a save that is due; a new half of the last seconds when
 * due, started with the whole state and every element's properties (read
 * on flight_thread); a problem still there after the gap between saves. */
static void
flight_tick (PmServer * self)
{
  gint64 now = g_get_real_time ();

  if (self->flight == NULL)
    return;
  if (self->flight_thread != NULL && !g_atomic_int_get (&self->flight_busy))
    g_clear_pointer (&self->flight_thread, g_thread_join);
  if (self->flight_save_at != 0 &&
      g_get_monotonic_time () >= self->flight_save_at)
    flight_save (self);
  flight_check (self, self->last_findings, "findings");
  if (pm_flight_due (self->flight, now)) {
    GPtrArray *state = state_messages (self);
    guint i;

    pm_flight_begin (self->flight, now);
    for (i = 0; i < state->len; i++)
      pm_flight_add (self->flight, g_ptr_array_index (state, i));
    g_ptr_array_unref (state);
    pm_monitor_events_rewind (self->monitor);
    if (self->flight_thread == NULL) {
      PmStateJob *job = g_new0 (PmStateJob, 1);

      job->flight = self->flight;
      job->elements = pm_model_find_elements (self->model, placed_element);
      job->busy = &self->flight_busy;
      g_atomic_int_set (&self->flight_busy, 1);
      self->flight_thread = g_thread_new ("pm-flight-state", read_state, job);
    }
  }
}

/* Watched pads' meters and metadata (and pictures, if asked), what came
 * in the last second. */
static void
record_media (PmServer * self)
{
  static const gchar *names[] = { "audio", "metadata", "video" };
  guint i, n = g_atomic_int_get (&self->record_pictures) ? 3 : 2;

  for (i = 0; i < n; i++) {
    gchar *body = pm_monitor_record_json (self->monitor, names[i]);

    if (body != NULL) {
      gchar *text = pm_json_message (names[i], body);

      record (self, text);
      g_free (text);
      g_free (body);
    }
  }
}

/* Sends one moment: the graph and log if a change was reported (or force),
 * then the levels; on a regular tick (sample) also pad stats, properties,
 * findings and latency, whose windows count regular ticks. A recorded
 * graph is followed by the levels of its moment. */
static void
update (PmServer * self, gboolean sample, gboolean force)
{
  gboolean changed = force || g_atomic_int_get (&self->update_scheduled);
  /* Recordings keep levels, pads, properties and latency once a second. */
  gboolean to_recording = sample && (self->tapping || self->flight != NULL)
      && self->ticks % 4 == 0;
  gboolean graph_sent = FALSE;
  gchar *levels, *latency;
  guint i;

  if (!sample && !changed)
    return;
  if (sample) {
    /* A finished state thread is joined at once. */
    if (self->state_thread != NULL && !g_atomic_int_get (&self->state_busy))
      g_clear_pointer (&self->state_thread, g_thread_join);
    pm_monitor_tick (self->monitor);
  }
  /* Read before the graph, so the levels are never newer than it. */
  g_free (self->last_levels);
  self->last_levels = pm_levels_to_json (self->model);
  if (changed)
    graph_sent = send_changes (self);
  if (!sample && !graph_sent)
    return;
  levels = pm_json_message ("levels", self->last_levels);
  if (graph_sent && !to_recording)
    record (self, levels);
  if (to_recording) {
    gchar *stats = pm_monitor_stats_json (self->monitor, NULL);

    if (self->tapping && !g_atomic_int_get (&self->state_busy))
      read_new_elements (self, FALSE);
    record (self, levels);
    if (stats != NULL) {
      gchar *text = pm_json_message ("pads", stats);

      record (self, text);
      g_free (text);
      g_free (stats);
    }
    stats = pm_monitor_events_json (self->monitor, NULL);
    if (stats != NULL) {
      gchar *text = pm_json_message ("pad-events", stats);

      record (self, text);
      g_free (text);
      g_free (stats);
    }
    record_media (self);
  }
  for (i = 0; i < self->clients->len; i++) {
    SoupWebsocketConnection *conn = g_ptr_array_index (self->clients, i);
    gchar *stats;

    send_text (conn, levels);
    if (!sample)
      continue;
    stats = pm_monitor_stats_json (self->monitor, conn);
    if (stats != NULL)
      send_stats (conn, stats);
    g_free (stats);
    stats = pm_monitor_events_json (self->monitor, conn);
    if (stats != NULL) {
      gchar *text = pm_json_message ("pad-events", stats);

      send_text (conn, text);
      g_free (text);
      g_free (stats);
    }
  }
  g_free (levels);
  if (!sample)
    return;
  send_properties (self, to_recording);

  /* Findings once per second, sent when they change; the recordings list
   * once per second while one is running, and once when it ends. */
  if (self->ticks++ % 4 == 0) {
    gboolean running = pm_recorder_running (self->recorder);
    gchar *text;

    g_free (self->last_perf);
    self->last_perf = pm_perf_sample (self->perf);
    text = pm_json_message ("performance", self->last_perf);
    /* CPU per thread: to every page, and recorded. */
    send_to_all (self, text);
    record (self, text);
    g_free (text);
    send_findings (self);
    flight_tick (self);
    if (running || self->was_running)
      send_recordings (self, NULL);
    self->was_running = running;
  }

  /* Measured once, sent to each page only what it measures. */
  pm_latency_tick (self->latency);
  for (i = 0; i < self->clients->len; i++) {
    SoupWebsocketConnection *conn = g_ptr_array_index (self->clients, i);

    latency = pm_latency_message (self->latency, conn);
    if (latency != NULL) {
      gchar *text = pm_json_message ("latency", latency);

      send_text (conn, text);
      g_free (text);
      g_free (latency);
    }
  }
  if (to_recording && (latency = pm_latency_message_all (self->latency))) {
    gchar *text = pm_json_message ("latency", latency);

    record (self, text);
    g_free (text);
    g_free (latency);
  }
}

/* Audio levels and pictures of watched pads to the pages that watch
 * them; stops when no pad is watched. */
static gboolean
audio_tick (gpointer user_data)
{
  PmServer *self = user_data;
  guint i;

  if (pm_monitor_count (self->monitor) == 0) {
    g_clear_pointer (&self->audio_tick, g_source_unref);
    return G_SOURCE_REMOVE;
  }
  pm_monitor_media_tick (self->monitor);
  for (i = 0; i < self->clients->len; i++) {
    SoupWebsocketConnection *conn = g_ptr_array_index (self->clients, i);
    gchar *audio = pm_monitor_audio_json (self->monitor, conn);
    gchar *video = pm_monitor_video_json (self->monitor, conn);
    gchar *metadata = pm_monitor_metadata_json (self->monitor, conn);

    if (audio != NULL) {
      gchar *text = pm_json_message ("audio", audio);

      send_text (conn, text);
      g_free (text);
      g_free (audio);
    }
    if (video != NULL) {
      gchar *text = pm_json_message ("video", video);

      send_text (conn, text);
      g_free (text);
      g_free (video);
    }
    if (metadata != NULL) {
      gchar *text = pm_json_message ("metadata", metadata);

      send_text (conn, text);
      g_free (text);
      g_free (metadata);
    }
  }
  return G_SOURCE_CONTINUE;
}

static void
start_audio_tick (PmServer * self)
{
  if (self->audio_tick != NULL)
    return;
  self->audio_tick = g_timeout_source_new (AUDIO_TICK_MS);
  g_source_set_callback (self->audio_tick, audio_tick, self, NULL);
  g_source_attach (self->audio_tick, self->context);
}

/* The one timer: at the next regular tick, or sooner when a reported
 * change is due. */
static gboolean
tick (gpointer user_data)
{
  PmServer *self = user_data;
  gint64 now = g_get_monotonic_time (), ready;
  gboolean sample;

  g_mutex_lock (&self->tick_lock);
  sample = now >= self->next_sample;
  g_mutex_unlock (&self->tick_lock);

  update (self, sample, FALSE);

  g_mutex_lock (&self->tick_lock);
  if (sample) {
    self->next_sample += TICK_US;
    if (self->next_sample <= now)
      self->next_sample = now + TICK_US;
  }
  ready = self->next_sample;
  if (g_atomic_int_get (&self->update_scheduled) && self->change_due < ready)
    ready = self->change_due;
  g_source_set_ready_time (self->tick, ready);
  g_mutex_unlock (&self->tick_lock);
  return G_SOURCE_CONTINUE;
}

static gboolean
tick_dispatch (GSource * source, GSourceFunc callback, gpointer user_data)
{
  return callback (user_data);
}

static GSourceFuncs tick_funcs = {.dispatch = tick_dispatch };

static void
handle_ws (SoupServer * soup, SoupServerMessage * msg, const char *path,
    SoupWebsocketConnection * conn, gpointer user_data)
{
  PmServer *self = user_data;
  gchar *graph = pm_model_to_json (self->model);
  gchar *log = pm_model_log_to_json (self->model, 0, NULL);
  gchar *hello = hello_body (self);
  gchar *text;

  g_ptr_array_add (self->clients, g_object_ref (conn));
  g_object_set_data (G_OBJECT (conn), "pm-server", self);
  g_signal_connect (conn, "closed", G_CALLBACK (on_ws_closed), self);
  g_mutex_lock (&self->lock);
  self->had_page = TRUE;
  g_cond_broadcast (&self->cond);
  g_mutex_unlock (&self->lock);
  g_signal_connect (conn, "message", G_CALLBACK (on_ws_message), self);

  /* The whole log once; later updates may repeat some of it, which the
   * page handles by entry id. */
  text = pm_json_message ("hello", hello);
  send_text (conn, text);
  g_free (text);
  text = pm_json_message ("graph", graph);
  send_text (conn, text);
  g_free (text);
  text = pm_json_message ("log", log);
  send_text (conn, text);
  g_free (text);
  send_recordings (self, conn);
  /* Findings are otherwise only sent when they change. */
  if (self->last_findings != NULL) {
    text = pm_json_message ("findings", self->last_findings);
    send_text (conn, text);
    g_free (text);
  }

  g_free (hello);
  g_free (log);
  g_free (graph);
}

static void
send_to_all (PmServer * self, const gchar * text)
{
  guint i;

  for (i = 0; i < self->clients->len; i++)
    send_text (g_ptr_array_index (self->clients, i), text);
}

/* The graph if it changed, and new log entries. TRUE if a graph went out. */
static gboolean
send_changes (PmServer * self)
{
  gchar *graph, *log, *text;
  gboolean graph_sent = FALSE;
  guint64 seq;

  /* Cleared first so changes made while serialising schedule another send. */
  g_atomic_int_set (&self->update_scheduled, 0);

  graph = pm_model_to_json (self->model);
  if (g_strcmp0 (graph, self->last_graph) != 0) {
    text = pm_json_message ("graph", graph);
    send_to_all (self, text);
    record (self, text);
    g_free (text);
    g_free (self->last_graph);
    self->last_graph = graph;
    graph_sent = TRUE;
  } else {
    g_free (graph);
  }

  /* Only entries added or repeated since the last send. */
  log = pm_model_log_to_json (self->model, self->log_sent, &seq);
  if (seq > self->log_sent) {
    flight_check (self, log, "entries");
    text = pm_json_message ("log", log);
    send_to_all (self, text);
    record (self, text);
    g_free (text);
    self->log_sent = seq;
  }
  g_free (log);

  return graph_sent;
}

/* Holds the calling thread until a page has connected (wait=true). */
void
pm_server_wait_for_page (PmServer * self)
{
  g_mutex_lock (&self->lock);
  while (!self->had_page)
    g_cond_wait (&self->cond, &self->lock);
  g_mutex_unlock (&self->lock);
}

/* Shared by the caller and the server thread; freed by the last one. */
typedef struct
{
  gint ref;
  PmServer *server;
  gboolean bye;
  GMutex lock;
  GCond cond;
  gboolean done;
} PmFlush;

static void
flush_unref (PmFlush * flush)
{
  if (!g_atomic_int_dec_and_test (&flush->ref))
    return;
  g_mutex_clear (&flush->lock);
  g_cond_clear (&flush->cond);
  g_free (flush);
}

static gboolean
flush_done (gpointer user_data)
{
  PmFlush *flush = user_data;

  g_mutex_lock (&flush->lock);
  flush->done = TRUE;
  g_cond_signal (&flush->cond);
  g_mutex_unlock (&flush->lock);
  return G_SOURCE_REMOVE;
}

static void send_findings (PmServer * self);

/* On the server thread: everything now, not at the next update. The
 * messages are only queued here; the loop writes them out before
 * flush_done, a little later. */
static gboolean
flush_now (gpointer user_data)
{
  PmFlush *flush = user_data;
  PmServer *self = flush->server;
  GSource *source;

  update (self, FALSE, TRUE);
  send_findings (self);
  if (g_atomic_int_compare_and_exchange (&self->hold_findings, 1, 0))
    self->findings_held_until = g_get_monotonic_time () + FINDINGS_HELD_US;
  if (flush->bye) {
    gchar *bye = pm_json_message ("bye", NULL);

    send_to_all (self, bye);
    g_free (bye);
    self->tapping = FALSE;
    pm_recorder_stop (self->recorder, "program-ended");
    if (self->flight_save_at != 0)
      flight_save (self);
  }
  source = g_timeout_source_new (100);
  g_source_set_callback (source, flush_done, flush,
      (GDestroyNotify) flush_unref);
  g_source_attach (source, self->context);
  g_source_unref (source);
  return G_SOURCE_REMOVE;
}

/* The next flush keeps the findings it sends for FINDINGS_HELD_US, or
 * until pm_server_release_findings. */
void
pm_server_hold_findings (PmServer * self)
{
  g_atomic_int_set (&self->hold_findings, 1);
}

/* A pipeline is starting: findings are current again. */
void
pm_server_release_findings (PmServer * self)
{
  g_atomic_int_set (&self->release_findings, 1);
}

/* Sends the current state to the pages at once, and with bye, tells them
 * the program is ending. Waits at most a second: the program may exit
 * right after. Not for the server thread itself. */
void
pm_server_flush (PmServer * self, gboolean bye)
{
  PmFlush *flush;
  gint64 end = g_get_monotonic_time () + G_USEC_PER_SEC;

  if (bye && !g_atomic_int_compare_and_exchange (&self->bye_sent, 0, 1))
    return;
  flush = g_new0 (PmFlush, 1);
  flush->ref = 2;
  flush->server = self;
  flush->bye = bye;
  g_mutex_init (&flush->lock);
  g_cond_init (&flush->cond);
  g_main_context_invoke (self->context, flush_now, flush);
  g_mutex_lock (&flush->lock);
  while (!flush->done && g_cond_wait_until (&flush->cond, &flush->lock,
          end));
  g_mutex_unlock (&flush->lock);
  flush_unref (flush);
}

void
pm_server_notify (PmServer * self)
{
  gint64 due;

  if (!g_atomic_int_compare_and_exchange (&self->update_scheduled, 0, 1))
    return;

  /* Sooner than the next regular tick only if that is further away. */
  due = g_get_monotonic_time () + CHANGE_US;
  g_mutex_lock (&self->tick_lock);
  self->change_due = due;
  if (self->tick != NULL && due < self->next_sample)
    g_source_set_ready_time (self->tick, due);
  g_mutex_unlock (&self->tick_lock);
}

/* The address this machine sends from by default (its default route), of
 * family; NULL if it has none. Nothing is sent: a UDP "connect" only picks
 * the route. */
static GInetAddress *
default_address (GSocketFamily family)
{
  gboolean v6 = family == G_SOCKET_FAMILY_IPV6;
  GSocket *s = g_socket_new (family, G_SOCKET_TYPE_DATAGRAM,
      G_SOCKET_PROTOCOL_UDP, NULL);
  GInetAddress *far = g_inet_address_new_from_string (v6 ? "2001:4860::"
      : "192.0.2.1");
  GSocketAddress *to = g_inet_socket_address_new (far, 9), *local = NULL;
  GInetAddress *found = NULL;

  if (s != NULL && g_socket_connect (s, to, NULL, NULL))
    local = g_socket_get_local_address (s, NULL);
  if (local != NULL) {
    found = g_object_ref (g_inet_socket_address_get_address
        (G_INET_SOCKET_ADDRESS (local)));
    if (g_inet_address_get_is_any (found))
      g_clear_object (&found);
  }
  g_clear_object (&local);
  g_object_unref (to);
  g_object_unref (far);
  g_clear_object (&s);
  return found;
}

/* Not a private, local or link address: reachable from the internet. */
static gboolean
is_public (GInetAddress * a)
{
  const guint8 *b = g_inet_address_to_bytes (a);

  if (g_inet_address_get_is_loopback (a) || g_inet_address_get_is_any (a) ||
      g_inet_address_get_is_link_local (a) ||
      g_inet_address_get_is_site_local (a))
    return FALSE;
  if (g_inet_address_get_family (a) == G_SOCKET_FAMILY_IPV6)
    /* Unique local addresses, fc00::/7. */
    return (b[0] & 0xfe) != 0xfc;
  /* Shared address space (carrier-grade NAT), 100.64.0.0/10. */
  return !(b[0] == 100 && (b[1] & 0xc0) == 64);
}

static gchar *
link_to (PmServer * self, const gchar * host, gboolean v6)
{
  gchar *h = v6 ? g_strdup_printf ("[%s]", host) : g_strdup (host);
  gchar *url = self->token ? g_strdup_printf ("http://%s:%u/?token=%s", h,
      self->port, self->token) : g_strdup_printf ("http://%s:%u/", h,
      self->port);

  g_free (h);
  return url;
}

static gboolean
listen (PmServer * self, GError ** error)
{
  guint port = self->requested_port;
  guint last = port == 0 ? 0 : MIN (port + PORT_ATTEMPTS - 1, G_MAXUINT16);
  GError *local = NULL;
  GSList *uris;

  GInetAddress *where = NULL;

  if (self->remote) {
    where = g_inet_address_new_from_string (self->address);
    if (where == NULL) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
          "address %s is not an IP address", self->address);
      return FALSE;
    }
  }
  for (; port <= last; port++) {
    g_clear_error (&local);
    if (where != NULL) {
      GSocketAddress *at = g_inet_socket_address_new (where, port);
      gboolean ok = soup_server_listen (self->soup, at, 0, &local);

      g_object_unref (at);
      if (ok)
        break;
    } else if (soup_server_listen_local (self->soup, port,
            SOUP_SERVER_LISTEN_IPV4_ONLY, &local)) {
      break;
    }
  }
  if (local != NULL) {
    g_clear_object (&where);
    g_propagate_error (error, local);
    return FALSE;
  }

  uris = soup_server_get_uris (self->soup);
  self->port = g_uri_get_port (uris->data);
  g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);
  if (where == NULL) {
    self->url = g_strdup_printf ("http://127.0.0.1:%u/", self->port);
  } else {
    /* One address: that one. All of them: the address the system uses by
     * default (works on any network), then the machine's name (stays the
     * same when the address changes). */
    GInetAddress *shown = g_inet_address_get_is_any (where) ?
        default_address (g_inet_address_get_family (where)) :
        g_object_ref (where);

    if (shown != NULL) {
      gchar *ip = g_inet_address_to_string (shown);

      self->url = link_to (self, ip,
          g_inet_address_get_family (shown) == G_SOCKET_FAMILY_IPV6);
      self->public_address = is_public (shown) ? g_strdup (ip) : NULL;
      g_free (ip);
    }
    if (g_inet_address_get_is_any (where)) {
      gchar *name = link_to (self, g_get_host_name (), FALSE);

      if (self->url == NULL)
        self->url = name;
      else
        self->name_url = name;
    }
    g_clear_object (&shown);
    g_object_unref (where);
  }
  return TRUE;
}

static void
signal_started (PmServer * self, GError * error)
{
  g_mutex_lock (&self->lock);
  self->error = error;
  self->started = TRUE;
  g_cond_signal (&self->cond);
  g_mutex_unlock (&self->lock);
}

static gpointer
server_thread (gpointer user_data)
{
  PmServer *self = user_data;
  GError *error = NULL;
  GSource *timer;
  gint64 ready;

  g_main_context_push_thread_default (self->context);
  pm_pad_log_ignore_this_thread ();

  self->soup = soup_server_new ("server-header", "pipeline-monitor ", NULL);
  soup_server_add_handler (self->soup, NULL, handle_ui, self, NULL);
  soup_server_add_handler (self->soup, "/api/hello", handle_hello, self, NULL);
  soup_server_add_handler (self->soup, "/api/graph", handle_graph, self, NULL);
  soup_server_add_handler (self->soup, "/api/log", handle_log, self, NULL);
  soup_server_add_handler (self->soup, "/api/levels", handle_levels, self,
      NULL);
  soup_server_add_handler (self->soup, "/api/findings", handle_findings, self,
      NULL);
  soup_server_add_handler (self->soup, "/api/properties", handle_properties,
      self, NULL);
  soup_server_add_handler (self->soup, "/api/recordings", handle_recordings,
      self, NULL);
  soup_server_add_handler (self->soup, "/api/opened", handle_opened, self,
      NULL);
  soup_server_add_handler (self->soup, "/api/dot", handle_dot, self, NULL);
  soup_server_add_handler (self->soup, "/api/performance", handle_performance,
      self, NULL);
  soup_server_add_handler (self->soup, "/api/pads", handle_watched_pads, self,
      NULL);
  soup_server_add_handler (self->soup, "/ws", handle_ws_request, self, NULL);
  soup_server_add_websocket_handler (self->soup, "/ws", NULL, NULL,
      handle_ws, self, NULL);

  if (!listen (self, &error)) {
    signal_started (self, error);
    goto done;
  }
  signal_started (self, NULL);

  timer = g_source_new (&tick_funcs, sizeof (GSource));
  g_source_set_callback (timer, tick, self, NULL);
  g_mutex_lock (&self->tick_lock);
  self->next_sample = g_get_monotonic_time () + TICK_US;
  ready = self->next_sample;
  /* Changes reported before the server started. */
  if (g_atomic_int_get (&self->update_scheduled) && self->change_due < ready)
    ready = self->change_due;
  g_source_set_ready_time (timer, ready);
  self->tick = timer;
  g_mutex_unlock (&self->tick_lock);
  g_source_attach (timer, self->context);
  g_main_loop_run (self->loop);
  g_mutex_lock (&self->tick_lock);
  g_source_destroy (self->tick);
  g_clear_pointer (&self->tick, g_source_unref);
  g_mutex_unlock (&self->tick_lock);
  if (self->audio_tick != NULL) {
    g_source_destroy (self->audio_tick);
    g_clear_pointer (&self->audio_tick, g_source_unref);
  }

done:
  while (self->clients->len > 0) {
    SoupWebsocketConnection *conn = g_ptr_array_steal_index (self->clients, 0);

    forget_client (self, conn);
    g_object_unref (conn);
  }
  soup_server_disconnect (self->soup);
  g_clear_object (&self->soup);
  while (g_main_context_iteration (self->context, FALSE));
  g_main_context_pop_thread_default (self->context);
  return NULL;
}

static gboolean
quit_loop (gpointer user_data)
{
  g_main_loop_quit (user_data);
  return G_SOURCE_REMOVE;
}

/* 128 random bits, as hex: from the system's source of secure randomness. */
static gchar *
random_token (void)
{
  guint8 bytes[16];
  GString *hex = g_string_new (NULL);
  guint i;

#ifdef G_OS_WIN32
  for (i = 0; i < sizeof (bytes); i += 4) {
    unsigned int r;

    rand_s (&r);
    memcpy (bytes + i, &r, 4);
  }
#else
  if (getentropy (bytes, sizeof (bytes)) != 0)
    g_error ("no secure random numbers for the token");
#endif
  for (i = 0; i < sizeof (bytes); i++)
    g_string_append_printf (hex, "%02x", bytes[i]);
  return g_string_free (hex, FALSE);
}

static gboolean
is_loopback (const gchar * address)
{
  GInetAddress *a;
  gboolean loopback;

  if (address == NULL || g_ascii_strcasecmp (address, "localhost") == 0)
    return TRUE;
  a = g_inet_address_new_from_string (address);
  loopback = a != NULL && g_inet_address_get_is_loopback (a);
  g_clear_object (&a);
  return loopback;
}

PmServer *
pm_server_new (PmModel * model, guint port, const gchar * ui_dir,
    GError ** error)
{
  return pm_server_new_full (model, port, ui_dir, NULL, error);
}

PmServer *
pm_server_new_full (PmModel * model, guint port, const gchar * ui_dir,
    const PmAccess * access, GError ** error)
{
  PmServer *self = g_new0 (PmServer, 1);

  if (access != NULL) {
    self->remote = !is_loopback (access->address);
    self->address = self->remote ? g_strdup (access->address) : NULL;
    if (self->remote && !access->no_token)
      self->token = access->token && *access->token ?
          g_strdup (access->token) : random_token ();
    self->show_secrets = access->show_secrets;
  }

  self->model = model;
  self->monitor = pm_monitor_new (model);
  self->latency = pm_latency_new (model);
  self->perf = pm_perf_new (model);
  self->findings = pm_findings_new (model);
  pm_findings_set_perf (self->findings, self->perf);
  /* Lets tests see leftover elements without waiting 30 s. */
  if (g_getenv ("PM_LEFTOVER_GRACE_MS") != NULL)
    pm_findings_set_leftover_times (self->findings,
        g_ascii_strtoll (g_getenv ("PM_LEFTOVER_GRACE_MS"), NULL, 10) * 1000,
        PM_LEFTOVER_WINDOW_US);
  /* Lets tests reach the "measure all" limit with a small pipeline. */
  if (g_getenv ("PM_MEASURE_ALL_LIMIT") != NULL)
    pm_latency_set_all_limit (self->latency,
        g_ascii_strtoull (g_getenv ("PM_MEASURE_ALL_LIMIT"), NULL, 10));
  self->ui_dir = g_strdup (ui_dir);
  self->requested_port = port;
  self->recorded = g_hash_table_new (NULL, NULL);
  self->flight_seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      g_free);
  {
    gchar *dir = pm_recorder_default_dir ();

    self->recorder = pm_recorder_new (dir, PM_RECORD_FILE_MAX,
        PM_RECORD_TOTAL_MAX);
    g_free (dir);
  }
  self->context = g_main_context_new ();
  self->loop = g_main_loop_new (self->context, FALSE);
  self->clients = g_ptr_array_new ();
  self->watches = g_hash_table_new_full (NULL, NULL, NULL,
      (GDestroyNotify) g_hash_table_unref);
  g_mutex_init (&self->lock);
  g_mutex_init (&self->tick_lock);
  g_cond_init (&self->cond);

  self->thread = g_thread_new ("pm-server", server_thread, self);

  g_mutex_lock (&self->lock);
  while (!self->started)
    g_cond_wait (&self->cond, &self->lock);
  g_mutex_unlock (&self->lock);

  if (self->error != NULL) {
    g_propagate_error (error, self->error);
    self->error = NULL;
    pm_server_free (self);
    return NULL;
  }
  return self;
}

void
pm_server_free (PmServer * self)
{
  GSource *source;

  g_free (self->address);
  g_free (self->token);
  g_free (self->name_url);
  g_free (self->public_address);

  pm_server_flush (self, TRUE);
  source = g_idle_source_new ();

  /* Queued rather than direct so a quit before the loop runs is not lost. */
  g_source_set_callback (source, quit_loop, self->loop, NULL);
  g_source_attach (source, self->context);
  g_source_unref (source);
  g_thread_join (self->thread);
  if (self->state_thread != NULL)
    g_thread_join (self->state_thread);
  if (self->flight_thread != NULL)
    g_thread_join (self->flight_thread);
  g_clear_pointer (&self->flight, pm_flight_free);
  g_hash_table_unref (self->flight_seen);
  g_free (self->flight_reason);
  g_free (self->flight_label);
  g_free (self->view);
  g_strfreev (self->pins);
  pm_recorder_free (self->recorder);
  g_hash_table_unref (self->recorded);

  g_ptr_array_unref (self->clients);
  g_hash_table_unref (self->watches);
  pm_latency_free (self->latency);
  pm_perf_free (self->perf);
  pm_findings_free (self->findings);
  pm_monitor_free (self->monitor);
  g_main_loop_unref (self->loop);
  g_main_context_unref (self->context);
  g_mutex_clear (&self->lock);
  g_mutex_clear (&self->tick_lock);
  g_cond_clear (&self->cond);
  g_free (self->last_graph);
  g_free (self->opened);
  g_free (self->ui_dir);
  g_free (self->last_levels);
  g_free (self->last_perf);
  g_free (self->last_findings);
  g_free (self->url);
  g_free (self);
}

typedef struct
{
  PmServer *server;
  PmRecorder *recorder;
  gboolean record;
  PmFlight *flight;
  guint64 flight_bytes;
  guint flight_max;
  guint64 flight_size;
  gint64 flight_span;
} PmRecordSetup;

static gboolean
apply_recordings (gpointer user_data)
{
  PmRecordSetup *setup = user_data;
  PmServer *self = setup->server;
  GError *error = NULL;

  pm_recorder_free (self->recorder);
  self->recorder = setup->recorder;
  if (setup->flight != NULL) {
    self->flight = setup->flight;
    self->flight_bytes = setup->flight_bytes;
    self->flight_max = setup->flight_max;
    self->flight_size = setup->flight_size;
    self->flight_span = setup->flight_span;
  }
  if (setup->record &&
      !start_recording (self, "recording", NULL, &error)) {
    g_printerr ("pipeline-monitor: cannot record: %s\n", error->message);
    g_error_free (error);
  }
  g_free (setup);
  return G_SOURCE_REMOVE;
}

typedef struct
{
  PmServer *server;
  gchar *opened;
} PmViewerSetup;

static gboolean
apply_viewer (gpointer user_data)
{
  PmViewerSetup *setup = user_data;

  setup->server->viewer = TRUE;
  g_free (setup->server->opened);
  setup->server->opened = setup->opened;
  g_free (setup);
  return G_SOURCE_REMOVE;
}

/* Serves recordings only (no program): pages show the viewer; opened is a
 * file to serve at /api/opened, or NULL. */
void
pm_server_set_viewer (PmServer * self, const gchar * opened)
{
  PmViewerSetup *setup = g_new0 (PmViewerSetup, 1);

  setup->server = self;
  setup->opened = g_strdup (opened);
  g_main_context_invoke (self->context, apply_viewer, setup);
}

/* Sets the recordings folder and limits; with record, starts recording. */
void
pm_server_set_pins (PmServer * self, const gchar * const *paths)
{
  g_strfreev (self->pins);
  self->pins = g_strdupv ((gchar **) paths);
}

void
pm_server_set_stalled_after (PmServer * self, gint ms)
{
  pm_findings_set_stalled_after (self->findings, ms);
}

void
pm_server_set_checks (PmServer * self, gint frozen_ms, gint black_ms,
    gint silence_ms)
{
  pm_findings_set_checks (self->findings, frozen_ms, black_ms, silence_ms);
}

void
pm_server_set_sync_tolerance (PmServer * self, gint64 late, gint64 early)
{
  pm_findings_set_sync_tolerance (self->findings, late, early);
}

gchar *
pm_server_set_ignore (PmServer * self, const gchar * spec)
{
  return pm_findings_set_ignore (self->findings, spec);
}

void
pm_server_set_recordings (PmServer * self, const PmRecordOptions * options)
{
  PmRecordSetup *setup = g_new0 (PmRecordSetup, 1);
  gchar *dir = options->dir ? g_strdup (options->dir) :
      pm_recorder_default_dir ();

  g_atomic_int_set (&self->record_pictures, options->pictures);
  setup->server = self;
  setup->recorder = pm_recorder_new (dir, options->file_max,
      options->total_max);
  setup->record = options->record;
  if (options->problems && self->flight == NULL) {
    setup->flight_bytes = MIN (options->file_max, FLIGHT_MAX_BYTES);
    setup->flight_span = options->last_us > 0 ? options->last_us :
        PM_RECORD_LAST_US;
    setup->flight = pm_flight_new (setup->flight_span, setup->flight_bytes);
    setup->flight_max = options->problems_max > 0 ? options->problems_max :
        PM_RECORD_PROBLEMS_MAX;
    setup->flight_size = options->problems_size > 0 ?
        options->problems_size : PM_RECORD_PROBLEMS_SIZE;
  }
  g_main_context_invoke (self->context, apply_recordings, setup);
  g_free (dir);
}

const gchar *
pm_server_get_url (PmServer * self)
{
  return self->url;
}

const gchar *
pm_server_get_token (PmServer * self)
{
  return self->token;
}

gboolean
pm_server_is_remote (PmServer * self)
{
  return self->remote;
}

const gchar *
pm_server_get_name_url (PmServer * self)
{
  return self->name_url;
}

const gchar *
pm_server_get_public_address (PmServer * self)
{
  return self->public_address;
}

gboolean
pm_server_address_is_public (const gchar * address)
{
  GInetAddress *a = g_inet_address_new_from_string (address);
  gboolean public = a != NULL && is_public (a);

  g_clear_object (&a);
  return public;
}
