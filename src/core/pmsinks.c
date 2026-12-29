/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmsinks.h"
#include "pmsinkcheck.h"
#include "pmsync.h"
#include "pmjson.h"

#include <gst/base/gstbasesink.h>
#include <string.h>

/* Kept in the sink pad's push record. The segment is the streaming thread's own;
 * the counts are shared with the server thread, under lock. */
typedef struct
{
  /* The sink (it holds the pad this is kept on). */
  GstElement *sink;
  GstSegment segment;
  gboolean has_segment;
  /* The last buffer's running time: buffers sharing it (packets of one
   * frame) are shown together, and timed once. */
  GstClockTime last_running;
  GMutex lock;
  /* Per slot: margins (due - arrival), their sum and the smallest. */
  struct
  {
    gint64 sum, worst;
    guint n, late;
  } slots[4], now;
  guint slot;
  gint64 slot_start;
  /* What reaches it: its picture or sound looked at. */
  PmSinkCheck *check;
  /* sync-test: the flashes or beeps played here, the last at event_us
   * (monotonic; under lock). */
  PmSyncTrack track;
  gint64 event_us;
} PmSinkTiming;

/* sync-test=on: the A/V sync test signal looked for at every sink. */
static gint sync_test;
/* No flash or beep for this long: the signal is gone (twice the longest
 * gap, and some). */
#define SYNC_GONE_US (6 * G_USEC_PER_SEC)

#define SLOT_US (250 * G_TIME_SPAN_MILLISECOND)

static void
timing_free (gpointer data)
{
  PmSinkTiming *s = data;

  pm_sink_check_free (s->check);
  g_mutex_clear (&s->lock);
  g_free (s);
}

static gboolean
is_sink_pad (GstPad * pad)
{
  GstObject *parent = gst_pad_get_parent (pad);
  gboolean sink = parent && GST_IS_BASE_SINK (parent) &&
      GST_BASE_SINK_PAD (parent) == pad;

  gst_clear_object (&parent);
  return sink;
}

/* The timing of the sink pushes out of pad go into, or NULL. A pad found
 * not to go into a sink is remembered (as its peer), not looked at again. */
static PmSinkTiming *
timing_for (GstPad * pad, PmPushTiming * t)
{
  GstPad *peer = GST_PAD_PEER (pad);
  PmPushTiming *into;
  PmSinkTiming *s;

  if (peer == NULL || g_atomic_pointer_get (&t->not_sink) == peer)
    return NULL;
  /* Only this thread pushes into the sink's pad: it makes the record. */
  into = pm_push_timing (peer);
  s = g_atomic_pointer_get (&into->sink);
  if (G_LIKELY (s != NULL))
    return s;
  if (!is_sink_pad (peer)) {
    g_atomic_pointer_set (&t->not_sink, peer);
    return NULL;
  }
  s = g_new0 (PmSinkTiming, 1);
  s->sink = GST_ELEMENT (GST_PAD_PARENT (peer));
  s->last_running = GST_CLOCK_TIME_NONE;
  g_mutex_init (&s->lock);
  s->slot_start = g_get_monotonic_time ();
  s->check = pm_sink_check_new ();
  pm_sink_check_set_sync (s->check, g_atomic_int_get (&sync_test));
  into->sink_free = timing_free;
  g_atomic_pointer_set (&into->sink, s);
  return s;
}

void
pm_sinks_linked (GstPad * pad)
{
  PmPushTiming *t = pm_push_timing_peek (pad);

  if (t)
    g_atomic_pointer_set (&t->not_sink, NULL);
}

void
pm_sinks_push_caps (GstPad * pad, PmPushTiming * t, GstEvent * event)
{
  PmSinkTiming *s = timing_for (pad, t);
  GstCaps *caps;

  if (s == NULL)
    return;
  gst_event_parse_caps (event, &caps);
  pm_sink_check_caps (s->check, caps);
}

gboolean
pm_sinks_check_state (GstElement * element, gint64 now_us,
    PmSinkCheckState * state)
{
  PmPushTiming *into = pm_push_timing_peek (GST_BASE_SINK_PAD (element));
  PmSinkTiming *s = into ? g_atomic_pointer_get (&into->sink) : NULL;

  if (s == NULL)
    return FALSE;
  pm_sink_check_state (s->check, now_us, state);
  return state->kind != PM_SINK_CHECK_NONE;
}

void
pm_sinks_push_segment (GstPad * pad, PmPushTiming * t, GstEvent * event)
{
  PmSinkTiming *s = timing_for (pad, t);
  const GstSegment *segment;
  GstPad *peer;

  if (s == NULL)
    return;
  gst_event_parse_segment (event, &segment);
  gst_segment_copy_into (segment, &s->segment);
  s->last_running = GST_CLOCK_TIME_NONE;
  /* A seek or flush: running times start again; events before it are not
   * compared with those after. */
  if (g_atomic_int_get (&sync_test)) {
    pm_sink_check_sync_reset (s->check);
    g_mutex_lock (&s->lock);
    s->track.n = 0;
    g_mutex_unlock (&s->lock);
  }
  /* As the sink gets it: the pads' offsets are applied after this hook,
   * the pushing pad's on the way out, the sink pad's on the way in. The
   * pushing pad's lock may be held here (GStreamer 1.26.0-1.26.3), so its
   * offset is read as it is. */
  peer = GST_PAD_PEER (pad);
  if (s->segment.format == GST_FORMAT_TIME)
    gst_segment_offset_running_time (&s->segment, GST_FORMAT_TIME,
        pad->offset + (peer ? gst_pad_get_offset (peer) : 0));
  s->has_segment = TRUE;
}

/* The due offset the sink uses now. */
static GstClockTimeDiff
due_of (GstBaseSink * sink)
{
  return (GstClockTimeDiff) gst_base_sink_get_latency (sink) +
      gst_base_sink_get_ts_offset (sink) -
      (GstClockTimeDiff) gst_base_sink_get_render_delay (sink);
}

void
pm_sinks_set_sync_test (gboolean on)
{
  g_atomic_int_set (&sync_test, on);
}

gboolean
pm_sinks_sync_test (void)
{
  return g_atomic_int_get (&sync_test);
}

/* The flashes or beeps starting in a buffer of this running time, as
 * played: at their time with the sink's latency and offset; video drawn
 * late (it came after that): when it came. (A sink not syncing is paired
 * by the timestamps.) ARRIVAL: the buffer's arrival in running time
 * (NONE: no clock). */
static void
sync_events (PmSinkTiming * s, GstBuffer * buffer, GstClockTime running,
    GstClockTime arrival, gboolean sync)
{
  GstClockTime events[4];
  GstBaseSink *sink = GST_BASE_SINK (s->sink);
  GstClockTimeDiff shift = (GstClockTimeDiff)
      gst_base_sink_get_latency (sink) + gst_base_sink_get_ts_offset (sink);
  gboolean video = pm_sink_check_kind (s->check) == PM_SINK_CHECK_VIDEO;
  guint n = pm_sink_check_sync (s->check, buffer, running, events,
      G_N_ELEMENTS (events)), i;

  for (i = 0; i < n; i++) {
    PmSyncEvent e = { events[i], 0, 0 };
    GstClockTimeDiff intended = (GstClockTimeDiff) events[i] + shift;

    e.played = MAX (intended, 0);
    if (GST_CLOCK_TIME_IS_VALID (arrival)) {
      /* When this event's part of the buffer came. */
      GstClockTime came = arrival + (events[i] > running ?
          events[i] - running : 0);

      if (sync && video && (GstClockTimeDiff) came > intended) {
        e.late = came - e.played;
        e.played = came;
      }
    }
    g_mutex_lock (&s->lock);
    pm_sync_track_add (&s->track, &e);
    s->event_us = g_get_monotonic_time ();
    g_mutex_unlock (&s->lock);
  }
}

void
pm_sinks_push_buffer (GstPad * pad, PmPushTiming * t, GstBuffer * buffer)
{
  PmSinkTiming *s = timing_for (pad, t);
  GstElement *sink = s ? s->sink : NULL;
  GstClock *clock;
  GstClockTime ts, running, base, arrival = GST_CLOCK_TIME_NONE;
  GstClockTimeDiff arrived = 0, due;
  gboolean sync;

  /* Its picture or sound, also when it does not sync. */
  if (s != NULL)
    pm_sink_check_buffer (s->check, buffer, g_get_monotonic_time ());
  if (s == NULL || !s->has_segment || s->segment.format != GST_FORMAT_TIME)
    return;
  ts = GST_BUFFER_PTS_IS_VALID (buffer) ? GST_BUFFER_PTS (buffer) :
      GST_BUFFER_DTS (buffer);
  running = GST_CLOCK_TIME_IS_VALID (ts) ?
      gst_segment_to_running_time (&s->segment, GST_FORMAT_TIME, ts) :
      GST_CLOCK_TIME_NONE;
  if (!GST_CLOCK_TIME_IS_VALID (running))
    return;
  sync = gst_base_sink_get_sync (GST_BASE_SINK (sink));
  /* Only while the clock runs for it. */
  GST_OBJECT_LOCK (sink);
  clock = GST_STATE (sink) == GST_STATE_PLAYING && GST_ELEMENT_CLOCK (sink) ?
      gst_object_ref (GST_ELEMENT_CLOCK (sink)) : NULL;
  base = GST_ELEMENT_CAST (sink)->base_time;
  GST_OBJECT_UNLOCK (sink);
  if (clock != NULL) {
    GstClockTime now = gst_clock_get_time (clock);

    arrived = GST_CLOCK_DIFF (base + running, now);
    arrival = now > base ? now - base : 0;
    gst_object_unref (clock);
  }
  if (g_atomic_int_get (&sync_test))
    sync_events (s, buffer, running, arrival, sync);
  if (!sync || clock == NULL || running == s->last_running)
    return;
  s->last_running = running;
  due = due_of (GST_BASE_SINK (sink));

  /* Kept as the margin itself: positive, that long before its time. */
  g_mutex_lock (&s->lock);
  s->now.worst = s->now.n == 0 ? due - arrived : MIN (s->now.worst,
      due - arrived);
  s->now.sum += due - arrived;
  s->now.n++;
  if (arrived > due)
    s->now.late++;
  g_mutex_unlock (&s->lock);
}

static gboolean
sink_filter (GstElement * element, gboolean top_level)
{
  return GST_IS_BASE_SINK (element);
}

static gint
compare_refs (gconstpointer a, gconstpointer b)
{
  const PmElementRef *ra = *(PmElementRef * const *) a;
  const PmElementRef *rb = *(PmElementRef * const *) b;

  return (ra->id > rb->id) - (ra->id < rb->id);
}

gboolean
pm_sinks_margin (GstElement * element, PmMargin * m)
{
  GstBaseSink *sink = GST_BASE_SINK (element);
  PmPushTiming *into = pm_push_timing_peek (GST_BASE_SINK_PAD (sink));
  PmSinkTiming *s = into ? g_atomic_pointer_get (&into->sink) : NULL;
  gboolean sync = gst_base_sink_get_sync (sink);
  gint64 now = g_get_monotonic_time (), sum = 0, worst = 0;
  guint n = 0, late = 0, i;

  if (s == NULL)
    return FALSE;
  g_mutex_lock (&s->lock);
  /* Not read for a while: what was counted is too old to show. */
  if (now - s->slot_start > 4 * SLOT_US) {
    memset (s->slots, 0, sizeof (s->slots));
    memset (&s->now, 0, sizeof (s->now));
    s->slot_start = now;
  } else if (now - s->slot_start >= SLOT_US) {
    s->slot = (s->slot + 1) % G_N_ELEMENTS (s->slots);
    s->slots[s->slot].sum = s->now.sum;
    s->slots[s->slot].worst = s->now.worst;
    s->slots[s->slot].n = s->now.n;
    s->slots[s->slot].late = s->now.late;
    memset (&s->now, 0, sizeof (s->now));
    s->slot_start = now;
  }
  for (i = 0; i < G_N_ELEMENTS (s->slots); i++) {
    if (s->slots[i].n == 0)
      continue;
    worst = n == 0 ? s->slots[i].worst : MIN (worst, s->slots[i].worst);
    sum += s->slots[i].sum;
    n += s->slots[i].n;
    late += s->slots[i].late;
  }
  if (!sync)
    memset (s->slots, 0, sizeof (s->slots));
  g_mutex_unlock (&s->lock);
  if (!sync || n == 0)
    return FALSE;
  m->avg = sum / (gint64) n;
  m->min = worst;
  m->buffers = n;
  m->late = late;
  return TRUE;
}

static void
append_sink (GString * json, PmElementRef * ref)
{
  GstBaseSink *sink = GST_BASE_SINK (ref->element);
  gboolean sync = gst_base_sink_get_sync (sink);
  GstClockTimeDiff ts_offset = gst_base_sink_get_ts_offset (sink);
  GstClockTime render_delay = gst_base_sink_get_render_delay (sink);
  gint64 max_lateness = gst_base_sink_get_max_lateness (sink);
  GstStructure *stats = gst_base_sink_get_stats (sink);
  guint64 rendered = 0, dropped = 0;
  PmMargin m;

  if (stats) {
    gst_structure_get_uint64 (stats, "rendered", &rendered);
    gst_structure_get_uint64 (stats, "dropped", &dropped);
    gst_structure_free (stats);
  }
  g_string_append_printf (json, "{\"element\":%" G_GUINT64_FORMAT ",",
      ref->id);
  pm_json_append_member_string (json, "path", ref->path);
  /* Pulling its data, it is not timed here. */
  g_string_append_printf (json, "\"pulls\":%s,", GST_PAD_MODE
      (GST_BASE_SINK_PAD (sink)) == GST_PAD_MODE_PULL ? "true" : "false");
  g_string_append_printf (json, "\"sync\":%s,\"ts_offset\":%"
      G_GINT64_FORMAT ",\"render_delay\":%" G_GUINT64_FORMAT
      ",\"max_lateness\":%" G_GINT64_FORMAT ",", sync ? "true" : "false",
      ts_offset, render_delay, max_lateness);
  if (pm_sinks_margin (ref->element, &m))
    g_string_append_printf (json, "\"margin\":{\"avg\":%" G_GINT64_FORMAT
        ",\"min\":%" G_GINT64_FORMAT ",\"buffers\":%u,\"late\":%u},",
        m.avg, m.min, m.buffers, m.late);
  else
    g_string_append (json, "\"margin\":null,");
  g_string_append_printf (json, "\"rendered\":%" G_GUINT64_FORMAT
      ",\"dropped\":%" G_GUINT64_FORMAT "},", rendered, dropped);
}

void
pm_sinks_append_json (GString * json, PmModel * model)
{
  GPtrArray *found = pm_model_find_elements (model, sink_filter);
  guint i;

  g_ptr_array_sort (found, compare_refs);
  g_string_append (json, "\"sinks\":[");
  for (i = 0; i < found->len; i++)
    append_sink (json, g_ptr_array_index (found, i));
  pm_json_close (json, ']');
  g_string_append_c (json, ',');
  g_ptr_array_unref (found);
}

typedef struct
{
  PmElementRef *ref;
  GstObject *top;
  gboolean video, sync;
  PmSyncTrack track;
} SyncSink;

/* The sinks looking for the signal, with their events (none when the
 * last is older than SYNC_GONE_US: the signal gone). */
static GArray *
sync_sinks (GPtrArray * found, gint64 now_us)
{
  GArray *sinks = g_array_new (FALSE, TRUE, sizeof (SyncSink));
  guint i;

  for (i = 0; i < found->len; i++) {
    PmElementRef *ref = g_ptr_array_index (found, i);
    PmPushTiming *into = pm_push_timing_peek (GST_BASE_SINK_PAD
        (ref->element));
    PmSinkTiming *s = into ? g_atomic_pointer_get (&into->sink) : NULL;
    PmSinkCheckKind kind = s ? pm_sink_check_kind (s->check) :
        PM_SINK_CHECK_NONE;
    SyncSink one;
    GstObject *o;

    if (kind == PM_SINK_CHECK_NONE)
      continue;
    memset (&one, 0, sizeof (one));
    one.ref = ref;
    one.video = kind == PM_SINK_CHECK_VIDEO;
    one.sync = gst_base_sink_get_sync (GST_BASE_SINK (ref->element));
    for (o = GST_OBJECT (ref->element); GST_OBJECT_PARENT (o) != NULL;
        o = GST_OBJECT_PARENT (o));
    one.top = o;
    g_mutex_lock (&s->lock);
    if (now_us - s->event_us < SYNC_GONE_US)
      one.track = s->track;
    g_mutex_unlock (&s->lock);
    g_array_append_val (sinks, one);
  }
  return sinks;
}

void
pm_sinks_sync_pairs (PmModel * model, gint64 now_us, PmSinksSyncFunc func,
    gpointer data)
{
  GPtrArray *found;
  GArray *sinks;
  guint v, a;

  if (!g_atomic_int_get (&sync_test))
    return;
  found = pm_model_find_elements (model, sink_filter);
  g_ptr_array_sort (found, compare_refs);
  sinks = sync_sinks (found, now_us);
  /* Each video sink with each audio sink of the same pipeline. */
  for (v = 0; v < sinks->len; v++)
    for (a = 0; a < sinks->len; a++) {
      SyncSink *sv = &g_array_index (sinks, SyncSink, v);
      SyncSink *sa = &g_array_index (sinks, SyncSink, a);
      gboolean stamped = !sv->sync || !sa->sync;
      PmSyncTrack tv, ta;
      PmSyncResult r;
      guint i;

      if (!sv->video || sa->video || sv->top != sa->top)
        continue;
      tv = sv->track;
      ta = sa->track;
      /* Not played by the clock: by the timestamps alone. */
      for (i = 0; stamped && i < tv.n; i++) {
        tv.events[i].played = tv.events[i].stamped;
        tv.events[i].late = 0;
      }
      for (i = 0; stamped && i < ta.n; i++)
        ta.events[i].played = ta.events[i].stamped;
      pm_sync_pair (&tv, &ta, &r);
      func (sv->ref, sa->ref, &r, stamped, data);
    }
  g_array_unref (sinks);
  g_ptr_array_unref (found);
}

static void
append_pair (PmElementRef * video, PmElementRef * audio,
    const PmSyncResult * r, gboolean stamped, gpointer data)
{
  GString *json = data;
  static const gchar *status[] = { "no-signal", "unpaired", "measured" };

  g_string_append_c (json, '{');
  pm_json_append_member_string (json, "video", video->path);
  pm_json_append_member_string (json, "audio", audio->path);
  g_string_append_printf (json, "\"status\":\"%s\",\"basis\":\"%s\",",
      status[r->status], stamped ? "timestamps" : "played");
  if (r->status == PM_SYNC_MEASURED)
    g_string_append_printf (json, "\"offset\":%" G_GINT64_FORMAT
        ",\"stamped\":%" G_GINT64_FORMAT ",\"video_late\":%" G_GINT64_FORMAT
        ",\"mean\":%" G_GINT64_FORMAT ",\"spread\":%" G_GINT64_FORMAT
        ",\"pairs\":%u,", r->offset, r->stamped, r->video_late, r->mean,
        r->spread, r->pairs);
  pm_json_close (json, '}');
  g_string_append_c (json, ',');
}

void
pm_sinks_append_sync_json (GString * json, PmModel * model)
{
  if (!g_atomic_int_get (&sync_test))
    return;
  g_string_append (json, "\"sync\":[");
  pm_sinks_sync_pairs (model, g_get_monotonic_time (), append_pair, json);
  pm_json_close (json, ']');
  g_string_append_c (json, ',');
}
