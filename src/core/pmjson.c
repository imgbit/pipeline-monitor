/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include "pmjson.h"

#include <string.h>

/* A message: {"type","protocol","time"} followed by the members of body,
 * a JSON object (or NULL for none). time: µs since 1970. */
gchar *
pm_json_message (const gchar * type, const gchar * body)
{
  gboolean members = body != NULL && body[0] == '{' && body[1] != '}';

  return g_strdup_printf ("{\"type\":\"%s\",\"protocol\":%d,\"time\":%"
      G_GINT64_FORMAT "%s%s", type, PM_PROTOCOL, g_get_real_time (),
      members ? "," : "}", members ? body + 1 : "");
}

/* Appends str as a JSON string, or null. Text that is not valid UTF-8
 * (GStreamer does not enforce it everywhere) gets replacement characters:
 * the WebSocket only carries valid UTF-8. */
void
pm_json_append_string (GString * json, const gchar * str)
{
  gchar *valid = NULL;
  const guchar *p;

  if (str == NULL) {
    g_string_append (json, "null");
    return;
  }
  if (!g_utf8_validate (str, -1, NULL))
    str = valid = g_utf8_make_valid (str, -1);

  g_string_append_c (json, '"');
  for (p = (const guchar *) str; *p != '\0'; p++) {
    switch (*p) {
      case '"':
        g_string_append (json, "\\\"");
        break;
      case '\\':
        g_string_append (json, "\\\\");
        break;
      case '\n':
        g_string_append (json, "\\n");
        break;
      case '\r':
        g_string_append (json, "\\r");
        break;
      case '\t':
        g_string_append (json, "\\t");
        break;
      default:
        if (*p < 0x20)
          g_string_append_printf (json, "\\u%04x", *p);
        else
          g_string_append_c (json, *p);
        break;
    }
  }
  g_string_append_c (json, '"');
  g_free (valid);
}

/* Appends "key":value, with null for G_MAXUINT64. */
void
pm_json_append_value (GString * json, const gchar * key, guint64 value)
{
  if (value == G_MAXUINT64)
    g_string_append_printf (json, "\"%s\":null,", key);
  else
    g_string_append_printf (json, "\"%s\":%" G_GUINT64_FORMAT ",", key,
        value);
}

/* Appends "key":"value", with null for NULL. */
void
pm_json_append_member_string (GString * json, const gchar * key,
    const gchar * value)
{
  g_string_append_printf (json, "\"%s\":", key);
  pm_json_append_string (json, value);
  g_string_append_c (json, ',');
}

/* Ends an object or array built from "member," parts. */
void
pm_json_close (GString * json, gchar end)
{
  if (json->str[json->len - 1] == ',')
    json->str[json->len - 1] = end;
  else
    g_string_append_c (json, end);
}

/* json-glib keeps whole numbers as gint64: a number above G_MAXINT64 (as
 * GST_CLOCK_TIME_NONE, 18446744073709551615) would come back clipped. Such
 * numbers travel through it as marked strings instead. */
#define BIG_MARK "\\u0001u64:"

static gboolean
too_big (const gchar * digits, gsize n)
{
  return n > 19 || (n == 19 && strncmp (digits, "9223372036854775807",
          19) > 0);
}

gchar *
pm_json_protect_big (const gchar * text)
{
  GString *out = g_string_sized_new (strlen (text) + 16);
  gboolean in_string = FALSE;
  const gchar *p = text;

  while (*p != '\0') {
    if (in_string) {
      if (*p == '\\' && p[1] != '\0') {
        g_string_append_len (out, p, 2);
        p += 2;
        continue;
      }
      if (*p == '"')
        in_string = FALSE;
      g_string_append_c (out, *p++);
    } else if (*p == '"') {
      in_string = TRUE;
      g_string_append_c (out, *p++);
    } else if (g_ascii_isdigit (*p) || *p == '-') {
      const gchar *start = p;
      gboolean plain = *p != '-';

      /* strchr also finds the terminating '\0': checked first. */
      while (*p != '\0' && (g_ascii_isdigit (*p) || strchr ("-+.eE", *p))) {
        if (!g_ascii_isdigit (*p))
          plain = FALSE;
        p++;
      }
      if (plain && too_big (start, p - start)) {
        g_string_append (out, "\"" BIG_MARK);
        g_string_append_len (out, start, p - start);
        g_string_append_c (out, '"');
      } else {
        g_string_append_len (out, start, p - start);
      }
    } else {
      g_string_append_c (out, *p++);
    }
  }
  return g_string_free (out, FALSE);
}

gchar *
pm_json_restore_big (const gchar * text)
{
  static GRegex *regex;
  gchar *restored;

  /* Raw: json-glib may write bytes that are not UTF-8. */
  if (g_once_init_enter (&regex)) {
    GRegex *r = g_regex_new ("\"\\\\u0001u64:([0-9]+)\"", G_REGEX_RAW, 0,
        NULL);

    g_once_init_leave (&regex, r);
  }
  restored = g_regex_replace (regex, text, -1, 0, "\\1", 0, NULL);
  return restored != NULL ? restored : g_strdup (text);
}

const gchar *
pm_json_big_digits (const gchar * value)
{
  return value != NULL && g_str_has_prefix (value, "\x01u64:") ?
      value + 5 : NULL;
}
