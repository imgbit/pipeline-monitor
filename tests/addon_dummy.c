/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Test modules, one per VARIANT: built with addon.h only. */
#include <pipeline-monitor/addon.h>
#include <math.h>

#if VARIANT == 'a' || VARIANT == 'b'
#define PAD_NAME "levels-dummy"
#define REPLACES "levels-stereo"
#else
#define PAD_NAME "levels-other"
#define REPLACES NULL
#endif
#if VARIANT == 'b'
#define PAD_VERSION PM_VERSION (1, 2, 0)
#else
#define PAD_VERSION PM_VERSION (1, 0, 0)
#endif

typedef struct
{
  guint64 buffers;
} State;

static gpointer
start (GstCaps * caps, gchar ** reason)
{
  return g_new0 (State, 1);
}

static void
stop (gpointer state)
{
  g_free (state);
}

static void
buffer (gpointer state, GstBuffer * buf, GstClockTime arrival,
    gboolean last_of_list)
{
  ((State *) state)->buffers++;
}

static gpointer
describe (gpointer state)
{
  PmLevelsFormat *f = g_new0 (PmLevelsFormat, 1);

  f->format = g_strdup ("S16LE");
  f->rate = 48000;
  f->channels = 1;
  f->interleaved = TRUE;
  f->positions = g_new0 (gchar *, 2);
  f->positions[0] = g_strdup ("mono");
  f->shown = 1;
  return f;
}

static gpointer
take (gpointer state, GstClockTime now)
{
  State *s = state;
  PmLevels *l;

  if (s->buffers == 0)
    return NULL;
  l = g_malloc0 (sizeof (PmLevels) + sizeof (PmAudioLevel));
  l->shown = 1;
  /* The variant and the buffers seen, readable in the message. */
  l->levels[0].peak_db = -(gdouble) PAD_VERSION / 1000000;
  l->levels[0].rms_db = -(gdouble) s->buffers;
  l->levels[0].silent_since = GST_CLOCK_TIME_NONE;
  s->buffers = 0;
  return l;
}

static const PmPadProvider pad = {
  .size = sizeof (PmPadProvider),
  .name = PAD_NAME,
  .version = PAD_VERSION,
#if VARIANT == 'x'
  .domain = "no-such-domain",
#else
  .domain = "audio",
#endif
  .replaces = REPLACES,
  .start = start,
  .stop = stop,
  .buffer = buffer,
  .describe = describe,
  .take = take,
};

static gboolean
matches (GstElement * element)
{
  return g_strcmp0 (G_OBJECT_TYPE_NAME (element), "GstFakeSink") == 0;
}

static gpointer
read_stats (GstElement * element)
{
  PmRtpStats *s = g_new (PmRtpStats, 1);

  s->pushed = 7;
  s->lost = s->late = s->duplicates = s->jitter = s->rtx_requests =
      s->rtx_success = s->rtx_rtt = -1;
  return s;
}

static const PmElementProvider element G_GNUC_UNUSED = {
  .size = sizeof (PmElementProvider),
  .name = "rtp-fake",
  .version = PM_VERSION (1, 0, 0),
  .domain = "rtp",
  .matches = matches,
  .read = read_stats,
};

static const PmPadProvider *const pads[] = { &pad, NULL };
#if VARIANT == 'a'
static const PmElementProvider *const elements[] = { &element, NULL };
#else
static const PmElementProvider *const elements[] = { NULL };
#endif

PM_ADDON_EXPORT const PmAddonInfo *
pm_addon_module_info (void)
{
  static const PmAddonInfo info = {
    .size = sizeof (PmAddonInfo),
#if VARIANT == 'o'
    /* Built for a later API. */
    .api_version = PM_ADDON_API_VERSION + 1,
#else
    .api_version = PM_ADDON_API_VERSION,
#endif
    .name = "dummy-" VARIANT_NAME,
    .version = "0.1",
    .pad_providers = pads,
    .element_providers = elements,
  };

  return &info;
}
