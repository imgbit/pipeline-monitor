/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef __PM_AUDIO_H__
#define __PM_AUDIO_H__

#include <gst/gst.h>
#include <gst/audio/audio.h>

#include "pmdomain.h"

G_BEGIN_DECLS

/* Channels measured: every one, up to this many. */
#define PM_AUDIO_MAX_CHANNELS 256
/* Below this RMS for PM_AUDIO_SILENT_AFTER, a channel is silent. */
#define PM_AUDIO_SILENT_DB (-60.0)
#define PM_AUDIO_SILENT_AFTER (2 * GST_SECOND)

/* One channel over some samples; values are scaled to full scale 1.0. */
typedef struct
{
  gdouble peak;
  gdouble sum_squares;
  guint64 samples;
  guint64 clipped;
  /* Samples that were not exactly 0. */
  guint64 nonzero;
} PmAudioSum;

typedef struct _PmAudioMeter PmAudioMeter;

/* NULL, with a reason (or NULL reason when there is nothing to say), when
 * the caps are not raw audio in system memory. */
PmAudioMeter *pm_audio_meter_new (GstCaps * caps, gchar ** reason);
void pm_audio_meter_free (PmAudioMeter * meter);

const GstAudioInfo *pm_audio_meter_info (PmAudioMeter * meter);
guint pm_audio_meter_shown (PmAudioMeter * meter);

/* Sums of one buffer per shown channel, without touching the meter's
 * state: call it outside any lock, then pm_audio_meter_add. */
gboolean pm_audio_measure (const GstAudioInfo * info, guint shown,
    GstBuffer * buffer, PmAudioSum * sums);
void pm_audio_meter_add (PmAudioMeter * meter, const PmAudioSum * sums);

/* Ends the window at NOW: fills one level per shown channel and starts
 * the next window. FALSE if no samples arrived in it. */
gboolean pm_audio_meter_take (PmAudioMeter * meter, GstClockTime now,
    PmAudioLevel * levels);

gdouble pm_audio_db (gdouble value);

/* A channel's short name ("FL", "LFE"; else its number, written in buf of
 * 16 bytes). */
const gchar *pm_audio_channel_label (GstAudioChannelPosition position,
    guint index, gchar * buf);
/* The other channel of its pair (FL-FR, RL-RR...; without positions 1-2,
 * 3-4...), or -1 (C, LFE, mono, an odd one out). */
gint pm_audio_channel_partner (const GstAudioInfo * info, guint c);

/* Fills the audio levels domain: every channel (up to
 * PM_AUDIO_MAX_CHANNELS). Named "levels-stereo" from when it measured two:
 * the name is how add-ons and addons= refer to it. */
const PmPadProvider *pm_levels_stereo_provider (void);

G_END_DECLS

#endif /* __PM_AUDIO_H__ */
