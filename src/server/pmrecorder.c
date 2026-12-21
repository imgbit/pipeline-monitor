/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmrecorder.h"
#include "pmjson.h"

#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <stdio.h>
#include <string.h>
#ifdef G_OS_WIN32
#include <io.h>
#define fdopen _fdopen
#else
#define O_BINARY 0
#endif

#define NAME_PREFIX "pipeline-monitor-"
#define NAME_SUFFIX ".jsonl"
/* How much of a file is read for its header line. */
#define MAX_HEADER (1024 * 1024)

struct _PmRecorder
{
  GMutex lock;
  gchar *dir;
  guint64 file_max, total_max;
  /* The recording being written, if any. */
  FILE *file;
  gchar *name;
  gchar *kind;
  gint64 started;
  guint64 size;
  /* Why the last recording ended early, until the next one starts. */
  gchar *failure;
  /* What the list needs from each file's header (name -> PmHeader): read
   * once, again only when the file's size or time changes. */
  GHashTable *headers;
};

typedef struct
{
  guint64 size;
  gint64 modified;
  gchar *kind;
  gint64 started;
  gchar *reason;
} PmHeader;

static void
header_free (PmHeader * h)
{
  g_free (h->kind);
  g_free (h->reason);
  g_free (h);
}

PmRecorder *
pm_recorder_new (const gchar * dir, guint64 file_max, guint64 total_max)
{
  PmRecorder *self = g_new0 (PmRecorder, 1);

  g_mutex_init (&self->lock);
  self->dir = g_strdup (dir);
  self->file_max = file_max;
  /* A finished recording must fit, or keep_total would delete it. */
  self->total_max = MAX (total_max, file_max);
  self->headers = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
      (GDestroyNotify) header_free);
  return self;
}

void
pm_recorder_free (PmRecorder * self)
{
  pm_recorder_stop (self, "program-ended");
  g_free (self->dir);
  g_free (self->failure);
  g_hash_table_unref (self->headers);
  g_mutex_clear (&self->lock);
  g_free (self);
}

gchar *
pm_recorder_default_dir (void)
{
  return g_build_filename (g_get_user_data_dir (), "pipeline-monitor",
      "recordings", NULL);
}

/* Secrets */

/* Names of properties that hold secrets: a part (between - and _) is one of
 * these words, or the last part is "key" (srtp-key, not key-int-max). */
static gboolean
secret_name (const gchar * name)
{
  static const gchar *words[] = { "password", "passwd", "passphrase", "pw",
    "secret", "token", "credential", "credentials", "auth", NULL
  };
  gchar **parts = g_strsplit_set (name, "-_", -1);
  guint n = g_strv_length (parts), i;
  gboolean secret = n > 0 && g_ascii_strcasecmp (parts[n - 1], "key") == 0;

  for (i = 0; i < n && !secret; i++) {
    gchar *part = g_ascii_strdown (parts[i], -1);

    secret = g_strv_contains (words, part);
    g_free (part);
  }
  g_strfreev (parts);
  return secret;
}

/* An SDP's ICE password (a=ice-pwd:...), in any text. */
static GRegex *
ice_password (void)
{
  static GRegex *regex;

  if (g_once_init_enter (&regex)) {
    GRegex *r = g_regex_new ("(a=ice-pwd:)[^\\\\\\r\\n\"]+", G_REGEX_RAW,
        0, NULL);

    g_once_init_leave (&regex, r);
  }
  return regex;
}

/* user:password@ in a URI, in any text. */
static GRegex *
uri_login (void)
{
  static GRegex *regex;

  if (g_once_init_enter (&regex)) {
    GRegex *r = g_regex_new ("([a-zA-Z][a-zA-Z0-9+.-]*://)[^/@\\s]+@", 0, 0,
        NULL);

    g_once_init_leave (&regex, r);
  }
  return regex;
}

/* Hides secrets in node; TRUE if anything was changed. */
static gboolean
hide_in (JsonNode * node)
{
  gboolean changed = FALSE;

  if (JSON_NODE_HOLDS_ARRAY (node)) {
    JsonArray *array = json_node_get_array (node);
    guint i;

    for (i = 0; i < json_array_get_length (array); i++)
      changed |= hide_in (json_array_get_element (array, i));
  } else if (JSON_NODE_HOLDS_OBJECT (node)) {
    JsonObject *object = json_node_get_object (node);
    JsonNode *name = json_object_get_member (object, "name");
    GList *members = json_object_get_members (object), *l;

    for (l = members; l != NULL; l = l->next) {
      JsonNode *member = json_object_get_member (object, l->data);

      /* A property: {"name":"...","value":...,"default":...} */
      if (name != NULL && JSON_NODE_HOLDS_VALUE (name) &&
          json_node_get_value_type (name) == G_TYPE_STRING &&
          (g_str_equal (l->data, "value") || g_str_equal (l->data, "default"))
          && JSON_NODE_HOLDS_VALUE (member) &&
          json_node_get_value_type (member) == G_TYPE_STRING &&
          secret_name (json_node_get_string (name))) {
        json_node_set_string (member, "(hidden)");
        changed = TRUE;
      } else {
        changed |= hide_in (member);
      }
    }
    g_list_free (members);
  } else if (JSON_NODE_HOLDS_VALUE (node) &&
      json_node_get_value_type (node) == G_TYPE_STRING) {
    const gchar *text = json_node_get_string (node);
    gchar *logins = g_regex_replace (uri_login (), text, -1, 0,
        "\\1(hidden)@", 0, NULL);
    gchar *hidden = logins ? g_regex_replace (ice_password (), logins, -1, 0,
        "\\1(hidden)", 0, NULL) : NULL;

    g_free (logins);
    if (hidden != NULL && strcmp (hidden, text) != 0) {
      json_node_set_string (node, hidden);
      changed = TRUE;
    }
    g_free (hidden);
  } else if (JSON_NODE_HOLDS_VALUE (node) &&
      json_node_get_value_type (node) == G_TYPE_DOUBLE &&
      !isfinite (json_node_get_double (node))) {
    /* A number too large to read (1e999) would be written back as "inf",
     * which is not JSON: the whole file could not be read. */
    json_node_init_null (node);
    changed = TRUE;
  }
  return changed;
}

static gboolean
hide_property_line (const GMatchInfo * info, GString * out, gpointer data)
{
  gchar *name = g_match_info_fetch (info, 2);
  gchar *all = g_match_info_fetch (info, 0);

  if (secret_name (name)) {
    gchar *before = g_match_info_fetch (info, 1);

    g_string_append_printf (out, "%s%s=\\\"(hidden)\\\"", before, name);
    g_free (before);
  }
  else
    g_string_append (out, all);
  g_free (all);
  g_free (name);
  return FALSE;
}

/* Text that is not JSON (GStreamer's .dot: name=value, one per line in
 * newer versions, after a written \n in older ones): passwords in URIs and the values of
 * secret properties replaced by "(hidden)". */
gchar *
pm_recorder_hide_secrets_text (const gchar * text)
{
  static GRegex *property;
  gchar *logins, *hidden;

  if (g_once_init_enter (&property)) {
    GRegex *r = g_regex_new ("(^|\\\\n)([A-Za-z][A-Za-z0-9_-]*)="
        "(?:\\\\[^n]|[^\\\\\\n\"])*", G_REGEX_MULTILINE | G_REGEX_RAW, 0,
        NULL);

    g_once_init_leave (&property, r);
  }
  {
    gchar *uris = g_regex_replace (uri_login (), text, -1, 0,
        "\\1(hidden)@", 0, NULL);

    logins = uris ? g_regex_replace (ice_password (), uris, -1, 0,
        "\\1(hidden)", 0, NULL) : NULL;
    g_free (uris);
  }
  if (logins == NULL)
    return g_strdup (text);
  hidden = g_regex_replace_eval (property, logins, -1, 0, 0,
      hide_property_line, NULL, NULL);
  g_free (logins);
  return hidden != NULL ? hidden : g_strdup (text);
}

/* The message (JSON text) with passwords in URIs and the values of
 * secret properties replaced by "(hidden)". */
gchar *
pm_recorder_hide_secrets (const gchar * message)
{
  gchar *safe = pm_json_protect_big (message);
  JsonNode *root = json_from_string (safe, NULL);
  gchar *text, *written;

  g_free (safe);
  if (root == NULL)
    return g_strdup (message);
  /* Nothing to hide: the message as it is. */
  if (!hide_in (root)) {
    json_node_unref (root);
    return g_strdup (message);
  }
  written = json_to_string (root, FALSE);
  json_node_unref (root);
  text = pm_json_restore_big (written);
  g_free (written);
  /* Some json-glib versions turn escapes like \777 into bytes that are not
   * UTF-8, and then refuse their own output. */
  if (!g_utf8_validate (text, -1, NULL)) {
    gchar *valid = g_utf8_make_valid (text, -1);

    g_free (text);
    text = valid;
  }
  return text;
}

/* Files */

static gboolean
valid_name (const gchar * name)
{
  const gchar *c;

  if (name == NULL || !g_str_has_prefix (name, NAME_PREFIX) ||
      !g_str_has_suffix (name, NAME_SUFFIX) || strstr (name, "..") != NULL)
    return FALSE;
  for (c = name; *c != '\0'; c++)
    if (!g_ascii_isalnum (*c) && *c != '-' && *c != '_' && *c != '.')
      return FALSE;
  return TRUE;
}

/* pipeline-monitor-<program>-<YYYYMMDD-HHMMSS>[-snapshot|-problem[-LABEL]]
 * [-N].jsonl, not yet in the folder; label: the kind of problem. */
static gchar *
new_name (PmRecorder * self, const gchar * kind, const gchar * program,
    const gchar * label)
{
  GDateTime *now = g_date_time_new_now_local ();
  gchar *stamp = g_date_time_format (now, "%Y%m%d-%H%M%S");
  GString *base = g_string_new (NAME_PREFIX);
  const gchar *c;
  gchar *name = NULL;
  guint n;

  for (c = program && *program ? program : "program"; *c != '\0' &&
      base->len < strlen (NAME_PREFIX) + 40; c++)
    g_string_append_c (base, g_ascii_isalnum (*c) || *c == '-' ||
        *c == '_' ? *c : '_');
  g_string_append_printf (base, "-%s%s", stamp,
      g_strcmp0 (kind, "snapshot") == 0 ? "-snapshot" :
      g_strcmp0 (kind, "problem") == 0 ? "-problem" : "");
  if (g_strcmp0 (kind, "problem") == 0 && label != NULL && *label != '\0') {
    g_string_append_c (base, '-');
    for (c = label; *c != '\0' && c - label < 24; c++)
      g_string_append_c (base, g_ascii_isalnum (*c) || *c == '-' ? *c : '_');
  }
  for (n = 1; name == NULL; n++) {
    gchar *candidate = n == 1 ?
        g_strconcat (base->str, NAME_SUFFIX, NULL) :
        g_strdup_printf ("%s-%u%s", base->str, n, NAME_SUFFIX);
    gchar *path = g_build_filename (self->dir, candidate, NULL);

    if (!g_file_test (path, G_FILE_TEST_EXISTS))
      name = candidate;
    else
      g_free (candidate);
    g_free (path);
  }
  g_string_free (base, TRUE);
  g_free (stamp);
  g_date_time_unref (now);
  return name;
}

typedef struct
{
  gchar *name;
  guint64 size;
  gint64 modified;
} PmFile;

static void
file_free (PmFile * f)
{
  g_free (f->name);
  g_free (f);
}

static gint
older_first (gconstpointer a, gconstpointer b)
{
  const PmFile *fa = *(PmFile * const *) a, *fb = *(PmFile * const *) b;

  return (fa->modified > fb->modified) - (fa->modified < fb->modified);
}

/* The recordings in the folder, oldest first. */
static GPtrArray *
list_files (PmRecorder * self)
{
  GPtrArray *files = g_ptr_array_new_with_free_func ((GDestroyNotify)
      file_free);
  GDir *dir = g_dir_open (self->dir, 0, NULL);
  const gchar *name;

  while (dir != NULL && (name = g_dir_read_name (dir)) != NULL) {
    gchar *path;
    GStatBuf st;

    if (!valid_name (name))
      continue;
    path = g_build_filename (self->dir, name, NULL);
    if (g_stat (path, &st) == 0) {
      PmFile *f = g_new0 (PmFile, 1);

      f->name = g_strdup (name);
      f->size = st.st_size;
      f->modified = (gint64) st.st_mtime * G_USEC_PER_SEC;
      g_ptr_array_add (files, f);
    }
    g_free (path);
  }
  if (dir != NULL)
    g_dir_close (dir);
  g_ptr_array_sort (files, older_first);
  return files;
}

/* Removes the oldest recordings (never the running one) until the folder
 * holds at most total_max bytes. */
static void
keep_total (PmRecorder * self)
{
  GPtrArray *files = list_files (self);
  guint64 total = 0;
  guint i;

  for (i = 0; i < files->len; i++)
    total += ((PmFile *) g_ptr_array_index (files, i))->size;
  for (i = 0; i < files->len && total > self->total_max; i++) {
    PmFile *f = g_ptr_array_index (files, i);
    gchar *path;

    if (g_strcmp0 (f->name, self->name) == 0)
      continue;
    path = g_build_filename (self->dir, f->name, NULL);
    if (g_unlink (path) == 0)
      total -= f->size;
    g_free (path);
  }
  g_ptr_array_unref (files);
}

static gboolean
write_line (PmRecorder * self, const gchar * text)
{
  if (fputs (text, self->file) < 0 || fputc ('\n', self->file) == EOF ||
      fflush (self->file) != 0)
    return FALSE;
  self->size += strlen (text) + 1;
  return TRUE;
}

static void
close_file (PmRecorder * self, const gchar * reason)
{
  gchar *body = g_strdup_printf ("{\"reason\":\"%s\"}", reason);
  gchar *end = pm_json_message ("end", body);

  /* After a failed write this may fail too: readers do without it. */
  write_line (self, end);
  fclose (self->file);
  self->file = NULL;
  g_clear_pointer (&self->name, g_free);
  g_clear_pointer (&self->kind, g_free);
  g_free (end);
  g_free (body);
}

/* Ends the recording after a failed write (e.g. the disk is full). */
static void
write_failed (PmRecorder * self)
{
  gint err = errno;

  g_free (self->failure);
  self->failure = g_strdup_printf ("The recording %s ended: %s.", self->name,
      g_strerror (err));
  close_file (self, "error");
}

/* Creates a recording (kind "recording" or "snapshot") and writes its
 * header with hello and view (JSON objects, or NULL). */
/* A new file in the folder, only the user may read it: it shows what the
 * program does. A name taken since new_name looked is tried again. */
static FILE *
open_new (PmRecorder * self, const gchar * kind, const gchar * program,
    const gchar * label, gchar ** name, GError ** error)
{
  gchar *path = NULL;
  FILE *file = NULL;
  gint fd = -1, tries;

  for (tries = 0; tries < 5; tries++) {
    *name = new_name (self, kind, program, label);
    path = g_build_filename (self->dir, *name, NULL);
    fd = g_open (path, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, 0600);
    if (fd >= 0 || errno != EEXIST)
      break;
    g_clear_pointer (name, g_free);
    g_clear_pointer (&path, g_free);
  }
  if (fd >= 0 && (file = fdopen (fd, "wb")) == NULL)
    g_close (fd, NULL);
  if (file == NULL) {
    gint err = errno;

    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
        "Cannot write in %s: %s", self->dir, g_strerror (err));
    if (path != NULL && fd >= 0)
      g_unlink (path);
    g_clear_pointer (name, g_free);
  }
  g_free (path);
  return file;
}

static GString *
header_line (const gchar * kind, gint64 started, const gchar * hello,
    const gchar * view, const gchar * reason)
{
  GString *header = g_string_new ("{\"format\":\"pipeline-monitor-recording\",");

  g_string_append_printf (header, "\"version\":%d,\"protocol\":%d,"
      "\"kind\":", PM_RECORDING_FORMAT_VERSION, PM_PROTOCOL);
  pm_json_append_string (header, kind);
  g_string_append_printf (header, ",\"started\":%" G_GINT64_FORMAT
      ",\"hello\":%s,\"view\":%s", started, hello ? hello : "null",
      view ? view : "null");
  if (reason != NULL) {
    g_string_append (header, ",\"reason\":");
    pm_json_append_string (header, reason);
  }
  g_string_append_c (header, '}');
  return header;
}

gboolean
pm_recorder_start (PmRecorder * self, const gchar * kind,
    const gchar * program, const gchar * hello, const gchar * view,
    GError ** error)
{
  GString *header;
  gchar *path = NULL, *hidden;
  gboolean ok = FALSE;

  g_mutex_lock (&self->lock);
  if (self->file != NULL) {
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_BUSY,
        "A recording is already running.");
    goto done;
  }
  if (g_mkdir_with_parents (self->dir, 0700) != 0) {
    gint err = errno;

    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
        "Cannot create %s: %s", self->dir, g_strerror (err));
    goto done;
  }
  keep_total (self);
  g_clear_pointer (&self->failure, g_free);

  self->file = open_new (self, kind, program, NULL, &self->name, error);
  if (self->file == NULL)
    goto done;
  self->kind = g_strdup (kind);
  self->started = g_get_real_time ();
  self->size = 0;

  header = header_line (kind, self->started, hello, view, NULL);
  hidden = pm_recorder_hide_secrets (header->str);
  ok = write_line (self, hidden);
  if (!ok) {
    gint err = errno;

    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
        "Cannot write %s: %s", self->name, g_strerror (err));
    fclose (self->file);
    self->file = NULL;
    path = g_build_filename (self->dir, self->name, NULL);
    g_unlink (path);
    g_free (path);
    g_clear_pointer (&self->name, g_free);
    g_clear_pointer (&self->kind, g_free);
  }
  g_free (hidden);
  g_string_free (header, TRUE);

done:
  g_mutex_unlock (&self->lock);
  return ok;
}

/* Appends a message, secrets hidden. At the file limit the recording ends
 * (reason "limit"). FALSE if no recording is running (any more). */
gboolean
pm_recorder_write (PmRecorder * self, const gchar * message)
{
  gchar *hidden;
  gboolean written = FALSE;

  g_mutex_lock (&self->lock);
  if (self->file != NULL) {
    hidden = pm_recorder_hide_secrets (message);
    if (self->size + strlen (hidden) + 1 > self->file_max) {
      close_file (self, "limit");
      keep_total (self);
    } else if (write_line (self, hidden)) {
      written = TRUE;
    } else {
      write_failed (self);
      keep_total (self);
    }
    g_free (hidden);
  }
  g_mutex_unlock (&self->lock);
  return written;
}

/* Ends the running recording, if any, with a last {"type":"end"} line. */
void
pm_recorder_stop (PmRecorder * self, const gchar * reason)
{
  g_mutex_lock (&self->lock);
  if (self->file != NULL) {
    close_file (self, reason);
    keep_total (self);
  }
  g_mutex_unlock (&self->lock);
}

/* A whole recording at once, beside a running one: the header, the
 * messages (secrets hidden) and the end. Returns the file's path. */
gchar *
pm_recorder_save (PmRecorder * self, const gchar * kind,
    const gchar * program, const gchar * label, const gchar * hello,
    const gchar * view, const gchar * reason, gint64 started,
    GPtrArray * messages, GError ** error)
{
  gchar *name = NULL, *path = NULL, *end, *body;
  GString *header;
  FILE *file;
  gboolean ok;
  guint i;

  g_mutex_lock (&self->lock);
  if (g_mkdir_with_parents (self->dir, 0700) != 0) {
    gint err = errno;

    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
        "Cannot create %s: %s", self->dir, g_strerror (err));
    goto done;
  }
  file = open_new (self, kind, program, label, &name, error);
  if (file == NULL)
    goto done;
  header = header_line (kind, started, hello, view, reason);
  messages = g_ptr_array_ref (messages);
  g_ptr_array_insert (messages, 0, g_string_free (header, FALSE));
  body = g_strdup_printf ("{\"reason\":\"%s\"}", kind);
  end = pm_json_message ("end", body);
  g_free (body);
  g_ptr_array_add (messages, end);
  ok = TRUE;
  for (i = 0; ok && i < messages->len; i++) {
    gchar *hidden = pm_recorder_hide_secrets (g_ptr_array_index (messages,
            i));

    ok = fputs (hidden, file) >= 0 && fputc ('\n', file) != EOF;
    g_free (hidden);
  }
  g_free (g_ptr_array_steal_index (messages, messages->len - 1));
  g_free (g_ptr_array_steal_index (messages, 0));
  g_ptr_array_unref (messages);
  path = g_build_filename (self->dir, name, NULL);
  if (fclose (file) != 0 || !ok) {
    gint err = errno;

    g_set_error (error, G_FILE_ERROR, g_file_error_from_errno (err),
        "Cannot write %s: %s", name, g_strerror (err));
    g_unlink (path);
    g_clear_pointer (&path, g_free);
  }
  keep_total (self);

done:
  g_mutex_unlock (&self->lock);
  g_free (name);
  return path;
}

gboolean
pm_recorder_running (PmRecorder * self)
{
  gboolean running;

  g_mutex_lock (&self->lock);
  running = self->file != NULL;
  g_mutex_unlock (&self->lock);
  return running;
}

/* The header of a recording file, parsed, or NULL. */
static JsonObject *
read_header (const gchar * path)
{
  FILE *file = g_fopen (path, "rb");
  GString *line = g_string_new (NULL);
  JsonNode *root;
  JsonObject *header = NULL;
  gchar block[16384];
  gsize got;

  if (file == NULL) {
    g_string_free (line, TRUE);
    return NULL;
  }
  /* The first line, read in blocks (byte by byte was slow on big
   * headers), at most MAX_HEADER bytes. */
  while (line->len < MAX_HEADER &&
      (got = fread (block, 1, sizeof (block), file)) > 0) {
    const gchar *end = memchr (block, '\n', got);
    gsize take = MIN (end ? (gsize) (end - block) : got,
        MAX_HEADER - line->len);

    g_string_append_len (line, block, take);
    /* A short block is the end of the file, or an error: no more reads. */
    if (end != NULL || got < sizeof (block))
      break;
  }
  fclose (file);
  root = json_from_string (line->str, NULL);
  if (root != NULL && JSON_NODE_HOLDS_OBJECT (root))
    header = json_object_ref (json_node_get_object (root));
  if (root != NULL)
    json_node_unref (root);
  g_string_free (line, TRUE);
  return header;
}

/* A header's member if it is a string (else NULL), or a whole number
 * (else 0): files may hold anything there. */
static const gchar *
header_string (JsonObject * header, const gchar * name)
{
  JsonNode *node = header ? json_object_get_member (header, name) : NULL;

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
      json_node_get_value_type (node) != G_TYPE_STRING)
    return NULL;
  return json_node_get_string (node);
}

static gint64
header_int (JsonObject * header, const gchar * name)
{
  JsonNode *node = header ? json_object_get_member (header, name) : NULL;

  if (node == NULL || !JSON_NODE_HOLDS_VALUE (node) ||
      json_node_get_value_type (node) != G_TYPE_INT64)
    return 0;
  return json_node_get_int (node);
}

typedef struct
{
  gchar *name, *kind, *reason;
  gint64 started, last;
  guint64 size;
  gboolean running;
} PmListed;

static void
listed_free (PmListed * l)
{
  g_free (l->name);
  g_free (l->kind);
  g_free (l->reason);
  g_free (l);
}

static gint
newer_first (gconstpointer a, gconstpointer b)
{
  const PmListed *la = *(PmListed * const *) a, *lb = *(PmListed * const *) b;

  if (la->started != lb->started)
    return (la->started < lb->started) - (la->started > lb->started);
  return g_strcmp0 (lb->name, la->name);
}

/* {"folder","file_max","total_max","failure","recordings":[{"name","kind",
 * "started","last","size","running"}]}, the latest started first. */
gchar *
pm_recorder_list_json (PmRecorder * self)
{
  GString *json = g_string_new ("{\"folder\":");
  GPtrArray *files, *listed = g_ptr_array_new_with_free_func ((GDestroyNotify)
      listed_free);
  guint i;

  g_mutex_lock (&self->lock);
  pm_json_append_string (json, self->dir);
  g_string_append_printf (json, ",\"file_max\":%" G_GUINT64_FORMAT
      ",\"total_max\":%" G_GUINT64_FORMAT ",\"failure\":",
      self->file_max, self->total_max);
  pm_json_append_string (json, self->failure);
  g_string_append (json, ",\"recordings\":[");
  files = list_files (self);
  for (i = 0; i < files->len; i++) {
    PmFile *f = g_ptr_array_index (files, i);
    PmListed *l = g_new0 (PmListed, 1);

    l->name = g_strdup (f->name);
    l->size = f->size;
    l->running = g_strcmp0 (f->name, self->name) == 0;
    if (l->running) {
      l->kind = g_strdup (self->kind);
      l->started = self->started;
      l->last = g_get_real_time ();
    } else {
      PmHeader *h = g_hash_table_lookup (self->headers, f->name);

      if (h == NULL || h->size != f->size || h->modified != f->modified) {
        gchar *path = g_build_filename (self->dir, f->name, NULL);
        JsonObject *header = read_header (path);

        h = g_new0 (PmHeader, 1);
        h->size = f->size;
        h->modified = f->modified;
        h->kind = g_strdup (header_string (header, "kind"));
        h->started = header_int (header, "started");
        h->reason = g_strdup (header_string (header, "reason"));
        g_hash_table_insert (self->headers, g_strdup (f->name), h);
        if (header != NULL)
          json_object_unref (header);
        g_free (path);
      }
      l->kind = g_strdup (h->kind);
      l->reason = g_strdup (h->reason);
      l->started = h->started;
      l->last = f->modified;
    }
    g_ptr_array_add (listed, l);
  }
  /* Files gone from the folder are forgotten. */
  {
    GHashTableIter iter;
    gpointer name;
    GHashTable *present = g_hash_table_new (g_str_hash, g_str_equal);

    for (i = 0; i < files->len; i++)
      g_hash_table_add (present, ((PmFile *) g_ptr_array_index (files,
                  i))->name);
    g_hash_table_iter_init (&iter, self->headers);
    while (g_hash_table_iter_next (&iter, &name, NULL))
      if (!g_hash_table_contains (present, name))
        g_hash_table_iter_remove (&iter);
    g_hash_table_unref (present);
  }
  g_ptr_array_unref (files);
  g_mutex_unlock (&self->lock);

  g_ptr_array_sort (listed, newer_first);
  for (i = 0; i < listed->len; i++) {
    PmListed *l = g_ptr_array_index (listed, i);

    if (i > 0)
      g_string_append_c (json, ',');
    g_string_append (json, "{\"name\":");
    pm_json_append_string (json, l->name);
    g_string_append (json, ",\"kind\":");
    pm_json_append_string (json, l->kind);
    if (l->reason != NULL) {
      g_string_append (json, ",\"reason\":");
      pm_json_append_string (json, l->reason);
    }
    g_string_append_printf (json, ",\"started\":%" G_GINT64_FORMAT
        ",\"last\":%" G_GINT64_FORMAT ",\"size\":%" G_GUINT64_FORMAT
        ",\"running\":%s}", l->started, l->last, l->size,
        l->running ? "true" : "false");
  }
  g_ptr_array_unref (listed);
  g_string_append (json, "]}");
  return g_string_free (json, FALSE);
}

/* The full path of the recording called name, or NULL if there is none. */
gchar *
pm_recorder_path (PmRecorder * self, const gchar * name)
{
  gchar *path;

  if (!valid_name (name))
    return NULL;
  path = g_build_filename (self->dir, name, NULL);
  if (!g_file_test (path, G_FILE_TEST_IS_REGULAR))
    g_clear_pointer (&path, g_free);
  return path;
}

/* Deletes a recording that is not running. */
gboolean
pm_recorder_delete (PmRecorder * self, const gchar * name)
{
  gchar *path;
  gboolean deleted = FALSE;

  g_mutex_lock (&self->lock);
  if (g_strcmp0 (name, self->name) != 0 &&
      (path = pm_recorder_path (self, name)) != NULL) {
    deleted = g_unlink (path) == 0;
    g_free (path);
  }
  g_mutex_unlock (&self->lock);
  return deleted;
}
