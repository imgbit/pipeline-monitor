/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmsinks.h"
#include "pmsinkcheck.h"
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
  /* "audio" or "video" from its caps (NULL: other). */
  const gchar *media;
  /* For A/V sync: how late buffers arrive against their due time (ns),
   * synced or not, averaged over a second; the last second's average. */
  gint64 av_sum, av_start, av_last, av_last_at;
  guint av_n;
} PmSinkTiming;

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
  if (caps && gst_caps_get_size (caps) > 0) {
    const gchar *name = gst_structure_get_name (gst_caps_get_structure (caps,
            0));

    g_atomic_pointer_set (&s->media, g_str_has_prefix (name, "audio/") ?
        "audio" : g_str_has_prefix (name, "video/") ? "video" : NULL);
  }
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

gboolean
pm_sinks_av (GstElement * element, gint64 now_us, PmSinkAv * av)
{
  GstBaseSink *sink = GST_BASE_SINK (element);
  PmPushTiming *into = pm_push_timing_peek (GST_BASE_SINK_PAD (sink));
  PmSinkTiming *s = into ? g_atomic_pointer_get (&into->sink) : NULL;
  gint64 late;

  if (s == NULL || g_atomic_pointer_get (&s->media) == NULL)
    return FALSE;
  g_mutex_lock (&s->lock);
  late = s->av_last;
  if (s->av_last_at == 0 || now_us - s->av_last_at > 2 * G_USEC_PER_SEC) {
    g_mutex_unlock (&s->lock);
    return FALSE;
  }
  g_mutex_unlock (&s->lock);
  av->media = g_atomic_pointer_get (&s->media);
  av->sync = gst_base_sink_get_sync (sink);
  av->ts_offset = gst_base_sink_get_ts_offset (sink);
  av->late = late;
  /* Synced: shown at its time, moved by ts-offset, or when it arrives if
   * later. Not synced: when it arrives. */
  av->shift = av->sync ? av->ts_offset + MAX (late, 0) : late +
      av->ts_offset;
  return TRUE;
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
  /* As the sink gets it: the pads' offsets are applied after this hook,
   * the pushing pad's on the way out, the sink pad's on the way in. */
  peer = GST_PAD_PEER (pad);
  if (s->segment.format == GST_FORMAT_TIME)
    gst_segment_offset_running_time (&s->segment, GST_FORMAT_TIME,
        gst_pad_get_offset (pad) + (peer ? gst_pad_get_offset (peer) : 0));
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
pm_sinks_push_buffer (GstPad * pad, PmPushTiming * t, GstBuffer * buffer)
{
  PmSinkTiming *s = timing_for (pad, t);
  GstElement *sink = s ? s->sink : NULL;
  GstClock *clock;
  GstClockTime ts, running, base;
  GstClockTimeDiff arrived, due;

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
  if (!GST_CLOCK_TIME_IS_VALID (running) || running == s->last_running)
    return;
  s->last_running = running;
  /* Only while the clock runs for it. */
  GST_OBJECT_LOCK (sink);
  clock = GST_STATE (sink) == GST_STATE_PLAYING && GST_ELEMENT_CLOCK (sink) ?
      gst_object_ref (GST_ELEMENT_CLOCK (sink)) : NULL;
  base = GST_ELEMENT_CAST (sink)->base_time;
  GST_OBJECT_UNLOCK (sink);
  if (clock == NULL)
    return;
  arrived = GST_CLOCK_DIFF (base + running, gst_clock_get_time (clock));
  gst_object_unref (clock);
  due = due_of (GST_BASE_SINK (sink));

  g_mutex_lock (&s->lock);
  {
    gint64 now = g_get_monotonic_time ();

    if (now - s->av_start >= G_USEC_PER_SEC) {
      if (s->av_n > 0 && now - s->av_start < 2 * G_USEC_PER_SEC) {
        s->av_last = s->av_sum / (gint64) s->av_n;
        s->av_last_at = now;
      }
      s->av_sum = 0;
      s->av_n = 0;
      s->av_start = now;
    }
    s->av_sum += arrived - due;
    s->av_n++;
  }
  if (!gst_base_sink_get_sync (GST_BASE_SINK (sink))) {
    g_mutex_unlock (&s->lock);
    return;
  }
  /* Kept as the margin itself: positive, that long before its time. */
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
