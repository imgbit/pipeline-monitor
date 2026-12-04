/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The structures' layout as a module sees them (addon.h); test_addons
 * compares it with the core's. */
#include <pipeline-monitor/addon.h>
#include "addon_layout.h"

const gsize pm_layout_addon[] = { PM_LAYOUT };
const guint pm_layout_addon_api = PM_ADDON_API_VERSION;
