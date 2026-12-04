/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_ADDONS_H__
#define __PM_ADDONS_H__

#include "pmdomain.h"

G_BEGIN_DECLS

/* The providers in use: built in, and from add-on modules. The registry is
 * set up once (pm_addons_load, else on first use with built-ins only) and
 * only read afterwards. */

/* What a module gives (laid out as in addon.h; the core never includes
 * that header: a test checks both agree). */
typedef struct
{
  gsize size;
  guint api_version;
  const gchar *name;
  const gchar *version;
  const PmPadProvider *const *pad_providers;
  const PmElementProvider *const *element_providers;
} PmAddonInfo;

#define PM_ADDON_API_VERSION 1
#define PM_ADDON_INFO "pm_addon_module_info"
typedef const PmAddonInfo *(*PmAddonInfoFunc) (void);

/* The installed add-ons folder (else the one built in). */
void pm_addons_set_installed_dir (const gchar * dir);

/* Loads the modules of the installed add-ons folder and PM_ADDONS_PATH (not
 * with modules FALSE: addons=none), then chooses a provider for each
 * domain; prefer: provider names the user chose (addons=NAME), or NULL.
 * Prints what was loaded or refused when there are modules. Once. */
void pm_addons_load (gboolean modules, const gchar * const *prefer);

/* The provider filling a pad domain, or NULL. */
const PmPadProvider *pm_addons_pad_provider (const gchar * domain);
/* The element providers in use (modules' first); NULL after the last. */
const PmElementProvider *pm_addons_element_provider (guint index);

/* {"audio":{"provider":…,"version":"1.0.0","module":null|"name 1.0"},…}
 * for hello. */
gchar *pm_addons_json (void);

/* For tests: forget everything and load from dir only. */
void pm_addons_reset_for_tests (const gchar * dir,
    const gchar * const *prefer);

G_END_DECLS

#endif /* __PM_ADDONS_H__ */
