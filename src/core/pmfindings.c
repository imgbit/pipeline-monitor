/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmfindings.h"
#include <gst/base/gstbasesrc.h>
#include "pmsinks.h"
#include "pmtransport.h"
#include "pmjson.h"
#include "pmlevels.h"
#include "pmperf.h"

#include <math.h>
#include <string.h>

/* Findings: problems found in the live pipeline, each at an element or a
 * pad, with an explanation and a hint. Built from what the model already
 * knows; checks for common causes are added over time. */

typedef enum
{
  PM_INFO,
  PM_WARNING,
  PM_ERROR,
} PmSeverity;

static const gchar *severity_names[] = { "info", "warning", "error" };

typedef struct
{
  gchar *id;
  PmSeverity severity;
  guint64 element;
  guint64 pad;
  gchar *path, *pad_path;
  gchar *text;
  gchar *hint;
  guint64 count;
  gint64 first, last;
  /* For format problems: what each side can handle. */
  gchar *upstream, *downstream;
  gboolean common;
  /* Audio: the channels it is about (numbers from 0), a JSON list, or
   * NULL. */
  gchar *channels;
} PmFinding;

static void
finding_free (PmFinding * f)
{
  g_free (f->id);
  g_free (f->path);
  g_free (f->pad_path);
  g_free (f->text);
  g_free (f->hint);
  g_free (f->upstream);
  g_free (f->downstream);
  g_free (f->channels);
  g_free (f);
}

/* What a result means where data stopped, and what to look at. */
static void
explain_flow (GstFlowReturn result, PmSeverity * severity,
    const gchar ** hint)
{
  switch (result) {
    case GST_FLOW_NOT_LINKED:
      *severity = PM_WARNING;
      *hint = "Pushing from this pad returned not-linked: the pad is not "
          "linked to anything.";
      break;
    case GST_FLOW_EOS:
      *severity = PM_INFO;
      *hint = "Pushing from this pad returned eos: downstream has already "
          "ended.";
      break;
    case GST_FLOW_NOT_NEGOTIATED:
      *severity = PM_ERROR;
      *hint = "No format was agreed on this link; what each side handles is "
          "below.";
      break;
    case GST_FLOW_NOT_SUPPORTED:
      *severity = PM_ERROR;
      *hint = "Pushing from this pad returned not-supported.";
      break;
    default:
      *severity = PM_ERROR;
      *hint = "Pushing from this pad returned an error; the element's "
          "message is under errors and warnings.";
      break;
  }
}

/* Most severe first, then by id, so the list does not reorder itself. */
static gint
compare_findings (gconstpointer a, gconstpointer b)
{
  const PmFinding *fa = *(PmFinding * const *) a;
  const PmFinding *fb = *(PmFinding * const *) b;

  if (fa->severity != fb->severity)
    return fb->severity - fa->severity;
  return g_strcmp0 (fa->id, fb->id);
}

/* Seconds kept for "in the last N s" counts. */
#define HISTORY 10
#define FULL_AFTER_US (5 * G_USEC_PER_SEC)
#define SILENT_AFTER_US (5 * G_USEC_PER_SEC)

/* Buffers counted at a pad by a probe; shared by the probe and the
 * queue's state, freed when both are done with it. */
typedef struct
{
  gint ref;
  gint count;
} PmCounter;

typedef struct
{
  GWeakRef pad;
  gulong id;
  PmCounter *counter;
} PmCountProbe;

/* A queue's "overrun" signals counted (it is full). */
typedef struct
{
  GWeakRef element;
  gulong id;
  PmCounter *counter;
} PmCountSignal;

/* What is remembered of a queue between ticks. */
typedef struct
{
  gint64 full_since;
  gboolean leaky;
  PmCountProbe in, out;
  PmCountSignal overrun;
  guint prev_in, prev_out, prev_level, prev_overruns;
  gboolean have_prev, overran_before;
  guint64 drops[HISTORY];
  guint64 ticks;
} PmQueueState;

/* And of a sink: its "dropped" counter, and for how many seconds in a row
 * most of its buffers arrived after their time. */
typedef struct
{
  guint64 last;
  gboolean have_last;
  guint64 drops[HISTORY];
  guint64 ticks;
  guint behind;
} PmSinkState;

#define BEHIND_S 5
/* Behind only this late on average: a few ms (a conversion in a live
 * pipeline without a queue) is not seen and not dropped (video sinks allow
 * 20 ms). */
#define BEHIND_NS (20 * GST_MSECOND)

/* An element's QoS totals a second apart: dropped and processed per
 * second, over HISTORY seconds. */
typedef struct
{
  guint64 last_dropped, last_processed;
  gboolean have_last;
  guint64 drops[HISTORY], done[HISTORY];
  guint64 ticks;
} PmQosState;

/* An SRT element's dropped packets, a jitter buffer's lost and late ones,
 * per second over HISTORY seconds. */
typedef struct
{
  PmTransportTotals last;
  gboolean have_last;
  guint64 dropped[HISTORY], lost[HISTORY], late[HISTORY];
  /* WebRTC: the far end's loss (per mille, -1 none) and keyframe requests
   * per second; seconds disconnected in a row. */
  gint loss_permille[HISTORY];
  guint64 keyframes[HISTORY];
  guint disconnected_for;
  guint64 ticks;
} PmTransportState;

struct _PmFindings
{
  PmModel *model;
  GHashTable *queues;
  GHashTable *sinks;
  /* Elements that posted QoS: PmQosState by id. */
  GHashTable *qos;
  /* SRT elements and jitter buffers: PmTransportState by id. */
  GHashTable *transport;
  guint64 tick;
  PmPerf *perf;
  gint64 leftover_grace, leftover_window;
  /* A source quiet this long is stalled (0: not looked for). */
  gint stalled_ms;
  /* A picture frozen or black, sound silent this long (0: not looked
   * for). */
  gint frozen_ms, black_ms, silence_ms;
  /* sync-test: audio this much later or earlier than video is a problem
   * (ns). */
  gint64 sync_late, sync_early;
  /* Problems not to report. */
  PmIgnore *ignore;
  /* Pipeline id -> PmLeftoverHistory. */
  GHashTable *leftovers;
};

/* The count of leftovers of one pipeline, noted every window / 5. */
#define LEFTOVER_SNAPSHOTS 11

typedef struct
{
  gint64 next;
  guint counts[LEFTOVER_SNAPSHOTS];
  guint n;
} PmLeftoverHistory;

static void
counter_unref (PmCounter * c)
{
  if (g_atomic_int_dec_and_test (&c->ref))
    g_free (c);
}

static GstPadProbeReturn
on_count (GstPad * pad, GstPadProbeInfo * info, gpointer user_data)
{
  PmCounter *c = user_data;
  guint n = 1;

  if (info->type & GST_PAD_PROBE_TYPE_BUFFER_LIST)
    n = gst_buffer_list_length (GST_PAD_PROBE_INFO_BUFFER_LIST (info));
  g_atomic_int_add (&c->count, n);
  return GST_PAD_PROBE_OK;
}

static void
count_probe_add (PmCountProbe * p, GstElement * element, const gchar * name)
{
  GstPad *pad = gst_element_get_static_pad (element, name);

  if (pad == NULL)
    return;
  p->counter = g_new0 (PmCounter, 1);
  p->counter->ref = 2;
  g_weak_ref_init (&p->pad, pad);
  p->id = gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER |
      GST_PAD_PROBE_TYPE_BUFFER_LIST, on_count, p->counter,
      (GDestroyNotify) counter_unref);
  gst_object_unref (pad);
}

static void
on_overrun (GstElement * queue, gpointer user_data)
{
  PmCounter *c = user_data;

  g_atomic_int_inc (&c->count);
}

static void
on_overrun_gone (gpointer data, GClosure * closure)
{
  counter_unref (data);
}

static void
count_signal_add (PmCountSignal * s, GstElement * element)
{
  s->counter = g_new0 (PmCounter, 1);
  s->counter->ref = 2;
  g_weak_ref_init (&s->element, element);
  s->id = g_signal_connect_data (element, "overrun", G_CALLBACK (on_overrun),
      s->counter, on_overrun_gone, 0);
}

static void
count_signal_clear (PmCountSignal * s)
{
  GstElement *element;

  if (s->counter == NULL)
    return;
  element = g_weak_ref_get (&s->element);
  if (element != NULL) {
    g_signal_handler_disconnect (element, s->id);
    gst_object_unref (element);
  }
  g_weak_ref_clear (&s->element);
  counter_unref (s->counter);
  s->counter = NULL;
}

static void
count_probe_clear (PmCountProbe * p)
{
  GstPad *pad;

  if (p->counter == NULL)
    return;
  pad = g_weak_ref_get (&p->pad);
  if (pad != NULL) {
    gst_pad_remove_probe (pad, p->id);
    gst_object_unref (pad);
  }
  g_weak_ref_clear (&p->pad);
  counter_unref (p->counter);
  p->counter = NULL;
}

static void
queue_state_free (PmQueueState * q)
{
  count_probe_clear (&q->in);
  count_probe_clear (&q->out);
  count_signal_clear (&q->overrun);
  g_free (q);
}

PmFindings *
pm_findings_new (PmModel * model)
{
  PmFindings *f = g_new0 (PmFindings, 1);

  f->model = model;
  f->queues = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      (GDestroyNotify) queue_state_free);
  f->sinks = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      g_free);
  f->qos = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      g_free);
  f->transport = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      g_free);
  f->leftovers = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free,
      g_free);
  f->leftover_grace = PM_LEFTOVER_GRACE_US;
  f->leftover_window = PM_LEFTOVER_WINDOW_US;
  f->stalled_ms = PM_STALLED_AFTER_MS;
  f->frozen_ms = PM_FROZEN_AFTER_MS;
  f->silence_ms = PM_SILENCE_AFTER_MS;
  f->sync_late = PM_SYNC_LATE_ITU;
  f->sync_early = PM_SYNC_EARLY_ITU;
  return f;
}

void
pm_findings_set_perf (PmFindings * f, PmPerf * perf)
{
  f->perf = perf;
}

void
pm_findings_set_leftover_times (PmFindings * f, gint64 grace_us,
    gint64 window_us)
{
  f->leftover_grace = grace_us;
  f->leftover_window = window_us;
}

void
pm_findings_set_stalled_after (PmFindings * f, gint ms)
{
  f->stalled_ms = ms;
}

struct _PmIgnore
{
  /* Kind, and element (NULL: everywhere). */
  GPtrArray *kinds, *elements;
};

PmIgnore *
pm_ignore_new (const gchar * spec, gchar ** bad)
{
  PmIgnore *ig = g_new0 (PmIgnore, 1);
  gchar **parts = g_strsplit (spec ? spec : "", "+", -1);
  GString *unread = g_string_new (NULL);
  guint i;

  ig->kinds = g_ptr_array_new_with_free_func (g_free);
  ig->elements = g_ptr_array_new_with_free_func (g_free);
  for (i = 0; parts[i] != NULL; i++) {
    gchar *colon = strchr (parts[i], ':');
    gchar *kind = g_strstrip (colon ? g_strndup (parts[i], colon - parts[i]) :
        g_strdup (parts[i]));

    if (*kind == '\0' || (colon != NULL && colon[1] == '\0') ||
        !pm_finding_kind_known (kind, -1)) {
      if (*parts[i] != '\0')
        g_string_append_printf (unread, "%s%s", unread->len ? ", " : "",
            parts[i]);
      g_free (kind);
      continue;
    }
    g_ptr_array_add (ig->kinds, kind);
    g_ptr_array_add (ig->elements, colon ? g_strdup (colon + 1) : NULL);
  }
  g_strfreev (parts);
  if (bad != NULL)
    *bad = g_string_free (unread, unread->len == 0);
  else
    g_string_free (unread, TRUE);
  return ig;
}

void
pm_ignore_free (PmIgnore * ig)
{
  if (ig == NULL)
    return;
  g_ptr_array_unref (ig->kinds);
  g_ptr_array_unref (ig->elements);
  g_free (ig);
}

gboolean
pm_ignore_matches (const PmIgnore * ig, const gchar * id, const gchar * path)
{
  gsize kind_len = strcspn (id, ":");
  guint i;

  for (i = 0; ig != NULL && i < ig->kinds->len; i++) {
    const gchar *kind = g_ptr_array_index (ig->kinds, i);
    const gchar *element = g_ptr_array_index (ig->elements, i);
    gsize plen = path ? strlen (path) : 0, elen = element ? strlen (element) : 0;

    if (strlen (kind) != kind_len || strncmp (kind, id, kind_len))
      continue;
    if (element == NULL || g_strcmp0 (path, element) == 0 ||
        (plen > elen && g_str_has_suffix (path, element) &&
            path[plen - elen - 1] == '/'))
      return TRUE;
  }
  return FALSE;
}

gchar *
pm_findings_set_ignore (PmFindings * f, const gchar * spec)
{
  gchar *bad;

  pm_ignore_free (f->ignore);
  f->ignore = pm_ignore_new (spec, &bad);
  return bad;
}

void
pm_findings_set_checks (PmFindings * f, gint frozen_ms, gint black_ms,
    gint silence_ms)
{
  f->frozen_ms = frozen_ms;
  f->black_ms = black_ms;
  f->silence_ms = silence_ms;
}

void
pm_findings_set_sync_tolerance (PmFindings * f, gint64 late, gint64 early)
{
  f->sync_late = late;
  f->sync_early = early;
}

void
pm_findings_free (PmFindings * f)
{
  g_hash_table_unref (f->queues);
  g_hash_table_unref (f->sinks);
  g_hash_table_unref (f->qos);
  g_hash_table_unref (f->transport);
  g_hash_table_unref (f->leftovers);
  pm_ignore_free (f->ignore);
  g_free (f);
}

static guint64 *
key_new (guint64 id)
{
  guint64 *key = g_new (guint64, 1);

  *key = id;
  return key;
}

/* Every kind of problem, and whether it means data stopped moving. A new
 * kind goes here first (finding_new warns about one that is not). */
static const struct
{
  const gchar *name;
  gboolean stops;
} kinds[] = {
  { "flow", TRUE }, { "blocked", TRUE }, { "stuck", TRUE },
  { "starved", TRUE }, { "full", TRUE }, { "stalled", TRUE },
  { "frozen", TRUE }, { "black", TRUE }, { "silence", TRUE },
  { "channel-silent", TRUE }, { "dropouts", TRUE }, { "drift", TRUE },
  { "link", FALSE }, { "missing", FALSE }, { "silent", FALSE },
  { "dropping", FALSE }, { "late", FALSE }, { "behind", FALSE },
  { "qos", FALSE }, { "busy", FALSE }, { "leftovers", FALSE },
  { "clipping", FALSE }, { "av-sync", FALSE },
  { "app-bytes", FALSE }, { "app-latency", FALSE }, { "app-grows", FALSE },
  { "app-full", FALSE }, { "app-segment", FALSE },
  { "srt-dropped", FALSE }, { "rtp-lost", FALSE },
  { "webrtc-failed", FALSE }, { "webrtc-disconnected", FALSE },
  { "webrtc-loss", FALSE }, { "webrtc-keyframes", FALSE },
};

static gint
kind_index (const gchar * name, gssize len)
{
  gsize n;
  guint i;

  if (name == NULL)
    return -1;
  n = len < 0 ? strlen (name) : (gsize) len;
  for (i = 0; i < G_N_ELEMENTS (kinds); i++)
    if (strlen (kinds[i].name) == n && strncmp (kinds[i].name, name, n) == 0)
      return i;
  return -1;
}

gboolean
pm_finding_kind_known (const gchar * name, gssize len)
{
  return kind_index (name, len) >= 0;
}

gboolean
pm_finding_kind_stops (const gchar * name, gssize len)
{
  gint i = kind_index (name, len);

  return i >= 0 && kinds[i].stops;
}

/* A finding at an element, or at one of its pads (pad 0: none). Its id is
 * the kind and the place's path, the same in every run. */
static PmFinding *
finding_new (const gchar * kind, PmSeverity severity, guint64 element,
    const gchar * path, guint64 pad, const gchar * pad_path)
{
  PmFinding *f = g_new0 (PmFinding, 1);

  g_warn_if_fail (pm_finding_kind_known (kind, -1));
  f->id = g_strdup_printf ("%s:%s", kind, pad_path ? pad_path :
      path ? path : "?");
  f->severity = severity;
  f->element = element;
  f->path = g_strdup (path);
  f->pad = pad;
  f->pad_path = g_strdup (pad_path);
  return f;
}

static gchar *
caps_string (GstCaps * caps)
{
  gchar *text = caps ? gst_caps_to_string (caps) : NULL;

  gst_clear_caps (&caps);
  return text;
}

/* Whether two caps strings have a format in common. */
static gboolean
caps_meet (const gchar * a, const gchar * b)
{
  GstCaps *ca = a ? gst_caps_from_string (a) : NULL;
  GstCaps *cb = b ? gst_caps_from_string (b) : NULL;
  gboolean meet = ca && cb && gst_caps_can_intersect (ca, cb);

  gst_clear_caps (&ca);
  gst_clear_caps (&cb);
  return meet;
}

/* For a src pad whose push was not negotiated: what it sends (or could)
 * and what its peer accepts. */
static void
add_formats (PmFindings *self, PmFinding * f, guint64 pad_id)
{
  GstPad *pad = pm_model_get_pad (self->model, pad_id);
  GstCaps *offered, *accepted;

  if (pad == NULL)
    return;
  if (GST_PAD_IS_SRC (pad)) {
    offered = gst_pad_get_current_caps (pad);
    if (offered == NULL)
      offered = gst_pad_query_caps (pad, NULL);
    accepted = gst_pad_peer_query_caps (pad, NULL);
    f->common = offered && accepted && gst_caps_can_intersect (offered,
        accepted);
    f->upstream = caps_string (offered);
    f->downstream = caps_string (accepted);
  }
  gst_object_unref (pad);
}

static void
add_flow (PmFindings * self, GPtrArray * findings)
{
  GPtrArray *records = pm_model_flow_records (self->model);
  guint i;

  for (i = 0; i < records->len; i++) {
    PmFlowRecord *r = g_ptr_array_index (records, i);
    PmSeverity severity;
    const gchar *hint;
    PmFinding *f;

    explain_flow (r->result, &severity, &hint);
    f = finding_new ("flow", severity, r->element, r->element_path, r->pad,
        r->path);
    f->text = g_strdup_printf ("Data stopped at %s: %s", r->path,
        gst_flow_get_name (r->result));
    f->hint = r->pulled ? g_strdup_printf ("Pulling data from upstream into "
        "this pad returned %s.", gst_flow_get_name (r->result)) :
        g_strdup (hint);
    f->count = r->count;
    f->first = r->first;
    f->last = r->last;
    if (r->result == GST_FLOW_NOT_NEGOTIATED)
      add_formats (self, f, r->pad);
    g_ptr_array_add (findings, f);
  }
  g_ptr_array_unref (records);
}

/* Pipelines not reaching their state, and for them: sinks that got no
 * data and how far data got. */
static void
add_stuck (PmFindings * self, GPtrArray * findings, gint64 stuck_after_us)
{
  GPtrArray *pending = pm_model_pending (self->model, stuck_after_us);
  guint i, j;

  for (i = 0; i < pending->len; i++) {
    PmPending *p = g_ptr_array_index (pending, i);
    PmFinding *f = finding_new ("stuck", PM_WARNING, p->element, p->path, 0,
        NULL);
    GPtrArray *starved;
    gchar *pending_list, *preroll;

    f->text = g_strdup_printf ("%s has not reached %s for %" G_GINT64_FORMAT
        " s (it is %s)", p->path, gst_element_state_get_name (p->pending),
        p->since_us / G_USEC_PER_SEC, gst_element_state_get_name (p->state));
    pending_list = pm_model_pending_elements (self->model, p->element);
    preroll = pm_model_preroll_summary (self->model, p->element);
    f->hint = pending_list ? g_strdup_printf ("Still changing state: %s.%s%s",
        pending_list, preroll ? " " : "", preroll ? preroll : "") :
        g_strdup (preroll);
    g_free (pending_list);
    g_free (preroll);
    g_ptr_array_add (findings, f);

    starved = pm_model_starved_sinks (self->model, p->element);
    for (j = 0; j < starved->len; j++) {
      PmSpot *s = g_ptr_array_index (starved, j);

      f = finding_new ("starved", PM_WARNING, s->element, s->element_path,
          s->pad, s->pad ? s->path : NULL);
      f->text = g_strdup_printf ("%s has no data", s->path);
      f->hint = s->detail ? g_strdup_printf ("The nearest pad before it "
          "that has received data is %s.", s->detail) :
          g_strdup ("No pad before it has received data yet.");
      g_ptr_array_add (findings, f);
    }
    g_ptr_array_unref (starved);
  }
  g_ptr_array_unref (pending);
}

static void
add_spots (GPtrArray * findings, GPtrArray * spots, const gchar * kind,
    PmSeverity severity, const gchar * text, const gchar * hint)
{
  guint i;

  for (i = 0; i < spots->len; i++) {
    PmSpot *s = g_ptr_array_index (spots, i);
    PmFinding *f = finding_new (kind, severity, s->element, s->element_path,
        s->pad, s->pad ? s->path : NULL);

    f->text = g_strdup_printf (text, s->path, s->detail ? s->detail : "");
    f->hint = g_strdup (hint);
    g_ptr_array_add (findings, f);
  }
  g_ptr_array_unref (spots);
}

#define BLOCKED_AFTER_MS 3000

/* An SRT listener that does not take a caller again after one left (its
 * default): the hint for a stalled srtsrc. */
static gboolean
srt_listener_once (GstElement * element)
{
  GParamSpec *mode = g_object_class_find_property (G_OBJECT_GET_CLASS
      (element), "mode");
  gboolean keep = TRUE;
  gint value = 0;
  GEnumValue *name;

  if (mode == NULL || !G_IS_PARAM_SPEC_ENUM (mode) ||
      g_object_class_find_property (G_OBJECT_GET_CLASS (element),
          "keep-listening") == NULL)
    return FALSE;
  g_object_get (element, "mode", &value, "keep-listening", &keep, NULL);
  name = g_enum_get_value (G_PARAM_SPEC_ENUM (mode)->enum_class, value);
  return !keep && name != NULL && g_strcmp0 (name->value_nick,
      "listener") == 0;
}

/* An element that sends nothing on purpose: its drop switch is on (a
 * boolean "drop", as valve has), or it routes to one of several outputs
 * (an "active-pad", as output-selector has: the others are idle). */
static gboolean
sends_nothing_on_purpose (GstElement * element)
{
  GParamSpec *drop = g_object_class_find_property (G_OBJECT_GET_CLASS
      (element), "drop");
  gboolean on = FALSE;

  if (drop != NULL && drop->value_type == G_TYPE_BOOLEAN &&
      (drop->flags & G_PARAM_READABLE)) {
    g_object_get (element, "drop", &on, NULL);
    if (on)
      return TRUE;
  }
  return element->numsrcpads > 1 && g_object_class_find_property
      (G_OBJECT_GET_CLASS (element), "active-pad") != NULL;
}

/* An element that still gets data but gives none towards a sink that has
 * had none for a while; not one that drops on purpose (a valve set to
 * drop, an output-selector's other branches). */
static void
add_stalled_sinks (PmFindings * self, GPtrArray * findings)
{
  GPtrArray *stalled = pm_model_stalled_sinks (self->model,
      pm_model_now_ms (), self->stalled_ms);
  GHashTable *named = g_hash_table_new (g_int64_hash, g_int64_equal);
  guint i;

  for (i = 0; i < stalled->len; i++) {
    PmSpot *s = g_ptr_array_index (stalled, i);
    GstElement *element;
    PmFinding *f;

    /* Once per element, also when it feeds several sinks. */
    if (g_hash_table_contains (named, &s->element))
      continue;
    g_hash_table_add (named, &s->element);
    element = pm_model_get_element (self->model, s->element);
    if (element != NULL && sends_nothing_on_purpose (element)) {
      gst_object_unref (element);
      continue;
    }
    if (element != NULL)
      gst_object_unref (element);
    f = finding_new ("stalled", PM_WARNING, s->element, s->element_path, 0,
        NULL);
    f->text = g_strdup_printf ("No %s at %s for %s s: %s gets data but has "
        "sent nothing", s->media, s->other, s->detail, s->path);
    f->hint = g_strdup ("Data still arrives at it, but nothing comes out: "
        "it may be waiting (e.g. a decoder for a keyframe after losses), "
        "dropping everything, or stuck.");
    g_ptr_array_add (findings, f);
  }
  g_hash_table_unref (named);
  g_ptr_array_unref (stalled);
}

/* Sources whose data stopped after flowing; a live source that ended its
 * stream (EOS) while its pipeline plays on counts too (a file's end does
 * not). */
static void
add_stalled (PmFindings * self, GPtrArray * findings)
{
  gint pass;

  if (self->stalled_ms <= 0)
    return;
  add_stalled_sinks (self, findings);
  for (pass = 0; pass < 2; pass++) {
    gboolean ended = pass == 1;
    GPtrArray *stalled = pm_model_stalled_sources (self->model,
        pm_model_now_ms (), self->stalled_ms, ended);
    guint i;

    for (i = 0; i < stalled->len; i++) {
      PmSpot *s = g_ptr_array_index (stalled, i);
      GstElement *element = pm_model_get_element (self->model, s->element);
      PmFinding *f;

      if (ended && (element == NULL || !GST_IS_BASE_SRC (element) ||
              !gst_base_src_is_live (GST_BASE_SRC (element)))) {
        if (element != NULL)
          gst_object_unref (element);
        continue;
      }
      f = finding_new ("stalled", PM_WARNING, s->element, s->element_path,
          0, NULL);
      f->text = ended ? g_strdup_printf ("%s ended its stream %s s ago; "
          "the pipeline is still playing, with no data", s->path, s->detail) :
          g_strdup_printf ("%s stopped sending data %s s ago", s->path,
          s->detail);
      if (element != NULL && srt_listener_once (element))
        f->hint = g_strdup ("It is an SRT listener with keep-listening=false "
            "(the default): once the sender has left, it does not take it "
            "again. Set keep-listening=true to accept the sender back.");
      else if (ended)
        f->hint = g_strdup ("A live source ended its stream (EOS), but the "
            "program kept the pipeline playing: no more data will come "
            "unless it is restarted.");
      else
        f->hint = g_strdup ("Its input stopped: the sender, the network or "
            "the device. The elements after it get no data either.");
      if (element != NULL)
        gst_object_unref (element);
      g_ptr_array_add (findings, f);
    }
    g_ptr_array_unref (stalled);
  }
}

/* Pushes that have not returned for 3 s, where the thread is held. */
static void
add_blocked (PmFindings * self, GPtrArray * findings)
{
  GPtrArray *blocked = pm_model_blocked_pushes (self->model,
      pm_model_now_ms (), BLOCKED_AFTER_MS);
  guint i;

  for (i = 0; i < blocked->len; i++) {
    PmBlocked *b = g_ptr_array_index (blocked, i);
    PmFinding *f = finding_new ("blocked", PM_WARNING, b->element,
        b->element_path, b->pad, b->path);

    f->text = g_strdup_printf ("Data flow blocked at %s%s%s for %d s",
        b->path, b->peer_path ? " → " : "", b->peer_path ? b->peer_path : "",
        b->ms / 1000);
    f->hint = b->peer_state ? g_strdup_printf ("The push into %s has not "
        "returned. %s.", b->peer_path, b->peer_state) :
        g_strdup ("The push from this pad has not returned.");
    g_ptr_array_add (findings, f);
  }
  g_ptr_array_unref (blocked);
}

static void
add_structure (PmFindings * self, GPtrArray * findings)
{
  GPtrArray *failed = pm_model_failed_links (self->model);
  guint i;

  add_spots (findings, pm_model_missing_plugins (self->model), "missing",
      PM_ERROR, "%s: missing %s", "It reported that no installed element "
      "can handle this.");
  add_spots (findings, pm_model_silent_sources (self->model,
          SILENT_AFTER_US), "silent", PM_INFO, "%s has sent no data for "
      "5 s while PLAYING%s", "");

  for (i = 0; i < failed->len; i++) {
    PmLinkFailure *l = g_ptr_array_index (failed, i);
    PmFinding *f = finding_new ("link", PM_ERROR, l->element,
        l->element_path, l->src, l->src ? l->src_path : NULL);

    g_free (f->id);
    f->id = g_strdup_printf ("link:%s>%s", l->src_path, l->sink_path);
    f->text = g_strdup_printf ("%s could not link to %s: %s", l->src_path,
        l->sink_path, l->result);
    f->hint = g_strdup ("What each side handles is below.");
    f->upstream = g_strdup (l->src_caps);
    f->downstream = g_strdup (l->sink_caps);
    f->common = caps_meet (l->src_caps, l->sink_caps);
    g_ptr_array_add (findings, f);
  }
  g_ptr_array_unref (failed);
}

static gboolean
queue_filter (GstElement * element, gboolean top_level)
{
  return pm_levels_is_queue (element);
}

/* How full a queue is: the most blocking limit (for multiqueue, of its
 * fullest stream). */
static gdouble
fill_of (gpointer object, guint max_buffers, guint max_bytes,
    guint64 max_time)
{
  guint buffers = 0, bytes = 0;
  guint64 time = 0;
  gdouble fill = 0;

  g_object_get (object, "current-level-buffers", &buffers,
      "current-level-bytes", &bytes, "current-level-time", &time, NULL);
  if (max_buffers)
    fill = MAX (fill, (gdouble) buffers / max_buffers);
  if (max_bytes)
    fill = MAX (fill, (gdouble) bytes / max_bytes);
  if (max_time)
    fill = MAX (fill, (gdouble) time / max_time);
  return fill;
}

static gdouble
queue_fill (GstElement * queue)
{
  guint max_buffers = 0, max_bytes = 0;
  guint64 max_time = 0;
  gdouble fill = 0;
  GstIterator *it;
  GValue item = G_VALUE_INIT;

  g_object_get (queue, "max-size-buffers", &max_buffers, "max-size-bytes",
      &max_bytes, "max-size-time", &max_time, NULL);
  if (g_object_class_find_property (G_OBJECT_GET_CLASS (queue),
          "current-level-buffers"))
    return fill_of (queue, max_buffers, max_bytes, max_time);
  it = gst_element_iterate_sink_pads (queue);
  while (gst_iterator_next (it, &item) == GST_ITERATOR_OK) {
    GstPad *pad = g_value_get_object (&item);

    if (g_object_class_find_property (G_OBJECT_GET_CLASS (pad),
            "current-level-buffers"))
      fill = MAX (fill, fill_of (pad, max_buffers, max_bytes, max_time));
    g_value_reset (&item);
  }
  g_value_unset (&item);
  gst_iterator_free (it);
  return fill;
}

static gboolean
is_leaky (GstElement * queue)
{
  gint leaky = 0;

  if (!g_object_class_find_property (G_OBJECT_GET_CLASS (queue), "leaky"))
    return FALSE;
  g_object_get (queue, "leaky", &leaky, NULL);
  return leaky != 0;
}

static guint64
history_sum (const guint64 * h)
{
  guint64 sum = 0;
  guint i;

  for (i = 0; i < HISTORY; i++)
    sum += h[i];
  return sum;
}

/* Queues full for a while, and leaky queues dropping data: dropped = in -
 * out - growth of the level, counted by probes on leaky queues only. */
static void
add_queues (PmFindings * self, GPtrArray * findings, GHashTable * seen)
{
  GPtrArray *queues = pm_model_find_elements (self->model, queue_filter);
  gint64 now = g_get_monotonic_time ();
  guint i;

  for (i = 0; i < queues->len; i++) {
    PmElementRef *ref = g_ptr_array_index (queues, i);
    PmQueueState *q = g_hash_table_lookup (self->queues, &ref->id);
    gdouble fill = queue_fill (ref->element);
    PmFinding *f;

    if (q == NULL) {
      q = g_new0 (PmQueueState, 1);
      g_hash_table_insert (self->queues, key_new (ref->id), q);
    }
    g_hash_table_add (seen, key_new (ref->id));

    if (fill >= 0.99) {
      if (q->full_since == 0)
        q->full_since = now;
    } else {
      q->full_since = 0;
    }
    q->leaky = is_leaky (ref->element);
    /* A full leaky queue drops instead of waiting: reported below. Not
     * live, a full queue is the usual pace: the source waits, nothing is
     * lost. */
    if (!q->leaky && ref->live && q->full_since != 0 &&
        now - q->full_since >= FULL_AFTER_US) {
      f = finding_new ("full", PM_WARNING, ref->id, ref->path, 0, NULL);
      f->text = g_strdup_printf ("%s has been full for %" G_GINT64_FORMAT
          " s", ref->path, (now - q->full_since) / G_USEC_PER_SEC);
      f->hint = g_strdup ("The pipeline is live; elements before it wait "
          "until it has room.");
      g_ptr_array_add (findings, f);
    }

    if (q->leaky && q->in.counter == NULL) {
      count_probe_add (&q->in, ref->element, "sink");
      count_probe_add (&q->out, ref->element, "src");
      count_signal_add (&q->overrun, ref->element);
    }
    if (q->leaky && q->in.counter && q->out.counter) {
      guint in = g_atomic_int_get (&q->in.counter->count);
      guint out = g_atomic_int_get (&q->out.counter->count);
      guint overruns = g_atomic_int_get (&q->overrun.counter->count);
      guint level = 0;
      gboolean overran;
      gint64 dropped;

      /* How many from the counts (read while data flows, so off by one at
       * times); whether at all from "overrun": it drops only when full. */
      g_object_get (ref->element, "current-level-buffers", &level, NULL);
      dropped = q->have_prev ? (gint64) (guint) (in - q->prev_in) -
          (gint64) (guint) (out - q->prev_out) - ((gint64) level -
          (gint64) q->prev_level) : 0;
      overran = q->have_prev && overruns != q->prev_overruns;
      q->drops[q->ticks++ % HISTORY] = overran || q->overran_before ?
          MAX (dropped, 0) : 0;
      q->overran_before = overran;
      q->prev_overruns = overruns;
      q->prev_in = in;
      q->prev_out = out;
      q->prev_level = level;
      q->have_prev = TRUE;
      if (history_sum (q->drops) > 0) {
        f = finding_new ("dropping", PM_WARNING, ref->id, ref->path, 0, NULL);
        f->text = g_strdup_printf ("%s (leaky) dropped %" G_GUINT64_FORMAT
            " buffers in the last %d s", ref->path, history_sum (q->drops),
            HISTORY);
        f->hint = g_strdup ("It is leaky: when full it drops buffers instead "
            "of waiting.");
        g_ptr_array_add (findings, f);
      }
    }
  }
  g_ptr_array_unref (queues);
}

static gboolean
sink_filter (GstElement * element, gboolean top_level)
{
  GType type = g_type_from_name ("GstBaseSink");

  return type != 0 && g_type_is_a (G_OBJECT_TYPE (element), type);
}

/* Audio drift from 0.2 % (device clocks differ far less). */
#define DRIFT_SHARE 0.002

static PmFinding *
sink_finding (const gchar * kind, PmElementRef * ref, gchar * text,
    const gchar * hint)
{
  PmFinding *f = finding_new (kind, PM_WARNING, ref->id, ref->path, 0, NULL);

  f->text = text;
  f->hint = g_strdup (hint);
  return f;
}

typedef struct
{
  PmFindings *self;
  GPtrArray *findings;
} SyncFound;

static gchar *
ms_text (gint64 ns)
{
  gint64 ms = (ns < 0 ? -ns : ns) / GST_MSECOND;

  return ms >= 1000 ? g_strdup_printf ("%.2f s", ms / 1000.0) :
      g_strdup_printf ("%" G_GINT64_FORMAT " ms", ms);
}

/* A video sink and an audio sink of the test signal further apart than
 * the tolerance, over the last pairs (not one alone). */
static void
sync_found (PmElementRef * video, PmElementRef * audio,
    const PmSyncResult * r, gboolean stamped, gpointer data)
{
  SyncFound *found = data;
  gboolean late = r->mean > 0;
  PmFinding *f;
  gchar *apart, *drawn = NULL;

  if (r->status != PM_SYNC_MEASURED || r->pairs < 2 ||
      (late ? r->mean <= found->self->sync_late :
          -r->mean <= found->self->sync_early))
    return;
  apart = ms_text (r->mean);
  if (r->video_late >= GST_MSECOND) {
    gchar *by = ms_text (r->video_late);

    drawn = g_strdup_printf (", video drawn %s late", by);
    g_free (by);
  }
  f = finding_new ("av-sync", PM_WARNING, video->id, video->path, 0, NULL);
  g_free (f->id);
  f->id = g_strdup_printf ("av-sync:%s+%s", video->path, audio->path);
  f->text = stamped ? g_strdup_printf ("Audio and video %s apart at %s and "
      "%s: audio %s (the test signal, in the timestamps: a sink does not "
      "wait for the clock)", apart, video->path, audio->path,
      late ? "late" : "early") : g_strdup_printf ("Audio and video %s apart "
      "at %s and %s: audio %s (the test signal, as played%s)", apart,
      video->path, audio->path, late ? "late" : "early", drawn ? drawn : "");
  f->hint = g_strdup ("A delay on one side only: a ts-offset or a latency "
      "on one sink, a slow branch drawing video late, timestamps moved "
      "on one stream (an encoder's delay not taken off, an offset on a "
      "pad). Delays after the sinks (the display, the sound device) come "
      "on top and are not seen here.");
  g_ptr_array_add (found->findings, f);
  g_free (apart);
  g_free (drawn);
}

static void
add_sync (PmFindings * self, GPtrArray * findings)
{
  SyncFound found = { self, findings };

  pm_sinks_sync_pairs (self->model, g_get_monotonic_time (), sync_found,
      &found);
}

/* What reaches the sinks: a picture frozen or black; sound silent, one
 * of two channels silent, clipping, dropouts. */
static void
add_sink_checks (PmFindings * self, GPtrArray * findings)
{
  GPtrArray *sinks = pm_model_find_elements (self->model, sink_filter);
  gint64 now = g_get_monotonic_time ();
  guint i;

  for (i = 0; i < sinks->len; i++) {
    PmElementRef *ref = g_ptr_array_index (sinks, i);
    PmSinkCheckState s;
    guint c;

    /* Only while it plays and gets data: else the picture or sound of
     * the past (no data now is a stall, reported as such). */
    if (GST_STATE (ref->element) != GST_STATE_PLAYING ||
        !pm_sinks_check_state (ref->element, now, &s) ||
        now - s.last_us > 2 * G_USEC_PER_SEC)
      continue;
    if (self->frozen_ms > 0 && s.frozen_since != 0 &&
        now - s.frozen_since >= self->frozen_ms * (gint64) 1000)
      g_ptr_array_add (findings, sink_finding ("frozen", ref,
              g_strdup_printf ("Frozen picture at %s for %d s: frames keep "
                  "coming, the picture does not change", ref->path,
                  (gint) ((now - s.frozen_since) / G_USEC_PER_SEC)),
              "Something before it repeats the same picture: a stuck "
              "camera, a decoder repeating its last frame, a sender "
              "showing one image."));
    if (self->black_ms > 0 && s.black_since != 0 &&
        now - s.black_since >= self->black_ms * (gint64) 1000)
      g_ptr_array_add (findings, sink_finding ("black", ref,
              g_strdup_printf ("Black picture at %s for %d s", ref->path,
                  (gint) ((now - s.black_since) / G_USEC_PER_SEC)),
              "The picture is black or nearly: a camera covered or off, a "
              "source not started yet, a wrong format or colour range."));
    if (self->silence_ms > 0 && s.silent_since != 0 &&
        now - s.silent_since >= self->silence_ms * (gint64) 1000)
      g_ptr_array_add (findings, sink_finding ("silence", ref,
              g_strdup_printf ("Silence at %s for %d s: %s", ref->path,
                  (gint) ((now - s.silent_since) / G_USEC_PER_SEC),
                  s.silent_zero ? "every sample is 0" : "below -60 dBFS"),
              s.silent_zero ? "Nothing produces sound: a muted or stopped "
              "source, a mixer input switched off, nothing connected." :
              "Something is there but far too quiet: a muted or "
              "disconnected input, a very low gain, the wrong input."));
    /* A silent channel: one side of a pair quiet that long while the
     * other has sound (C, LFE and other single channels are often quiet
     * on purpose); the other's pauses, shorter, count as sound. Stereo
     * says left or right, as before. */
    if (self->silence_ms > 0 && s.silent_since == 0) {
      GString *names = g_string_new (NULL), *list = g_string_new ("[");
      gint64 longest = 0;
      gboolean zero = TRUE;
      guint silent = 0, last = 0;

      for (c = 0; c < s.channels; c++) {
        gint p = s.channel_partner[c];
        gint64 since = s.channel_silent_since[c];
        gint64 other = p >= 0 ? s.channel_silent_since[p] : 0;

        if (p < 0 || since == 0 ||
            now - since < self->silence_ms * (gint64) 1000 || (other != 0 &&
                now - other >= self->silence_ms * (gint64) 1000))
          continue;
        g_string_append_printf (names, "%s%s", silent ? ", " : "",
            s.channel_label[c]);
        g_string_append_printf (list, "%s%u", silent ? "," : "", c);
        longest = MAX (longest, now - since);
        zero &= s.channel_zero[c];
        last = c;
        silent++;
      }
      g_string_append_c (list, ']');
      if (silent > 0) {
        PmFinding *f;

        if (s.channels == 2)
          f = sink_finding ("channel-silent", ref,
              g_strdup_printf ("The %s channel is silent at %s for %d s "
                  "while the %s has sound%s", last ? "right" : "left",
                  ref->path, (gint) (longest / G_USEC_PER_SEC),
                  last ? "left" : "right",
                  zero ? " (every sample is 0)" : ""),
              "One side of a stereo pair has no sound: a cable or input "
              "not connected, a mono source on one channel only, a "
              "channel mix that drops it.");
        else
          f = sink_finding ("channel-silent", ref,
              g_strdup_printf ("%s %s %s silent at %s for %d s while %s "
                  "pair%s %s sound%s", silent > 1 ? "Channels" : "Channel",
                  names->str, silent > 1 ? "are" : "is", ref->path,
                  (gint) (longest / G_USEC_PER_SEC),
                  silent > 1 ? "their" : "its", silent > 1 ? "s" : "",
                  silent > 1 ? "have" : "has",
                  zero ? " (every sample is 0)" : ""),
              "One side of a channel pair has no sound: an input not "
              "connected, a channel map that drops or moves it, a source "
              "with fewer channels than the stream.");
        f->channels = g_strdup (list->str);
        g_ptr_array_add (findings, f);
      }
      g_string_free (names, TRUE);
      g_string_free (list, TRUE);
    }
    if (s.clipping_seconds >= 2) {
      GString *names = g_string_new (NULL), *list = g_string_new ("[");
      guint n = 0;
      PmFinding *f;

      for (c = 0; c < s.channels; c++)
        if (s.channel_clipping[c]) {
          g_string_append_printf (names, "%s%s", n ? ", " : "",
              s.channel_label[c]);
          g_string_append_printf (list, "%s%u", n ? "," : "", c);
          n++;
        }
      g_string_append_c (list, ']');
      /* More than two channels: which ones. */
      f = sink_finding ("clipping", ref, s.channels > 2 && n > 0 ?
          g_strdup_printf ("Clipping at %s on %s: the sound is cut off at "
              "full scale in %u of the last 3 s", ref->path, names->str,
              s.clipping_seconds) :
          g_strdup_printf ("Clipping at %s: the sound is cut off at full "
              "scale in %u of the last 3 s", ref->path,
              s.clipping_seconds),
          "The level is too high before it: you hear distortion. "
          "Lower a gain or volume earlier in the pipeline.");
      if (n > 0)
        f->channels = g_strdup (list->str);
      g_ptr_array_add (findings, f);
      g_string_free (names, TRUE);
      g_string_free (list, TRUE);
    }
    if (fabs (s.drift) >= DRIFT_SHARE)
      g_ptr_array_add (findings, sink_finding ("drift", ref,
              g_strdup_printf ("Audio timestamps at %s run %.1f %% %s than "
                  "its samples", ref->path, fabs (s.drift) * 100,
                  s.drift > 0 ? "faster" : "slower"),
              "The sink corrects this by skipping or repeating sound: you "
              "hear jumps or clicks, and the sound moves against the "
              "picture. A wrong sample rate in the caps, or a source that "
              "stamps its buffers by another clock."));
    if (s.dropouts >= 3)
      g_ptr_array_add (findings, sink_finding ("dropouts", ref,
              g_strdup_printf ("Audio dropouts at %s: %u in the last 10 s "
                  "(the longest %d ms)", ref->path, s.dropouts,
                  (gint) (s.dropout_longest / 1000)),
              "Samples are missing or empty for a moment: you hear clicks "
              "or cracks. Something before it cannot keep up (the CPU, "
              "the network, a device), or the timestamps jump."));
  }
  g_ptr_array_unref (sinks);
}

/* Sinks dropping buffers (too late to show): basesink's "dropped". */
static void
add_sinks (PmFindings * self, GPtrArray * findings, GHashTable * seen)
{
  GPtrArray *sinks = pm_model_find_elements (self->model, sink_filter);
  guint i;

  for (i = 0; i < sinks->len; i++) {
    PmElementRef *ref = g_ptr_array_index (sinks, i);
    PmSinkState *s = g_hash_table_lookup (self->sinks, &ref->id);
    GstStructure *stats = NULL;
    guint64 dropped = 0;
    PmMargin margin;

    if (s == NULL) {
      s = g_new0 (PmSinkState, 1);
      g_hash_table_insert (self->sinks, key_new (ref->id), s);
    }
    g_hash_table_add (seen, key_new (ref->id));
    g_object_get (ref->element, "stats", &stats, NULL);
    if (stats == NULL)
      continue;
    gst_structure_get_uint64 (stats, "dropped", &dropped);
    gst_structure_free (stats);
    s->drops[s->ticks++ % HISTORY] = s->have_last && dropped > s->last ?
        dropped - s->last : 0;
    s->last = dropped;
    s->have_last = TRUE;
    if (pm_sinks_margin (ref->element, &margin) && margin.late * 2 >
        margin.buffers && -margin.avg >= BEHIND_NS)
      s->behind++;
    else
      s->behind = 0;
    /* Behind: one problem, its drops in it too. */
    if (s->behind >= BEHIND_S) {
      PmFinding *f = finding_new ("behind", PM_WARNING, ref->id, ref->path, 0,
          NULL);
      gdouble ms = -margin.avg / 1e6;
      gchar *late = ms >= 1000 ? g_strdup_printf ("%.1f s", ms / 1000) :
          g_strdup_printf ("%.0f ms", ms);

      f->text = history_sum (s->drops) > 0 ?
          g_strdup_printf ("%s gets its buffers %s after their time, and "
          "dropped %" G_GUINT64_FORMAT " in the last %d s", ref->path, late,
          history_sum (s->drops), HISTORY) :
          g_strdup_printf ("%s gets its buffers %s after their time",
          ref->path, late);
      f->hint = ref->no_room ? g_strdup ("It has no room for its processing "
          "deadline: nothing before it can hold data (no queue), so "
          "GStreamer shortened the deadline to 0 and each buffer is late by "
          "the time it takes to get there. Add a queue before it.") :
          g_strdup ("Its buffers arrive after their time on the pipeline "
          "clock; past max-lateness it drops them. Upstream is slower than "
          "real time, or the latency is too low.");
      g_ptr_array_add (findings, f);
      g_free (late);
    } else if (history_sum (s->drops) > 0) {
      PmFinding *f = finding_new ("late", PM_WARNING, ref->id, ref->path, 0,
          NULL);

      f->text = g_strdup_printf ("%s dropped %" G_GUINT64_FORMAT " buffers "
          "in the last %d s", ref->path, history_sum (s->drops), HISTORY);
      f->hint = g_strdup ("It dropped them because they arrived later than "
          "its max-lateness.");
      g_ptr_array_add (findings, f);
    }
  }
  g_ptr_array_unref (sinks);
}

/* Elements that dropped buffers and said so in QoS messages (decoders,
 * filters, encoders, mixers): those never reach a sink. Totals go down
 * when the element resets them (a flush): no drops counted then. */
static void
add_qos (PmFindings * self, GPtrArray * findings, GHashTable * seen)
{
  GPtrArray *found = pm_model_find_qos_elements (self->model);
  guint i;

  for (i = 0; i < found->len; i++) {
    PmElementRef *ref = g_ptr_array_index (found, i);
    PmQosState *q = g_hash_table_lookup (self->qos, &ref->id);
    guint slot;

    if (q == NULL) {
      q = g_new0 (PmQosState, 1);
      g_hash_table_insert (self->qos, key_new (ref->id), q);
    }
    g_hash_table_add (seen, key_new (ref->id));
    slot = q->ticks++ % HISTORY;
    q->drops[slot] = q->have_last && ref->qos_dropped > q->last_dropped ?
        ref->qos_dropped - q->last_dropped : 0;
    q->done[slot] = q->have_last && ref->qos_processed != G_MAXUINT64 &&
        ref->qos_processed > q->last_processed ?
        ref->qos_processed - q->last_processed : 0;
    q->last_dropped = ref->qos_dropped;
    q->last_processed = ref->qos_processed;
    q->have_last = TRUE;
    if (history_sum (q->drops) > 0) {
      PmFinding *f = finding_new ("qos", PM_WARNING, ref->id, ref->path, 0,
          NULL);

      f->text = history_sum (q->done) > 0 ?
          g_strdup_printf ("%s dropped %" G_GUINT64_FORMAT " of %"
          G_GUINT64_FORMAT " buffers in the last %d s", ref->path,
          history_sum (q->drops), history_sum (q->drops) +
          history_sum (q->done), HISTORY) :
          g_strdup_printf ("%s dropped %" G_GUINT64_FORMAT " buffers in the "
          "last %d s", ref->path, history_sum (q->drops), HISTORY);
      f->hint = g_strdup ("Dropped before the sink: not in the sink's own "
          "counts.");
      g_ptr_array_add (findings, f);
    }
  }
  g_ptr_array_unref (found);
}

static gboolean
transport_filter (GstElement * element, gboolean top_level)
{
  return pm_transport_kind (element) != PM_TRANSPORT_NONE;
}

/* The increase of a total since the last second; 0 when it went down
 * (a reconnection starts it again). */
static guint64
grown (guint64 now, guint64 before, gboolean have)
{
  return have && now > before ? now - before : 0;
}

/* WebRTC: the connection failed or stays disconnected; the far end
 * reports losing over 2 % of what is sent; keyframe requests more than
 * once a second. (Loss of received streams: their jitter buffers' own
 * rule.) */
#define WEBRTC_DISCONNECTED_S 5
#define WEBRTC_LOSS_PERMILLE 20

static void
add_webrtc (GPtrArray * findings, PmElementRef * ref, PmTransportState * t,
    const PmTransportTotals * now)
{
  guint64 keyframes = history_sum (t->keyframes);
  gint loss = 0, reports = 0;
  guint i;

  for (i = 0; i < HISTORY; i++)
    if (t->loss_permille[i] >= 0 && i < t->ticks) {
      loss += t->loss_permille[i];
      reports++;
    }
  if (now->failed) {
    PmFinding *f = finding_new ("webrtc-failed", PM_ERROR, ref->id,
        ref->path, 0, NULL);

    f->text = g_strdup_printf ("%s: the WebRTC connection failed",
        ref->path);
    f->hint = g_strdup (now->ice_failed ? "ICE found no way between the "
        "peers: a firewall, NAT without a STUN or TURN server, or "
        "candidates that never arrived." : "The connection could not be "
        "made secure (DTLS) or was lost.");
    g_ptr_array_add (findings, f);
  } else if (t->disconnected_for > WEBRTC_DISCONNECTED_S) {
    PmFinding *f = finding_new ("webrtc-disconnected", PM_WARNING, ref->id,
        ref->path, 0, NULL);

    f->text = g_strdup_printf ("%s: WebRTC disconnected for %u s",
        ref->path, t->disconnected_for);
    f->hint = g_strdup ("The peer stopped answering; ICE may still get it "
        "back.");
    g_ptr_array_add (findings, f);
  }
  if (reports > 0 && loss / reports > WEBRTC_LOSS_PERMILLE) {
    PmFinding *f = finding_new ("webrtc-loss", PM_WARNING, ref->id,
        ref->path, 0, NULL);

    f->text = g_strdup_printf ("%s: the far end lost %.1f %% of the packets "
        "sent in the last %d s", ref->path, loss / reports / 10.0, HISTORY);
    f->hint = g_strdup ("As the receiver reports it (RTCP): the network "
        "drops them on the way.");
    g_ptr_array_add (findings, f);
  }
  if (keyframes > HISTORY) {
    PmFinding *f = finding_new ("webrtc-keyframes", PM_WARNING, ref->id,
        ref->path, 0, NULL);

    f->text = g_strdup_printf ("%s: %" G_GUINT64_FORMAT " keyframe requests "
        "in the last %d s", ref->path, keyframes, HISTORY);
    f->hint = g_strdup ("PLI and FIR: the receiver keeps losing the picture "
        "and asks for a whole frame, after loss or when its decoder falls "
        "behind.");
    g_ptr_array_add (findings, f);
  }
}

/* SRT dropping packets (they missed their latency), jitter buffers losing
 * packets or getting them late: as the elements count them. */
static void
add_transport (PmFindings * self, GPtrArray * findings, GHashTable * seen)
{
  GPtrArray *found = pm_model_find_elements (self->model, transport_filter);
  guint i;

  for (i = 0; i < found->len; i++) {
    PmElementRef *ref = g_ptr_array_index (found, i);
    PmTransportState *t = g_hash_table_lookup (self->transport, &ref->id);
    PmTransportTotals now;
    guint slot;

    if (!pm_transport_totals (ref->element, &now))
      continue;
    if (t == NULL) {
      t = g_new0 (PmTransportState, 1);
      g_hash_table_insert (self->transport, key_new (ref->id), t);
    }
    g_hash_table_add (seen, key_new (ref->id));
    slot = t->ticks++ % HISTORY;
    t->dropped[slot] = grown (now.dropped, t->last.dropped, t->have_last);
    t->lost[slot] = grown (now.lost, t->last.lost, t->have_last);
    t->late[slot] = grown (now.late, t->last.late, t->have_last);
    t->keyframes[slot] = grown (now.keyframes, t->last.keyframes,
        t->have_last);
    t->loss_permille[slot] = now.send_loss >= 0 ?
        (gint) (now.send_loss * 1000 + 0.5) : -1;
    t->disconnected_for = now.disconnected ? t->disconnected_for + 1 : 0;
    t->last = now;
    t->have_last = TRUE;
    if (now.kind == PM_TRANSPORT_WEBRTC) {
      add_webrtc (findings, ref, t, &now);
    } else if (now.kind != PM_TRANSPORT_RTP &&
        history_sum (t->dropped) > 0) {
      PmFinding *f = finding_new ("srt-dropped", PM_WARNING, ref->id,
          ref->path, 0, NULL);

      f->text = g_strdup_printf ("%s dropped %" G_GUINT64_FORMAT " packets "
          "in the last %d s", ref->path, history_sum (t->dropped), HISTORY);
      f->hint = now.latency_ms >= 0 ?
          g_strdup_printf ("They did not get through within its %"
          G_GINT64_FORMAT " ms latency.", now.latency_ms) :
          g_strdup ("They did not get through within its latency.");
      g_ptr_array_add (findings, f);
    } else if (now.kind == PM_TRANSPORT_RTP &&
        history_sum (t->lost) + history_sum (t->late) > 0) {
      PmFinding *f = finding_new ("rtp-lost", PM_WARNING, ref->id,
          ref->path, 0, NULL);

      f->text = history_sum (t->late) == 0 ?
          g_strdup_printf ("%s lost %" G_GUINT64_FORMAT " packets in the "
          "last %d s", ref->path, history_sum (t->lost), HISTORY) :
          g_strdup_printf ("%s lost %" G_GUINT64_FORMAT " packets and got %"
          G_GUINT64_FORMAT " late in the last %d s", ref->path,
          history_sum (t->lost), history_sum (t->late), HISTORY);
      f->hint = g_strdup (history_sum (t->late) == 0 ? "They never arrived." :
          "Lost: never arrived. Late: arrived after their time, and were "
          "dropped.");
      g_ptr_array_add (findings, f);
    }
  }
  g_ptr_array_unref (found);
}

static gboolean
app_filter (GstElement * element, gboolean top_level)
{
  GType src = g_type_from_name ("GstAppSrc");
  GType sink = g_type_from_name ("GstAppSink");

  return !top_level && ((src != 0 && g_type_is_a (G_OBJECT_TYPE (element),
              src)) || (sink != 0 && g_type_is_a (G_OBJECT_TYPE (element),
              sink)));
}

static gboolean
has_prop (GstElement * element, const gchar * name)
{
  return g_object_class_find_property (G_OBJECT_GET_CLASS (element),
      name) != NULL;
}

/* Whether a and b are in the same top-level pipeline. */
static gboolean
same_top (const gchar * a, const gchar * b)
{
  gsize n = strcspn (a, "/");

  return strncmp (a, b, n) == 0 && (b[n] == '/' || b[n] == '\0');
}

/* How far past its limits an app queue is (1: at a limit; 0: no limit
 * set or no level to read), the limit named in *limit. */
static gdouble
app_fill (GstElement * element, const gchar ** limit)
{
  static const gchar *names[][2] = {
    {"max-buffers", "current-level-buffers"},
    {"max-bytes", "current-level-bytes"},
    {"max-time", "current-level-time"},
  };
  gdouble fill = 0;
  guint i;

  for (i = 0; i < G_N_ELEMENTS (names); i++) {
    GValue max = G_VALUE_INIT, level = G_VALUE_INIT;
    gdouble m, l;

    if (!has_prop (element, names[i][0]) || !has_prop (element, names[i][1]))
      continue;
    g_value_init (&max, G_TYPE_UINT64);
    g_value_init (&level, G_TYPE_UINT64);
    {
      GValue raw = G_VALUE_INIT;

      g_object_get_property (G_OBJECT (element), names[i][0], &raw);
      g_value_transform (&raw, &max);
      g_value_unset (&raw);
      g_object_get_property (G_OBJECT (element), names[i][1], &raw);
      g_value_transform (&raw, &level);
      g_value_unset (&raw);
    }
    m = g_value_get_uint64 (&max);
    l = g_value_get_uint64 (&level);
    if (m > 0 && l / m > fill) {
      fill = l / m;
      *limit = names[i][0];
    }
  }
  return fill;
}

#define FED_FRESH_US (5 * G_USEC_PER_SEC)

static gchar *
clock_text (GstClockTime t)
{
  guint64 ms = t / GST_MSECOND;

  return g_strdup_printf ("%" G_GUINT64_FORMAT ":%02u:%02u.%03u",
      ms / 3600000, (guint) (ms / 60000 % 60), (guint) (ms / 1000 % 60),
      (guint) (ms % 1000));
}

/* An appsink's buffers leave the appsrc in another segment than the one
 * they arrived in: their timestamps are then read against another start. */
static void
add_segment_lost (PmFindings * self, GPtrArray * findings,
    PmElementRef * ref, GstElement * appsrc)
{
  GPtrArray *list = pm_model_fed_by_list (self->model, ref->id);
  gint64 now = g_get_real_time ();
  guint i;

  for (i = 0; i < list->len; i++) {
    PmFedBy *fb = g_ptr_array_index (list, i);
    gchar *in, *out;
    PmFinding *f;

    if (now - fb->last > FED_FRESH_US || !fb->in_has_segment ||
        !fb->out_has_segment || fb->in_segment.format != GST_FORMAT_TIME ||
        fb->out_segment.format != GST_FORMAT_TIME ||
        fb->in_segment.start == fb->out_segment.start)
      continue;
    in = clock_text (fb->in_segment.start);
    out = clock_text (fb->out_segment.start);
    f = finding_new ("app-segment", PM_WARNING, ref->id, ref->path, 0, NULL);
    f->text = g_strdup_printf ("%s sends %s's buffers in a segment from %s, "
        "not the one they arrived in (from %s)", ref->path,
        fb->path ? fb->path : "an appsink", out, in);
    f->hint = g_strdup ("Their timestamps are read against another start, "
        "so they play at another time. appsrc keeps its own segment unless "
        "samples are pushed (push-sample) with handle-segment-change=true "
        "and format=time.");
    g_ptr_array_add (findings, f);
    g_free (in);
    g_free (out);
  }
  g_ptr_array_unref (list);
}

/* appsrc and appsink: what their settings do here. */
static void
add_apps (PmFindings * self, GPtrArray * findings, GHashTable * seen)
{
  GPtrArray *apps = pm_model_find_elements (self->model, app_filter);
  GPtrArray *sinks = pm_model_find_elements (self->model, sink_filter);
  gint64 now = g_get_monotonic_time ();
  guint i, j;

  for (i = 0; i < apps->len; i++) {
    PmElementRef *ref = g_ptr_array_index (apps, i);
    GstElement *e = ref->element;
    gboolean is_src = has_prop (e, "is-live") && has_prop (e, "format");
    PmQueueState *q = g_hash_table_lookup (self->queues, &ref->id);
    const gchar *limit = NULL;
    gdouble fill = app_fill (e, &limit);
    gint leaky = 0;
    gboolean block = FALSE, drop = FALSE;
    PmFinding *f;

    if (q == NULL) {
      q = g_new0 (PmQueueState, 1);
      g_hash_table_insert (self->queues, key_new (ref->id), q);
    }
    g_hash_table_add (seen, key_new (ref->id));
    if (has_prop (e, "leaky-type"))
      g_object_get (e, "leaky-type", &leaky, NULL);
    if (has_prop (e, "block"))
      g_object_get (e, "block", &block, NULL);
    if (has_prop (e, "drop"))
      g_object_get (e, "drop", &drop, NULL);
    /* Past a limit (appsrc) or at one (appsink), since when. */
    if (fill > (is_src ? 1.0 : 0.99)) {
      if (q->full_since == 0)
        q->full_since = now;
    } else {
      q->full_since = 0;
    }

    if (is_src) {
      GstPad *pad = gst_element_get_static_pad (e, "src");
      GstEvent *event = pad ? gst_pad_get_sticky_event (pad,
          GST_EVENT_SEGMENT, 0) : NULL;
      GstCaps *caps = pad ? gst_pad_get_current_caps (pad) : NULL;
      const gchar *media = caps && gst_caps_get_size (caps) > 0 ?
          gst_structure_get_name (gst_caps_get_structure (caps, 0)) : NULL;
      gboolean live = FALSE;
      gint64 min_latency = 0;

      if (event != NULL) {
        const GstSegment *segment;

        gst_event_parse_segment (event, &segment);
        if (segment->format == GST_FORMAT_BYTES && media &&
            (g_str_has_prefix (media, "audio/") ||
                g_str_has_prefix (media, "video/"))) {
          f = finding_new ("app-bytes", PM_WARNING, ref->id, ref->path, 0,
              NULL);
          f->text = g_strdup_printf ("%s sends a segment in bytes with %s",
              ref->path, media);
          f->hint = g_strdup ("format is bytes (its default): a sink reads "
              "the timestamps in the segment's format, as byte positions, "
              "and cannot play them in time. Set format=time.");
          g_ptr_array_add (findings, f);
        }
        gst_event_unref (event);
      }
      g_clear_pointer (&caps, gst_caps_unref);
      gst_clear_object (&pad);

      g_object_get (e, "is-live", &live, NULL);
      if (has_prop (e, "min-latency"))
        g_object_get (e, "min-latency", &min_latency, NULL);
      for (j = 0; live && min_latency == -1 && j < sinks->len; j++) {
        PmElementRef *sink = g_ptr_array_index (sinks, j);

        if (!sink->no_room || !same_top (ref->path, sink->path))
          continue;
        f = finding_new ("app-latency", PM_WARNING, ref->id, ref->path, 0,
            NULL);
        f->text = g_strdup_printf ("%s has no room for its processing "
            "deadline, and %s is live without min-latency", sink->path,
            ref->path);
        f->hint = g_strdup ("Without min-latency, appsrc reports a latency "
            "with no room to add. The sink then plays each buffer as soon "
            "as it arrives, late by its processing time, and warns "
            "\"please add queues\". Set min-latency to at least how late "
            "a buffer can be when it is pushed.");
        g_ptr_array_add (findings, f);
        break;
      }

      add_segment_lost (self, findings, ref, e);

      if (!block && leaky == 0 && q->full_since != 0 &&
          now - q->full_since >= FULL_AFTER_US) {
        f = finding_new ("app-grows", PM_WARNING, ref->id, ref->path, 0,
            NULL);
        f->text = g_strdup_printf ("%s has held more than its %s for %"
            G_GINT64_FORMAT " s (%.0f×), and keeps queueing", ref->path,
            limit, (now - q->full_since) / G_USEC_PER_SEC, fill);
        f->hint = g_strdup ("More is pushed into it than leaves it. Past "
            "its limits appsrc only emits enough-data; to stop there, set "
            "block=true (the push waits) or leaky-type (it drops).");
        g_ptr_array_add (findings, f);
      }
    } else if (!drop && leaky == 0 && ref->live && q->full_since != 0 &&
        now - q->full_since >= FULL_AFTER_US) {
      f = finding_new ("app-full", PM_WARNING, ref->id, ref->path, 0, NULL);
      f->text = g_strdup_printf ("%s has been at its %s for %"
          G_GINT64_FORMAT " s", ref->path, limit,
          (now - q->full_since) / G_USEC_PER_SEC);
      f->hint = g_strdup ("The program does not pull samples as fast as "
          "they come; meanwhile appsink waits, holding up its pipeline. "
          "To lose old samples instead, set drop=true or leaky-type.");
      g_ptr_array_add (findings, f);
    }
  }
  g_ptr_array_unref (sinks);
  g_ptr_array_unref (apps);
}

/* Whether the pipeline at path's top level must keep up with time: live,
 * or with a sink that syncs to the clock. Otherwise (a file transcoded as
 * fast as it goes) a whole core is just its pace. */
static gboolean
keeps_time (PmFindings * self, const gchar * path, gboolean live)
{
  const gchar *slash = strchr (path, '/');
  gsize top = slash ? (gsize) (slash - path) : strlen (path);
  GPtrArray *sinks;
  gboolean found = live;
  guint i;

  if (found)
    return TRUE;
  sinks = pm_model_find_elements (self->model, sink_filter);
  for (i = 0; i < sinks->len && !found; i++) {
    PmElementRef *ref = g_ptr_array_index (sinks, i);
    gboolean sync = FALSE;

    if (strncmp (ref->path, path, top) != 0 || ref->path[top] != '/')
      continue;
    g_object_get (ref->element, "sync", &sync, NULL);
    found = sync;
  }
  g_ptr_array_unref (sinks);
  return found;
}

/* A streaming thread using a whole core for a while, in a pipeline that
 * must keep up with time: its elements can go no faster. Shown at the
 * first element it runs. */
static void
add_busy (PmFindings * self, GPtrArray * findings)
{
  GPtrArray *busy;
  guint i;

  if (self->perf == NULL)
    return;
  busy = pm_perf_busy (self->perf, PM_BUSY_SECONDS);
  for (i = 0; i < busy->len; i++) {
    PmBusyThread *b = g_ptr_array_index (busy, i);
    GPtrArray *elements = pm_model_thread_elements (self->model, b->id);
    GString *names = g_string_new (NULL);
    PmElementRef *first;
    PmFinding *f;
    guint j;

    first = elements->len ? g_ptr_array_index (elements, 0) : NULL;
    if (first == NULL || !keeps_time (self, first->path, first->live)) {
      g_ptr_array_unref (elements);
      g_string_free (names, TRUE);
      continue;
    }
    for (j = 0; j < elements->len; j++) {
      PmElementRef *ref = g_ptr_array_index (elements, j);
      const gchar *slash = strrchr (ref->path, '/');

      g_string_append_printf (names, "%s%s", j ? ", " : "",
          slash ? slash + 1 : ref->path);
    }
    f = finding_new ("busy", PM_WARNING, first->id, first->path, 0, NULL);
    f->text = g_strdup_printf ("thread %s uses %.0f %% of a core; it runs %s",
        b->name, b->cpu * 100, names->str);
    f->hint = g_strdup ("A thread runs on one core at a time, so these "
        "elements cannot go faster. A queue before the slowest of them "
        "gives it a thread of its own; or make that element do less (a "
        "cheaper setting, a hardware element).");
    g_ptr_array_add (findings, f);
    g_string_free (names, TRUE);
    g_ptr_array_unref (elements);
  }
  g_ptr_array_unref (busy);
}

static gchar *
ago (gint64 us)
{
  gint64 s = us / G_USEC_PER_SEC;

  return s < 60 ? g_strdup_printf ("%" G_GINT64_FORMAT " s", s) :
      g_strdup_printf ("%" G_GINT64_FORMAT " min", s / 60);
}

/* Elements taken out of a pipeline and still alive after the grace time:
 * something holds them. A warning when their count keeps growing (more
 * than a window ago, and more again): a leak each time a branch comes and
 * goes. Shown at the pipeline they left. */
static void
add_leftovers (PmFindings * self, GPtrArray * findings)
{
  gint64 now = g_get_monotonic_time ();
  GPtrArray *all = pm_model_leftovers (self->model,
      now - self->leftover_grace);
  GHashTable *counts = g_hash_table_new_full (g_int64_hash, g_int64_equal,
      g_free, NULL);
  GHashTableIter iter;
  gpointer key, value;
  guint i;

  for (i = 0; i < all->len; i++) {
    PmLeftover *left = g_ptr_array_index (all, i);
    guint n = GPOINTER_TO_UINT (g_hash_table_lookup (counts,
            &left->pipeline));

    g_hash_table_insert (counts, key_new (left->pipeline),
        GUINT_TO_POINTER (n + 1));
  }

  /* Each pipeline's count, noted every window / 5 (pipelines without
   * leftovers start again). */
  g_hash_table_iter_init (&iter, self->leftovers);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (!g_hash_table_contains (counts, key))
      g_hash_table_iter_remove (&iter);
  g_hash_table_iter_init (&iter, counts);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    PmLeftoverHistory *h = g_hash_table_lookup (self->leftovers, key);

    if (h == NULL) {
      h = g_new0 (PmLeftoverHistory, 1);
      g_hash_table_insert (self->leftovers, key_new (*(guint64 *) key), h);
    }
    if (now >= h->next) {
      if (h->n == LEFTOVER_SNAPSHOTS)
        memmove (h->counts, h->counts + 1, sizeof (guint) * (h->n-- - 1));
      h->counts[h->n++] = GPOINTER_TO_UINT (value);
      h->next = now + self->leftover_window / 5;
    }
  }

  g_hash_table_iter_init (&iter, counts);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    guint64 pipeline = *(guint64 *) key;
    PmLeftoverHistory *h = g_hash_table_lookup (self->leftovers, key);
    /* Grew over each of the last two windows. */
    gboolean growing = h->n == LEFTOVER_SNAPSHOTS &&
        h->counts[10] > h->counts[5] && h->counts[5] > h->counts[0];
    GString *names = g_string_new (NULL);
    PmLeftover *first = NULL;
    guint shown = 0, n = GPOINTER_TO_UINT (value);
    gchar *window = ago (self->leftover_window);
    PmFinding *f;

    for (i = 0; i < all->len; i++) {
      PmLeftover *left = g_ptr_array_index (all, i);
      gchar *when;

      if (left->pipeline != pipeline)
        continue;
      if (first == NULL)
        first = left;
      if (shown++ == 5) {
        g_string_append_printf (names, " and %u more", n - 5);
        break;
      }
      when = ago (now - left->removed_at);
      g_string_append_printf (names, "%s%s (removed %s ago)", shown > 1 ?
          ", " : "", left->name, when);
      g_free (when);
    }
    /* Counted from all, so never: for the analyzer. */
    if (first == NULL) {
      g_string_free (names, TRUE);
      g_free (window);
      continue;
    }
    f = finding_new ("leftovers", growing ? PM_WARNING : PM_INFO, pipeline,
        first->pipeline_path, 0, NULL);
    if (growing)
      f->text = g_strdup_printf ("Elements taken out of %s keep piling up: "
          "%u still alive, %u %s ago, %u before that: %s",
          first->pipeline_path, n, h->counts[5], window, h->counts[0],
          names->str);
    else
      f->text = g_strdup_printf ("%u %s taken out of %s %s still alive: %s",
          n, n == 1 ? "element" : "elements", first->pipeline_path,
          n == 1 ? "is" : "are", names->str);
    f->hint = g_strdup_printf ("Something still holds a reference to them: "
        "the application, a signal handler, a pad probe, or messages from "
        "them waiting on a bus nobody reads (%s still has %d). If they are "
        "kept to be used again, this is expected.", first->name, first->refs);
    g_ptr_array_add (findings, f);
    g_string_free (names, TRUE);
    g_free (window);
  }
  g_hash_table_unref (counts);
  g_ptr_array_unref (all);
}

/* Forgets queues and sinks that are gone. */
static void
forget_others (GHashTable * table, GHashTable * seen)
{
  GHashTableIter iter;
  gpointer key;

  g_hash_table_iter_init (&iter, table);
  while (g_hash_table_iter_next (&iter, &key, NULL))
    if (!g_hash_table_contains (seen, key))
      g_hash_table_iter_remove (&iter);
}

/* Once per second: all findings as {"findings":[{"id",
 * "severity","element","pad","text","hint","count","first","last",
 * "caps":{"upstream","downstream","common"}}]}. No time in it, so an
 * unchanged list gives the same text and need not be sent again. */
gchar *
pm_findings_tick (PmFindings * self, gint64 stuck_after_us)
{
  GPtrArray *findings = g_ptr_array_new_with_free_func ((GDestroyNotify)
      finding_free);
  /* Ids of the queues and sinks that still exist. */
  GHashTable *seen = g_hash_table_new_full (g_int64_hash, g_int64_equal,
      g_free, NULL);
  GString *json = g_string_new (NULL);
  guint i;

  add_flow (self, findings);
  add_blocked (self, findings);
  add_stalled (self, findings);
  add_stuck (self, findings, stuck_after_us);
  add_structure (self, findings);
  add_queues (self, findings, seen);
  add_sinks (self, findings, seen);
  add_sink_checks (self, findings);
  add_sync (self, findings);
  add_qos (self, findings, seen);
  add_transport (self, findings, seen);
  add_apps (self, findings, seen);
  add_busy (self, findings);
  add_leftovers (self, findings);
  forget_others (self->queues, seen);
  forget_others (self->sinks, seen);
  forget_others (self->qos, seen);
  forget_others (self->transport, seen);
  for (i = findings->len; i > 0; i--) {
    PmFinding *f = g_ptr_array_index (findings, i - 1);

    if (pm_ignore_matches (self->ignore, f->id, f->path))
      g_ptr_array_remove_index (findings, i - 1);
  }
  g_ptr_array_sort (findings, compare_findings);

  g_string_append (json, "{\"findings\":[");
  for (i = 0; i < findings->len; i++) {
    PmFinding *f = g_ptr_array_index (findings, i);

    if (i > 0)
      g_string_append_c (json, ',');
    g_string_append (json, "{\"id\":");
    pm_json_append_string (json, f->id);
    g_string_append_printf (json, ",\"severity\":\"%s\",\"element\":%"
        G_GUINT64_FORMAT, severity_names[f->severity], f->element);
    g_string_append (json, ",\"path\":");
    pm_json_append_string (json, f->path);
    if (f->channels != NULL)
      g_string_append_printf (json, ",\"channels\":%s", f->channels);
    if (f->pad != 0) {
      g_string_append_printf (json, ",\"pad\":%" G_GUINT64_FORMAT, f->pad);
      g_string_append (json, ",\"pad_path\":");
      pm_json_append_string (json, f->pad_path);
    }
    g_string_append (json, ",\"text\":");
    pm_json_append_string (json, f->text);
    g_string_append (json, ",\"hint\":");
    pm_json_append_string (json, f->hint ? f->hint : "");
    if (f->count > 0)
      g_string_append_printf (json, ",\"count\":%" G_GUINT64_FORMAT
          ",\"first\":%" G_GINT64_FORMAT ",\"last\":%" G_GINT64_FORMAT,
          f->count, f->first, f->last);
    if (f->upstream != NULL || f->downstream != NULL) {
      g_string_append (json, ",\"caps\":{\"upstream\":");
      pm_json_append_string (json, f->upstream ? f->upstream : "");
      g_string_append (json, ",\"downstream\":");
      pm_json_append_string (json, f->downstream ? f->downstream : "");
      g_string_append_printf (json, ",\"common\":%s}",
          f->common ? "true" : "false");
    }
    g_string_append_c (json, '}');
  }
  g_string_append (json, "]}");
  g_ptr_array_unref (findings);
  g_hash_table_unref (seen);
  return g_string_free (json, FALSE);
}
