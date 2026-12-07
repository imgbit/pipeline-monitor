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
/* A value is kept up to LONG_LEN bytes; sent whole when it changed or
 * every FULL_EVERY takes, else cut at SHORT_LEN with "…". */
#define LONG_LEN 4096
#define SHORT_LEN 200
#define FULL_EVERY 8

typedef struct
{
  GType api;
  gchar kind[48];
  /* "custom meta", or NULL: the meta's type name. */
  const gchar *source;
  guint64 count;
  guint recent;
  GstClockTime last_seen;
  guint n_fields;
  const gchar *keys[MAX_FIELDS];
  gchar *values[MAX_FIELDS];
  /* Changed since the last take: the slot, each value. */
  gboolean changed;
  gboolean fresh[MAX_FIELDS];
  /* Captions: any content (not only padding) since watching started. A
   * caption's text comes once and stays shown over padding, so only
   * none at all says something. */
  gboolean content;
} Slot;

typedef struct
{
  Slot slots[MAX_KINDS];
  guint n_slots;
  guint buffers;
  gboolean changed;
  guint takes;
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
  gchar *value;
  va_list args;

  if (i >= MAX_FIELDS)
    return;
  va_start (args, format);
  value = g_strdup_vprintf (format, args);
  va_end (args);
  if (strlen (value) > LONG_LEN)
    *g_utf8_find_prev_char (value, value + LONG_LEN + 1) = '\0';
  if (slot->keys[i] != key || g_strcmp0 (slot->values[i], value) != 0) {
    slot->keys[i] = key;
    g_free (slot->values[i]);
    slot->values[i] = value;
    slot->changed = TRUE;
    slot->fresh[i] = TRUE;
  } else {
    g_free (value);
  }
  if (slot->n_fields <= i)
    slot->n_fields = i + 1;
}

/* Field i absent: looked at, not there (value NULL). */
static void
set_absent (Slot * slot, guint i, const gchar * key)
{
  if (i >= MAX_FIELDS)
    return;
  if (slot->keys[i] != key || slot->values[i] != NULL) {
    slot->keys[i] = key;
    g_clear_pointer (&slot->values[i], g_free);
    slot->changed = TRUE;
    slot->fresh[i] = TRUE;
  }
  if (slot->n_fields <= i)
    slot->n_fields = i + 1;
}

/* CEA-608 pairs that are all padding (0x80 0x80: a parity-coded nothing),
 * in each form a caption meta comes in. CDP: not looked into. */
static gboolean
captions_padding (const GstVideoCaptionMeta * c)
{
  gsize i, step, at;

  switch (c->caption_type) {
    case GST_VIDEO_CAPTION_TYPE_CEA608_RAW:
      step = 2, at = 0;
      break;
    case GST_VIDEO_CAPTION_TYPE_CEA608_S334_1A:
      step = 3, at = 1;
      break;
    case GST_VIDEO_CAPTION_TYPE_CEA708_RAW:
      /* cc_data: a byte of flags (cc_valid 0x04, cc_type 0x03), then two. */
      for (i = 0; i + 2 < c->size; i += 3) {
        gboolean valid = c->data[i] & 0x04;
        guint type = c->data[i] & 0x03;

        if (valid && (type > 1 || c->data[i + 1] != 0x80 ||
                c->data[i + 2] != 0x80))
          return FALSE;
      }
      return c->size >= 3;
    default:
      return FALSE;
  }
  for (i = at; i + 1 < c->size; i += step)
    if (c->data[i] != 0x80 || c->data[i + 1] != 0x80)
      return FALSE;
  return c->size >= step;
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

/* Up to RAW_BYTES of data in hex, "…" when there is more. */
#define RAW_BYTES 256
static gchar *
hex_of (const guint8 * data, gsize len)
{
  GString *out = g_string_new (NULL);
  gsize i;

  for (i = 0; i < MIN (len, RAW_BYTES); i++)
    g_string_append_printf (out, "%s%02x", i ? " " : "", data[i]);
  if (len > RAW_BYTES)
    g_string_append (out, " …");
  return g_string_free (out, FALSE);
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
    gchar *raw;

    if ((slot = slot_for (s, api, "captions")) == NULL)
      goto out;
    raw = hex_of (c->data, c->size);

    set_field (slot, 0, "type", "%s", caption_type (c->caption_type));
    set_field (slot, 1, "bytes", "%" G_GSIZE_FORMAT, c->size);
    set_field (slot, 2, "data", "%s", raw);
    g_free (raw);
    /* What is decoded here: only whether it is all padding. */
    slot->content |= !captions_padding (c);
    if (!slot->content)
      set_field (slot, 3, "decoded", "padding only since pinned");
    else
      set_absent (slot, 3, "decoded");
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
    gchar text[LONG_LEN + 1];

    if ((slot = slot_for (s, api, "sei-unregistered")) == NULL)
      goto out;
    set_field (slot, 0, "uuid", "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
        "%02x%02x%02x%02x%02x%02x", u->uuid[0], u->uuid[1], u->uuid[2],
        u->uuid[3], u->uuid[4], u->uuid[5], u->uuid[6], u->uuid[7],
        u->uuid[8], u->uuid[9], u->uuid[10], u->uuid[11], u->uuid[12],
        u->uuid[13], u->uuid[14], u->uuid[15]);
    set_field (slot, 1, "bytes", "%" G_GSIZE_FORMAT, u->size);
    text_start (text, sizeof (text), u->data, u->size);
    if (text[0]) {
      set_field (slot, 2, "text", "%s%s", text, u->size > LONG_LEN ? "…" :
          "");
    } else {
      gchar *raw = hex_of (u->data, u->size);

      set_field (slot, 2, "data", "%s", raw);
      g_free (raw);
      set_absent (slot, 3, "decoded");
    }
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
    /* Its fields, by name, as far as there is room. */
    const GstStructure *st =
        gst_custom_meta_get_structure ((GstCustomMeta *) meta);
    guint i, n = gst_structure_n_fields (st);

    if ((slot = slot_for (s, api, g_type_name (meta->info->type))) == NULL)
      goto out;
    slot->source = "custom meta";
    for (i = 0; i < n && i < MAX_FIELDS; i++) {
      const gchar *name = gst_structure_nth_field_name (st, i);
      const GValue *v = gst_structure_get_value (st, name);
      gchar *text = G_VALUE_HOLDS_STRING (v) ? g_value_dup_string (v) :
          gst_value_serialize (v);

      /* Field names live as long as the process (interned). */
      set_field (slot, i, g_intern_string (name), "%s", text ? text : "");
      g_free (text);
    }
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
  State *s = state;
  guint i, f;

  for (i = 0; i < s->n_slots; i++)
    for (f = 0; f < MAX_FIELDS; f++)
      g_free (s->slots[i].values[f]);
  g_free (s);
}

/* A long value whole, or its first SHORT_LEN bytes and "…". */
static gchar *
value_to_send (const gchar * value, gboolean whole)
{
  const gchar *end;

  if (value == NULL || whole || strlen (value) <= SHORT_LEN)
    return g_strdup (value);
  GString *cut;

  end = g_utf8_find_prev_char (value, value + SHORT_LEN + 1);
  cut = g_string_new_len (value, end - value);
  g_string_append (cut, "…");
  return g_string_free (cut, FALSE);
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

/* Where it was read: "GstVideoTimeCodeMetaAPI" as "GstVideoTimeCodeMeta",
 * or "custom meta". */
static gchar *
slot_source (Slot * slot)
{
  const gchar *api = g_type_name (slot->api);

  if (slot->source)
    return g_strdup (slot->source);
  if (g_str_has_suffix (api, "API"))
    return g_strndup (api, strlen (api) - 3);
  return g_strdup (api);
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
  s->takes++;
  items = g_malloc0 (sizeof (PmMetaItems) + s->n_slots * sizeof (PmMetaItem));
  items->n_items = s->n_slots;
  for (i = 0; i < s->n_slots; i++) {
    Slot *slot = &s->slots[i];
    PmMetaItem *item = &items->items[i];

    item->kind = g_strdup (slot->kind);
    item->source = slot_source (slot);
    item->count = slot->count;
    item->recent = slot->recent;
    item->recent_of = s->buffers;
    item->last_seen = slot->last_seen;
    item->n_fields = slot->n_fields;
    item->fields = g_new0 (PmMetaField, MAX (slot->n_fields, 1));
    for (f = 0; f < slot->n_fields; f++) {
      item->fields[f].key = g_strdup (slot->keys[f]);
      item->fields[f].state = slot->keys[f] == NULL ? PM_UNKNOWN :
          slot->values[f] ? PM_PRESENT : PM_ABSENT;
      item->fields[f].value = value_to_send (slot->values[f],
          slot->fresh[f] || s->takes % FULL_EVERY == 1);
      slot->fresh[f] = FALSE;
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

/* Streams that are metadata themselves (KLV, ID3, ONVIF, captions or
 * subtitles as their own stream): how often, how big, how they start. */

#define START_BYTES 256
#define START_TEXT LONG_LEN

typedef struct
{
  const gchar *caps, *kind, *label;
  gboolean text;
} StreamKind;

static const StreamKind stream_kinds[] = {
  {"meta/x-klv", "klv", "KLV", FALSE},
  {"meta/x-id3", "id3", "ID3", FALSE},
  {"application/x-id3", "id3", "ID3", FALSE},
  {"application/x-onvif-metadata", "onvif", "ONVIF", TRUE},
  {"closedcaption/x-cea-608", "captions-stream", "CEA-608", FALSE},
  {"closedcaption/x-cea-708", "captions-stream", "CEA-708", FALSE},
  {"text/x-raw", "subtitles", "plain text", TRUE},
  {"application/x-subtitle-vtt", "subtitles", "WebVTT", TRUE},
  {"application/x-ssa", "subtitles", "SSA", TRUE},
  {"application/x-ass", "subtitles", "ASS", TRUE},
};

typedef struct
{
  const StreamKind *kind;
  guint64 count, bytes;
  guint recent;
  gsize last_size;
  GstClockTime first_at, last_seen, taken_at;
  guint8 start[START_TEXT];
  gsize start_len;
} StreamState;

static gpointer
stream_start (GstCaps * caps, gchar ** reason)
{
  const GstStructure *s = caps ? gst_caps_get_structure (caps, 0) : NULL;
  StreamState *state;
  guint i;

  if (reason)
    *reason = NULL;
  for (i = 0; s && i < G_N_ELEMENTS (stream_kinds); i++)
    if (gst_structure_has_name (s, stream_kinds[i].caps)) {
      state = g_new0 (StreamState, 1);
      state->kind = &stream_kinds[i];
      state->first_at = state->last_seen = state->taken_at =
          GST_CLOCK_TIME_NONE;
      return state;
    }
  return NULL;
}

static void
stream_buffer (gpointer data, GstBuffer * buffer, GstClockTime arrival,
    gboolean last_of_list)
{
  StreamState *s = data;
  gsize size = gst_buffer_get_size (buffer);

  s->count++;
  s->recent++;
  s->bytes += size;
  s->last_size = size;
  if (!GST_CLOCK_TIME_IS_VALID (s->first_at))
    s->first_at = arrival;
  s->last_seen = arrival;
  s->start_len = gst_buffer_extract (buffer, 0, s->start, s->kind->text ?
      START_TEXT : START_BYTES);
}

static gchar *
start_text (StreamState * s)
{
  GString *out = g_string_new (NULL);
  gsize i;

  if (s->kind->text) {
    const gchar *end = NULL;

    /* Up to the last whole character. */
    g_utf8_validate ((const gchar *) s->start, s->start_len, &end);
    g_string_append_len (out, (const gchar *) s->start,
        end - (const gchar *) s->start);
    for (i = 0; i < out->len; i++)
      if (out->str[i] == '\n' || out->str[i] == '\r' || out->str[i] == '\t')
        out->str[i] = ' ';
    if (s->last_size > out->len)
      g_string_append (out, "…");
    return g_string_free (out, FALSE);
  }
  for (i = 0; i < s->start_len; i++)
    g_string_append_printf (out, "%s%02x", i ? " " : "", s->start[i]);
  if (s->last_size > s->start_len)
    g_string_append (out, " …");
  return g_string_free (out, FALSE);
}

/* Well-known KLV keys (16-byte SMPTE universal labels). */
static const struct
{
  guint8 key[16];
  const gchar *name;
} klv_keys[] = {
  {{0x06, 0x0e, 0x2b, 0x34, 0x02, 0x0b, 0x01, 0x01, 0x0e, 0x01, 0x03, 0x01,
          0x01, 0x00, 0x00, 0x00}, "MISB ST 0601 UAS Datalink"},
  {{0x06, 0x0e, 0x2b, 0x34, 0x02, 0x0b, 0x01, 0x01, 0x0e, 0x01, 0x03, 0x01,
          0x02, 0x00, 0x00, 0x00}, "MISB ST 0806 Remote Video Terminal"},
  {{0x06, 0x0e, 0x2b, 0x34, 0x02, 0x03, 0x01, 0x01, 0x0e, 0x01, 0x03, 0x03,
          0x02, 0x00, 0x00, 0x00}, "MISB ST 0102 Security"},
  {{0x06, 0x0e, 0x2b, 0x34, 0x02, 0x0b, 0x01, 0x01, 0x0e, 0x01, 0x03, 0x03,
          0x06, 0x00, 0x00, 0x00}, "MISB ST 0903 VMTI"},
  {{0x06, 0x0e, 0x2b, 0x34, 0x02, 0x01, 0x01, 0x01, 0x0e, 0x01, 0x01, 0x02,
          0x01, 0x01, 0x00, 0x00}, "MISB EG 0104 Predator UAV"},
};

/* What the newest KLV packet's key says, or NULL (not KLV's own). */
static const gchar *
klv_key_name (StreamState * s)
{
  static const guint8 smpte[4] = { 0x06, 0x0e, 0x2b, 0x34 };
  guint i;

  if (s->start_len < 16 || memcmp (s->start, smpte, 4) != 0)
    return NULL;
  for (i = 0; i < G_N_ELEMENTS (klv_keys); i++)
    if (memcmp (s->start, klv_keys[i].key, 16) == 0)
      return klv_keys[i].name;
  return "SMPTE label, not a known one";
}

static gpointer
stream_take (gpointer data, GstClockTime now)
{
  StreamState *s = data;
  PmMetaItems *items;
  PmMetaItem *item;
  GstClockTime span;
  gdouble rate;

  /* Nothing new: the row stays as it was. */
  if (s->recent == 0)
    return NULL;
  items = g_malloc0 (sizeof (PmMetaItems) + sizeof (PmMetaItem));
  items->n_items = 1;
  item = &items->items[0];
  item->kind = g_strdup (s->kind->kind);
  item->source = g_strdup_printf ("stream %s", s->kind->caps);
  item->count = s->count;
  item->recent = item->recent_of = s->recent;
  item->last_seen = s->last_seen;
  item->n_fields = 6;
  item->fields = g_new0 (PmMetaField, 6);
  item->fields[0].key = g_strdup ("format");
  item->fields[0].state = PM_PRESENT;
  item->fields[0].value = g_strdup (s->kind->label);
  /* Since the last take; the first time, from the buffers' spacing (one
   * buffer: unknown). */
  item->fields[1].key = g_strdup ("rate");
  if (GST_CLOCK_TIME_IS_VALID (s->taken_at)) {
    span = now > s->taken_at ? now - s->taken_at : 0;
    rate = span > 0 ? s->recent * (gdouble) GST_SECOND / span : 0;
  } else {
    span = s->last_seen - s->first_at;
    rate = s->recent > 1 && span > 0 ? (s->recent - 1) *
        (gdouble) GST_SECOND / span : 0;
  }
  if (rate > 0) {
    item->fields[1].state = PM_PRESENT;
    item->fields[1].value = g_strdup_printf ("%.1f/s", rate);
  }
  item->fields[2].key = g_strdup ("bytes");
  item->fields[2].state = PM_PRESENT;
  item->fields[2].value = g_strdup_printf ("%" G_GSIZE_FORMAT,
      s->last_size);
  item->fields[3].key = g_strdup (s->kind->text ? "text" : "start");
  item->fields[3].state = PM_PRESENT;
  item->fields[3].value = start_text (s);
  /* KLV: whose key; other kinds leave it unknown. */
  item->fields[4].key = g_strdup ("key");
  if (g_str_equal (s->kind->kind, "klv")) {
    const gchar *name = klv_key_name (s);

    item->fields[4].state = name ? PM_PRESENT : PM_ABSENT;
    item->fields[4].value = g_strdup (name);
  }
  /* Not decoded here (subtitles are their text already). */
  item->fields[5].key = g_strdup ("decoded");
  if (!g_str_equal (s->kind->kind, "subtitles"))
    item->fields[5].state = PM_ABSENT;
  s->recent = 0;
  s->taken_at = now;
  return items;
}

const PmPadProvider *
pm_metadata_stream_provider (void)
{
  static const PmPadProvider provider = {
    .size = sizeof (PmPadProvider),
    .name = "metadata-stream",
    .version = PM_VERSION (1, 0, 0),
    .domain = "metadata",
    .start = stream_start,
    .stop = g_free,
    .buffer = stream_buffer,
    .describe = meta_describe,
    .take = stream_take,
  };

  return &provider;
}
