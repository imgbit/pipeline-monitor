/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <gst/video/video.h>
#include <gst/net/net.h>
#include <string.h>

#include "pmmeta.h"

static const guint8 x264_uuid[16] = { 0xdc, 0x45, 0xe9, 0xbd, 0xe6, 0xd9,
  0x48, 0xb7, 0x96, 0x2c, 0xd8, 0x20, 0xd9, 0x23, 0xee, 0xef
};

/* What the provider sends after these buffers (take at 1 s). */
static gchar *
message (GstBuffer ** buffers, guint n, gpointer state)
{
  const PmPadProvider *p = pm_metadata_provider ();
  const PmPadDomain *d = pm_pad_domain (p->domain);
  GString *json = g_string_new (NULL);
  gpointer values;
  guint i;

  for (i = 0; i < n; i++)
    p->buffer (state, buffers[i], (i + 1) * 100 * GST_MSECOND, TRUE);
  values = p->take (state, GST_SECOND);
  d->write_values (json, values, GST_SECOND);
  d->free_values (values);
  return g_string_free (json, FALSE);
}

static GstBuffer *
everything (void)
{
  GstBuffer *b = gst_buffer_new ();
  GstVideoTimeCode tc;
  guint8 cc[4] = { 0xfc, 0x94, 0x2c, 0x00 };
  gchar sei[40] = "x264 - core 164";
  GInetAddress *ip = g_inet_address_new_from_string ("192.168.1.20");
  GSocketAddress *from = g_inet_socket_address_new (ip, 5004);
  GstCaps *ntp = gst_caps_new_empty_simple ("timestamp/x-ntp");
  GstCustomMeta *custom;
  GstBuffer *key = gst_buffer_new_wrapped (g_strdup ("SECRET-KEY"), 10);

  gst_video_time_code_init (&tc, 30000, 1001, NULL,
      GST_VIDEO_TIME_CODE_FLAGS_DROP_FRAME, 1, 2, 3, 4, 0);
  gst_buffer_add_video_time_code_meta (b, &tc);
  gst_video_time_code_clear (&tc);
  gst_buffer_add_video_caption_meta (b, GST_VIDEO_CAPTION_TYPE_CEA708_RAW,
      cc, sizeof (cc));
  gst_buffer_add_video_afd_meta (b, 0, GST_VIDEO_AFD_SPEC_ATSC_A53,
      GST_VIDEO_AFD_16_9_TOP_ALIGNED);
  gst_buffer_add_video_bar_meta (b, 0, TRUE, 140, 940);
  gst_buffer_add_video_sei_user_data_unregistered_meta (b,
      (guint8 *) x264_uuid, (guint8 *) sei, strlen (sei));
  gst_buffer_add_reference_timestamp_meta (b, ntp, 5 * GST_SECOND,
      GST_CLOCK_TIME_NONE);
  gst_buffer_add_net_address_meta (b, from);
  gst_buffer_add_video_region_of_interest_meta (b, "face", 1, 2, 3, 4);
  gst_buffer_add_protection_meta (b, gst_structure_new ("application/x-cenc",
          "protection-system", G_TYPE_STRING,
          "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed", "kid", GST_TYPE_BUFFER, key,
          NULL));
  custom = gst_buffer_add_custom_meta (b, "pm-test-meta");
  gst_structure_set (gst_custom_meta_get_structure (custom), "scene",
      G_TYPE_INT, 7, NULL);
  /* Layout, not metadata: not listed. */
  gst_buffer_add_video_meta (b, 0, GST_VIDEO_FORMAT_I420, 16, 16);
  gst_buffer_unref (key);
  gst_caps_unref (ntp);
  g_object_unref (from);
  g_object_unref (ip);
  return b;
}

static const gchar *expected_all =
    "\"items\":["
    "{\"kind\":\"timecode\",\"source\":\"GstVideoTimeCodeMeta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"timecode\":\"01:02:03;04\","
    "\"rate\":\"30000/1001\",\"drop_frame\":\"yes\"}},"
    "{\"kind\":\"captions\",\"source\":\"GstVideoCaptionMeta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"type\":\"CEA-708 (cc_data)\","
    "\"bytes\":\"4\",\"data\":\"fc 94 2c 00\",\"decoded\":null}},"
    "{\"kind\":\"afd\",\"source\":\"GstVideoAFDMeta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"value\":\"2\",\"meaning\":"
    "\"16:9 box, top\",\"spec\":\"ATSC A/53\",\"field\":\"0\"}},"
    "{\"kind\":\"bar\",\"source\":\"GstVideoBarMeta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"bars\":\"letterbox\",\"sizes\":"
    "\"140, 940\",\"field\":\"0\"}},"
    "{\"kind\":\"sei-unregistered\",\"source\":\"GstVideoSEIUserDataUnregisteredMeta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"uuid\":"
    "\"dc45e9bd-e6d9-48b7-962c-d820d923eeef\",\"bytes\":\"15\",\"text\":"
    "\"x264 - core 164\"}},"
    "{\"kind\":\"reference-timestamp\",\"source\":\"GstReferenceTimestampMeta\",\"count\":1,\"recent\":1,"
    "\"recent_of\":2,\"seen_ago\":900000000,\"fields\":{\"reference\":"
    "\"timestamp/x-ntp\",\"timestamp\":\"0:00:05.000000000\"}},"
    "{\"kind\":\"net-address\",\"source\":\"GstNetAddressMeta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"from\":\"192.168.1.20:5004\"}},"
    "{\"kind\":\"region-of-interest\",\"source\":\"GstVideoRegionOfInterestMeta\",\"count\":1,\"recent\":1,"
    "\"recent_of\":2,\"seen_ago\":900000000,\"fields\":{\"type\":\"face\"}},"
    "{\"kind\":\"protection\",\"source\":\"GstProtectionMeta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"scheme\":\"application/x-cenc\","
    "\"system\":\"edef8ba9-79d6-4ace-a3c8-27dcd51d21ed\"}},"
    "{\"kind\":\"pm-test-meta\",\"source\":\"custom meta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"scene\":\"7\"}}],";

static void
test_kinds (void)
{
  const PmPadProvider *p = pm_metadata_provider ();
  gpointer state = p->start (NULL, NULL);
  GstBuffer *buffers[2] = { everything (), gst_buffer_new () };
  gchar *json = message (buffers, 2, state);

  g_assert_cmpstr (json, ==, expected_all);
  g_assert_null (strstr (json, "SECRET"));
  g_free (json);
  /* Nothing new: nothing to send. */
  g_assert_null (p->take (state, 2 * GST_SECOND));
  gst_buffer_unref (buffers[0]);
  gst_buffer_unref (buffers[1]);
  p->stop (state);
}

/* Once only (an encoder's SEI): it stays, with its count and age. */
static void
test_stays (void)
{
  const PmPadProvider *p = pm_metadata_provider ();
  gpointer state = p->start (NULL, NULL);
  GstBuffer *first = gst_buffer_new (), *plain = gst_buffer_new ();
  GstBuffer *buffers[3] = { first, plain, plain };
  gchar *json;

  gst_buffer_add_video_sei_user_data_unregistered_meta (first,
      (guint8 *) x264_uuid, (guint8 *) "\x01\x02", 2);
  json = message (buffers, 1, state);
  g_free (json);
  json = message (buffers + 1, 2, state);
  g_assert_cmpstr (json, ==, "\"items\":[{\"kind\":\"sei-unregistered\",\"source\":\"GstVideoSEIUserDataUnregisteredMeta\","
      "\"count\":1,\"recent\":0,\"recent_of\":2,\"seen_ago\":900000000,"
      "\"fields\":{\"uuid\":\"dc45e9bd-e6d9-48b7-962c-d820d923eeef\","
      "\"bytes\":\"2\",\"data\":\"01 02\",\"decoded\":null}}],");
  g_free (json);
  gst_buffer_unref (first);
  gst_buffer_unref (plain);
  p->stop (state);
}

/* A long value: whole when it changes, then short ("…") but whole again
 * every 8th take. */
static void
test_long_value (void)
{
  const PmPadProvider *p = pm_metadata_provider ();
  gpointer state = p->start (NULL, NULL);
  GstBuffer *b = gst_buffer_new ();
  GString *text = g_string_new (NULL);
  guint i;

  while (text->len < 2000)
    g_string_append (text, "options: bitrate=4000 keyint=60 ");
  gst_buffer_add_video_sei_user_data_unregistered_meta (b,
      (guint8 *) x264_uuid, (guint8 *) text->str, text->len);
  for (i = 1; i <= 9; i++) {
    PmMetaItems *items;
    const gchar *v;

    p->buffer (state, b, i * GST_SECOND, TRUE);
    items = p->take (state, i * GST_SECOND);
    v = items->items[0].fields[2].value;
    if (i == 1 || i == 9)
      g_assert_cmpuint (strlen (v), ==, text->len);
    else
      g_assert_true (strlen (v) < 210 && g_str_has_suffix (v, "…"));
    pm_meta_items_free (items);
  }
  gst_buffer_unref (b);
  g_string_free (text, TRUE);
  p->stop (state);
}

/* Captions that are only padding say so; any content: not decoded. */
static void
test_caption_padding (void)
{
  static const guint8 padding608[] = { 0x80, 0x80, 0x80, 0x80 };
  static const guint8 padding708[] = { 0xfc, 0x80, 0x80, 0xf9, 0x00, 0x00 };
  static const guint8 content708[] = { 0xfc, 0x94, 0x2c, 0xf9, 0x00, 0x00 };
  struct
  {
    GstVideoCaptionType type;
    const guint8 *data;
    gsize size;
    const gchar *decoded;
  } cases[] = {
    {GST_VIDEO_CAPTION_TYPE_CEA608_RAW, padding608, 4,
        "padding only since pinned"},
    {GST_VIDEO_CAPTION_TYPE_CEA708_RAW, padding708, 6,
        "padding only since pinned"},
    {GST_VIDEO_CAPTION_TYPE_CEA708_RAW, content708, 6, NULL},
  };
  const PmPadProvider *p = pm_metadata_provider ();
  guint i;

  for (i = 0; i < G_N_ELEMENTS (cases); i++) {
    gpointer state = p->start (NULL, NULL);
    GstBuffer *b = gst_buffer_new ();
    PmMetaItems *items;

    gst_buffer_add_video_caption_meta (b, cases[i].type, cases[i].data,
        cases[i].size);
    p->buffer (state, b, 0, TRUE);
    items = p->take (state, GST_SECOND);
    g_assert_cmpstr (items->items[0].fields[3].key, ==, "decoded");
    g_assert_cmpint (items->items[0].fields[3].state, ==,
        cases[i].decoded ? PM_PRESENT : PM_ABSENT);
    g_assert_cmpstr (items->items[0].fields[3].value, ==, cases[i].decoded);
    pm_meta_items_free (items);
    gst_buffer_unref (b);
    p->stop (state);
  }
}

/* A pad without metadata: nothing at all. */
static void
test_none (void)
{
  const PmPadProvider *p = pm_metadata_provider ();
  gpointer state = p->start (NULL, NULL);
  GstBuffer *b = gst_buffer_new ();

  gst_buffer_add_video_meta (b, 0, GST_VIDEO_FORMAT_I420, 16, 16);
  p->buffer (state, b, 0, TRUE);
  g_assert_null (p->take (state, GST_SECOND));
  gst_buffer_unref (b);
  p->stop (state);
}

/* A stream that is metadata: format, rate, size, and how the newest
 * buffer starts (hex, or text). */
static gchar *
stream_message (const gchar * caps_text, const gchar ** data, guint n)
{
  const PmPadProvider *p = pm_metadata_stream_provider ();
  const PmPadDomain *d = pm_pad_domain (p->domain);
  GstCaps *caps = gst_caps_from_string (caps_text);
  gpointer state = p->start (caps, NULL), values;
  GString *json = g_string_new (NULL);
  guint i;

  g_assert_nonnull (state);
  for (i = 0; i < n; i++) {
    GstBuffer *b = gst_buffer_new_memdup (data[i], strlen (data[i]));

    p->buffer (state, b, (i + 1) * 40 * GST_MSECOND, TRUE);
    gst_buffer_unref (b);
  }
  values = p->take (state, (n + 1) * 40 * GST_MSECOND);
  d->write_values (json, values, (n + 1) * 40 * GST_MSECOND);
  d->free_values (values);
  /* Nothing new: nothing sent. */
  g_assert_null (p->take (state, GST_SECOND));
  p->stop (state);
  gst_caps_unref (caps);
  return g_string_free (json, FALSE);
}

static void
test_streams (void)
{
  const gchar *klv[] = { "\x06\x0e\x2b\x34\x02\x0b\x01\x01\x0e\x01"
        "\x03\x01\x01\x10\x10\x10\x81\x90 and more",
    "\x06\x0e\x2b\x34\x02\x0b\x01\x01\x0e\x01\x03\x01\x01\x10\x10"
        "\x10\x81\x91 and the rest"
  };
  const gchar *subs[] = { "Hello\ncaptions" };
  const PmPadProvider *p = pm_metadata_stream_provider ();
  GstCaps *video = gst_caps_from_string ("video/x-raw");
  gchar *json;

  json = stream_message ("meta/x-klv, parsed=(boolean)true", klv, 2);
  g_assert_cmpstr (json, ==, "\"items\":[{\"kind\":\"klv\",\"source\":\"stream meta/x-klv\",\"count\":2,"
      "\"recent\":2,\"recent_of\":2,\"seen_ago\":40000000,\"fields\":{"
      "\"format\":\"KLV\",\"rate\":\"25.0/s\",\"bytes\":\"31\","
      "\"start\":\"06 0e 2b 34 02 0b 01 01 0e 01 03 01 01 10 10 10"
      " 81 91 20 61 6e 64 20 74 68 65 20 72 65 73 74\","
      "\"key\":\"SMPTE label, not a known one\",\"decoded\":null}}],");
  g_free (json);
  /* MISB ST 0601's key, named. */
  {
    static const guint8 uas[20] = { 0x06, 0x0e, 0x2b, 0x34, 0x02, 0x0b, 0x01,
      0x01, 0x0e, 0x01, 0x03, 0x01, 0x01, 0x00, 0x00, 0x00, 0x02, 0x41, 0x42
    };
    GstCaps *klv_caps = gst_caps_from_string ("meta/x-klv");
    gpointer state = p->start (klv_caps, NULL);
    GstBuffer *b = gst_buffer_new_memdup (uas, sizeof (uas));
    PmMetaItems *items;

    p->buffer (state, b, 0, TRUE);
    items = p->take (state, GST_SECOND);
    g_assert_cmpstr (items->items[0].fields[4].key, ==, "key");
    g_assert_cmpstr (items->items[0].fields[4].value, ==,
        "MISB ST 0601 UAS Datalink");
    pm_meta_items_free (items);
    p->stop (state);
    gst_buffer_unref (b);
    gst_caps_unref (klv_caps);
  }
  json = stream_message ("text/x-raw, format=(string)utf8", subs, 1);
  g_assert_cmpstr (json, ==, "\"items\":[{\"kind\":\"subtitles\",\"source\":\"stream text/x-raw\","
      "\"count\":1,\"recent\":1,\"recent_of\":1,\"seen_ago\":40000000,"
      "\"fields\":{\"format\":\"plain text\",\"bytes\":\"14\","
      "\"text\":\"Hello captions\"}}],");
  g_free (json);
  /* Not a metadata stream. */
  g_assert_null (p->start (video, NULL));
  gst_caps_unref (video);
}

/* A meta type the provider does not know: shown by its name ("GstFooMetaAPI"
 * as "Foo"), with no fields. */
static gboolean
no_init (GstMeta * meta, gpointer params, GstBuffer * buffer)
{
  return TRUE;
}

static const GstMetaInfo *
own_meta (const gchar * api_name, const gchar * impl_name)
{
  static const gchar *tags[] = { NULL };
  GType api = gst_meta_api_type_register (api_name, tags);

  return gst_meta_register (api, impl_name, sizeof (GstMeta), no_init, NULL,
      NULL);
}

static void
test_other_kinds (void)
{
  const PmPadProvider *p = pm_metadata_provider ();
  gpointer state = p->start (NULL, NULL);
  GstBuffer *b = gst_buffer_new ();
  GstBuffer *buffers[1] = { b };
  gchar *json;

  gst_buffer_add_meta (b, own_meta ("GstPmSceneMetaAPI", "GstPmSceneMeta"),
      NULL);
  gst_buffer_add_meta (b, own_meta ("AppDepthMetaAPI", "AppDepthMeta"), NULL);
  json = message (buffers, 1, state);
  g_assert_nonnull (strstr (json, "{\"kind\":\"PmScene\",\"source\":"
          "\"GstPmSceneMeta\""));
  g_assert_nonnull (strstr (json, "{\"kind\":\"AppDepth\",\"source\":"
          "\"AppDepthMeta\""));
  g_free (json);
  gst_buffer_unref (b);
  p->stop (state);
}

/* Every AFD value and spec, and every caption type, by name. */
static void
test_names (void)
{
  static const struct
  {
    GstVideoAFDValue value;
    const gchar *meaning;
  } afd[] = {
    {GST_VIDEO_AFD_16_9_TOP_ALIGNED, "16:9 box, top"},
    {GST_VIDEO_AFD_14_9_TOP_ALIGNED, "14:9 box, top"},
    {GST_VIDEO_AFD_GREATER_THAN_16_9, "box wider than 16:9, centre"},
    {GST_VIDEO_AFD_4_3_FULL_16_9_FULL, "as the coded frame"},
    {GST_VIDEO_AFD_4_3_FULL_4_3_PILLAR, "4:3, centre"},
    {GST_VIDEO_AFD_16_9_LETTER_16_9_FULL, "16:9, centre"},
    {GST_VIDEO_AFD_14_9_LETTER_14_9_PILLAR, "14:9, centre"},
    {GST_VIDEO_AFD_4_3_FULL_14_9_CENTER, "4:3, protect 14:9"},
    {GST_VIDEO_AFD_16_9_LETTER_14_9_CENTER, "16:9, protect 14:9"},
    {GST_VIDEO_AFD_16_9_LETTER_4_3_CENTER, "16:9, protect 4:3"},
    {GST_VIDEO_AFD_UNAVAILABLE, "reserved"},
  };
  static const struct
  {
    GstVideoAFDSpec spec;
    const gchar *name;
  } specs[] = {
    {GST_VIDEO_AFD_SPEC_DVB_ETSI, "DVB"},
    {GST_VIDEO_AFD_SPEC_SMPTE_ST2016_1, "SMPTE ST 2016-1"},
  };
  static const struct
  {
    GstVideoCaptionType type;
    const gchar *name;
  } captions[] = {
    {GST_VIDEO_CAPTION_TYPE_CEA608_RAW, "CEA-608"},
    {GST_VIDEO_CAPTION_TYPE_CEA608_S334_1A, "CEA-608 (S334-1A)"},
    {GST_VIDEO_CAPTION_TYPE_CEA708_CDP, "CEA-708 (CDP)"},
  };
  const PmPadProvider *p = pm_metadata_provider ();
  guint8 cc[3] = { 0x00, 0x14, 0x2c };
  guint i;

  for (i = 0; i < G_N_ELEMENTS (afd) + G_N_ELEMENTS (specs) +
      G_N_ELEMENTS (captions); i++) {
    gpointer state = p->start (NULL, NULL);
    GstBuffer *b = gst_buffer_new ();
    GstBuffer *buffers[1] = { b };
    const gchar *want;
    gchar *json, *field;

    if (i < G_N_ELEMENTS (afd)) {
      gst_buffer_add_video_afd_meta (b, 0, GST_VIDEO_AFD_SPEC_ATSC_A53,
          afd[i].value);
      want = afd[i].meaning;
    } else if (i < G_N_ELEMENTS (afd) + G_N_ELEMENTS (specs)) {
      guint j = i - G_N_ELEMENTS (afd);

      gst_buffer_add_video_afd_meta (b, 0, specs[j].spec,
          GST_VIDEO_AFD_16_9_TOP_ALIGNED);
      want = specs[j].name;
    } else {
      guint j = i - G_N_ELEMENTS (afd) - G_N_ELEMENTS (specs);

      gst_buffer_add_video_caption_meta (b, captions[j].type, cc, sizeof (cc));
      want = captions[j].name;
    }
    json = message (buffers, 1, state);
    field = g_strdup_printf ("\"%s\"", want);
    if (strstr (json, field) == NULL)
      g_error ("%u: %s not in %s", i, field, json);
    g_free (field);
    g_free (json);
    gst_buffer_unref (b);
    p->stop (state);
  }
}

/* More kinds than it keeps, more fields than it shows, a value longer than
 * it keeps, more bytes than it shows: cut, nothing lost on the way. */
static void
test_limits (void)
{
  static const gchar *tags[] = { NULL };
  const PmPadProvider *p = pm_metadata_provider ();
  gpointer state = p->start (NULL, NULL);
  GstBuffer *b = gst_buffer_new ();
  GstBuffer *buffers[1] = { b };
  GstCustomMeta *custom;
  gchar *long_text = g_strnfill (5000, 'x');
  guint8 bytes[300] = { 0 };
  gchar *json, *at;
  guint i, items = 0;

  for (i = 0; i < 30; i++) {
    gchar *name = g_strdup_printf ("pm-many-%u", i);

    gst_meta_register_custom (name, tags, NULL, NULL, NULL);
    gst_buffer_add_custom_meta (b, name);
    g_free (name);
  }
  custom = gst_buffer_add_custom_meta (b, "pm-test-meta");
  gst_structure_set (gst_custom_meta_get_structure (custom), "a", G_TYPE_INT,
      1, "b", G_TYPE_INT, 2, "c", G_TYPE_INT, 3, "d", G_TYPE_INT, 4, "e",
      G_TYPE_INT, 5, NULL);
  json = message (buffers, 1, state);
  for (at = json; (at = strstr (at, "{\"kind\":")) != NULL; at++)
    items++;
  g_assert_cmpuint (items, ==, 24);
  g_assert_null (strstr (json, "pm-many-29"));
  g_free (json);
  gst_buffer_unref (b);
  p->stop (state);

  state = p->start (NULL, NULL);
  b = gst_buffer_new ();
  buffers[0] = b;
  custom = gst_buffer_add_custom_meta (b, "pm-test-meta");
  gst_structure_set (gst_custom_meta_get_structure (custom), "a", G_TYPE_INT,
      1, "b", G_TYPE_INT, 2, "c", G_TYPE_INT, 3, "d", G_TYPE_INT, 4, "e",
      G_TYPE_INT, 5, NULL);
  gst_buffer_add_video_caption_meta (b, GST_VIDEO_CAPTION_TYPE_CEA608_RAW,
      bytes, sizeof (bytes));
  json = message (buffers, 1, state);
  g_assert_nonnull (strstr (json, "\"d\":\"4\"}"));
  g_assert_null (strstr (json, "\"e\":"));
  g_assert_nonnull (strstr (json, "00 00 …\""));
  g_free (json);
  gst_buffer_unref (b);
  p->stop (state);

  /* A field value over 4 KB: kept up to 4 KB. */
  state = p->start (NULL, NULL);
  b = gst_buffer_new ();
  buffers[0] = b;
  custom = gst_buffer_add_custom_meta (b, "pm-test-meta");
  gst_structure_set (gst_custom_meta_get_structure (custom), "note",
      G_TYPE_STRING, long_text, NULL);
  json = message (buffers, 1, state);
  /* Sent whole the first time: 4096 of them, not one more. */
  g_assert_nonnull (strstr (json, long_text + 5000 - 4096));
  g_assert_null (strstr (json, long_text + 5000 - 4097));
  g_free (json);
  gst_buffer_unref (b);
  p->stop (state);
  g_free (long_text);
}

int
main (int argc, char **argv)
{
  static const gchar *tags[] = { NULL };

  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  gst_meta_register_custom ("pm-test-meta", tags, NULL, NULL, NULL);
  g_test_add_func ("/meta/kinds", test_kinds);
  g_test_add_func ("/meta/stays", test_stays);
  g_test_add_func ("/meta/none", test_none);
  g_test_add_func ("/meta/long-value", test_long_value);
  g_test_add_func ("/meta/caption-padding", test_caption_padding);
  g_test_add_func ("/meta/streams", test_streams);
  g_test_add_func ("/meta/other-kinds", test_other_kinds);
  g_test_add_func ("/meta/names", test_names);
  g_test_add_func ("/meta/limits", test_limits);
  return g_test_run ();
}
