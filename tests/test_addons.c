/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <glib/gstdio.h>
#include <string.h>
#include <gst/video/video.h>

#include "pmaddons.h"
#include "pmtransport.h"
#include "addon_layout.h"

extern const gsize pm_layout_addon[];
extern const guint pm_layout_addon_api;
static const gsize layout_core[] = { PM_LAYOUT };

static GString *said;

static void
keep_message (const gchar * text)
{
  g_string_append (said, text);
}

/* A folder with copies of these modules (a name ending in "broken": a
 * file that is no library), loaded alone; what was printed. */
static const gchar *
load (const gchar * const *modules, const gchar * const *prefer)
{
  gchar *dir = g_dir_make_tmp ("pm-addons-XXXXXX", NULL);
  guint i;

  for (i = 0; modules[i]; i++) {
    gchar *base = g_path_get_basename (modules[i]);
    gchar *to = g_build_filename (dir, base, NULL);
    gchar *data = NULL;
    gsize len = 0;

    if (g_str_has_suffix (modules[i], "broken")) {
      g_free (to);
      to = g_strconcat (dir, G_DIR_SEPARATOR_S "broken",
          strrchr (ADDON_A, '.'), NULL);
      data = g_strdup ("not a library");
      len = strlen (data);
    } else {
      g_assert_true (g_file_get_contents (modules[i], &data, &len, NULL));
    }
    g_assert_true (g_file_set_contents (to, data, len, NULL));
    g_free (data);
    g_free (to);
    g_free (base);
  }
  g_string_truncate (said, 0);
  pm_addons_reset_for_tests (dir, prefer);
  /* The modules stay loaded; their files can go. */
  for (i = 0; modules[i]; i++) {
    gchar *base = g_path_get_basename (modules[i]);
    gchar *path = g_str_has_suffix (modules[i], "broken") ?
        g_strconcat (dir, G_DIR_SEPARATOR_S "broken",
        strrchr (ADDON_A, '.'), NULL) : g_build_filename (dir, base, NULL);

    g_remove (path);
    g_free (path);
    g_free (base);
  }
  g_rmdir (dir);
  g_free (dir);
  return said->str;
}

static void
test_layout (void)
{
  guint i;

  g_assert_cmpuint (G_N_ELEMENTS (layout_core), >, 60);
  for (i = 0; i < G_N_ELEMENTS (layout_core); i++)
    if (pm_layout_addon[i] != layout_core[i])
      g_error ("addon.h and the core differ at item %u of PM_LAYOUT: %"
          G_GSIZE_FORMAT " and %" G_GSIZE_FORMAT, i, pm_layout_addon[i],
          layout_core[i]);
  g_assert_cmpuint (pm_layout_addon_api, ==, PM_ADDON_API_VERSION);
}

static void
test_builtin (void)
{
  gchar *json;

  pm_addons_reset_for_tests (NULL, NULL);
  g_assert_cmpstr (pm_addons_pad_provider ("audio")->name, ==,
      "levels-stereo");
  g_assert_cmpstr (pm_addons_pad_provider ("video")->name, ==, "picture");
  g_assert_null (pm_addons_pad_provider ("nothing"));
  json = pm_addons_json ();
  g_assert_cmpstr (json, ==, "{\"audio\":{\"provider\":\"levels-stereo\","
      "\"version\":\"1.0.0\",\"module\":null},\"video\":{\"provider\":"
      "\"picture\",\"version\":\"1.0.0\",\"module\":null},\"metadata\":[{"
      "\"provider\":\"metadata\",\"version\":\"1.0.0\",\"module\":null},{"
      "\"provider\":\"metadata-stream\",\"version\":\"1.0.0\",\"module\":"
      "null}],"
      "\"rtp\":{"
      "\"provider\":\"rtp\",\"version\":\"1.0.0\",\"module\":null},\"srt\":{"
      "\"provider\":\"srt\",\"version\":\"1.0.0\",\"module\":null}}");
  g_free (json);
}

/* What the audio provider in use measures for 3 buffers, written by the
 * core. */
static gchar *
audio_values (void)
{
  const PmPadProvider *p = pm_addons_pad_provider ("audio");
  const PmPadDomain *d = pm_pad_domain (p->domain);
  GstCaps *caps = gst_caps_from_string ("audio/x-raw,format=S16LE,"
      "rate=48000,channels=1,layout=interleaved");
  gpointer state = p->start (caps, NULL);
  GstBuffer *buf = gst_buffer_new_and_alloc (960);
  GString *json = g_string_new (NULL);
  gpointer format, values;
  guint i;

  gst_buffer_memset (buf, 0, 0, 960);
  for (i = 0; i < 3; i++)
    p->buffer (state, buf, i * 10 * GST_MSECOND, TRUE);
  format = p->describe (state);
  values = p->take (state, 30 * GST_MSECOND);
  d->write_format (json, format);
  d->write_values (json, values, 30 * GST_MSECOND);
  d->free_format (format);
  d->free_values (values);
  p->stop (state);
  gst_buffer_unref (buf);
  gst_caps_unref (caps);
  return g_string_free (json, FALSE);
}

static void
test_replace (void)
{
  const gchar *modules[] = { ADDON_A, NULL };
  const gchar *out = load (modules, NULL);
  GstElement *sink = gst_element_factory_make ("fakesink", NULL);
  gchar *json, *values;
  const PmElementProvider *e;

  g_assert_nonnull (strstr (out, "add-on dummy-a 0.1"));
  g_assert_nonnull (strstr (out, "audio: levels-dummy 1.0.0 (add-on "
          "dummy-a 0.1, replaces levels-stereo)"));
  g_assert_cmpstr (pm_addons_pad_provider ("audio")->name, ==,
      "levels-dummy");
  g_assert_cmpstr (pm_addons_pad_provider ("video")->name, ==, "picture");
  /* A module's element provider first, the built-in ones after. */
  e = pm_addons_element_provider (0);
  g_assert_cmpstr (e->name, ==, "rtp-fake");
  g_assert_nonnull (pm_addons_element_provider (2));
  g_assert_null (pm_addons_element_provider (3));
  g_assert_cmpint (pm_transport_kind (sink), ==, PM_TRANSPORT_RTP);
  gst_object_unref (sink);

  values = audio_values ();
  g_assert_cmpstr (values, ==, "\"format\":\"S16LE\",\"rate\":48000,"
      "\"channels\":1,\"interleaved\":true,\"positions\":[\"mono\"],"
      "\"shown\":1,\"levels\":[{\"peak\":[-1.00],\"rms\":[-3.00],"
      "\"clipped\":0,\"clipped_total\":0,\"silent_for\":null,"
      "\"digital_silence\":false}],");
  g_free (values);
  json = pm_addons_json ();
  g_assert_nonnull (strstr (json, "\"audio\":{\"provider\":\"levels-dummy\","
          "\"version\":\"1.0.0\",\"module\":\"dummy-a 0.1\"}"));
  g_assert_nonnull (strstr (json, "\"rtp\":{\"provider\":\"rtp-fake\""));
  g_free (json);
}

/* The user's choice wins over a module's replaces. */
static void
test_choice (void)
{
  const gchar *modules[] = { ADDON_A, NULL };
  const gchar *stereo[] = { "levels-stereo", NULL };

  load (modules, stereo);
  g_assert_cmpstr (pm_addons_pad_provider ("audio")->name, ==,
      "levels-stereo");
}

static void
test_version (void)
{
  const gchar *modules[] = { ADDON_B, ADDON_A, NULL };
  gchar *values;

  load (modules, NULL);
  g_assert_cmpuint (pm_addons_pad_provider ("audio")->version, ==,
      PM_VERSION (1, 2, 0));
  values = audio_values ();
  g_assert_nonnull (strstr (values, "\"peak\":[-1.00]"));
  g_free (values);
}

static void
test_two (void)
{
  const gchar *modules[] = { ADDON_C, NULL };
  const gchar *stereo[] = { "levels-stereo", NULL };
  const gchar *out = load (modules, NULL);

  g_assert_cmpstr (pm_addons_pad_provider ("audio")->name, ==,
      "levels-other");
  g_assert_nonnull (strstr (out, "audio: 2 providers, using levels-other; "
          "choose with addons=NAME"));
  out = load (modules, stereo);
  g_assert_cmpstr (pm_addons_pad_provider ("audio")->name, ==,
      "levels-stereo");
  g_assert_null (strstr (out, "2 providers"));
}

/* A collecting domain: the module's rows next to the built-in ones. */
static void
test_collecting (void)
{
  const gchar *modules[] = { ADDON_M, NULL };
  const PmPadProvider *p;
  const PmPadDomain *d;
  GstBuffer *b = gst_buffer_new ();
  GstVideoTimeCode tc;
  GString *json = g_string_new (NULL);
  gpointer state, values;
  gchar *hello;

  load (modules, NULL);
  p = pm_addons_pad_provider ("metadata");
  d = pm_pad_domain (p->domain);
  g_assert_cmpstr (p->name, ==, "combined");
  hello = pm_addons_json ();
  g_assert_nonnull (strstr (hello, "\"metadata\":[{\"provider\":"
          "\"caption-text\",\"version\":\"1.0.0\",\"module\":\"dummy-m 0.1\"},"
          "{\"provider\":\"metadata\""));
  g_free (hello);

  gst_video_time_code_init (&tc, 25, 1, NULL, 0, 10, 0, 0, 0, 0);
  gst_buffer_add_video_time_code_meta (b, &tc);
  gst_video_time_code_clear (&tc);
  state = p->start (NULL, NULL);
  p->buffer (state, b, GST_SECOND, TRUE);
  values = p->take (state, GST_SECOND);
  d->write_values (json, values, GST_SECOND);
  g_assert_cmpstr (json->str, ==, "\"items\":[{\"kind\":\"caption-text\","
      "\"count\":1,\"recent\":0,\"recent_of\":0,\"seen_ago\":0,\"fields\":"
      "{\"text\":\"Hello\",\"language\":null}},{\"kind\":\"timecode\","
      "\"source\":\"GstVideoTimeCodeMeta\","
      "\"count\":1,\"recent\":1,\"recent_of\":1,\"seen_ago\":0,\"fields\":"
      "{\"timecode\":\"10:00:00:00\",\"rate\":\"25\",\"drop_frame\":\"no\"}}],");
  d->free_values (values);
  g_assert_null (p->take (state, 2 * GST_SECOND));
  p->stop (state);
  g_string_free (json, TRUE);
  gst_buffer_unref (b);
}

static void
test_refused (void)
{
  const gchar *modules[] = { ADDON_O, ADDON_X, ADDON_NONE, "broken", NULL };
  const gchar *out = load (modules, NULL);

  g_assert_cmpstr (pm_addons_pad_provider ("audio")->name, ==,
      "levels-stereo");
  g_assert_nonnull (strstr (out, "built for add-on API version 2, this is "
          "1"));
  g_assert_nonnull (strstr (out, "a pad provider was refused"));
  g_assert_nonnull (strstr (out, "not an add-on module (no "
          "pm_addon_module_info)"));
  g_assert_nonnull (strstr (out, "add-on broken"));
  g_assert_nonnull (strstr (out, " not loaded: "));
}

static void
test_none (void)
{
  const gchar *modules[] = { ADDON_A, NULL };

  load (modules, NULL);
  pm_addons_reset_for_tests (NULL, NULL);
  g_assert_cmpstr (pm_addons_pad_provider ("audio")->name, ==,
      "levels-stereo");
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  g_test_init (&argc, &argv, NULL);
  said = g_string_new (NULL);
  g_set_printerr_handler (keep_message);
  g_test_add_func ("/addons/layout", test_layout);
  g_test_add_func ("/addons/builtin", test_builtin);
  g_test_add_func ("/addons/replace", test_replace);
  g_test_add_func ("/addons/choice", test_choice);
  g_test_add_func ("/addons/version", test_version);
  g_test_add_func ("/addons/two", test_two);
  g_test_add_func ("/addons/collecting", test_collecting);
  g_test_add_func ("/addons/refused", test_refused);
  g_test_add_func ("/addons/none", test_none);
  return g_test_run ();
}
