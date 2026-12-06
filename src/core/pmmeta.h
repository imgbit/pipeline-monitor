/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_META_H__
#define __PM_META_H__

#include "pmdomain.h"

G_BEGIN_DECLS

/* Fills "metadata": what the pad's buffers carry (GstMeta). */
const PmPadProvider *pm_metadata_provider (void);
/* Fills "metadata" for streams that are metadata (KLV, ID3, ONVIF,
 * captions or subtitles as a stream). */
const PmPadProvider *pm_metadata_stream_provider (void);

G_END_DECLS

#endif /* __PM_META_H__ */
