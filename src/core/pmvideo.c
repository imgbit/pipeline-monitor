/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmvideo.h"
#include "pmjson.h"

#include <string.h>

struct _PmVideoThumb
{
  GstVideoInfo in, out;
  GstVideoConverter *converter;
  /* The previous picture, to tell whether it changed. */
  guint8 *previous;
  GstClockTime unchanged_since;
};

PmVideoThumb *
pm_video_thumb_new (GstCaps * caps, gchar ** reason)
{
  GstStructure *s;
  GstCapsFeatures *features;
  const gchar *name;
  PmVideoThumb *thumb;
  gint width, height;
  gdouble shape;

  *reason = NULL;
  if (caps == NULL || gst_caps_get_size (caps) == 0)
    return NULL;
  s = gst_caps_get_structure (caps, 0);
  name = gst_structure_get_name (s);
  if (!g_str_has_prefix (name, "video/") && !g_str_has_prefix (name,
          "image/"))
    return NULL;
  /* Compressed: nothing to say, its caps tell. */
  if (strcmp (name, "video/x-raw") != 0)
    return NULL;
  features = gst_caps_get_features (caps, 0);
  if (features != NULL && !gst_caps_features_is_any (features) &&
      !gst_caps_features_contains (features,
          GST_CAPS_FEATURE_MEMORY_SYSTEM_MEMORY)) {
    gchar *text = gst_caps_features_to_string (features);

    *reason = g_strdup_printf ("frames in GPU or device memory (%s): no "
        "picture", text);
    g_free (text);
    return NULL;
  }

  thumb = g_new0 (PmVideoThumb, 1);
  if (!gst_video_info_from_caps (&thumb->in, caps) ||
      GST_VIDEO_INFO_WIDTH (&thumb->in) <= 0 ||
      GST_VIDEO_INFO_HEIGHT (&thumb->in) <= 0) {
    g_free (thumb);
    *reason = g_strdup ("video caps not complete yet");
    return NULL;
  }

  /* The shape shown, with the pixel aspect ratio; the longest side
   * PM_VIDEO_SIZE. */
  shape = (gdouble) GST_VIDEO_INFO_WIDTH (&thumb->in) *
      MAX (GST_VIDEO_INFO_PAR_N (&thumb->in), 1) /
      (GST_VIDEO_INFO_HEIGHT (&thumb->in) *
      MAX (GST_VIDEO_INFO_PAR_D (&thumb->in), 1));
  if (shape >= 1) {
    width = PM_VIDEO_SIZE;
    height = MAX (1, (gint) (PM_VIDEO_SIZE / shape + 0.5));
  } else {
    height = PM_VIDEO_SIZE;
    width = MAX (1, (gint) (PM_VIDEO_SIZE * shape + 0.5));
  }
  gst_video_info_set_interlaced_format (&thumb->out, GST_VIDEO_FORMAT_RGB,
      GST_VIDEO_INFO_INTERLACE_MODE (&thumb->in), width, height);
  /* The converter wants these alike. */
  GST_VIDEO_INFO_FPS_N (&thumb->out) = GST_VIDEO_INFO_FPS_N (&thumb->in);
  GST_VIDEO_INFO_FPS_D (&thumb->out) = GST_VIDEO_INFO_FPS_D (&thumb->in);
  thumb->converter = gst_video_converter_new (&thumb->in, &thumb->out,
      gst_structure_new ("config",
          GST_VIDEO_CONVERTER_OPT_RESAMPLER_METHOD,
          GST_TYPE_VIDEO_RESAMPLER_METHOD, GST_VIDEO_RESAMPLER_METHOD_NEAREST,
          GST_VIDEO_CONVERTER_OPT_CHROMA_RESAMPLER_METHOD,
          GST_TYPE_VIDEO_RESAMPLER_METHOD, GST_VIDEO_RESAMPLER_METHOD_NEAREST,
          GST_VIDEO_CONVERTER_OPT_DITHER_METHOD, GST_TYPE_VIDEO_DITHER_METHOD,
          GST_VIDEO_DITHER_NONE,
          GST_VIDEO_CONVERTER_OPT_THREADS, G_TYPE_UINT, 1, NULL));
  if (thumb->converter == NULL) {
    *reason = g_strdup_printf ("format %s: no picture",
        gst_video_format_to_string (GST_VIDEO_INFO_FORMAT (&thumb->in)));
    g_free (thumb);
    return NULL;
  }
  thumb->unchanged_since = GST_CLOCK_TIME_NONE;
  return thumb;
}

void
pm_video_thumb_free (PmVideoThumb * thumb)
{
  if (thumb == NULL)
    return;
  gst_video_converter_free (thumb->converter);
  g_free (thumb->previous);
  g_free (thumb);
}

const GstVideoInfo *
pm_video_thumb_info (PmVideoThumb * thumb)
{
  return &thumb->in;
}

void
pm_picture_free (PmPicture * picture)
{
  if (picture == NULL)
    return;
  g_free (picture->rgb);
  g_free (picture);
}

PmPicture *
pm_video_thumb_take (PmVideoThumb * thumb, GstBuffer * buffer,
    GstClockTime now)
{
  GstVideoFrame in, out;
  GstBuffer *small;
  PmPicture *p;
  gsize size = GST_VIDEO_INFO_SIZE (&thumb->out);
  gint x, y, stride;
  gdouble sum = 0, max = 0;

  if (!gst_video_frame_map (&in, &thumb->in, buffer, GST_MAP_READ))
    return NULL;
  small = gst_buffer_new_allocate (NULL, size, NULL);
  if (!gst_video_frame_map (&out, &thumb->out, small, GST_MAP_WRITE)) {
    gst_video_frame_unmap (&in);
    gst_buffer_unref (small);
    return NULL;
  }
  gst_video_converter_frame (thumb->converter, &in, &out);
  gst_video_frame_unmap (&in);

  p = g_new0 (PmPicture, 1);
  p->width = GST_VIDEO_INFO_WIDTH (&thumb->out);
  p->height = GST_VIDEO_INFO_HEIGHT (&thumb->out);
  p->pts = GST_BUFFER_PTS (buffer);
  p->rgb = g_malloc ((gsize) p->width * p->height * 3);
  stride = GST_VIDEO_FRAME_PLANE_STRIDE (&out, 0);
  for (y = 0; y < p->height; y++) {
    const guint8 *row = (const guint8 *) GST_VIDEO_FRAME_PLANE_DATA (&out,
        0) + (gsize) y * stride;

    memcpy (p->rgb + (gsize) y * p->width * 3, row, (gsize) p->width * 3);
    for (x = 0; x < p->width; x++) {
      /* Rec. 709 luma of the shown colours. */
      gdouble luma = (0.2126 * row[x * 3] + 0.7152 * row[x * 3 + 1] +
          0.0722 * row[x * 3 + 2]) / 255.0;

      sum += luma;
      if (luma > max)
        max = luma;
    }
  }
  gst_video_frame_unmap (&out);
  gst_buffer_unref (small);

  p->brightness_avg = sum / (p->width * p->height);
  p->brightness_max = max;
  p->black = max < PM_VIDEO_BLACK;

  size = (gsize) p->width * p->height * 3;
  if (thumb->previous == NULL || memcmp (thumb->previous, p->rgb, size) != 0)
    thumb->unchanged_since = now;
  g_free (thumb->previous);
  thumb->previous = g_memdup2 (p->rgb, size);
  p->unchanged_since = thumb->unchanged_since;
  return p;
}

/* As a media kind of the pad monitor: "video" messages. The streaming
 * thread makes at most one picture per PM_VIDEO_EVERY, of the newest
 * buffer; it waits in pending for the server's tick. */

typedef struct
{
  PmVideoThumb *thumb;
  GstClockTime picture_at;
  PmPicture *pending;
} PmVideoState;

static gpointer
video_setup (GstCaps * caps, gchar ** reason)
{
  PmVideoThumb *thumb = pm_video_thumb_new (caps, reason);
  PmVideoState *v;

  if (thumb == NULL)
    return NULL;
  v = g_new0 (PmVideoState, 1);
  v->thumb = thumb;
  v->picture_at = GST_CLOCK_TIME_NONE;
  return v;
}

static void
video_free (gpointer state)
{
  PmVideoState *v = state;

  if (v == NULL)
    return;
  pm_video_thumb_free (v->thumb);
  pm_picture_free (v->pending);
  g_free (v);
}

static gpointer
video_measure (gpointer state, GstBuffer * buffer, GstBufferList * list,
    GstClockTime arrival)
{
  PmVideoState *v = state;

  if (GST_CLOCK_TIME_IS_VALID (v->picture_at) &&
      arrival - v->picture_at < PM_VIDEO_EVERY)
    return NULL;
  if (list) {
    guint n = gst_buffer_list_length (list);

    buffer = n > 0 ? gst_buffer_list_get (list, n - 1) : NULL;
  }
  if (buffer == NULL)
    return NULL;
  v->picture_at = arrival;
  return pm_video_thumb_take (v->thumb, buffer, arrival);
}

static gpointer
video_add (gpointer state, gpointer measured)
{
  PmVideoState *v = state;
  PmPicture *old = v->pending;

  v->pending = measured;
  return old;
}

static gpointer
video_take (gpointer state, GstClockTime now)
{
  PmVideoState *v = state;
  PmPicture *p = v->pending;

  v->pending = NULL;
  return p;
}

static void
picture_free (gpointer p)
{
  pm_picture_free (p);
}

static gchar *
video_describe (gpointer state)
{
  const GstVideoInfo *info = pm_video_thumb_info (((PmVideoState *)
          state)->thumb);
  GString *json = g_string_new (NULL);

  pm_json_append_member_string (json, "format",
      gst_video_format_to_string (GST_VIDEO_INFO_FORMAT (info)));
  pm_json_append_value (json, "width", GST_VIDEO_INFO_WIDTH (info));
  pm_json_append_value (json, "height", GST_VIDEO_INFO_HEIGHT (info));
  return g_string_free (json, FALSE);
}

static void
video_write (GString * json, gpointer taken, GstClockTime now)
{
  const PmPicture *p = taken;
  gchar *rgb;

  if (p == NULL) {
    g_string_append (json, "\"picture\":null,");
    return;
  }
  g_string_append (json, "\"picture\":{");
  pm_json_append_value (json, "width", p->width);
  pm_json_append_value (json, "height", p->height);
  pm_json_append_value (json, "pts", p->pts);
  g_string_append_printf (json, "\"brightness_avg\":%.3f,"
      "\"brightness_max\":%.3f,\"black\":%s,", p->brightness_avg,
      p->brightness_max, p->black ? "true" : "false");
  pm_json_append_value (json, "unchanged_for", now - p->unchanged_since);
  rgb = g_base64_encode (p->rgb, (gsize) p->width * p->height * 3);
  pm_json_append_member_string (json, "rgb", rgb);
  g_free (rgb);
  pm_json_close (json, '}');
  g_string_append_c (json, ',');
}

/* One table, reached by a function: the tests load the plugin and also
 * build these files in, and a global would be defined twice. */
const PmMediaKind *
pm_video_kind (void)
{
  static const PmMediaKind kind = {
    .name = "video",
    .setup = video_setup,
    .free = video_free,
    .measure = video_measure,
    .add = video_add,
    .free_measured = picture_free,
    .take = video_take,
    .free_taken = picture_free,
    .describe = video_describe,
    .write = video_write,
    .keep_taken = TRUE,
  };

  return &kind;
}
