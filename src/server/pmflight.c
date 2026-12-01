/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmflight.h"

#include <string.h>

typedef struct
{
  gint64 began;
  GPtrArray *lines;
  guint64 size;
} PmHalf;

struct _PmFlight
{
  GMutex lock;
  gint64 span_us;
  guint64 max_bytes;
  /* halves[1] is the current one; either may be empty (lines NULL). */
  PmHalf halves[2];
};

static void
half_clear (PmHalf * h)
{
  g_clear_pointer (&h->lines, g_ptr_array_unref);
  h->size = 0;
  h->began = 0;
}

PmFlight *
pm_flight_new (gint64 span_us, guint64 max_bytes)
{
  PmFlight *self = g_new0 (PmFlight, 1);

  g_mutex_init (&self->lock);
  self->span_us = span_us;
  self->max_bytes = max_bytes;
  return self;
}

void
pm_flight_free (PmFlight * self)
{
  half_clear (&self->halves[0]);
  half_clear (&self->halves[1]);
  g_mutex_clear (&self->lock);
  g_free (self);
}

gboolean
pm_flight_due (PmFlight * self, gint64 now)
{
  PmHalf *h;
  gboolean due;

  g_mutex_lock (&self->lock);
  h = &self->halves[1];
  due = h->lines == NULL || now - h->began >= self->span_us ||
      h->size >= self->max_bytes / 2;
  g_mutex_unlock (&self->lock);
  return due;
}

void
pm_flight_begin (PmFlight * self, gint64 now)
{
  g_mutex_lock (&self->lock);
  half_clear (&self->halves[0]);
  self->halves[0] = self->halves[1];
  self->halves[1].lines = g_ptr_array_new_with_free_func (g_free);
  self->halves[1].size = 0;
  self->halves[1].began = now;
  g_mutex_unlock (&self->lock);
}

void
pm_flight_add (PmFlight * self, const gchar * message)
{
  PmHalf *h;

  g_mutex_lock (&self->lock);
  h = &self->halves[1];
  if (h->lines != NULL) {
    g_ptr_array_add (h->lines, g_strdup (message));
    h->size += strlen (message) + 1;
  }
  g_mutex_unlock (&self->lock);
}

GPtrArray *
pm_flight_lines (PmFlight * self, guint64 max_bytes, gint64 * since)
{
  GPtrArray *out = g_ptr_array_new_with_free_func (g_free);
  guint i, k;

  g_mutex_lock (&self->lock);
  k = self->halves[0].lines != NULL &&
      self->halves[0].size + self->halves[1].size <= max_bytes ? 0 : 1;
  *since = self->halves[k].began;
  for (; k < 2; k++) {
    PmHalf *h = &self->halves[k];

    for (i = 0; h->lines != NULL && i < h->lines->len; i++)
      g_ptr_array_add (out, g_strdup (g_ptr_array_index (h->lines, i)));
  }
  g_mutex_unlock (&self->lock);
  return out;
}

guint64
pm_flight_size (PmFlight * self)
{
  guint64 size;

  g_mutex_lock (&self->lock);
  size = self->halves[0].size + self->halves[1].size;
  g_mutex_unlock (&self->lock);
  return size;
}
