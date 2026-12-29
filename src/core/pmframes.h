/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_FRAMES_H__
#define __PM_FRAMES_H__

#include <gst/gst.h>
#include <gst/video/video.h>

G_BEGIN_DECLS

/* How a video frame kept in some memory is read by the CPU, for the checks
 * at sinks (frozen, black) and the pictures of pinned pads. One reader per
 * kind of memory; GStreamer maps them all (a GPU frame is copied down), so
 * a reader only says which memory it reads, how often and what it cannot
 * read. Adding one: an entry in the table in pmframes.c. */
typedef struct
{
  /* As in frame-readers=: "system", "gl", "d3d11", "d3d12", "dmabuf". */
  const gchar *name;
  /* The caps feature of its memory (NULL: system memory). */
  const gchar *feature;
  /* At most one frame per this (0: every frame); reading a GPU frame
   * waits for the GPU. */
  GstClockTime every;
  /* Whether frames with these caps can be read, else why not (to free).
   * NULL: always. */
  gboolean (*usable) (const GstCaps * caps, gchar ** reason);
} PmFrameReader;

/* The reader for raw video caps, or NULL with the reason (to free; NULL
 * when there is nothing to say, as for caps that are not raw video). */
const PmFrameReader *pm_frame_reader_for (const GstCaps * caps,
    gchar ** reason);

/* The layout of frames with these caps, as the reader maps them (DMABuf
 * since GStreamer 1.24 names its format in drm-format). */
gboolean pm_frame_info (const GstCaps * caps, GstVideoInfo * info);

/* The luma of the pixel at x, y of a mapped frame, 0..255 (RGB formats:
 * weighted; YUV and grey: their first component), whatever its depth. */
guint pm_frame_luma (const GstVideoFrame * frame, gint x, gint y);

/* frame-readers=system+gl+...: only these read (the default: all). Returns
 * the names it does not know (to free), or NULL. */
gchar *pm_frame_readers_set (const gchar * spec);

G_END_DECLS

#endif
