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
    "{\"kind\":\"timecode\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"timecode\":\"01:02:03;04\","
    "\"rate\":\"30000/1001\",\"drop_frame\":\"yes\"}},"
    "{\"kind\":\"captions\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"type\":\"CEA-708 (cc_data)\","
    "\"bytes\":\"4\"}},"
    "{\"kind\":\"afd\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"value\":\"2\",\"meaning\":"
    "\"16:9 box, top\",\"spec\":\"ATSC A/53\",\"field\":\"0\"}},"
    "{\"kind\":\"bar\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"bars\":\"letterbox\",\"sizes\":"
    "\"140, 940\",\"field\":\"0\"}},"
    "{\"kind\":\"sei-unregistered\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"uuid\":"
    "\"dc45e9bd-e6d9-48b7-962c-d820d923eeef\",\"bytes\":\"15\",\"text\":"
    "\"x264 - core 164\"}},"
    "{\"kind\":\"reference-timestamp\",\"count\":1,\"recent\":1,"
    "\"recent_of\":2,\"seen_ago\":900000000,\"fields\":{\"reference\":"
    "\"timestamp/x-ntp\",\"timestamp\":\"0:00:05.000000000\"}},"
    "{\"kind\":\"net-address\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"from\":\"192.168.1.20:5004\"}},"
    "{\"kind\":\"region-of-interest\",\"count\":1,\"recent\":1,"
    "\"recent_of\":2,\"seen_ago\":900000000,\"fields\":{\"type\":\"face\"}},"
    "{\"kind\":\"protection\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"scheme\":\"application/x-cenc\","
    "\"system\":\"edef8ba9-79d6-4ace-a3c8-27dcd51d21ed\"}},"
    "{\"kind\":\"pm-test-meta\",\"count\":1,\"recent\":1,\"recent_of\":2,"
    "\"seen_ago\":900000000,\"fields\":{\"custom\":"
    "\"pm-test-meta, scene=(int)7;\"}}],";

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
  g_assert_cmpstr (json, ==, "\"items\":[{\"kind\":\"sei-unregistered\","
      "\"count\":1,\"recent\":0,\"recent_of\":2,\"seen_ago\":900000000,"
      "\"fields\":{\"uuid\":\"dc45e9bd-e6d9-48b7-962c-d820d923eeef\","
      "\"bytes\":\"2\"}}],");
  g_free (json);
  gst_buffer_unref (first);
  gst_buffer_unref (plain);
  p->stop (state);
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
  return g_test_run ();
}
