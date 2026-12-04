/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* A library that is no add-on module. */
#ifdef _WIN32
__declspec(dllexport)
#endif
int pm_not_an_addon (void);

int
pm_not_an_addon (void)
{
  return 1;
}
