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

static const PmPadProvider pad G_GNUC_UNUSED = {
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

/* Variant m: rows of its own next to the built-in metadata. */
static gpointer
meta_take (gpointer state, GstClockTime now)
{
  State *s = state;
  PmMetaItems *items;

  if (s->buffers == 0)
    return NULL;
  items = g_malloc0 (sizeof (PmMetaItems) + sizeof (PmMetaItem));
  items->n_items = 1;
  items->items[0].kind = g_strdup ("caption-text");
  items->items[0].count = s->buffers;
  items->items[0].last_seen = now;
  items->items[0].n_fields = 2;
  items->items[0].fields = g_new0 (PmMetaField, 2);
  items->items[0].fields[0].key = g_strdup ("text");
  items->items[0].fields[0].state = PM_PRESENT;
  items->items[0].fields[0].value = g_strdup ("Hello");
  items->items[0].fields[1].key = g_strdup ("language");
  items->items[0].fields[1].state = PM_ABSENT;
  s->buffers = 0;
  return items;
}

static gpointer
meta_describe (gpointer state)
{
  return NULL;
}

static const PmPadProvider meta G_GNUC_UNUSED = {
  .size = sizeof (PmPadProvider),
  .name = "caption-text",
  .version = PM_VERSION (1, 0, 0),
  .domain = "metadata",
  .start = start,
  .stop = stop,
  .buffer = buffer,
  .describe = meta_describe,
  .take = meta_take,
};

/* Variant k: a KLV decoder, replacing the built-in stream provider (as a
 * paid decoder would): KLV packets with "decoded" filled. */
static gpointer
klv_start (GstCaps * caps, gchar ** reason)
{
  const GstStructure *s = caps ? gst_caps_get_structure (caps, 0) : NULL;

  return s && gst_structure_has_name (s, "meta/x-klv") ? g_new0 (State,
      1) : NULL;
}

static gpointer
klv_take (gpointer state, GstClockTime now)
{
  State *s = state;
  PmMetaItems *items;
  PmMetaItem *item;

  if (s->buffers == 0)
    return NULL;
  items = g_malloc0 (sizeof (PmMetaItems) + sizeof (PmMetaItem));
  items->n_items = 1;
  item = &items->items[0];
  item->kind = g_strdup ("klv");
  item->source = g_strdup ("stream meta/x-klv");
  item->count = s->buffers;
  item->recent = item->recent_of = s->buffers;
  item->last_seen = now;
  item->n_fields = 2;
  item->fields = g_new0 (PmMetaField, 2);
  item->fields[0].key = g_strdup ("type");
  item->fields[0].state = PM_PRESENT;
  item->fields[0].value = g_strdup ("MISB ST 0601 UAS Datalink");
  item->fields[1].key = g_strdup ("decoded");
  item->fields[1].state = PM_PRESENT;
  item->fields[1].value = g_strdup ("latitude 52.2297, longitude 21.0122 "
      "(test decoder)");
  s->buffers = 0;
  return items;
}

static const PmPadProvider klv G_GNUC_UNUSED = {
  .size = sizeof (PmPadProvider),
  .name = "klv-decoder",
  .version = PM_VERSION (1, 0, 0),
  .domain = "metadata",
  .replaces = "metadata-stream",
  .start = klv_start,
  .stop = stop,
  .buffer = buffer,
  .describe = meta_describe,
  .take = klv_take,
};

#if VARIANT == 'm'
static const PmPadProvider *const pads[] = { &meta, NULL };
#elif VARIANT == 'k'
static const PmPadProvider *const pads[] = { &klv, NULL };
#else
static const PmPadProvider *const pads[] = { &pad, NULL };
#endif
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
