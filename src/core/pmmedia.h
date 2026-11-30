/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_MEDIA_H__
#define __PM_MEDIA_H__

#include <gst/gst.h>

G_BEGIN_DECLS

/* One kind of media view of a watched pad (audio levels, pictures): what
 * it does with the pad's data; the pad monitor runs every kind the same
 * way and sends one message type per kind.
 *
 * Streaming thread: setup at each caps, measure per buffer (without the
 * pad's lock), add (under it). Server thread, under the pad's lock: take
 * and describe. Server thread, from its own copies: write. */
typedef struct
{
  /* The message type: "audio", "video". */
  const gchar *name;
  /* A state for these caps, or NULL with a reason (NULL: nothing to
   * say). */
  gpointer (*setup) (GstCaps * caps, gchar ** reason);
  void (*free) (gpointer state);
  /* What a buffer (or list) adds, or NULL; arrival in ns. */
  gpointer (*measure) (gpointer state, GstBuffer * buffer,
      GstBufferList * list, GstClockTime arrival);
  /* Adds it to the state; returns what to free after the lock is let go,
   * or NULL. */
  gpointer (*add) (gpointer state, gpointer measured);
  void (*free_measured) (gpointer measured);
  /* What is new since the last take (owned by the caller), or NULL. */
  gpointer (*take) (gpointer state, GstClockTime now);
  void (*free_taken) (gpointer taken);
  /* The format's members, as JSON with a comma after each. */
  gchar *(*describe) (gpointer state);
  /* The data's member: the newest taken, or NULL. */
  void (*write) (GString * json, gpointer taken, GstClockTime now);
  /* The newest taken stays and is sent again with the format (a
   * picture); otherwise only new data is sent (levels). */
  gboolean keep_taken;
} PmMediaKind;

G_END_DECLS

#endif /* __PM_MEDIA_H__ */
