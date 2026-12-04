/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmmeta.h"

#include <gst/video/video.h>
#include <gst/net/net.h>
#include <string.h>

/* The metadata GStreamer attaches to buffers, as far as it can be read
 * generically. Each buffer only updates fixed slots (no allocation); the
 * rows are built when the core takes them. */

#define MAX_KINDS 24
#define MAX_FIELDS 4
#define VALUE_LEN 96

typedef struct
{
  GType api;
  gchar kind[48];
  guint64 count;
  guint recent;
  GstClockTime last_seen;
  guint n_fields;
  const gchar *keys[MAX_FIELDS];
  gchar values[MAX_FIELDS][VALUE_LEN];
  /* The values changed since the last take. */
  gboolean changed;
} Slot;

typedef struct
{
  Slot slots[MAX_KINDS];
  guint n_slots;
  guint buffers;
  gboolean changed;
} State;

/* Memory layout and processing helpers, not what the stream carries. */
static gboolean
skipped (GType api)
{
  static const gchar *names[] = {
    "GstVideoMetaAPI", "GstAudioMetaAPI", "GstParentBufferMetaAPI",
    "GstVideoGLTextureUploadMetaAPI", "GstGLSyncMetaAPI",
    "GstVideoCropMetaAPI", "GstVideoAffineTransformationMetaAPI",
    "GstVideoCodecAlphaMetaAPI", "GstDmaBufMetaAPI", "GstCudaMemoryMetaAPI",
    "GstD3D11MemoryMetaAPI", NULL
  };
  const gchar *name = g_type_name (api);
  guint i;

  for (i = 0; names[i]; i++)
    if (g_strcmp0 (name, names[i]) == 0)
      return TRUE;
  return gst_meta_api_type_has_tag (api, g_quark_from_static_string
      (GST_META_TAG_MEMORY_STR));
}

static Slot *
slot_for (State * s, GType api, const gchar * kind)
{
  guint i;

  for (i = 0; i < s->n_slots; i++)
    if (s->slots[i].api == api && strcmp (s->slots[i].kind, kind) == 0)
      return &s->slots[i];
  if (s->n_slots == MAX_KINDS)
    return NULL;
  s->slots[s->n_slots].api = api;
  g_strlcpy (s->slots[s->n_slots].kind, kind, sizeof (s->slots[0].kind));
  s->changed = TRUE;
  return &s->slots[s->n_slots++];
}

/* Field i of slot: key and value (printf); marks a change. */
static void
set_field (Slot * slot, guint i, const gchar * key, const gchar * format,
    ...)
{
  gchar value[VALUE_LEN];
  va_list args;

  va_start (args, format);
  g_vsnprintf (value, sizeof (value), format, args);
  va_end (args);
  if (i >= MAX_FIELDS)
    return;
  if (slot->keys[i] != key || strcmp (slot->values[i], value) != 0) {
    slot->keys[i] = key;
    memcpy (slot->values[i], value, sizeof (value));
    slot->changed = TRUE;
  }
  if (slot->n_fields <= i)
    slot->n_fields = i + 1;
}

static const gchar *
caption_type (GstVideoCaptionType t)
{
  switch (t) {
    case GST_VIDEO_CAPTION_TYPE_CEA608_RAW:
      return "CEA-608";
    case GST_VIDEO_CAPTION_TYPE_CEA608_S334_1A:
      return "CEA-608 (S334-1A)";
    case GST_VIDEO_CAPTION_TYPE_CEA708_RAW:
      return "CEA-708 (cc_data)";
    case GST_VIDEO_CAPTION_TYPE_CEA708_CDP:
      return "CEA-708 (CDP)";
    default:
      return "unknown";
  }
}

static const gchar *
afd_spec (GstVideoAFDSpec spec)
{
  switch (spec) {
    case GST_VIDEO_AFD_SPEC_DVB_ETSI:
      return "DVB";
    case GST_VIDEO_AFD_SPEC_ATSC_A53:
      return "ATSC A/53";
    case GST_VIDEO_AFD_SPEC_SMPTE_ST2016_1:
      return "SMPTE ST 2016-1";
    default:
      return "unknown";
  }
}

/* The active format (ETSI TS 101 154, ATSC A/53, SMPTE ST 2016-1). */
static const gchar *
afd_meaning (guint afd)
{
  switch (afd) {
    case 2:
      return "16:9 box, top";
    case 3:
      return "14:9 box, top";
    case 4:
      return "box wider than 16:9, centre";
    case 8:
      return "as the coded frame";
    case 9:
      return "4:3, centre";
    case 10:
      return "16:9, centre";
    case 11:
      return "14:9, centre";
    case 13:
      return "4:3, protect 14:9";
    case 14:
      return "16:9, protect 14:9";
    case 15:
      return "16:9, protect 4:3";
    default:
      return "reserved";
  }
}

/* Printable start of data, or "" when it is not text. */
static void
text_start (gchar * out, gsize size, const guint8 * data, gsize len)
{
  gsize i, n = MIN (len, size - 1);

  for (i = 0; i < n && data[i] != 0; i++)
    if (data[i] < 0x20 || data[i] > 0x7e) {
      out[0] = 0;
      return;
    }
  memcpy (out, data, i);
  out[i] = 0;
}

static void
read_meta (State * s, GstMeta * meta)
{
  GType api = meta->info->api;
  Slot *slot;

  if (skipped (api))
    return;

  if (api == GST_VIDEO_TIME_CODE_META_API_TYPE) {
    GstVideoTimeCode *tc = &((GstVideoTimeCodeMeta *) meta)->tc;
    gchar *text = gst_video_time_code_to_string (tc);

    if ((slot = slot_for (s, api, "timecode")) == NULL)
      goto out;
    set_field (slot, 0, "timecode", "%s", text);
    if (tc->config.fps_d == 1)
      set_field (slot, 1, "rate", "%d", tc->config.fps_n);
    else
      set_field (slot, 1, "rate", "%d/%d", tc->config.fps_n,
          tc->config.fps_d);
    set_field (slot, 2, "drop_frame", "%s", tc->config.flags &
        GST_VIDEO_TIME_CODE_FLAGS_DROP_FRAME ? "yes" : "no");
    g_free (text);
  } else if (api == GST_VIDEO_CAPTION_META_API_TYPE) {
    GstVideoCaptionMeta *c = (GstVideoCaptionMeta *) meta;

    if ((slot = slot_for (s, api, "captions")) == NULL)
      goto out;
    set_field (slot, 0, "type", "%s", caption_type (c->caption_type));
    set_field (slot, 1, "bytes", "%" G_GSIZE_FORMAT, c->size);
  } else if (api == GST_VIDEO_AFD_META_API_TYPE) {
    GstVideoAFDMeta *a = (GstVideoAFDMeta *) meta;

    if ((slot = slot_for (s, api, "afd")) == NULL)
      goto out;
    set_field (slot, 0, "value", "%u", a->afd);
    set_field (slot, 1, "meaning", "%s", afd_meaning (a->afd));
    set_field (slot, 2, "spec", "%s", afd_spec (a->spec));
    set_field (slot, 3, "field", "%u", a->field);
  } else if (api == GST_VIDEO_BAR_META_API_TYPE) {
    GstVideoBarMeta *b = (GstVideoBarMeta *) meta;

    if ((slot = slot_for (s, api, "bar")) == NULL)
      goto out;
    set_field (slot, 0, "bars", "%s", b->is_letterbox ? "letterbox" :
        "pillarbox");
    set_field (slot, 1, "sizes", "%u, %u", b->bar_data1, b->bar_data2);
    set_field (slot, 2, "field", "%u", b->field);
#if GST_CHECK_VERSION (1, 22, 0)
  } else if (api == GST_VIDEO_SEI_USER_DATA_UNREGISTERED_META_API_TYPE) {
    GstVideoSEIUserDataUnregisteredMeta *u =
        (GstVideoSEIUserDataUnregisteredMeta *) meta;
    gchar text[41];

    if ((slot = slot_for (s, api, "sei-unregistered")) == NULL)
      goto out;
    set_field (slot, 0, "uuid", "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
        "%02x%02x%02x%02x%02x%02x", u->uuid[0], u->uuid[1], u->uuid[2],
        u->uuid[3], u->uuid[4], u->uuid[5], u->uuid[6], u->uuid[7],
        u->uuid[8], u->uuid[9], u->uuid[10], u->uuid[11], u->uuid[12],
        u->uuid[13], u->uuid[14], u->uuid[15]);
    set_field (slot, 1, "bytes", "%" G_GSIZE_FORMAT, u->size);
    text_start (text, sizeof (text), u->data, u->size);
    if (text[0])
      set_field (slot, 2, "text", "%s%s", text, u->size > 40 ? "…" : "");
#endif
  } else if (api == GST_REFERENCE_TIMESTAMP_META_API_TYPE) {
    GstReferenceTimestampMeta *r = (GstReferenceTimestampMeta *) meta;
    const GstStructure *st = gst_caps_get_structure (r->reference, 0);

    if ((slot = slot_for (s, api, "reference-timestamp")) == NULL)
      goto out;
    set_field (slot, 0, "reference", "%s", gst_structure_get_name (st));
    set_field (slot, 1, "timestamp", "%" GST_TIME_FORMAT,
        GST_TIME_ARGS (r->timestamp));
  } else if (api == GST_NET_ADDRESS_META_API_TYPE) {
    GSocketAddress *a = ((GstNetAddressMeta *) meta)->addr;

    if ((slot = slot_for (s, api, "net-address")) == NULL)
      goto out;
    if (G_IS_INET_SOCKET_ADDRESS (a)) {
      gchar *ip = g_inet_address_to_string (g_inet_socket_address_get_address
          (G_INET_SOCKET_ADDRESS (a)));

      set_field (slot, 0, "from", "%s:%u", ip, g_inet_socket_address_get_port
          (G_INET_SOCKET_ADDRESS (a)));
      g_free (ip);
    }
  } else if (api == GST_VIDEO_REGION_OF_INTEREST_META_API_TYPE) {
    GstVideoRegionOfInterestMeta *r = (GstVideoRegionOfInterestMeta *) meta;

    if ((slot = slot_for (s, api, "region-of-interest")) == NULL)
      goto out;
    set_field (slot, 0, "type", "%s", g_quark_to_string (r->roi_type));
  } else if (api == GST_PROTECTION_META_API_TYPE) {
    const GstStructure *info = ((GstProtectionMeta *) meta)->info;
    const gchar *system = info ? gst_structure_get_string (info,
        "protection-system") : NULL;

    /* Never the keys. */
    if ((slot = slot_for (s, api, "protection")) == NULL)
      goto out;
    set_field (slot, 0, "scheme", "%s", info ?
        gst_structure_get_name (info) : "");
    if (system)
      set_field (slot, 1, "system", "%s", system);
  } else if (gst_meta_info_is_custom (meta->info)) {
    const GstStructure *st =
        gst_custom_meta_get_structure ((GstCustomMeta *) meta);
    gchar *text = gst_structure_to_string (st);

    if ((slot = slot_for (s, api, g_type_name (meta->info->type))) == NULL) {
      g_free (text);
      goto out;
    }
    set_field (slot, 0, "custom", "%s", text);
    g_free (text);
  } else {
    /* Any other: its name, "GstFooMetaAPI" as "Foo". */
    const gchar *name = g_type_name (api);
    gchar kind[48];
    gsize len;

    g_strlcpy (kind, g_str_has_prefix (name, "Gst") ? name + 3 : name,
        sizeof (kind));
    len = strlen (kind);
    if (len > 7 && strcmp (kind + len - 7, "MetaAPI") == 0)
      kind[len - 7] = 0;
    if ((slot = slot_for (s, api, kind)) == NULL)
      goto out;
  }
  slot->count++;
  slot->recent++;
out:
  return;
}

static gboolean
each_meta (GstBuffer * buffer, GstMeta ** meta, gpointer user_data)
{
  read_meta (user_data, *meta);
  return TRUE;
}

static gpointer
meta_start (GstCaps * caps, gchar ** reason)
{
  if (reason)
    *reason = NULL;
  return g_new0 (State, 1);
}

static void
meta_stop (gpointer state)
{
  g_free (state);
}

static void
meta_buffer (gpointer state, GstBuffer * buffer, GstClockTime arrival,
    gboolean last_of_list)
{
  State *s = state;
  guint before[MAX_KINDS], i, n = s->n_slots;

  for (i = 0; i < n; i++)
    before[i] = s->slots[i].recent;
  s->buffers++;
  gst_buffer_foreach_meta (buffer, each_meta, s);
  for (i = 0; i < s->n_slots; i++)
    if (i >= n || s->slots[i].recent != before[i])
      s->slots[i].last_seen = arrival;
}

static gpointer
meta_describe (gpointer state)
{
  return NULL;
}

/* The items, when buffers came or something changed. */
static gpointer
meta_take (gpointer state, GstClockTime now)
{
  State *s = state;
  PmMetaItems *items;
  guint i, f;

  if (s->n_slots == 0 || (s->buffers == 0 && !s->changed))
    return NULL;
  items = g_malloc0 (sizeof (PmMetaItems) + s->n_slots * sizeof (PmMetaItem));
  items->n_items = s->n_slots;
  for (i = 0; i < s->n_slots; i++) {
    Slot *slot = &s->slots[i];
    PmMetaItem *item = &items->items[i];

    item->kind = g_strdup (slot->kind);
    item->count = slot->count;
    item->recent = slot->recent;
    item->recent_of = s->buffers;
    item->last_seen = slot->last_seen;
    item->n_fields = slot->n_fields;
    item->fields = g_new0 (PmMetaField, MAX (slot->n_fields, 1));
    for (f = 0; f < slot->n_fields; f++) {
      item->fields[f].key = g_strdup (slot->keys[f]);
      item->fields[f].state = slot->keys[f] ? PM_PRESENT : PM_UNKNOWN;
      item->fields[f].value = g_strdup (slot->values[f]);
    }
    slot->recent = 0;
    slot->changed = FALSE;
  }
  s->buffers = 0;
  s->changed = FALSE;
  return items;
}

const PmPadProvider *
pm_metadata_provider (void)
{
  static const PmPadProvider provider = {
    .size = sizeof (PmPadProvider),
    .name = "metadata",
    .version = PM_VERSION (1, 0, 0),
    .domain = "metadata",
    .start = meta_start,
    .stop = meta_stop,
    .buffer = meta_buffer,
    .describe = meta_describe,
    .take = meta_take,
  };

  return &provider;
}
