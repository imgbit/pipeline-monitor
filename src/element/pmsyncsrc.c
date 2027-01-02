/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmsyncsrc.h"
#include "pmsync.h"

#include <gst/base/gstpushsrc.h>
#include <gst/audio/audio.h>
#include <gst/video/video.h>
#include <math.h>
#include <string.h>

/* What both parts share: the frame rate the events are placed on, and
 * where to stop. */
typedef struct
{
  gint fps_n, fps_d;
  GstClockTime duration;
} PmSyncTiming;

/* Live, a buffer is made when it is complete, at the end of its time
 * (as a capture device gives it): waited for on the clock here, not by
 * the base class, which would move the timestamps by when the first buffer
 * after each start or pause comes (each part differently: audio and video
 * apart). Unlock cancels the wait (pause, flush). */
typedef struct
{
  GstClockID id;
  gboolean flushing;
} PmSyncWait;

static GstFlowReturn
wait_until (GstBaseSrc * src, PmSyncWait * w, GstClockTime running)
{
  GstClock *clock;
  GstClockID id;
  GstClockReturn ret;
  GstClockTime base;

  if (!gst_base_src_is_live (src) ||
      (clock = gst_element_get_clock (GST_ELEMENT (src))) == NULL)
    return GST_FLOW_OK;
  /* (It takes the object lock itself.) */
  base = gst_element_get_base_time (GST_ELEMENT (src));
  GST_OBJECT_LOCK (src);
  if (w->flushing) {
    GST_OBJECT_UNLOCK (src);
    gst_object_unref (clock);
    return GST_FLOW_FLUSHING;
  }
  id = w->id = gst_clock_new_single_shot_id (clock, base + running);
  GST_OBJECT_UNLOCK (src);
  gst_object_unref (clock);
  ret = gst_clock_id_wait (id, NULL);
  GST_OBJECT_LOCK (src);
  w->id = NULL;
  GST_OBJECT_UNLOCK (src);
  gst_clock_id_unref (id);
  return ret == GST_CLOCK_UNSCHEDULED ? GST_FLOW_FLUSHING : GST_FLOW_OK;
}

static void
wait_unlock (GstBaseSrc * src, PmSyncWait * w, gboolean unlock)
{
  GST_OBJECT_LOCK (src);
  w->flushing = unlock;
  if (unlock && w->id != NULL)
    gst_clock_id_unschedule (w->id);
  GST_OBJECT_UNLOCK (src);
}

/* Not live, it can be seeked like a file. */
static gboolean
part_is_seekable (GstBaseSrc * src)
{
  return !gst_base_src_is_live (src);
}

/* ---- The video part: I420, black with a white frame at each event. ---- */

#define PM_TYPE_SYNC_VIDEO_SRC (pm_sync_video_src_get_type ())
G_DECLARE_FINAL_TYPE (PmSyncVideoSrc, pm_sync_video_src, PM, SYNC_VIDEO_SRC,
    GstPushSrc)

struct _PmSyncVideoSrc
{
  GstPushSrc parent;
  PmSyncTiming timing;
  GstVideoInfo info;
  guint64 frame, event;
  GstClockTime seek_to;
  PmSyncWait wait;
};

G_DEFINE_TYPE (PmSyncVideoSrc, pm_sync_video_src, GST_TYPE_PUSH_SRC);

static gboolean
video_unlock (GstBaseSrc * src)
{
  wait_unlock (src, &PM_SYNC_VIDEO_SRC (src)->wait, TRUE);
  return TRUE;
}

static gboolean
video_unlock_stop (GstBaseSrc * src)
{
  wait_unlock (src, &PM_SYNC_VIDEO_SRC (src)->wait, FALSE);
  return TRUE;
}

static GstStaticPadTemplate video_template = GST_STATIC_PAD_TEMPLATE ("src",
    GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw, format=(string)I420, "
        "width=(int)[16, 8192], height=(int)[16, 8192], "
        "framerate=(fraction)[1/1, 240/1]"));

static GstCaps *
video_get_caps (GstBaseSrc * src, GstCaps * filter)
{
  PmSyncVideoSrc *self = PM_SYNC_VIDEO_SRC (src);
  GstCaps *caps = gst_pad_get_pad_template_caps (GST_BASE_SRC_PAD (src));

  /* The events are placed on this frame rate: only it. */
  caps = gst_caps_make_writable (caps);
  gst_caps_set_simple (caps, "framerate", GST_TYPE_FRACTION,
      self->timing.fps_n, self->timing.fps_d, NULL);
  if (filter != NULL) {
    GstCaps *both = gst_caps_intersect_full (filter, caps,
        GST_CAPS_INTERSECT_FIRST);

    gst_caps_unref (caps);
    caps = both;
  }
  return caps;
}

static GstCaps *
video_fixate (GstBaseSrc * src, GstCaps * caps)
{
  GstStructure *s;

  caps = gst_caps_make_writable (caps);
  s = gst_caps_get_structure (caps, 0);
  gst_structure_fixate_field_nearest_int (s, "width", 1280);
  gst_structure_fixate_field_nearest_int (s, "height", 720);
  return GST_BASE_SRC_CLASS (pm_sync_video_src_parent_class)->fixate (src,
      caps);
}

static gboolean
video_set_caps (GstBaseSrc * src, GstCaps * caps)
{
  return gst_video_info_from_caps (&PM_SYNC_VIDEO_SRC (src)->info, caps);
}

static gboolean
video_start (GstBaseSrc * src)
{
  PmSyncVideoSrc *self = PM_SYNC_VIDEO_SRC (src);

  self->frame = self->event = 0;
  self->seek_to = GST_CLOCK_TIME_NONE;
  return TRUE;
}

static gboolean
video_do_seek (GstBaseSrc * src, GstSegment * segment)
{
  PM_SYNC_VIDEO_SRC (src)->seek_to = segment->position;
  return TRUE;
}

/* Live: a buffer is ready only at the end of its time: that long late at
 * least (a frame, or 10 ms of sound). */
static gboolean
part_query (GstBaseSrc * src, GstQuery * query, GstClockTime one)
{
  if (GST_QUERY_TYPE (query) == GST_QUERY_LATENCY) {
    gboolean live = gst_base_src_is_live (src);

    gst_query_set_latency (query, live, live ? one : 0, live ? one : 0);
    return TRUE;
  }
  return GST_BASE_SRC_CLASS (g_type_class_peek_parent (G_OBJECT_GET_CLASS
              (src)))->query (src, query);
}

static gboolean
video_query (GstBaseSrc * src, GstQuery * query)
{
  PmSyncVideoSrc *self = PM_SYNC_VIDEO_SRC (src);

  return part_query (src, query, pm_sync_frame_time (1, self->timing.fps_n,
          self->timing.fps_d));
}

static GstFlowReturn
video_create (GstPushSrc * src, GstBuffer ** out)
{
  PmSyncVideoSrc *self = PM_SYNC_VIDEO_SRC (src);
  const PmSyncTiming *t = &self->timing;
  GstClockTime pts;
  GstVideoFrame frame;
  GstBuffer *buffer;
  gboolean flash;
  guint c;
  gint y;

  /* After a seek: on from the first frame at or after it. */
  if (GST_CLOCK_TIME_IS_VALID (self->seek_to)) {
    self->frame = gst_util_uint64_scale_ceil (self->seek_to, t->fps_n,
        (guint64) t->fps_d * GST_SECOND);
    self->event = 0;
    self->seek_to = GST_CLOCK_TIME_NONE;
  }
  pts = pm_sync_frame_time (self->frame, t->fps_n, t->fps_d);
  if (GST_CLOCK_TIME_IS_VALID (t->duration) && pts >= t->duration)
    return GST_FLOW_EOS;
  {
    GstFlowReturn ret = wait_until (GST_BASE_SRC (src), &self->wait,
        pm_sync_frame_time (self->frame + 1, t->fps_n, t->fps_d));

    if (ret != GST_FLOW_OK)
      return ret;
  }
  /* The latest event at or before this frame; white for its flash's
   * frames. */
  while (pm_sync_event_frame (self->event + 1, t->fps_n, t->fps_d) <=
      self->frame)
    self->event++;
  {
    guint64 first = pm_sync_event_frame (self->event, t->fps_n, t->fps_d);
    guint64 frames = MAX (1, gst_util_uint64_scale_round (PM_SYNC_FLASH,
            t->fps_n, (guint64) t->fps_d * GST_SECOND));

    flash = first <= self->frame && self->frame < first + frames;
  }

  buffer = gst_buffer_new_allocate (NULL, GST_VIDEO_INFO_SIZE (&self->info),
      NULL);
  if (!gst_video_frame_map (&frame, &self->info, buffer, GST_MAP_WRITE)) {
    gst_buffer_unref (buffer);
    return GST_FLOW_ERROR;
  }
  /* Studio range: black 16, white 235; no colour. */
  for (c = 0; c < 3; c++)
    for (y = 0; y < GST_VIDEO_FRAME_COMP_HEIGHT (&frame, c); y++)
      memset ((guint8 *) GST_VIDEO_FRAME_COMP_DATA (&frame, c) +
          (gsize) y * GST_VIDEO_FRAME_COMP_STRIDE (&frame, c),
          c > 0 ? 128 : flash ? 235 : 16,
          GST_VIDEO_FRAME_COMP_WIDTH (&frame, c));
  gst_video_frame_unmap (&frame);

  GST_BUFFER_PTS (buffer) = pts;
  GST_BUFFER_DURATION (buffer) =
      pm_sync_frame_time (self->frame + 1, t->fps_n, t->fps_d) - pts;
  GST_BUFFER_OFFSET (buffer) = self->frame;
  self->frame++;
  *out = buffer;
  return GST_FLOW_OK;
}

static void
pm_sync_video_src_class_init (PmSyncVideoSrcClass * klass)
{
  GstElementClass *element = GST_ELEMENT_CLASS (klass);
  GstBaseSrcClass *base = GST_BASE_SRC_CLASS (klass);

  gst_element_class_add_static_pad_template (element, &video_template);
  gst_element_class_set_static_metadata (element, "A/V sync test video",
      "Source/Video", "The video of pmsyncsrc", "Łukasz Huńczak");
  base->get_caps = video_get_caps;
  base->fixate = video_fixate;
  base->set_caps = video_set_caps;
  base->start = video_start;
  base->unlock = video_unlock;
  base->unlock_stop = video_unlock_stop;
  base->query = video_query;
  base->is_seekable = part_is_seekable;
  base->do_seek = video_do_seek;
  GST_PUSH_SRC_CLASS (klass)->create = video_create;
}

static void
pm_sync_video_src_init (PmSyncVideoSrc * self)
{
  gst_base_src_set_format (GST_BASE_SRC (self), GST_FORMAT_TIME);
}

/* ---- The audio part: S16, silence with a beep at each event. ---- */

#define PM_TYPE_SYNC_AUDIO_SRC (pm_sync_audio_src_get_type ())
G_DECLARE_FINAL_TYPE (PmSyncAudioSrc, pm_sync_audio_src, PM, SYNC_AUDIO_SRC,
    GstPushSrc)

struct _PmSyncAudioSrc
{
  GstPushSrc parent;
  PmSyncTiming timing;
  GstAudioInfo info;
  guint64 sample, event;
  GstClockTime seek_to;
  PmSyncWait wait;
};

G_DEFINE_TYPE (PmSyncAudioSrc, pm_sync_audio_src, GST_TYPE_PUSH_SRC);

static gboolean
audio_unlock (GstBaseSrc * src)
{
  wait_unlock (src, &PM_SYNC_AUDIO_SRC (src)->wait, TRUE);
  return TRUE;
}

static gboolean
audio_unlock_stop (GstBaseSrc * src)
{
  wait_unlock (src, &PM_SYNC_AUDIO_SRC (src)->wait, FALSE);
  return TRUE;
}

static GstStaticPadTemplate audio_template = GST_STATIC_PAD_TEMPLATE ("src",
    GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("audio/x-raw, format=(string)" GST_AUDIO_NE (S16) ", "
        "layout=(string)interleaved, rate=(int)[8000, 192000], "
        "channels=(int)[1, 64]"));

static GstCaps *
audio_fixate (GstBaseSrc * src, GstCaps * caps)
{
  GstStructure *s;

  caps = gst_caps_make_writable (caps);
  s = gst_caps_get_structure (caps, 0);
  gst_structure_fixate_field_nearest_int (s, "rate", 48000);
  gst_structure_fixate_field_nearest_int (s, "channels", 2);
  /* More than two: GStreamer's usual layout for that many (6: 5.1), else
   * no positions. */
  if (!gst_structure_has_field (s, "channel-mask")) {
    gint channels;

    if (gst_structure_get_int (s, "channels", &channels) && channels > 2)
      gst_structure_set (s, "channel-mask", GST_TYPE_BITMASK,
          gst_audio_channel_get_fallback_mask (channels), NULL);
  }
  return GST_BASE_SRC_CLASS (pm_sync_audio_src_parent_class)->fixate (src,
      caps);
}

static gboolean
audio_set_caps (GstBaseSrc * src, GstCaps * caps)
{
  return gst_audio_info_from_caps (&PM_SYNC_AUDIO_SRC (src)->info, caps);
}

static gboolean
audio_start (GstBaseSrc * src)
{
  PmSyncAudioSrc *self = PM_SYNC_AUDIO_SRC (src);

  self->sample = self->event = 0;
  self->seek_to = GST_CLOCK_TIME_NONE;
  return TRUE;
}

static gboolean
audio_do_seek (GstBaseSrc * src, GstSegment * segment)
{
  PM_SYNC_AUDIO_SRC (src)->seek_to = segment->position;
  return TRUE;
}

/* The sample event N's beep starts at: its flash frame's time. */
static guint64
beep_start (PmSyncAudioSrc * self, guint64 n)
{
  const PmSyncTiming *t = &self->timing;

  return gst_util_uint64_scale_round (pm_sync_frame_time (pm_sync_event_frame
          (n, t->fps_n, t->fps_d), t->fps_n, t->fps_d),
      GST_AUDIO_INFO_RATE (&self->info), GST_SECOND);
}

static gboolean
audio_query (GstBaseSrc * src, GstQuery * query)
{
  return part_query (src, query, 10 * GST_MSECOND);
}

static GstFlowReturn
audio_create (GstPushSrc * src, GstBuffer ** out)
{
  PmSyncAudioSrc *self = PM_SYNC_AUDIO_SRC (src);
  guint rate = GST_AUDIO_INFO_RATE (&self->info);
  guint channels = GST_AUDIO_INFO_CHANNELS (&self->info);
  guint64 first, count = MAX (rate / 100, 1);
  guint64 beep = gst_util_uint64_scale (PM_SYNC_BEEP, rate, GST_SECOND);
  GstClockTime pts;
  GstBuffer *buffer;
  GstMapInfo map;
  guint64 e, s;
  guint c;

  if (rate == 0)
    return GST_FLOW_NOT_NEGOTIATED;
  /* After a seek: on from the first sample at or after it. */
  if (GST_CLOCK_TIME_IS_VALID (self->seek_to)) {
    self->sample = gst_util_uint64_scale_ceil (self->seek_to, rate,
        GST_SECOND);
    self->event = 0;
    self->seek_to = GST_CLOCK_TIME_NONE;
  }
  first = self->sample;
  pts = gst_util_uint64_scale (first, GST_SECOND, rate);
  if (GST_CLOCK_TIME_IS_VALID (self->timing.duration) &&
      pts >= self->timing.duration)
    return GST_FLOW_EOS;
  {
    GstFlowReturn ret = wait_until (GST_BASE_SRC (src), &self->wait,
        gst_util_uint64_scale (first + count, GST_SECOND, rate));

    if (ret != GST_FLOW_OK)
      return ret;
  }
  buffer = gst_buffer_new_allocate (NULL, count * channels * sizeof (gint16),
      NULL);
  gst_buffer_map (buffer, &map, GST_MAP_WRITE);
  memset (map.data, 0, map.size);
  while (beep_start (self, self->event) + beep <= first)
    self->event++;
  for (e = self->event; beep_start (self, e) < first + count; e++) {
    guint64 start = beep_start (self, e);

    for (s = MAX (start, first); s < MIN (start + beep, first + count); s++) {
      gint16 v = (gint16) lrint (PM_SYNC_BEEP_LEVEL * 32767 *
          sin (2 * G_PI * PM_SYNC_BEEP_HZ * (gdouble) (s - start) / rate));

      for (c = 0; c < channels; c++)
        ((gint16 *) map.data)[(s - first) * channels + c] = v;
    }
  }
  gst_buffer_unmap (buffer, &map);

  GST_BUFFER_PTS (buffer) = pts;
  GST_BUFFER_DURATION (buffer) =
      gst_util_uint64_scale (first + count, GST_SECOND, rate) - pts;
  GST_BUFFER_OFFSET (buffer) = first;
  GST_BUFFER_OFFSET_END (buffer) = first + count;
  self->sample = first + count;
  *out = buffer;
  return GST_FLOW_OK;
}

static void
pm_sync_audio_src_class_init (PmSyncAudioSrcClass * klass)
{
  GstElementClass *element = GST_ELEMENT_CLASS (klass);
  GstBaseSrcClass *base = GST_BASE_SRC_CLASS (klass);

  gst_element_class_add_static_pad_template (element, &audio_template);
  gst_element_class_set_static_metadata (element, "A/V sync test audio",
      "Source/Audio", "The audio of pmsyncsrc", "Łukasz Huńczak");
  base->fixate = audio_fixate;
  base->set_caps = audio_set_caps;
  base->start = audio_start;
  base->unlock = audio_unlock;
  base->unlock_stop = audio_unlock_stop;
  base->query = audio_query;
  base->is_seekable = part_is_seekable;
  base->do_seek = audio_do_seek;
  GST_PUSH_SRC_CLASS (klass)->create = audio_create;
}

static void
pm_sync_audio_src_init (PmSyncAudioSrc * self)
{
  gst_base_src_set_format (GST_BASE_SRC (self), GST_FORMAT_TIME);
}

/* ---- pmsyncsrc: both parts, on pads "video" and "audio". ---- */

struct _PmSyncSrc
{
  GstBin parent;
  PmSyncVideoSrc *video;
  PmSyncAudioSrc *audio;
  PmSyncTiming timing;
  gboolean live;
};

G_DEFINE_TYPE (PmSyncSrc, pm_sync_src, GST_TYPE_BIN);

enum
{
  PROP_0,
  PROP_FRAMERATE,
  PROP_IS_LIVE,
  PROP_DURATION,
};

static GstStaticPadTemplate bin_video_template =
GST_STATIC_PAD_TEMPLATE ("video", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("video/x-raw"));
static GstStaticPadTemplate bin_audio_template =
GST_STATIC_PAD_TEMPLATE ("audio", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS ("audio/x-raw"));

/* The settings to both parts (they read them when they start). */
static void
share (PmSyncSrc * self)
{
  self->video->timing = self->audio->timing = self->timing;
  gst_base_src_set_live (GST_BASE_SRC (self->video), self->live);
  gst_base_src_set_live (GST_BASE_SRC (self->audio), self->live);
}

static void
pm_sync_src_set_property (GObject * object, guint id, const GValue * value,
    GParamSpec * pspec)
{
  PmSyncSrc *self = PM_SYNC_SRC (object);

  switch (id) {
    case PROP_FRAMERATE:
      self->timing.fps_n = gst_value_get_fraction_numerator (value);
      self->timing.fps_d = gst_value_get_fraction_denominator (value);
      break;
    case PROP_IS_LIVE:
      self->live = g_value_get_boolean (value);
      break;
    case PROP_DURATION:
      self->timing.duration = g_value_get_uint64 (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
      return;
  }
  share (self);
}

static void
pm_sync_src_get_property (GObject * object, guint id, GValue * value,
    GParamSpec * pspec)
{
  PmSyncSrc *self = PM_SYNC_SRC (object);

  switch (id) {
    case PROP_FRAMERATE:
      gst_value_set_fraction (value, self->timing.fps_n, self->timing.fps_d);
      break;
    case PROP_IS_LIVE:
      g_value_set_boolean (value, self->live);
      break;
    case PROP_DURATION:
      g_value_set_uint64 (value, self->timing.duration);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec);
  }
}

static void
pm_sync_src_class_init (PmSyncSrcClass * klass)
{
  GObjectClass *object = G_OBJECT_CLASS (klass);
  GstElementClass *element = GST_ELEMENT_CLASS (klass);

  object->set_property = pm_sync_src_set_property;
  object->get_property = pm_sync_src_get_property;
  g_object_class_install_property (object, PROP_FRAMERATE,
      gst_param_spec_fraction ("framerate", "Frame rate",
          "The video's frame rate; the events fall on its frames", 1, 1,
          240, 1, 30, 1, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
          GST_PARAM_MUTABLE_READY));
  g_object_class_install_property (object, PROP_IS_LIVE,
      g_param_spec_boolean ("is-live", "Live",
          "Play in real time, as a live source", FALSE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
          GST_PARAM_MUTABLE_READY));
  g_object_class_install_property (object, PROP_DURATION,
      g_param_spec_uint64 ("duration", "Duration",
          "End after this long (ns; none: never)", 0, G_MAXUINT64,
          GST_CLOCK_TIME_NONE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS |
          GST_PARAM_MUTABLE_READY));
  gst_element_class_add_static_pad_template (element, &bin_video_template);
  gst_element_class_add_static_pad_template (element, &bin_audio_template);
  gst_element_class_set_static_metadata (element, "A/V sync test signal",
      "Source/Audio/Video",
      "A white frame and a beep at the same moments, at irregular gaps, "
      "to measure audio/video sync", "Łukasz Huńczak");
}

/* The part, then a queue (a live source straight into its sinks leaves
 * them no time for their processing deadline), out on the bin's pad. */
static void
add_part (PmSyncSrc * self, GstElement * part, GstStaticPadTemplate * tmpl)
{
  GstElement *queue = gst_element_factory_make ("queue", NULL);
  GstPad *src = gst_element_get_static_pad (queue, "src");
  GstPadTemplate *t = gst_static_pad_template_get (tmpl);
  GstPad *ghost;

  /* In the bin first: a ghost pad's target is one of its children. */
  gst_bin_add_many (GST_BIN (self), part, queue, NULL);
  gst_element_link (part, queue);
  ghost = gst_ghost_pad_new_from_template (tmpl->name_template, src, t);
  gst_element_add_pad (GST_ELEMENT (self), ghost);
  gst_object_unref (t);
  gst_object_unref (src);
}

static void
pm_sync_src_init (PmSyncSrc * self)
{
  self->video = g_object_new (PM_TYPE_SYNC_VIDEO_SRC, "name", "video", NULL);
  self->audio = g_object_new (PM_TYPE_SYNC_AUDIO_SRC, "name", "audio", NULL);
  self->timing.fps_n = 30;
  self->timing.fps_d = 1;
  self->timing.duration = GST_CLOCK_TIME_NONE;
  share (self);
  add_part (self, GST_ELEMENT (self->video), &bin_video_template);
  add_part (self, GST_ELEMENT (self->audio), &bin_audio_template);
}
