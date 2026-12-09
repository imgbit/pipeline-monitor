/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmmodel.h"
#include "pmjson.h"
#include "pmthread.h"

typedef struct _PmElement PmElement;

struct _PmElement
{
  guint64 id;
  gchar *name;
  gchar *factory;
  gchar *type;
  gboolean is_bin;
  gboolean is_pipeline;
  GstState state;
  GstState pending;
  /* When the pending state was set (monotonic µs), 0 if none. */
  gint64 pending_since;
  /* When the state last changed (monotonic µs). */
  gint64 state_since;
  /* Descriptions from missing-plugin messages. */
  GPtrArray *missing;
  guint64 errors;
  guint64 warnings;
  /* Queues: counted from their signals and BUFFERING messages. */
  guint64 overruns;
  guint64 underruns;
  gint buffering;
  /* A sink that warned it has no room for its processing deadline. */
  gboolean no_room;
  /* Its last QoS message's totals (buffers), once it posted one. */
  gboolean has_qos;
  guint64 qos_processed, qos_dropped;
  /* An appsrc: the appsinks its buffers were seen to come from
   * (PmFedBy), NULL until one is. */
  GPtrArray *fed_by;
  PmPreroll preroll;
  gboolean live;
  /* Gives the element back while it exists, without keeping it alive. */
  GWeakRef ref;
  PmElement *parent;
  GPtrArray *children;
  GPtrArray *pads;
  /* Taken out of a bin (monotonic µs), 0 if in one or never was; the path
   * it had there and the id of the pipeline it left. */
  gint64 removed_at;
  gchar *left_path;
  guint64 left_pipeline;
};

typedef struct _PmPad PmPad;

struct _PmPad
{
  guint64 id;
  gchar *name;
  GstPadDirection direction;
  gchar *presence;
  gchar *caps;
  gboolean is_ghost;
  /* The last push or pull that did not return OK, if any: data stopped
   * here. Times in µs since 1970. */
  GstFlowReturn flow;
  guint64 flow_count;
  gint64 flow_first, flow_last;
  PmElement *element;
  /* Gives the pad back while it exists, without keeping it alive. */
  GWeakRef ref;
};

/* A link that could not be made, with what each pad could handle. */
typedef struct
{
  gpointer src, sink;
  gchar *src_path, *sink_path;
  gchar *result;
  gchar *src_caps, *sink_caps;
} PmFailedLink;

#define MAX_FAILED_LINKS 20

static void failed_link_free (PmFailedLink * f);

typedef struct _PmLink PmLink;

struct _PmLink
{
  gpointer src;
  gpointer sink;
};

#define LOG_SIZE 500

typedef struct _PmLogEntry PmLogEntry;

struct _PmLogEntry
{
  guint64 id;
  guint64 seq;
  gint64 first;
  gint64 last;
  guint64 count;
  PmLogLevel level;
  gchar *source;
  guint64 element_id;
  gchar *path;
  gchar *text;
  gchar *debug;
  gchar *domain;
  gint code;
  gchar *key;
  GList *link;
};

/* Objects are keyed by address. The model holds no references and only
 * reads an object while a caller passes it in. */
struct _PmModel
{
  GMutex lock;
  guint64 next_id;
  GHashTable *elements;
  GHashTable *pads;
  GHashTable *links_by_src;
  GHashTable *links_by_sink;
  /* PmFailedLink, oldest first. */
  GQueue failed_links;

  PmModelChangedFunc changed_func;
  gpointer changed_data;

  /* Oldest first. Repeats of an entry update it and move it to the end. */
  gboolean log_enabled;
  GQueue log;
  GHashTable *log_by_key;
  guint64 next_log_id;
  guint64 log_seq;

  /* PmThread by id; ids are never reused. serial tells models apart in the
   * threads' own records (a new model may reuse a freed one's address). */
  GHashTable *threads;
  gint last_thread;
  guint serial;
};

typedef struct
{
  gint id;
  guint64 os_id;
  gchar *name;
  /* Runs a GStreamer task; alive until the task ends. */
  gboolean task;
  gboolean alive;
  /* The operating system no longer has it; kept for a pad that shows it. */
  gboolean gone;
  gint64 created_us;
} PmThread;

/* Each thread's own record of its id, for the model with that serial. */
typedef struct
{
  guint serial;
  gint id;
} PmThreadKey;

static GPrivate thread_key = G_PRIVATE_INIT (g_free);
static GQuark timing_quark (void);
static guint model_serial;

static void
pm_thread_free (PmThread * thread)
{
  g_free (thread->name);
  g_free (thread);
}

static void
pm_element_free (PmElement * element)
{
  g_free (element->name);
  g_free (element->factory);
  g_free (element->type);
  g_free (element->left_path);
  if (element->fed_by != NULL)
    g_ptr_array_unref (element->fed_by);
  g_ptr_array_unref (element->children);
  g_ptr_array_unref (element->pads);
  if (element->missing != NULL)
    g_ptr_array_unref (element->missing);
  g_weak_ref_clear (&element->ref);
  g_free (element);
}

static void
pm_log_entry_free (PmLogEntry * entry)
{
  g_free (entry->source);
  g_free (entry->path);
  g_free (entry->text);
  g_free (entry->debug);
  g_free (entry->domain);
  g_free (entry->key);
  g_free (entry);
}

static void
pm_pad_free (PmPad * pad)
{
  g_free (pad->name);
  g_free (pad->presence);
  g_free (pad->caps);
  g_weak_ref_clear (&pad->ref);
  g_free (pad);
}

/* Pads' push records: made in pm_model_new, before any streaming thread
 * reads it. */
static GQuark timing_q;

PmModel *
pm_model_new (void)
{
  PmModel *model = g_new0 (PmModel, 1);

  if (timing_q == 0)
    timing_q = g_quark_from_static_string ("pipeline-monitor-push");
  g_mutex_init (&model->lock);
  model->next_id = 1;
  model->elements = g_hash_table_new_full (NULL, NULL, NULL,
      (GDestroyNotify) pm_element_free);
  model->pads = g_hash_table_new_full (NULL, NULL, NULL,
      (GDestroyNotify) pm_pad_free);
  model->links_by_src = g_hash_table_new (NULL, NULL);
  model->links_by_sink = g_hash_table_new_full (NULL, NULL, NULL, g_free);
  model->log_enabled = TRUE;
  g_queue_init (&model->log);
  model->log_by_key = g_hash_table_new (g_str_hash, g_str_equal);
  model->next_log_id = 1;
  model->threads = g_hash_table_new_full (NULL, NULL, NULL,
      (GDestroyNotify) pm_thread_free);
  model->serial = g_atomic_int_add (&model_serial, 1) + 1;

  return model;
}

void
pm_model_free (PmModel * model)
{
  g_queue_clear_full (&model->failed_links, (GDestroyNotify) failed_link_free);
  g_hash_table_unref (model->links_by_src);
  g_hash_table_unref (model->links_by_sink);
  g_hash_table_unref (model->pads);
  g_hash_table_unref (model->elements);
  g_hash_table_unref (model->log_by_key);
  g_queue_clear_full (&model->log, (GDestroyNotify) pm_log_entry_free);
  g_hash_table_unref (model->threads);
  g_mutex_clear (&model->lock);
  g_free (model);
}

/* Called with the lock held, so the callback must be cheap. Holding the lock
 * also means no call is in progress once the callback is cleared. */
static void
changed (PmModel * model)
{
  if (model->changed_func != NULL)
    model->changed_func (model->changed_data);
}

void
pm_model_set_changed_func (PmModel * model, PmModelChangedFunc func,
    gpointer user_data)
{
  g_mutex_lock (&model->lock);
  model->changed_func = func;
  model->changed_data = user_data;
  g_mutex_unlock (&model->lock);
}

static void
remove_link (PmModel * model, PmLink * link)
{
  changed (model);
  g_hash_table_remove (model->links_by_src, link->src);
  g_hash_table_remove (model->links_by_sink, link->sink);
}

static void
remove_links_of (PmModel * model, gpointer pad)
{
  PmLink *link;

  if ((link = g_hash_table_lookup (model->links_by_src, pad)))
    remove_link (model, link);
  if ((link = g_hash_table_lookup (model->links_by_sink, pad)))
    remove_link (model, link);
}

static void
failed_link_free (PmFailedLink * f)
{
  g_free (f->src_path);
  g_free (f->sink_path);
  g_free (f->result);
  g_free (f->src_caps);
  g_free (f->sink_caps);
  g_free (f);
}

/* Forgets failed links of a pad: it is gone, or linked now. A failed link
 * stays while its src pad is there and not linked: the
 * other side may be gone already (gst-launch removes the capsfilter it
 * made for the link), its name and caps are kept as text. */
static void
forget_failed_links (PmModel * model, gpointer pad)
{
  GList *l = model->failed_links.head;

  while (l != NULL) {
    GList *next = l->next;
    PmFailedLink *f = l->data;

    if (f->src == pad) {
      failed_link_free (f);
      g_queue_delete_link (&model->failed_links, l);
      changed (model);
    } else if (f->sink == pad) {
      f->sink = NULL;
    }
    l = next;
  }
}

static void
remove_pad (PmModel * model, gpointer object)
{
  PmPad *pad = g_hash_table_lookup (model->pads, object);

  remove_links_of (model, object);
  forget_failed_links (model, object);
  if (pad == NULL)
    return;
  g_ptr_array_remove (pad->element->pads, object);
  g_hash_table_remove (model->pads, object);
  changed (model);
}

static void
set_parent (PmModel * model, gpointer object, PmElement * element,
    PmElement * parent)
{
  if (element->parent == parent)
    return;
  changed (model);
  if (element->parent != NULL)
    g_ptr_array_remove (element->parent->children, object);
  element->parent = parent;
  if (parent != NULL)
    g_ptr_array_add (parent->children, object);
}

static void
remove_element (PmModel * model, gpointer object, PmElement * element)
{
  while (element->children->len > 0) {
    gpointer child = g_ptr_array_index (element->children, 0);
    set_parent (model, child, g_hash_table_lookup (model->elements, child),
        NULL);
  }
  while (element->pads->len > 0)
    remove_pad (model, g_ptr_array_index (element->pads, 0));
  set_parent (model, object, element, NULL);
  g_hash_table_remove (model->elements, object);
}

static gboolean
replace_string (gchar ** dest, const gchar * value)
{
  if (value == NULL || g_strcmp0 (*dest, value) == 0)
    return FALSE;
  g_free (*dest);
  *dest = g_strdup (value);
  return TRUE;
}

void
pm_model_update_element (PmModel * model, gpointer object, const gchar * name,
    const gchar * factory, const gchar * type, gboolean is_bin,
    gboolean is_pipeline)
{
  PmElement *element;
  gboolean updated = FALSE;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element == NULL) {
    updated = TRUE;
    element = g_new0 (PmElement, 1);
    element->id = model->next_id++;
    element->state = GST_STATE_NULL;
    element->children = g_ptr_array_new ();
    element->pads = g_ptr_array_new ();
    element->buffering = -1;
    g_weak_ref_init (&element->ref, object);
    g_hash_table_insert (model->elements, object, element);
  }
  updated |= replace_string (&element->name, name);
  updated |= replace_string (&element->factory, factory);
  updated |= replace_string (&element->type, type);
  updated |= element->is_bin != is_bin || element->is_pipeline != is_pipeline;
  element->is_bin = is_bin;
  element->is_pipeline = is_pipeline;
  if (updated)
    changed (model);
  g_mutex_unlock (&model->lock);
}

static gchar *element_path (PmElement * element);
static PmElement *top_level (PmElement * element);

void
pm_model_set_parent (PmModel * model, gpointer object, gpointer parent)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL) {
    PmElement *to = parent ? g_hash_table_lookup (model->elements, parent)
        : NULL;

    /* Leaving a pipeline: noted, to see whether it is freed. */
    if (to == NULL && element->parent != NULL &&
        top_level (element)->is_pipeline) {
      g_free (element->left_path);
      element->left_path = element_path (element);
      element->left_pipeline = top_level (element)->id;
      element->removed_at = g_get_monotonic_time ();
    } else if (to != NULL) {
      element->removed_at = 0;
    }
    set_parent (model, object, element, to);
  }
  g_mutex_unlock (&model->lock);
}

static void
store_state (PmModel * model, gpointer object, GstState state,
    GstState pending)
{
  PmElement *element = g_hash_table_lookup (model->elements, object);

  if (element != NULL && (element->state != state ||
          element->pending != pending)) {
    if (state != element->state)
      element->state_since = g_get_monotonic_time ();
    if (pending == GST_STATE_VOID_PENDING)
      element->pending_since = 0;
    else if (pending != element->pending)
      element->pending_since = g_get_monotonic_time ();
    element->state = state;
    element->pending = pending;
    changed (model);
  }
}

/* Reads the state inside the lock so that concurrent callers cannot store
 * an older value over a newer one. */
void
pm_model_sync_state (PmModel * model, GstElement * object)
{
  g_mutex_lock (&model->lock);
  store_state (model, object, GST_STATE (object), GST_STATE_PENDING (object));
  g_mutex_unlock (&model->lock);
}

void
pm_model_set_state (PmModel * model, gpointer object, GstState state,
    GstState pending)
{
  g_mutex_lock (&model->lock);
  store_state (model, object, state, pending);
  g_mutex_unlock (&model->lock);
}

void
pm_model_add_pad (PmModel * model, gpointer element_object, gpointer object,
    const gchar * name, GstPadDirection direction, const gchar * presence,
    gboolean is_ghost)
{
  PmElement *element;
  PmPad *pad;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, element_object);
  if (element == NULL)
    goto done;

  pad = g_hash_table_lookup (model->pads, object);
  if (pad == NULL) {
    pad = g_new0 (PmPad, 1);
    pad->id = model->next_id++;
    g_weak_ref_init (&pad->ref, object);
    g_hash_table_insert (model->pads, object, pad);
  } else {
    g_ptr_array_remove (pad->element->pads, object);
  }
  replace_string (&pad->name, name);
  replace_string (&pad->presence, presence);
  pad->direction = direction;
  pad->is_ghost = is_ghost;
  pad->element = element;
  g_ptr_array_add (element->pads, object);
  changed (model);

done:
  g_mutex_unlock (&model->lock);
}

/* Returns a new reference to the pad with this id, or NULL if the model
 * doesn't know it or it no longer exists. Only used when the page pins a
 * pad, so a linear search is fine. */
GstPad *
pm_model_get_pad (PmModel * model, guint64 id)
{
  GHashTableIter iter;
  gpointer value;
  GstPad *object = NULL;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->pads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmPad *pad = value;

    if (pad->id == id) {
      object = g_weak_ref_get (&pad->ref);
      break;
    }
  }
  g_mutex_unlock (&model->lock);
  return object;
}

/* caps is the pad's current caps as text, or NULL when it has none. */
void
pm_model_set_caps (PmModel * model, gpointer object, const gchar * caps)
{
  PmPad *pad;

  g_mutex_lock (&model->lock);
  pad = g_hash_table_lookup (model->pads, object);
  if (pad != NULL && g_strcmp0 (pad->caps, caps) != 0) {
    g_free (pad->caps);
    pad->caps = g_strdup (caps);
    changed (model);
  }
  g_mutex_unlock (&model->lock);
}

void
pm_model_remove_pad (PmModel * model, gpointer object)
{
  g_mutex_lock (&model->lock);
  remove_pad (model, object);
  g_mutex_unlock (&model->lock);
}

void
pm_model_link (PmModel * model, gpointer src, gpointer sink)
{
  PmLink *link;

  g_mutex_lock (&model->lock);
  if ((link = g_hash_table_lookup (model->links_by_src, src)))
    remove_link (model, link);
  if ((link = g_hash_table_lookup (model->links_by_sink, sink)))
    remove_link (model, link);

  forget_failed_links (model, src);
  forget_failed_links (model, sink);
  link = g_new0 (PmLink, 1);
  link->src = src;
  link->sink = sink;
  g_hash_table_insert (model->links_by_src, src, link);
  g_hash_table_insert (model->links_by_sink, sink, link);
  changed (model);
  g_mutex_unlock (&model->lock);
}

void
pm_model_unlink (PmModel * model, gpointer src, gpointer sink)
{
  PmLink *link;

  g_mutex_lock (&model->lock);
  link = g_hash_table_lookup (model->links_by_src, src);
  if (link != NULL && link->sink == sink)
    remove_link (model, link);
  g_mutex_unlock (&model->lock);
}

void
pm_model_remove_object (PmModel * model, gpointer object)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL)
    remove_element (model, object, element);
  else
    remove_pad (model, object);
  g_mutex_unlock (&model->lock);
}

/* Names and texts: "" when missing. */
static void
append_string (GString * json, const gchar * str)
{
  pm_json_append_string (json, str ? str : "");
}

static void
append_pad (GString * json, PmPad * pad, const gchar * element_path,
    GHashTable * threads)
{
  gchar *path = g_strdup_printf ("%s:%s", element_path, pad->name);
  GstPad *object = g_weak_ref_get (&pad->ref);

  g_string_append_printf (json, "{\"id\":%" G_GUINT64_FORMAT ",\"name\":",
      pad->id);
  append_string (json, pad->name);
  g_string_append (json, ",\"path\":");
  append_string (json, path);
  g_free (path);
  g_string_append_printf (json, ",\"direction\":\"%s\"",
      pad->direction == GST_PAD_SRC ? "src" :
      pad->direction == GST_PAD_SINK ? "sink" : "unknown");
  if (pad->presence != NULL)
    g_string_append_printf (json, ",\"presence\":\"%s\"", pad->presence);
  if (object != NULL) {
    GstPadMode mode = GST_PAD_MODE (object);
    PmPushTiming *t = g_object_get_qdata (G_OBJECT (object),
        timing_quark ());
    gint thread = t != NULL ? g_atomic_int_get (&t->thread) : 0;
    gint other = t != NULL ? g_atomic_int_get (&t->other_thread) : 0;

    g_string_append_printf (json, ",\"mode\":\"%s\"",
        mode == GST_PAD_MODE_PUSH ? "push" :
        mode == GST_PAD_MODE_PULL ? "pull" : "none");
    if (thread > 0) {
      g_string_append_printf (json, ",\"thread\":%d", thread);
      g_hash_table_add (threads, GINT_TO_POINTER (thread));
    }
    if (thread > 0 && other > 0) {
      g_string_append_printf (json, ",\"threads\":[%d,%d]", thread, other);
      g_hash_table_add (threads, GINT_TO_POINTER (other));
    }
    gst_object_unref (object);
  }
  if (pad->caps != NULL) {
    g_string_append (json, ",\"caps\":");
    append_string (json, pad->caps);
  }
  if (pad->flow_count > 0)
    g_string_append_printf (json, ",\"flow\":{\"result\":\"%s\","
        "\"count\":%" G_GUINT64_FORMAT ",\"first\":%" G_GINT64_FORMAT
        ",\"last\":%" G_GINT64_FORMAT "}", gst_flow_get_name (pad->flow),
        pad->flow_count, pad->flow_first, pad->flow_last);
  g_string_append_printf (json, ",\"ghost\":%s}",
      pad->is_ghost ? "true" : "false");
}

static const gchar *preroll_names[] = { NULL, "waiting", "done", "eos",
  "live", "no-wait"
};

static gchar *element_path (PmElement * element);

static void
append_element (PmModel * model, GString * json, PmElement * element,
    GHashTable * threads)
{
  gchar *path = element_path (element);
  guint i;

  g_string_append_printf (json, "{\"id\":%" G_GUINT64_FORMAT ",\"name\":",
      element->id);
  append_string (json, element->name);
  g_string_append (json, ",\"path\":");
  append_string (json, path);
  g_string_append (json, ",\"factory\":");
  append_string (json, element->factory);
  g_string_append (json, ",\"type\":");
  append_string (json, element->type);
  g_string_append_printf (json, ",\"bin\":%s,\"state\":\"%s\"",
      element->is_bin ? "true" : "false",
      gst_element_state_get_name (element->state));
  if (element->pending != GST_STATE_VOID_PENDING)
    g_string_append_printf (json, ",\"pending\":\"%s\"",
        gst_element_state_get_name (element->pending));
  if (element->preroll != PM_PREROLL_UNKNOWN)
    g_string_append_printf (json, ",\"preroll\":\"%s\"",
        preroll_names[element->preroll]);
  if (element->errors > 0)
    g_string_append_printf (json, ",\"errors\":%" G_GUINT64_FORMAT,
        element->errors);
  if (element->warnings > 0)
    g_string_append_printf (json, ",\"warnings\":%" G_GUINT64_FORMAT,
        element->warnings);
  g_string_append (json, ",\"pads\":[");

  for (i = 0; i < element->pads->len; i++) {
    if (i > 0)
      g_string_append_c (json, ',');
    append_pad (json, g_hash_table_lookup (model->pads,
            g_ptr_array_index (element->pads, i)), path, threads);
  }
  g_free (path);

  g_string_append (json, "],\"children\":[");
  for (i = 0; i < element->children->len; i++) {
    if (i > 0)
      g_string_append_c (json, ',');
    append_element (model, json, g_hash_table_lookup (model->elements,
            g_ptr_array_index (element->children, i)), threads);
  }
  g_string_append (json, "]}");
}

static gint
compare_elements (gconstpointer a, gconstpointer b)
{
  const PmElement *ea = *(PmElement * const *) a;
  const PmElement *eb = *(PmElement * const *) b;

  return (ea->id > eb->id) - (ea->id < eb->id);
}

typedef struct _PmLinkIds PmLinkIds;

struct _PmLinkIds
{
  guint64 src;
  guint64 sink;
};

static gint
compare_links (gconstpointer a, gconstpointer b)
{
  const PmLinkIds *la = a, *lb = b;

  if (la->src != lb->src)
    return (la->src > lb->src) - (la->src < lb->src);
  return (la->sink > lb->sink) - (la->sink < lb->sink);
}

static gint
compare_ints (gconstpointer a, gconstpointer b)
{
  return GPOINTER_TO_INT (a) - GPOINTER_TO_INT (b);
}

gchar *
pm_model_to_json (PmModel * model)
{
  GString *json = g_string_new ("{\"pipelines\":[");
  GPtrArray *roots = g_ptr_array_new ();
  GArray *links = g_array_new (FALSE, FALSE, sizeof (PmLinkIds));
  GHashTable *threads = g_hash_table_new (NULL, NULL);
  GHashTableIter iter;
  gpointer value;
  guint i;

  /* Counted by tests/bench_overhead.py (G_MESSAGES_DEBUG=pipeline-monitor). */
  g_log ("pipeline-monitor", G_LOG_LEVEL_DEBUG, "graph built");

  g_mutex_lock (&model->lock);

  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    if (element->parent == NULL && element->is_pipeline)
      g_ptr_array_add (roots, element);
  }
  g_ptr_array_sort (roots, compare_elements);
  for (i = 0; i < roots->len; i++) {
    if (i > 0)
      g_string_append_c (json, ',');
    append_element (model, json, g_ptr_array_index (roots, i), threads);
  }

  /* A link is stored as soon as it is made, which can be before its pads
   * are added to an element, so only export links with both ends known. */
  g_hash_table_iter_init (&iter, model->links_by_sink);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmLink *link = value;
    PmPad *src = g_hash_table_lookup (model->pads, link->src);
    PmPad *sink = g_hash_table_lookup (model->pads, link->sink);
    if (src != NULL && sink != NULL) {
      PmLinkIds ids = { src->id, sink->id };
      g_array_append_val (links, ids);
    }
  }
  g_array_sort (links, compare_links);

  g_string_append (json, "],\"links\":[");
  for (i = 0; i < links->len; i++) {
    PmLinkIds *ids = &g_array_index (links, PmLinkIds, i);
    g_string_append_printf (json,
        "%s{\"src\":%" G_GUINT64_FORMAT ",\"sink\":%" G_GUINT64_FORMAT "}",
        i > 0 ? "," : "", ids->src, ids->sink);
  }

  /* Threads a pad shows, and tasks still running (one may wait). */
  g_string_append (json, "],\"threads\":[");
  {
    gboolean first = TRUE;

    GList *ids = g_list_sort (g_hash_table_get_keys (model->threads),
        compare_ints), *l;

    for (l = ids; l != NULL; l = l->next) {
      PmThread *t = g_hash_table_lookup (model->threads, l->data);

      if (!(t->task && t->alive) &&
          !g_hash_table_contains (threads, GINT_TO_POINTER (t->id)))
        continue;
      g_string_append_printf (json, "%s{\"id\":%d,\"os\":%" G_GUINT64_FORMAT
          ",\"name\":", first ? "" : ",", t->id, t->os_id);
      append_string (json, t->name);
      g_string_append_printf (json, ",\"task\":%s,\"alive\":%s}",
          t->task ? "true" : "false", t->alive ? "true" : "false");
      first = FALSE;
    }
    g_list_free (ids);
  }
  g_string_append (json, "]}");

  g_mutex_unlock (&model->lock);

  g_hash_table_unref (threads);
  g_ptr_array_unref (roots);
  g_array_unref (links);

  return g_string_free (json, FALSE);
}

void
pm_model_set_log_enabled (PmModel * model, gboolean enabled)
{
  g_mutex_lock (&model->lock);
  model->log_enabled = enabled;
  g_mutex_unlock (&model->lock);
}

static gchar *
element_path (PmElement * element)
{
  GString *path = g_string_new (NULL);

  for (; element != NULL; element = element->parent) {
    g_string_prepend (path, element->name ? element->name : "?");
    if (element->parent != NULL)
      g_string_prepend_c (path, '/');
  }
  return g_string_free (path, FALSE);
}

static PmElement *
top_level (PmElement * element)
{
  while (element->parent != NULL)
    element = element->parent;
  return element;
}

static gchar *
pad_path (PmPad * pad)
{
  gchar *element = element_path (pad->element);
  gchar *path = g_strdup_printf ("%s:%s", element, pad->name);

  g_free (element);
  return path;
}

void
pm_model_count_queue_event (PmModel * model, gpointer object,
    gboolean overrun)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL) {
    if (overrun)
      element->overruns++;
    else
      element->underruns++;
  }
  g_mutex_unlock (&model->lock);
}

void
pm_model_set_live (PmModel * model, gpointer object, gboolean live)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL)
    element->live = live;
  g_mutex_unlock (&model->lock);
}

void
pm_model_set_buffering (PmModel * model, gpointer object, gint percent)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL)
    element->buffering = percent;
  g_mutex_unlock (&model->lock);
}

void
pm_element_ref_free (PmElementRef * ref)
{
  gst_object_unref (ref->element);
  g_free (ref->path);
  g_free (ref);
}

/* The elements that exist and match filter, each with a new reference. The
 * filter runs with the model locked and must not call back into it. */
static GPtrArray *find_elements (PmModel * model, PmElementFilter filter,
    gboolean qos);

GPtrArray *
pm_model_find_elements (PmModel * model, PmElementFilter filter)
{
  return find_elements (model, filter, FALSE);
}

GPtrArray *
pm_model_find_qos_elements (PmModel * model)
{
  return find_elements (model, NULL, TRUE);
}

void
pm_model_set_qos (PmModel * model, gpointer object, guint64 processed,
    guint64 dropped)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL) {
    element->has_qos = TRUE;
    element->qos_processed = processed;
    element->qos_dropped = dropped;
  }
  g_mutex_unlock (&model->lock);
}

/* Elements filter accepts, or (qos) those that posted QoS messages. */
static GPtrArray *
find_elements (PmModel * model, PmElementFilter filter, gboolean qos)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_element_ref_free);
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    GstElement *object = g_weak_ref_get (&element->ref);
    PmElementRef *ref;

    if (object == NULL)
      continue;
    if (qos ? !element->has_qos : !filter (object, element->parent == NULL)) {
      gst_object_unref (object);
      continue;
    }
    ref = g_new0 (PmElementRef, 1);
    ref->element = object;
    ref->id = element->id;
    ref->path = element_path (element);
    ref->overruns = element->overruns;
    ref->underruns = element->underruns;
    ref->buffering = element->buffering;
    ref->no_room = element->no_room;
    ref->qos_processed = element->qos_processed;
    ref->qos_dropped = element->qos_dropped;
    ref->live = top_level (element)->live;
    g_ptr_array_add (found, ref);
  }
  g_mutex_unlock (&model->lock);
  return found;
}

/* A push or pull at pad did not return OK. Repeats only count up; the
 * graph is sent again only when the result is new for the pad. */
void
pm_model_record_flow (PmModel * model, gpointer object, GstFlowReturn res)
{
  PmPad *pad;
  gint64 now = g_get_real_time ();

  g_mutex_lock (&model->lock);
  pad = g_hash_table_lookup (model->pads, object);
  if (pad != NULL) {
    if (pad->flow_count == 0 || pad->flow != res) {
      pad->flow = res;
      pad->flow_count = 0;
      pad->flow_first = now;
      changed (model);
    }
    pad->flow_count++;
    pad->flow_last = now;
  }
  g_mutex_unlock (&model->lock);
}

void
pm_flow_record_free (PmFlowRecord * record)
{
  g_free (record->path);
  g_free (record->element_path);
  g_free (record);
}

typedef gboolean (*PmPadMatch) (gpointer object, PmPad * pad, gpointer data);
static gpointer nearest_pad (PmModel * model, gpointer start,
    gboolean downstream, PmPadMatch match, gpointer data);

static gboolean
same_flow (gpointer object, PmPad * pad, gpointer result)
{
  return pad->flow_count > 0 && pad->flow == GPOINTER_TO_INT (result);
}

/* Whether a pad downstream of pad has the same flow result: a failed push
 * returns the same result to every element upstream, and only the most
 * downstream one is where data stopped. */
static gboolean
echoed_downstream (PmModel * model, gpointer start, GstFlowReturn result)
{
  return nearest_pad (model, start, TRUE, same_flow,
      GINT_TO_POINTER (result)) != NULL;
}

/* Pads where data stopped (a flow record), for the findings; the echoes
 * of the same result further upstream left out. */
GPtrArray *
pm_model_flow_records (PmModel * model)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_flow_record_free);
  GHashTableIter iter;
  gpointer key, value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->pads);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    PmPad *pad = value;
    PmFlowRecord *record;
    gchar *element;

    if (pad->flow_count == 0 || pad->element == NULL ||
        echoed_downstream (model, key, pad->flow))
      continue;
    record = g_new0 (PmFlowRecord, 1);
    record->pad = pad->id;
    record->element = pad->element->id;
    element = element_path (pad->element);
    record->path = g_strdup_printf ("%s:%s", element, pad->name);
    record->element_path = element;
    record->result = pad->flow;
    record->pulled = pad->direction == GST_PAD_SINK;
    record->count = pad->flow_count;
    record->first = pad->flow_first;
    record->last = pad->flow_last;
    g_ptr_array_add (found, record);
  }
  g_mutex_unlock (&model->lock);
  return found;
}

void
pm_pending_free (PmPending * pending)
{
  g_free (pending->path);
  g_free (pending);
}

/* Top-level pipelines that have had a pending state for at least
 * min_us. */
GPtrArray *
pm_model_pending (PmModel * model, gint64 min_us)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_pending_free);
  GHashTableIter iter;
  gpointer value;
  gint64 now = g_get_monotonic_time ();

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    PmPending *pending;

    if (!element->is_pipeline || element->parent != NULL ||
        element->pending_since == 0 || now - element->pending_since < min_us)
      continue;
    pending = g_new0 (PmPending, 1);
    pending->element = element->id;
    pending->path = element_path (element);
    pending->state = element->state;
    pending->pending = element->pending;
    pending->since_us = now - element->pending_since;
    g_ptr_array_add (found, pending);
  }
  g_mutex_unlock (&model->lock);
  return found;
}

/* A new reference to the element with this id, or NULL if the model does
 * not know it or it is gone. */
GstElement *
pm_model_get_element (PmModel * model, guint64 id)
{
  GHashTableIter iter;
  gpointer value;
  GstElement *object = NULL;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;

    if (element->id == id) {
      object = g_weak_ref_get (&element->ref);
      break;
    }
  }
  g_mutex_unlock (&model->lock);
  return object;
}

/* The model's id of a pad, or 0 if it is not known. */
guint64
pm_model_pad_id (PmModel * model, gpointer object)
{
  PmPad *pad;
  guint64 id;

  g_mutex_lock (&model->lock);
  pad = g_hash_table_lookup (model->pads, object);
  id = pad ? pad->id : 0;
  g_mutex_unlock (&model->lock);
  return id;
}

/* The path of the element or pad with this id (pipeline0/bin/name, a pad
 * with ":pad"), or NULL if not known. Element and pad ids never clash. */
gchar *
pm_model_path (PmModel * model, guint64 id)
{
  GHashTableIter iter;
  gpointer value;
  gchar *path = NULL;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (path == NULL && g_hash_table_iter_next (&iter, NULL, &value))
    if (((PmElement *) value)->id == id)
      path = element_path (value);
  g_hash_table_iter_init (&iter, model->pads);
  while (path == NULL && g_hash_table_iter_next (&iter, NULL, &value)) {
    PmPad *pad = value;

    if (pad->id == id && pad->element != NULL) {
      gchar *element = element_path (pad->element);

      path = g_strdup_printf ("%s:%s", element, pad->name);
      g_free (element);
    }
  }
  g_mutex_unlock (&model->lock);
  return path;
}

/* The path of an element (pipeline0/bin/name), or NULL if not known. */
gchar *
pm_model_element_path (PmModel * model, gpointer object)
{
  PmElement *element;
  gchar *path;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  path = element ? element_path (element) : NULL;
  g_mutex_unlock (&model->lock);
  return path;
}

void
pm_model_add_log (PmModel * model, gpointer object, PmLogLevel level,
    const gchar * source, const gchar * text, const gchar * debug,
    const gchar * domain, gint code)
{
  PmElement *element;
  PmLogEntry *entry;
  gchar *key;
  gint64 now = g_get_real_time ();

  g_mutex_lock (&model->lock);
  if (!model->log_enabled)
    goto done;

  element = object ? g_hash_table_lookup (model->elements, object) : NULL;
  if (element != NULL) {
    if (level == PM_LOG_ERROR)
      element->errors++;
    else
      element->warnings++;
  }

  key = g_strdup_printf ("%" G_GUINT64_FORMAT "|%d|%s|%s",
      element ? element->id : 0, level, source, text);
  entry = g_hash_table_lookup (model->log_by_key, key);
  if (entry != NULL) {
    g_free (key);
    entry->count++;
    entry->last = now;
    g_queue_unlink (&model->log, entry->link);
    g_queue_push_tail_link (&model->log, entry->link);
  } else {
    entry = g_new0 (PmLogEntry, 1);
    entry->id = model->next_log_id++;
    entry->first = entry->last = now;
    entry->count = 1;
    entry->level = level;
    entry->source = g_strdup (source);
    entry->element_id = element ? element->id : 0;
    entry->path = element ? element_path (element) : g_strdup ("?");
    entry->text = g_strdup (text);
    entry->debug = g_strdup (debug);
    entry->domain = g_strdup (domain);
    entry->code = code;
    entry->key = key;
    g_queue_push_tail (&model->log, entry);
    entry->link = model->log.tail;
    g_hash_table_insert (model->log_by_key, entry->key, entry);

    if (model->log.length > LOG_SIZE) {
      PmLogEntry *oldest = g_queue_pop_head (&model->log);

      g_hash_table_remove (model->log_by_key, oldest->key);
      pm_log_entry_free (oldest);
    }
  }
  entry->seq = ++model->log_seq;
  changed (model);

done:
  g_mutex_unlock (&model->lock);
}

static void
append_log_entry (GString * json, PmLogEntry * entry)
{
  g_string_append_printf (json, "{\"id\":%" G_GUINT64_FORMAT
      ",\"level\":\"%s\",\"source\":", entry->id,
      entry->level == PM_LOG_ERROR ? "error" : "warning");
  append_string (json, entry->source);
  g_string_append_printf (json, ",\"element\":%" G_GUINT64_FORMAT
      ",\"path\":", entry->element_id);
  append_string (json, entry->path);
  g_string_append (json, ",\"text\":");
  append_string (json, entry->text);
  if (entry->debug != NULL) {
    g_string_append (json, ",\"debug\":");
    append_string (json, entry->debug);
  }
  if (entry->domain != NULL) {
    g_string_append (json, ",\"domain\":");
    append_string (json, entry->domain);
    g_string_append_printf (json, ",\"code\":%d", entry->code);
  }
  g_string_append_printf (json, ",\"count\":%" G_GUINT64_FORMAT
      ",\"first\":%" G_GINT64_FORMAT ",\"last\":%" G_GINT64_FORMAT "}",
      entry->count, entry->first, entry->last);
}

/* Entries added or repeated after sequence number "since", oldest first.
 * "seq" receives the sequence number to pass as "since" next time.
 * Times are µs since the Unix epoch. */
gchar *
pm_model_log_to_json (PmModel * model, guint64 since, guint64 * seq)
{
  GString *json = g_string_new (NULL);
  gboolean first = TRUE;
  GList *l;

  g_mutex_lock (&model->lock);
  g_string_append_printf (json, "{\"enabled\":%s,\"seq\":%" G_GUINT64_FORMAT
      ",\"entries\":[", model->log_enabled ? "true" : "false",
      model->log_seq);
  if (seq != NULL)
    *seq = model->log_seq;
  for (l = model->log.head; l != NULL; l = l->next) {
    PmLogEntry *entry = l->data;

    if (entry->seq <= since)
      continue;
    if (!first)
      g_string_append_c (json, ',');
    append_log_entry (json, entry);
    first = FALSE;
  }
  g_mutex_unlock (&model->lock);
  g_string_append (json, "]}");

  return g_string_free (json, FALSE);
}

/* Problems in the structure of the graph, for the findings. */

void
pm_spot_free (PmSpot * spot)
{
  g_free (spot->path);
  g_free (spot->element_path);
  g_free (spot->detail);
  g_free (spot->other);
  g_free (spot);
}

static PmSpot *
spot_new (PmElement * element, PmPad * pad, const gchar * detail)
{
  PmSpot *spot = g_new0 (PmSpot, 1);
  gchar *path = element_path (element);

  spot->element = element->id;
  spot->pad = pad ? pad->id : 0;
  spot->path = pad ? g_strdup_printf ("%s:%s", path, pad->name) :
      g_strdup (path);
  spot->detail = g_strdup (detail);
  spot->element_path = path;
  return spot;
}

static GPtrArray *
spots_new (void)
{
  return g_ptr_array_new_with_free_func ((GDestroyNotify) pm_spot_free);
}

static guint
count_pads (PmModel * model, PmElement * element, GstPadDirection direction)
{
  guint i, n = 0;

  for (i = 0; i < element->pads->len; i++) {
    PmPad *pad = g_hash_table_lookup (model->pads,
        g_ptr_array_index (element->pads, i));

    if (pad != NULL && pad->direction == direction)
      n++;
  }
  return n;
}

static gboolean
is_sink (PmModel * model, PmElement * element)
{
  return !element->is_bin && count_pads (model, element, GST_PAD_SINK) > 0 &&
      count_pads (model, element, GST_PAD_SRC) == 0;
}

/* The pads data goes to from pad: its peer, the inside of a ghost pad, or
 * for an element's sink pad, the element's src pads. */
static void
downstream_of (PmModel * model, gpointer pad, GPtrArray * out)
{
  PmPad *p = g_hash_table_lookup (model->pads, pad);
  PmLink *link = g_hash_table_lookup (model->links_by_src, pad);
  guint i;

  if (link != NULL) {
    g_ptr_array_add (out, link->sink);
    return;
  }
  if (p == NULL || p->direction != GST_PAD_SINK || p->element->is_bin)
    return;
  for (i = 0; i < p->element->pads->len; i++) {
    gpointer other = g_ptr_array_index (p->element->pads, i);
    PmPad *o = g_hash_table_lookup (model->pads, other);

    if (o != NULL && o->direction == GST_PAD_SRC)
      g_ptr_array_add (out, other);
  }
}

/* The pads data comes from into pad: the reverse of downstream_of. */
static void
upstream_of (PmModel * model, gpointer pad, GPtrArray * out)
{
  PmPad *p = g_hash_table_lookup (model->pads, pad);
  PmLink *link = g_hash_table_lookup (model->links_by_sink, pad);
  guint i;

  if (link != NULL) {
    g_ptr_array_add (out, link->src);
    return;
  }
  if (p == NULL || p->direction != GST_PAD_SRC || p->element->is_bin)
    return;
  for (i = 0; i < p->element->pads->len; i++) {
    gpointer other = g_ptr_array_index (p->element->pads, i);
    PmPad *o = g_hash_table_lookup (model->pads, other);

    if (o != NULL && o->direction == GST_PAD_SINK)
      g_ptr_array_add (out, other);
  }
}

/* Walks from start, downstream or upstream, nearest pads first; returns the
 * first pad known to the model for which match is TRUE, or NULL. */
static gpointer
nearest_pad (PmModel * model, gpointer start, gboolean downstream,
    PmPadMatch match, gpointer data)
{
  GHashTable *seen = g_hash_table_new (NULL, NULL);
  GPtrArray *level = g_ptr_array_new ();
  gpointer found = NULL;

  g_ptr_array_add (level, start);
  g_hash_table_add (seen, start);
  while (level->len > 0 && found == NULL) {
    GPtrArray *next = g_ptr_array_new ();
    guint i, j;

    for (i = 0; i < level->len && found == NULL; i++) {
      GPtrArray *step = g_ptr_array_new ();

      if (downstream)
        downstream_of (model, g_ptr_array_index (level, i), step);
      else
        upstream_of (model, g_ptr_array_index (level, i), step);
      for (j = 0; j < step->len; j++) {
        gpointer pad = g_ptr_array_index (step, j);
        PmPad *p = g_hash_table_lookup (model->pads, pad);

        if (p == NULL || g_hash_table_contains (seen, pad))
          continue;
        g_hash_table_add (seen, pad);
        if (match (pad, p, data)) {
          found = pad;
          break;
        }
        g_ptr_array_add (next, pad);
      }
      g_ptr_array_unref (step);
    }
    g_ptr_array_unref (level);
    level = next;
  }
  g_ptr_array_unref (level);
  g_hash_table_unref (seen);
  return found;
}

static gboolean
has_caps (gpointer object, PmPad * pad, gpointer data)
{
  return pad->caps != NULL;
}

/* Sinks of a pipeline whose sink pads have no caps: no data reached them.
 * detail: the pad nearest upstream that has caps (how far data got), or
 * NULL if none. */
GPtrArray *
pm_model_starved_sinks (PmModel * model, guint64 pipeline)
{
  GPtrArray *found = spots_new ();
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    guint i;

    if (!is_sink (model, element) || top_level (element)->id != pipeline)
      continue;
    for (i = 0; i < element->pads->len; i++) {
      gpointer start = g_ptr_array_index (element->pads, i);
      PmPad *pad = g_hash_table_lookup (model->pads, start);
      PmPad *up;
      gchar *reached = NULL;

      if (pad == NULL || pad->caps != NULL)
        continue;
      up = g_hash_table_lookup (model->pads, nearest_pad (model, start, FALSE,
              has_caps, NULL));
      if (up != NULL) {
        gchar *path = element_path (up->element);

        reached = g_strdup_printf ("%s:%s", path, up->name);
        g_free (path);
      }
      g_ptr_array_add (found, spot_new (element, pad, reached));
      g_free (reached);
    }
  }
  g_mutex_unlock (&model->lock);
  return found;
}

static gboolean
pad_moved (PmPad * pad)
{
  GstPad *object = g_weak_ref_get (&pad->ref);
  PmPushTiming *t;
  gboolean moved;

  if (object == NULL)
    return FALSE;
  t = g_object_get_qdata (G_OBJECT (object), timing_quark ());
  moved = t != NULL && g_atomic_int_get (&t->moved);
  gst_object_unref (object);
  return moved;
}

/* Sources in PLAYING for at least min_us whose src pads have no caps and
 * no data has gone through: they have not produced anything. */
/* Whether elements of this factory can have inputs (a sink pad template:
 * always, sometimes or on request). One with none requested yet, such as
 * an rtpfunnel nothing sends through, is not a source. */
static gboolean
can_have_inputs (const gchar * factory)
{
  GstElementFactory *f = factory ? gst_element_factory_find (factory) : NULL;
  const GList *t;
  gboolean found = FALSE;

  if (f == NULL)
    return FALSE;
  for (t = gst_element_factory_get_static_pad_templates (f); t && !found;
      t = t->next)
    found = ((GstStaticPadTemplate *) t->data)->direction == GST_PAD_SINK;
  gst_object_unref (f);
  return found;
}

GPtrArray *
pm_model_silent_sources (PmModel * model, gint64 min_us)
{
  GPtrArray *found = spots_new ();
  GHashTableIter iter;
  gpointer value;
  gint64 now = g_get_monotonic_time ();

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    guint i, srcs = 0, producing = 0;

    if (element->is_bin || element->state != GST_STATE_PLAYING ||
        now - element->state_since < min_us ||
        count_pads (model, element, GST_PAD_SINK) > 0 ||
        can_have_inputs (element->factory))
      continue;
    for (i = 0; i < element->pads->len; i++) {
      PmPad *pad = g_hash_table_lookup (model->pads,
          g_ptr_array_index (element->pads, i));

      if (pad == NULL || pad->direction != GST_PAD_SRC)
        continue;
      srcs++;
      if (pad->caps != NULL || pad_moved (pad))
        producing++;
    }
    if (srcs > 0 && producing == 0)
      g_ptr_array_add (found, spot_new (element, NULL, NULL));
  }
  g_mutex_unlock (&model->lock);
  return found;
}

/* Caps of streams that are quiet between items by nature. */
static gboolean
sparse_caps (const gchar * caps)
{
  static const gchar *const sparse[] = { "text/", "subpicture/",
    "application/x-subtitle", "application/x-ssa", "application/x-ass",
    "application/x-klv", "meta/", "application/x-onvif-metadata",
    "application/x-id3", "closedcaption/", NULL
  };
  guint i;

  for (i = 0; caps != NULL && sparse[i] != NULL; i++)
    if (g_str_has_prefix (caps, sparse[i]))
      return TRUE;
  return FALSE;
}

GPtrArray *
pm_model_stalled_sources (PmModel * model, gint now_ms, gint min_ms,
    gboolean ended)
{
  GPtrArray *found = spots_new ();
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    gint quiet = -1;
    guint i;

    if (element->is_bin || element->state != GST_STATE_PLAYING ||
        count_pads (model, element, GST_PAD_SINK) > 0)
      continue;
    for (i = 0; i < element->pads->len; i++) {
      PmPad *pad = g_hash_table_lookup (model->pads,
          g_ptr_array_index (element->pads, i));
      GstPad *object;
      PmPushTiming *t;
      gint end = 0, since;

      if (pad == NULL || pad->direction != GST_PAD_SRC ||
          sparse_caps (pad->caps))
        continue;
      object = g_weak_ref_get (&pad->ref);
      if (object == NULL)
        continue;
      t = g_object_get_qdata (G_OBJECT (object), timing_quark ());
      if (t != NULL && g_atomic_int_get (&t->start_ms) == 0 &&
          ! !g_atomic_int_get (&t->ended) == ! !ended)
        end = g_atomic_int_get (&t->end_ms);
      gst_object_unref (object);
      if (end == 0)
        continue;
      since = now_ms - (end - 1);
      /* The source counts as stalled when all its streams are. */
      quiet = quiet < 0 ? since : MIN (quiet, since);
    }
    if (quiet >= min_ms) {
      gchar *seconds = g_strdup_printf ("%d", quiet / 1000);

      g_ptr_array_add (found, spot_new (element, NULL, seconds));
      g_free (seconds);
    }
  }
  g_mutex_unlock (&model->lock);
  return found;
}

/* The push timing of a pad still in the model: its last push's end (0:
 * none), whether one is held, whether EOS went out. */
static gboolean
pad_timing (PmPad * pad, gint * end, gboolean * held, gboolean * ended)
{
  GstPad *object = g_weak_ref_get (&pad->ref);
  PmPushTiming *t;

  if (object == NULL)
    return FALSE;
  t = g_object_get_qdata (G_OBJECT (object), timing_quark ());
  *end = t ? g_atomic_int_get (&t->end_ms) : 0;
  *held = t && g_atomic_int_get (&t->start_ms) != 0;
  *ended = t && g_atomic_int_get (&t->ended);
  gst_object_unref (object);
  return TRUE;
}

typedef struct
{
  gint now_ms, min_ms;
} PmRecent;

/* A src pad that pushed within min_ms. */
static gboolean
pushed_recently (gpointer key, PmPad * pad, gpointer data)
{
  PmRecent *r = data;
  gint end;
  gboolean held, ended;

  return pad->direction == GST_PAD_SRC && pad_timing (pad, &end, &held,
      &ended) && !ended && end != 0 && r->now_ms - (end - 1) < r->min_ms;
}

GPtrArray *
pm_model_stalled_sinks (PmModel * model, gint now_ms, gint min_ms)
{
  GPtrArray *found = spots_new ();
  GHashTableIter iter;
  gpointer value;
  PmRecent recent = { now_ms, min_ms };

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    guint i;

    if (!is_sink (model, element) || element->state != GST_STATE_PLAYING)
      continue;
    for (i = 0; i < element->pads->len; i++) {
      gpointer start = g_ptr_array_index (element->pads, i);
      PmPad *pad = g_hash_table_lookup (model->pads, start);
      PmLink *link = g_hash_table_lookup (model->links_by_sink, start);
      PmPad *feeder, *into;
      PmLink *on;
      gpointer moving;
      gint end;
      gboolean held, ended;
      gchar *seconds;
      PmSpot *spot;

      if (pad == NULL || link == NULL || sparse_caps (pad->caps))
        continue;
      feeder = g_hash_table_lookup (model->pads, link->src);
      if (feeder == NULL || !pad_timing (feeder, &end, &held, &ended) ||
          end == 0 || held || ended || now_ms - (end - 1) < min_ms)
        continue;
      /* Where data still moves: the element it goes into gets data and
       * gives none towards this sink. */
      moving = nearest_pad (model, start, FALSE, pushed_recently, &recent);
      on = moving ? g_hash_table_lookup (model->links_by_src, moving) : NULL;
      into = on ? g_hash_table_lookup (model->pads, on->sink) : NULL;
      if (into == NULL || into->element == element)
        continue;
      seconds = g_strdup_printf ("%d", (now_ms - (end - 1)) / 1000);
      spot = spot_new (into->element, NULL, seconds);
      spot->other = element_path (element);
      spot->media = pad->caps == NULL ? "data" :
          g_str_has_prefix (pad->caps, "video/") ||
          g_str_has_prefix (pad->caps, "image/") ? "video" :
          g_str_has_prefix (pad->caps, "audio/") ? "audio" : "data";
      g_ptr_array_add (found, spot);
      g_free (seconds);
    }
  }
  g_mutex_unlock (&model->lock);
  return found;
}

/* A link that failed while building. src_name and sink_name are used when
 * the pads are not in the model (pads of elements outside a pipeline). */
void
pm_model_record_failed_link (PmModel * model, gpointer src, gpointer sink,
    const gchar * src_name, const gchar * sink_name, const gchar * result,
    const gchar * src_caps, const gchar * sink_caps)
{
  PmFailedLink *f = g_new0 (PmFailedLink, 1);
  PmPad *pad;

  g_mutex_lock (&model->lock);
  forget_failed_links (model, src);
  f->src = src;
  f->sink = sink;
  pad = g_hash_table_lookup (model->pads, src);
  f->src_path = pad ? pad_path (pad) : g_strdup (src_name);
  pad = g_hash_table_lookup (model->pads, sink);
  f->sink_path = pad ? pad_path (pad) : g_strdup (sink_name);
  f->result = g_strdup (result);
  f->src_caps = g_strdup (src_caps);
  f->sink_caps = g_strdup (sink_caps);
  g_queue_push_tail (&model->failed_links, f);
  if (model->failed_links.length > MAX_FAILED_LINKS)
    failed_link_free (g_queue_pop_head (&model->failed_links));
  changed (model);
  g_mutex_unlock (&model->lock);
}

void
pm_link_failure_free (PmLinkFailure * f)
{
  g_free (f->src_path);
  g_free (f->sink_path);
  g_free (f->element_path);
  g_free (f->result);
  g_free (f->src_caps);
  g_free (f->sink_caps);
  g_free (f);
}

GPtrArray *
pm_model_failed_links (PmModel * model)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_link_failure_free);
  GList *l;

  g_mutex_lock (&model->lock);
  for (l = model->failed_links.head; l != NULL; l = l->next) {
    PmFailedLink *f = l->data;
    PmLinkFailure *copy = g_new0 (PmLinkFailure, 1);
    PmPad *src = g_hash_table_lookup (model->pads, f->src);
    PmPad *sink = g_hash_table_lookup (model->pads, f->sink);

    copy->src = src ? src->id : 0;
    copy->sink = sink ? sink->id : 0;
    copy->element = src ? src->element->id : sink ? sink->element->id : 0;
    copy->element_path = src ? element_path (src->element) :
        sink ? element_path (sink->element) : NULL;
    copy->src_path = g_strdup (f->src_path);
    copy->sink_path = g_strdup (f->sink_path);
    copy->result = g_strdup (f->result);
    copy->src_caps = g_strdup (f->src_caps);
    copy->sink_caps = g_strdup (f->sink_caps);
    g_ptr_array_add (found, copy);
  }
  g_mutex_unlock (&model->lock);
  return found;
}

/* A missing-plugin message: what could not be found (a decoder for some
 * caps, a URI handler...). */
void
pm_model_record_missing (PmModel * model, gpointer object, const gchar * what)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL) {
    if (element->missing == NULL)
      element->missing = g_ptr_array_new_with_free_func (g_free);
    if (!g_ptr_array_find_with_equal_func (element->missing, what,
            g_str_equal, NULL)) {
      g_ptr_array_add (element->missing, g_strdup (what));
      changed (model);
    }
  }
  g_mutex_unlock (&model->lock);
}

GPtrArray *
pm_model_missing_plugins (PmModel * model)
{
  GPtrArray *found = spots_new ();
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    guint i;

    for (i = 0; element->missing && i < element->missing->len; i++)
      g_ptr_array_add (found, spot_new (element, NULL,
              g_ptr_array_index (element->missing, i)));
  }
  g_mutex_unlock (&model->lock);
  return found;
}

/* Pushes in progress, for blocked data flow. Each pad gets a small slot
 * (qdata) written by its streaming thread at the start and end of every
 * push, without locks; the findings read it once per second. */

static GQuark
timing_quark (void)
{
  return timing_q;
}

static void
push_timing_free (gpointer data)
{
  PmPushTiming *t = data;

  if (t->sink)
    t->sink_free (t->sink);
  g_free (t->pairing);
  g_free (t);
}

PmPushTiming *
pm_push_timing_peek (GstPad * pad)
{
  return timing_q ? g_object_get_qdata (G_OBJECT (pad), timing_q) : NULL;
}

PmPushTiming *
pm_push_timing (GstPad * pad)
{
  PmPushTiming *t = g_object_get_qdata (G_OBJECT (pad), timing_quark ());

  if (t == NULL) {
    t = g_new0 (PmPushTiming, 1);
    g_object_set_qdata_full (G_OBJECT (pad), timing_quark (), t,
        push_timing_free);
  }
  return t;
}

void
pm_blocked_free (PmBlocked * b)
{
  g_free (b->path);
  g_free (b->element_path);
  g_free (b->peer_path);
  g_free (b->peer_state);
  g_free (b);
}

static gboolean
is_blocked (gpointer object, PmPad * pad, gpointer blocked)
{
  return g_hash_table_contains (blocked, object);
}

/* Whether a src pad of element finished a push within the last min_ms:
 * then a push into it that has not returned is one input still giving
 * outputs (a subtitle parser holding a file's block until each subtitle's
 * time), not a held thread. */
static gboolean
pushing_out (PmModel * model, PmElement * element, gint now_ms, gint min_ms)
{
  GHashTableIter iter;
  gpointer value;

  g_hash_table_iter_init (&iter, model->pads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmPad *pad = value;
    GstPad *object;
    PmPushTiming *t;
    gint end;

    if (pad->element != element || pad->direction != GST_PAD_SRC)
      continue;
    object = g_weak_ref_get (&pad->ref);
    if (object == NULL)
      continue;
    t = g_object_get_qdata (G_OBJECT (object), timing_quark ());
    end = t ? g_atomic_int_get (&t->end_ms) : 0;
    gst_object_unref (object);
    if (end != 0 && now_ms - (end - 1) < min_ms)
      return TRUE;
  }
  return FALSE;
}

/* Pushes that have not returned for at least min_ms (now_ms on the same
 * clock as the slots). Only the innermost of a chain of waiting pushes is
 * reported: that is where the thread is held. */
GPtrArray *
pm_model_blocked_pushes (PmModel * model, gint now_ms, gint min_ms)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_blocked_free);
  GHashTable *blocked = g_hash_table_new (NULL, NULL);
  GHashTableIter iter;
  gpointer key, value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->pads);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    PmPad *pad = value;
    GstPad *object = g_weak_ref_get (&pad->ref);
    PmPushTiming *t;
    gint start;

    if (object == NULL)
      continue;
    t = g_object_get_qdata (G_OBJECT (object), timing_quark ());
    start = t ? g_atomic_int_get (&t->start_ms) : 0;
    gst_object_unref (object);
    if (start != 0 && now_ms - (start - 1) >= min_ms)
      g_hash_table_insert (blocked, key, GINT_TO_POINTER (start));
  }

  g_hash_table_iter_init (&iter, blocked);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    PmPad *pad = g_hash_table_lookup (model->pads, key);
    PmLink *link = g_hash_table_lookup (model->links_by_src, key);
    PmPad *peer = link ? g_hash_table_lookup (model->pads, link->sink) : NULL;
    PmBlocked *b;
    gchar *path;

    if (nearest_pad (model, key, TRUE, is_blocked, blocked) != NULL)
      continue;
    if (peer != NULL && pushing_out (model, peer->element, now_ms, min_ms))
      continue;
    b = g_new0 (PmBlocked, 1);
    b->pad = pad->id;
    b->element = pad->element->id;
    b->element_path = element_path (pad->element);
    b->path = g_strdup_printf ("%s:%s", b->element_path, pad->name);
    if (peer != NULL) {
      path = element_path (peer->element);
      b->peer_path = g_strdup_printf ("%s:%s", path, peer->name);
      g_free (path);
      b->peer_state = peer->element->pending != GST_STATE_VOID_PENDING ?
          g_strdup_printf ("%s is in %s, waiting for %s", peer->element->name,
          gst_element_state_get_name (peer->element->state),
          gst_element_state_get_name (peer->element->pending)) :
          g_strdup_printf ("%s is in %s%s", peer->element->name,
          gst_element_state_get_name (peer->element->state),
          peer->element->preroll == PM_PREROLL_DONE ? " and prerolled" : "");
    }
    b->ms = now_ms - (GPOINTER_TO_INT (value) - 1);
    g_ptr_array_add (found, b);
  }
  g_mutex_unlock (&model->lock);
  g_hash_table_unref (blocked);
  return found;
}

/* Elements of a pipeline still changing state, as "name (A -> B)". */
gchar *
pm_model_pending_elements (PmModel * model, guint64 pipeline)
{
  GString *text = g_string_new (NULL);
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;

    if (element->is_bin || element->pending == GST_STATE_VOID_PENDING ||
        top_level (element)->id != pipeline)
      continue;
    g_string_append_printf (text, "%s%s (%s → %s)", text->len ? ", " : "",
        element->name, gst_element_state_get_name (element->state),
        gst_element_state_get_name (element->pending));
  }
  g_mutex_unlock (&model->lock);
  return g_string_free (text, text->len == 0);
}

void
pm_model_set_preroll (PmModel * model, gpointer object, PmPreroll preroll)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  if (element != NULL && element->preroll != preroll) {
    element->preroll = preroll;
    changed (model);
  }
  g_mutex_unlock (&model->lock);
}

static gboolean
has_preroll_inside (PmModel * model, PmElement * element)
{
  guint i;

  for (i = 0; i < element->children->len; i++) {
    PmElement *child = g_hash_table_lookup (model->elements,
        g_ptr_array_index (element->children, i));

    if (child != NULL && (child->preroll != PM_PREROLL_UNKNOWN ||
            has_preroll_inside (model, child)))
      return TRUE;
  }
  return FALSE;
}

static void
append_name (GString * list, PmElement * element, PmElement * top)
{
  GString *name = g_string_new (element->name);
  PmElement *e;

  for (e = element->parent; e != NULL && e != top; e = e->parent) {
    g_string_prepend_c (name, '/');
    g_string_prepend (name, e->name);
  }
  g_string_append_printf (list, "%s%s", list->len ? ", " : "", name->str);
  g_string_free (name, TRUE);
}

/* "Prerolled: a. Waiting for preroll: b." for the innermost sinks and bins
 * of a pipeline whose preroll is known; NULL if none. */
gchar *
pm_model_preroll_summary (PmModel * model, guint64 pipeline)
{
  GString *done = g_string_new (NULL);
  GString *eos = g_string_new (NULL);
  GString *waiting = g_string_new (NULL);
  GString *text = g_string_new (NULL);
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    PmElement *top = top_level (element);

    if (top->id != pipeline || has_preroll_inside (model, element))
      continue;
    switch (element->preroll) {
      case PM_PREROLL_DONE:
        append_name (done, element, top);
        break;
      case PM_PREROLL_DONE_EOS:
        append_name (eos, element, top);
        break;
      case PM_PREROLL_WAITING:
        append_name (waiting, element, top);
        break;
      default:
        break;
    }
  }
  g_mutex_unlock (&model->lock);

  if (done->len)
    g_string_append_printf (text, "Prerolled: %s.", done->str);
  if (eos->len)
    g_string_append_printf (text, "%sPrerolled on end of stream: %s.",
        text->len ? " " : "", eos->str);
  if (waiting->len)
    g_string_append_printf (text, "%sWaiting for preroll: %s.",
        text->len ? " " : "", waiting->str);
  g_string_free (done, TRUE);
  g_string_free (eos, TRUE);
  g_string_free (waiting, TRUE);
  return g_string_free (text, text->len == 0);
}

/* Tracer hook timestamps count from GStreamer's start; offset is the
 * system time (gst_util_get_timestamp) at that start, set once. */
static gint64 ts_offset;
static GMutex ts_lock;

void
pm_model_set_ts_offset (gint64 offset)
{
  g_mutex_lock (&ts_lock);
  ts_offset = offset;
  g_mutex_unlock (&ts_lock);
}

/* Now, in ms on the push slots' clock. */
gint
pm_model_now_ms (void)
{
  gint64 offset;

  g_mutex_lock (&ts_lock);
  offset = ts_offset;
  g_mutex_unlock (&ts_lock);
  return (gint) ((gst_util_get_timestamp () - offset) / GST_MSECOND);
}

gint
pm_model_current_thread (PmModel * model)
{
  PmThreadKey *key = g_private_get (&thread_key);
  PmThread *thread;

  if (G_LIKELY (key != NULL && key->serial == model->serial))
    return key->id;

  thread = g_new0 (PmThread, 1);
  thread->os_id = pm_thread_os_id ();
  thread->name = pm_thread_os_name ();
  thread->created_us = g_get_monotonic_time ();
  g_mutex_lock (&model->lock);
  thread->id = ++model->last_thread;
  g_hash_table_insert (model->threads, GINT_TO_POINTER (thread->id), thread);
  g_mutex_unlock (&model->lock);

  if (key == NULL) {
    key = g_new0 (PmThreadKey, 1);
    g_private_set (&thread_key, key);
  }
  key->serial = model->serial;
  key->id = thread->id;
  return thread->id;
}

void
pm_model_thread_task (PmModel * model, const gchar * name)
{
  gint id = pm_model_current_thread (model);
  PmThread *thread;

  g_mutex_lock (&model->lock);
  thread = g_hash_table_lookup (model->threads, GINT_TO_POINTER (id));
  if (thread != NULL && (!thread->task || !thread->alive ||
          g_strcmp0 (thread->name, name))) {
    g_free (thread->name);
    thread->name = g_strdup (name);
    thread->task = TRUE;
    thread->alive = TRUE;
    changed (model);
  }
  g_mutex_unlock (&model->lock);
}

static gboolean drop_gone_all (PmModel * model);

void
pm_model_thread_ended (PmModel * model)
{
  gint id = pm_model_current_thread (model);
  PmThread *thread;

  g_mutex_lock (&model->lock);
  thread = g_hash_table_lookup (model->threads, GINT_TO_POINTER (id));
  if (thread != NULL && thread->alive) {
    thread->alive = FALSE;
    drop_gone_all (model);
    changed (model);
  }
  g_mutex_unlock (&model->lock);
}

/* Whether thread (an id) has ended: its task stopped, or the operating
 * system no longer has it. Called with the lock held. */
static gboolean
thread_gone (PmModel * model, gint id)
{
  PmThread *t = g_hash_table_lookup (model->threads, GINT_TO_POINTER (id));

  return t == NULL || t->gone || (t->task && !t->alive);
}

/* Takes ended threads out of t: a second one goes, a first one gives its
 * place to the second (one alone stays, to show what last ran the pad).
 * TRUE if t changed. Called with the lock held. */
static gboolean
drop_gone (PmModel * model, PmPushTiming * t)
{
  gint first = g_atomic_int_get (&t->thread);
  gint other = g_atomic_int_get (&t->other_thread);

  if (other != 0 && thread_gone (model, other)) {
    g_atomic_int_set (&t->other_thread, 0);
    return TRUE;
  }
  if (other != 0 && thread_gone (model, first)) {
    g_atomic_int_set (&t->thread, other);
    g_atomic_int_set (&t->other_thread, 0);
    return TRUE;
  }
  return FALSE;
}

/* drop_gone on every pad. Called with the lock held. */
static gboolean
drop_gone_all (PmModel * model)
{
  GHashTableIter iter;
  gpointer value;
  gboolean change = FALSE;

  g_hash_table_iter_init (&iter, model->pads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    GstPad *pad = g_weak_ref_get (&((PmPad *) value)->ref);
    PmPushTiming *t;

    if (pad == NULL)
      continue;
    t = g_object_get_qdata (G_OBJECT (pad), timing_quark ());
    if (t != NULL && drop_gone (model, t))
      change = TRUE;
    gst_object_unref (pad);
  }
  return change;
}

void
pm_model_note_pad_thread (PmModel * model, PmPushTiming * t, gint thread)
{
  gint first, other;
  gboolean change;

  /* The usual case, without the lock: one of the pad's threads. */
  if (G_LIKELY (thread == g_atomic_int_get (&t->thread) ||
          thread == g_atomic_int_get (&t->other_thread)))
    return;

  g_mutex_lock (&model->lock);
  change = drop_gone (model, t);
  first = g_atomic_int_get (&t->thread);
  other = g_atomic_int_get (&t->other_thread);
  if (thread != first && thread != other) {
    if (first == 0 || thread_gone (model, first)) {
      g_atomic_int_set (&t->thread, thread);
      change = TRUE;
    } else if (other == 0) {
      g_atomic_int_set (&t->other_thread, thread);
      change = TRUE;
    }
    /* A third at once: not shown; the two are enough to say "several". */
  }
  if (change)
    changed (model);
  g_mutex_unlock (&model->lock);
}

gboolean
pm_model_thread_info (PmModel * model, guint64 os_id, gint * id,
    gchar ** name, gboolean * task)
{
  PmThread *newest = NULL;
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  /* The newest: an OS id can be reused by a later thread. */
  g_hash_table_iter_init (&iter, model->threads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmThread *t = value;

    if (t->os_id == os_id && (newest == NULL || t->id > newest->id))
      newest = t;
  }
  if (newest != NULL) {
    *id = newest->id;
    *name = g_strdup (newest->name);
    *task = newest->task;
  }
  g_mutex_unlock (&model->lock);
  return newest != NULL;
}

void
pm_model_forget_threads (PmModel * model, GArray * alive, gint64 sampled_us)
{
  GHashTable *os_ids = g_hash_table_new (g_int64_hash, g_int64_equal);
  GHashTable *shown = g_hash_table_new (NULL, NULL);
  GHashTableIter iter;
  gpointer value;
  gboolean gone = FALSE;
  guint i;

  for (i = 0; i < alive->len; i++)
    g_hash_table_add (os_ids, &g_array_index (alive, PmThreadSample,
            i).os_id);
  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->threads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmThread *t = value;

    if (!t->gone && t->created_us < sampled_us &&
        !g_hash_table_contains (os_ids, &t->os_id)) {
      t->gone = TRUE;
      gone = TRUE;
    }
  }
  if (gone && drop_gone_all (model))
    changed (model);
  /* Threads a pad still shows keep their names. */
  g_hash_table_iter_init (&iter, model->pads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    GstPad *pad = g_weak_ref_get (&((PmPad *) value)->ref);
    PmPushTiming *t;

    if (pad == NULL)
      continue;
    t = g_object_get_qdata (G_OBJECT (pad), timing_quark ());
    if (t != NULL) {
      g_hash_table_add (shown, GINT_TO_POINTER (g_atomic_int_get
              (&t->thread)));
      g_hash_table_add (shown, GINT_TO_POINTER (g_atomic_int_get
              (&t->other_thread)));
    }
    gst_object_unref (pad);
  }
  g_hash_table_iter_init (&iter, model->threads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmThread *t = value;

    if (t->gone && !g_hash_table_contains (shown, GINT_TO_POINTER (t->id)))
      g_hash_table_iter_remove (&iter);
  }
  g_mutex_unlock (&model->lock);
  g_hash_table_unref (shown);
  g_hash_table_unref (os_ids);
}

guint
pm_model_thread_count (PmModel * model)
{
  guint n;

  g_mutex_lock (&model->lock);
  n = g_hash_table_size (model->threads);
  g_mutex_unlock (&model->lock);
  return n;
}

/* Puts refs in the order data passes through them: an element after those
 * that feed it (oldest first where nothing says otherwise). */
static void
order_by_flow (GPtrArray * refs, GArray * feeds)
{
  GPtrArray *ordered = g_ptr_array_new ();
  guint i, j, k;

  while (refs->len > 0) {
    for (i = 0; i < refs->len; i++) {
      PmElementRef *ref = g_ptr_array_index (refs, i);
      gboolean fed = FALSE;

      /* Fed by one not placed yet? */
      for (j = 0; j + 1 < feeds->len && !fed; j += 2) {
        if (g_array_index (feeds, guint64, j + 1) != ref->id)
          continue;
        for (k = 0; k < refs->len; k++)
          if (k != i && ((PmElementRef *) g_ptr_array_index (refs, k))->id ==
              g_array_index (feeds, guint64, j))
            fed = TRUE;
      }
      if (!fed)
        break;
    }
    /* A loop: take the oldest. */
    if (i == refs->len)
      i = 0;
    g_ptr_array_add (ordered, g_ptr_array_steal_index (refs, i));
  }
  for (i = 0; i < ordered->len; i++)
    g_ptr_array_add (refs, g_ptr_array_index (ordered, i));
  g_ptr_array_unref (ordered);
}

static gint
compare_refs (gconstpointer a, gconstpointer b)
{
  const PmElementRef *ra = *(PmElementRef **) a, *rb = *(PmElementRef **) b;

  return (ra->id > rb->id) - (ra->id < rb->id);
}

GPtrArray *
pm_model_thread_elements (PmModel * model, gint thread)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_element_ref_free);
  GHashTable *seen = g_hash_table_new (NULL, NULL);
  /* Element ids: data goes from feeds[2i] into feeds[2i+1]. */
  GArray *feeds = g_array_new (FALSE, FALSE, sizeof (guint64));
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->pads);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmPad *pad = value;
    /* The table's keys are not held: only the pad's weak reference. */
    GstPad *pad_object = g_weak_ref_get (&pad->ref);
    PmPushTiming *t = pad_object ? g_object_get_qdata (G_OBJECT (pad_object),
        timing_quark ()) : NULL;
    gboolean serves = t != NULL && (g_atomic_int_get (&t->thread) == thread
        || g_atomic_int_get (&t->other_thread) == thread);
    GstElement *object;
    PmElementRef *ref;

    PmLink *link = serves && pad_object ?
        g_hash_table_lookup (model->links_by_src, pad_object) : NULL;
    PmPad *peer = link ? g_hash_table_lookup (model->pads, link->sink) : NULL;
    /* The pad's own element, and the one its data goes into: it runs that
     * one's input too (a queue's, before its own thread). */
    PmElement *served[2] = { serves ? pad->element : NULL,
      peer ? peer->element : NULL
    };
    guint k;

    if (pad_object != NULL)
      gst_object_unref (pad_object);
    if (served[0] != NULL && served[1] != NULL) {
      g_array_append_val (feeds, served[0]->id);
      g_array_append_val (feeds, served[1]->id);
    }
    for (k = 0; k < G_N_ELEMENTS (served); k++) {
      if (served[k] == NULL || g_hash_table_contains (seen, served[k]))
        continue;
      object = g_weak_ref_get (&served[k]->ref);
      if (object == NULL)
        continue;
      g_hash_table_add (seen, served[k]);
      ref = g_new0 (PmElementRef, 1);
      ref->element = object;
      ref->id = served[k]->id;
      ref->path = element_path (served[k]);
      ref->live = top_level (served[k])->live;
      g_ptr_array_add (found, ref);
    }
  }
  g_mutex_unlock (&model->lock);
  g_hash_table_unref (seen);
  g_ptr_array_sort (found, compare_refs);
  order_by_flow (found, feeds);
  g_array_unref (feeds);
  return found;
}

void
pm_leftover_free (PmLeftover * left)
{
  g_free (left->name);
  g_free (left->left_path);
  g_free (left->pipeline_path);
  g_free (left);
}

static gint
compare_leftovers (gconstpointer a, gconstpointer b)
{
  const PmLeftover *la = *(PmLeftover **) a, *lb = *(PmLeftover **) b;

  if (la->removed_at != lb->removed_at)
    return (la->removed_at > lb->removed_at) -
        (la->removed_at < lb->removed_at);
  return (la->id > lb->id) - (la->id < lb->id);
}

GPtrArray *
pm_model_leftovers (PmModel * model, gint64 older_than)
{
  GPtrArray *found = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_leftover_free);
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (g_hash_table_iter_next (&iter, NULL, &value)) {
    PmElement *element = value;
    GstElement *object;
    PmLeftover *left;
    const gchar *slash;

    /* Only the one taken out, not what is inside it. */
    if (element->removed_at == 0 || element->removed_at > older_than ||
        element->parent != NULL)
      continue;
    object = g_weak_ref_get (&element->ref);
    if (object == NULL)
      continue;
    left = g_new0 (PmLeftover, 1);
    left->id = element->id;
    left->name = g_strdup (element->name);
    left->left_path = g_strdup (element->left_path);
    left->pipeline = element->left_pipeline;
    slash = strchr (element->left_path, '/');
    left->pipeline_path = slash ? g_strndup (element->left_path,
        slash - element->left_path) : g_strdup (element->left_path);
    left->removed_at = element->removed_at;
    /* Without the one taken just now. */
    left->refs = GST_OBJECT_REFCOUNT_VALUE (object) - 1;
    gst_object_unref (object);
    g_ptr_array_add (found, left);
  }
  g_mutex_unlock (&model->lock);
  g_ptr_array_sort (found, compare_leftovers);
  return found;
}

void
pm_model_note_no_room (PmModel * model, gpointer sink)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, sink);
  if (element != NULL)
    element->no_room = TRUE;
  g_mutex_unlock (&model->lock);
}


static void
fed_by_locked (PmElement * element, guint64 sink, gboolean shared,
    GstClockTime in_pts, const GstSegment * in_segment, GstClockTime out_pts,
    const GstSegment * out_segment, GstClockTime delay)
{
  PmFedBy *f = NULL;
  guint i;

  if (element->fed_by == NULL)
    element->fed_by = g_ptr_array_new_with_free_func (g_free);
  for (i = 0; i < element->fed_by->len && f == NULL; i++)
    if (((PmFedBy *) g_ptr_array_index (element->fed_by, i))->sink == sink)
      f = g_ptr_array_index (element->fed_by, i);
  if (f == NULL) {
    f = g_new0 (PmFedBy, 1);
    f->sink = sink;
    g_ptr_array_add (element->fed_by, f);
  }
  f->samples++;
  f->last = g_get_real_time ();
  /* Once seen shared, it stays so. */
  f->shared = f->shared || shared;
  f->in_pts = in_pts;
  f->out_pts = out_pts;
  f->delay = delay;
  f->in_has_segment = in_segment != NULL;
  if (in_segment)
    gst_segment_copy_into (in_segment, &f->in_segment);
  f->out_has_segment = out_segment != NULL;
  if (out_segment)
    gst_segment_copy_into (out_segment, &f->out_segment);
}

void
pm_model_fed_by (PmModel * model, gpointer appsrc, guint64 sink,
    gboolean shared, GstClockTime in_pts, const GstSegment * in_segment,
    GstClockTime out_pts, const GstSegment * out_segment, GstClockTime delay)
{
  PmElement *element;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, appsrc);
  if (element != NULL)
    fed_by_locked (element, sink, shared, in_pts, in_segment, out_pts,
        out_segment, delay);
  g_mutex_unlock (&model->lock);
}

void
pm_model_fed_by_id (PmModel * model, guint64 appsrc, guint64 sink,
    gboolean shared, GstClockTime in_pts, const GstSegment * in_segment,
    GstClockTime out_pts, const GstSegment * out_segment, GstClockTime delay)
{
  PmElement *element = NULL;
  GHashTableIter iter;
  gpointer value;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (element == NULL && g_hash_table_iter_next (&iter, NULL, &value))
    if (((PmElement *) value)->id == appsrc)
      element = value;
  if (element != NULL)
    fed_by_locked (element, sink, shared, in_pts, in_segment, out_pts,
        out_segment, delay);
  g_mutex_unlock (&model->lock);
}

static void
append_fed_segment (GString * json, const gchar * key, gboolean has,
    const GstSegment * segment)
{
  if (!has) {
    g_string_append_printf (json, "\"%s\":null,", key);
    return;
  }
  g_string_append_printf (json, "\"%s\":{", key);
  pm_json_append_member_string (json, "format",
      gst_format_get_name (segment->format));
  pm_json_append_value (json, "start", segment->start);
  pm_json_append_value (json, "base", segment->base);
  g_string_append_printf (json, "\"rate\":%g,", segment->rate);
  pm_json_close (json, '}');
  g_string_append_c (json, ',');
}

gchar *
pm_model_fed_by_json (PmModel * model, guint64 appsrc)
{
  PmElement *element = NULL, *sink;
  GHashTableIter iter;
  gpointer value;
  GString *json;
  guint i;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (element == NULL && g_hash_table_iter_next (&iter, NULL, &value))
    if (((PmElement *) value)->id == appsrc)
      element = value;
  if (element == NULL || element->fed_by == NULL) {
    g_mutex_unlock (&model->lock);
    return NULL;
  }
  json = g_string_new ("\"fed_by\":[");
  for (i = 0; i < element->fed_by->len; i++) {
    PmFedBy *f = g_ptr_array_index (element->fed_by, i);
    gchar *path;

    sink = NULL;
    g_hash_table_iter_init (&iter, model->elements);
    while (sink == NULL && g_hash_table_iter_next (&iter, NULL, &value))
      if (((PmElement *) value)->id == f->sink)
        sink = value;
    path = sink ? element_path (sink) : NULL;
    g_string_append_c (json, '{');
    pm_json_append_value (json, "element", f->sink);
    pm_json_append_member_string (json, "path", path);
    pm_json_append_value (json, "samples", f->samples);
    g_string_append_printf (json, "\"shared\":%s,", f->shared ? "true" :
        "false");
    g_string_append_printf (json, "\"last\":%" G_GINT64_FORMAT ",",
        f->last);
    pm_json_append_value (json, "in_pts", f->in_pts);
    pm_json_append_value (json, "out_pts", f->out_pts);
    pm_json_append_value (json, "delay", f->delay);
    append_fed_segment (json, "in_segment", f->in_has_segment,
        &f->in_segment);
    append_fed_segment (json, "out_segment", f->out_has_segment,
        &f->out_segment);
    pm_json_close (json, '}');
    g_string_append_c (json, ',');
    g_free (path);
  }
  pm_json_close (json, ']');
  g_string_append_c (json, ',');
  g_mutex_unlock (&model->lock);
  return g_string_free (json, FALSE);
}

guint64
pm_model_element_id (PmModel * model, gpointer object)
{
  PmElement *element;
  guint64 id;

  g_mutex_lock (&model->lock);
  element = g_hash_table_lookup (model->elements, object);
  id = element ? element->id : 0;
  g_mutex_unlock (&model->lock);
  return id;
}

GPtrArray *
pm_model_fed_by_list (PmModel * model, guint64 appsrc)
{
  GPtrArray *list = g_ptr_array_new_with_free_func ((GDestroyNotify)
      pm_fed_by_free);
  PmElement *element = NULL, *sink;
  GHashTableIter iter;
  gpointer value;
  guint i;

  g_mutex_lock (&model->lock);
  g_hash_table_iter_init (&iter, model->elements);
  while (element == NULL && g_hash_table_iter_next (&iter, NULL, &value))
    if (((PmElement *) value)->id == appsrc)
      element = value;
  for (i = 0; element && element->fed_by && i < element->fed_by->len; i++) {
    PmFedBy *f = g_memdup2 (g_ptr_array_index (element->fed_by, i),
        sizeof (PmFedBy));

    sink = NULL;
    g_hash_table_iter_init (&iter, model->elements);
    while (sink == NULL && g_hash_table_iter_next (&iter, NULL, &value))
      if (((PmElement *) value)->id == f->sink)
        sink = value;
    f->path = sink ? element_path (sink) : NULL;
    g_ptr_array_add (list, f);
  }
  g_mutex_unlock (&model->lock);
  return list;
}

void
pm_fed_by_free (PmFedBy * f)
{
  g_free (f->path);
  g_free (f);
}

