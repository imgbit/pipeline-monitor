/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmframes.h"

#include <string.h>

/* A GPU frame is read at most this often. */
#define GPU_EVERY (200 * GST_MSECOND)

/* A GL texture an external image is bound to (Android, some embedded
 * decoders) cannot be read back. */
static gboolean
gl_usable (const GstCaps * caps, gchar ** reason)
{
  const gchar *target = gst_structure_get_string (gst_caps_get_structure
      (caps, 0), "texture-target");

  if (g_strcmp0 (target, "external-oes") == 0) {
    *reason = g_strdup ("frames in an external GL texture (external-oes), "
        "which cannot be read");
    return FALSE;
  }
  return TRUE;
}

/* A DMABuf in a tiled or compressed layout (a DRM modifier other than
 * linear) maps as that layout: not readable as a picture. */
static gboolean
dmabuf_usable (const GstCaps * caps, gchar ** reason)
{
  const gchar *drm = gst_structure_get_string (gst_caps_get_structure
      (caps, 0), "drm-format");
  const gchar *colon = drm ? strchr (drm, ':') : NULL;

  if (colon != NULL && g_ascii_strtoull (colon + 1, NULL, 16) != 0) {
    *reason = g_strdup_printf ("frames in DMABuf with a tiled layout (%s), "
        "which cannot be read", drm);
    return FALSE;
  }
  return TRUE;
}

static const PmFrameReader readers[] = {
  {"system", NULL, 0, NULL},
  {"gl", "memory:GLMemory", GPU_EVERY, gl_usable},
  {"d3d11", "memory:D3D11Memory", GPU_EVERY, NULL},
  {"d3d12", "memory:D3D12Memory", GPU_EVERY, NULL},
  {"dmabuf", "memory:DMABuf", GPU_EVERY, dmabuf_usable},
};

/* Which readers read (frame-readers=); set once, at the start. */
static gboolean off[G_N_ELEMENTS (readers)];

gchar *
pm_frame_readers_set (const gchar * spec)
{
  gchar **names = g_strsplit (spec ? spec : "", "+", -1);
  GString *unknown = g_string_new (NULL);
  guint i, j;

  for (j = 0; j < G_N_ELEMENTS (readers); j++)
    off[j] = TRUE;
  for (i = 0; names[i] != NULL; i++) {
    const gchar *name = g_strstrip (names[i]);
    gboolean known = FALSE;

    for (j = 0; j < G_N_ELEMENTS (readers); j++)
      if (strcmp (readers[j].name, name) == 0) {
        off[j] = FALSE;
        known = TRUE;
      }
    if (!known && *name != '\0')
      g_string_append_printf (unknown, "%s%s", unknown->len ? ", " : "",
          name);
  }
  g_strfreev (names);
  return g_string_free (unknown, unknown->len == 0);
}

const PmFrameReader *
pm_frame_reader_for (const GstCaps * caps, gchar ** reason)
{
  GstCapsFeatures *features;
  guint i;

  *reason = NULL;
  if (caps == NULL || gst_caps_get_size (caps) == 0 ||
      !gst_structure_has_name (gst_caps_get_structure (caps, 0),
          "video/x-raw"))
    return NULL;
  features = gst_caps_get_features (caps, 0);
  for (i = 0; i < G_N_ELEMENTS (readers); i++) {
    const PmFrameReader *r = &readers[i];
    gboolean mine = r->feature == NULL ? features == NULL ||
        gst_caps_features_is_any (features) ||
        gst_caps_features_contains (features,
        GST_CAPS_FEATURE_MEMORY_SYSTEM_MEMORY) : features != NULL &&
        gst_caps_features_contains (features, r->feature);

    if (!mine)
      continue;
    if (off[i]) {
      *reason = g_strdup_printf ("frames in %s, not read "
          "(frame-readers= leaves out %s)", r->feature ? r->feature :
          "system memory", r->name);
      return NULL;
    }
    if (r->usable != NULL && !r->usable (caps, reason))
      return NULL;
    return r;
  }
  {
    gchar *text = gst_caps_features_to_string (features);

    *reason = g_strdup_printf ("frames in %s, which is not read", text);
    g_free (text);
  }
  return NULL;
}

gboolean
pm_frame_info (const GstCaps * caps, GstVideoInfo * info)
{
#if GST_CHECK_VERSION(1, 24, 0)
  if (gst_video_is_dma_drm_caps (caps)) {
    GstVideoInfoDmaDrm drm;

    return gst_video_info_dma_drm_from_caps (&drm, caps) &&
        gst_video_info_dma_drm_to_video_info (&drm, info);
  }
#endif
  return gst_video_info_from_caps (info, caps);
}

/* One component of the pixel at x, y, scaled to 0..255. */
static guint
component (const GstVideoFrame * frame, guint c, gint x, gint y)
{
  const GstVideoFormatInfo *f = frame->info.finfo;
  const guint8 *p = (const guint8 *) GST_VIDEO_FRAME_COMP_DATA (frame, c) +
      GST_VIDEO_SUB_SCALE (GST_VIDEO_FORMAT_INFO_H_SUB (f, c), y) *
      GST_VIDEO_FRAME_COMP_STRIDE (frame, c) +
      GST_VIDEO_SUB_SCALE (GST_VIDEO_FORMAT_INFO_W_SUB (f, c), x) *
      GST_VIDEO_FRAME_COMP_PSTRIDE (frame, c);
  guint depth = GST_VIDEO_FORMAT_INFO_DEPTH (f, c);
  guint v;

  if (depth == 8 && f->shift[c] == 0)
    return *p;
  v = GST_VIDEO_FORMAT_INFO_IS_LE (f) ? GST_READ_UINT16_LE (p) :
      GST_READ_UINT16_BE (p);
  v = (v >> f->shift[c]) & ((1u << depth) - 1);
  return depth > 8 ? v >> (depth - 8) : v;
}

guint
pm_frame_luma (const GstVideoFrame * frame, gint x, gint y)
{
  return GST_VIDEO_FORMAT_INFO_IS_RGB (frame->info.finfo) ?
      (77 * component (frame, 0, x, y) + 150 * component (frame, 1, x, y) +
      29 * component (frame, 2, x, y)) >> 8 : component (frame, 0, x, y);
}
