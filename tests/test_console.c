/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* Windows only: pipeline-monitor status in a real console shows text that
 * is not ASCII as it is, not in the console's code page.
 * Usage: test_console PIPELINE-MONITOR */

#include <glib.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

/* "naïve × µs" in UTF-8, written so that any compiler reads it alike. */
#define SAMPLE "na\xc3\xafve \xc3\x97 \xc2\xb5s"

int
main (int argc, char **argv)
{
  gchar *dir, *file, *command;
  gunichar2 *wide;
  STARTUPINFOW si = { sizeof (si) };
  PROCESS_INFORMATION pi;
  CONSOLE_SCREEN_BUFFER_INFO info;
  HANDLE screen;
  DWORD cells, read;
  COORD origin = { 0, 0 };
  WCHAR *chars;
  gchar *shown;
  gboolean found;

  if (argc != 2) {
    g_printerr ("usage: test_console PIPELINE-MONITOR\n");
    return 2;
  }

  dir = g_dir_make_tmp ("pm-console-XXXXXX", NULL);
  file = g_build_filename (dir, "console.jsonl", NULL);
  g_assert_true (g_file_set_contents (file,
          "{\"format\":\"pipeline-monitor-recording\",\"version\":1,"
          "\"protocol\":1,\"kind\":\"recording\",\"started\":1,"
          "\"hello\":{\"version\":\"0\",\"gstreamer\":\"1\","
          "\"program\":\"p\",\"pid\":1}}\n"
          "{\"type\":\"log\",\"protocol\":1,\"time\":2,\"entries\":[{\"id\":1,"
          "\"level\":\"warning\",\"source\":\"message\",\"text\":\"" SAMPLE
          "\",\"count\":1,\"first\":2,\"last\":2}]}\n", -1, NULL));

  /* A console of our own, which the command writes to: its standard
   * handles are the console's, not the test's (redirected by the test
   * runner). */
  FreeConsole ();
  g_assert_true (AllocConsole ());
  {
    SECURITY_ATTRIBUTES sa = { sizeof (sa), NULL, TRUE };
    HANDLE out = CreateFileW (L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    HANDLE in = CreateFileW (L"CONIN$", GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);

    g_assert_true (out != INVALID_HANDLE_VALUE);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    si.hStdInput = in;
  }
  command = g_strdup_printf ("\"%s\" status \"%s\" --log", argv[1], file);
  wide = g_utf8_to_utf16 (command, -1, NULL, NULL, NULL);
  g_assert_true (CreateProcessW (NULL, wide, NULL, NULL, TRUE, 0, NULL,
          NULL, &si, &pi));
  WaitForSingleObject (pi.hProcess, 20000);
  CloseHandle (pi.hProcess);
  CloseHandle (pi.hThread);

  screen = CreateFileW (L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
  g_assert_true (screen != INVALID_HANDLE_VALUE);
  g_assert_true (GetConsoleScreenBufferInfo (screen, &info));
  cells = (DWORD) info.dwSize.X * (DWORD) (info.dwCursorPosition.Y + 1);
  chars = g_new0 (WCHAR, cells + 1);
  g_assert_true (ReadConsoleOutputCharacterW (screen, chars, cells, origin,
          &read));
  shown = g_utf16_to_utf8 ((gunichar2 *) chars, read, NULL, NULL, NULL);
  found = shown != NULL && strstr (shown, SAMPLE) != NULL;
  FreeConsole ();

  if (!found) {
    /* The output, to see what came out instead. */
    gchar *text = g_strdup_printf ("console shows: %s\n", shown ? shown :
        "(nothing)");

    g_file_set_contents (g_build_filename (g_get_tmp_dir (),
            "pm-console-shown.txt", NULL), text, -1, NULL);
    fprintf (stderr, "%s", text);
  }
  g_unlink (file);
  g_rmdir (dir);
  return found ? 0 : 1;
}
