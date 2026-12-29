/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_SYNC_SRC_H__
#define __PM_SYNC_SRC_H__

#include <gst/gst.h>

G_BEGIN_DECLS

/* pmsyncsrc: the A/V sync test signal on two pads, "video" (black, a white
 * frame at each event) and "audio" (silence, a beep at each event). */
#define PM_TYPE_SYNC_SRC (pm_sync_src_get_type ())
G_DECLARE_FINAL_TYPE (PmSyncSrc, pm_sync_src, PM, SYNC_SRC, GstBin)

G_END_DECLS

#endif /* __PM_SYNC_SRC_H__ */
