/* SPDX-FileCopyrightText: 2026 Łukasz Huńczak */
/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Every structure's size and every field's offset, in one list; expanded
 * once with addon.h and once with the core's headers. */
#define S(t) sizeof (t)
#define O(t, f) G_STRUCT_OFFSET (t, f)
#define PM_LAYOUT \
  S (PmPadProvider), O (PmPadProvider, name), O (PmPadProvider, version), \
  O (PmPadProvider, domain), O (PmPadProvider, replaces), \
  O (PmPadProvider, start), O (PmPadProvider, stop), \
  O (PmPadProvider, buffer), O (PmPadProvider, describe), \
  O (PmPadProvider, take), \
  S (PmElementProvider), O (PmElementProvider, name), \
  O (PmElementProvider, version), O (PmElementProvider, domain), \
  O (PmElementProvider, replaces), O (PmElementProvider, matches), \
  O (PmElementProvider, read), \
  S (PmLevelsFormat), O (PmLevelsFormat, format), O (PmLevelsFormat, rate), \
  O (PmLevelsFormat, channels), O (PmLevelsFormat, interleaved), \
  O (PmLevelsFormat, positions), O (PmLevelsFormat, shown), \
  S (PmAudioLevel), O (PmAudioLevel, peak_db), O (PmAudioLevel, rms_db), \
  O (PmAudioLevel, clipped), O (PmAudioLevel, clipped_total), \
  O (PmAudioLevel, silent_since), O (PmAudioLevel, digital_silence), \
  S (PmLevels), O (PmLevels, shown), O (PmLevels, levels), \
  S (PmPictureFormat), O (PmPictureFormat, format), \
  O (PmPictureFormat, width), O (PmPictureFormat, height), \
  S (PmPicture), O (PmPicture, width), O (PmPicture, height), \
  O (PmPicture, rgb), O (PmPicture, pts), O (PmPicture, brightness_avg), \
  O (PmPicture, brightness_max), O (PmPicture, black), \
  O (PmPicture, unchanged_since), \
  S (PmSrtLink), O (PmSrtLink, packets), O (PmSrtLink, lost), \
  O (PmSrtLink, retransmitted), O (PmSrtLink, dropped), \
  O (PmSrtLink, latency_ms), O (PmSrtLink, rtt_ms), O (PmSrtLink, rate_mbps), \
  S (PmSrtStats), O (PmSrtStats, receive), O (PmSrtStats, n_links), \
  O (PmSrtStats, links), \
  S (PmRtpStats), O (PmRtpStats, pushed), O (PmRtpStats, lost), \
  O (PmRtpStats, late), O (PmRtpStats, duplicates), O (PmRtpStats, jitter), \
  O (PmRtpStats, rtx_requests), O (PmRtpStats, rtx_success), \
  O (PmRtpStats, rtx_rtt), \
  S (PmWebRtcStream), O (PmWebRtcStream, send), O (PmWebRtcStream, media), \
  O (PmWebRtcStream, codec), O (PmWebRtcStream, packets), \
  O (PmWebRtcStream, bytes), O (PmWebRtcStream, lost), \
  O (PmWebRtcStream, discarded), O (PmWebRtcStream, duplicated), \
  O (PmWebRtcStream, nack), O (PmWebRtcStream, pli), O (PmWebRtcStream, fir), \
  O (PmWebRtcStream, bitrate), O (PmWebRtcStream, fraction_lost), \
  O (PmWebRtcStream, jitter_ms), O (PmWebRtcStream, rtt_ms), \
  S (PmWebRtcStats), O (PmWebRtcStats, connection), O (PmWebRtcStats, ice), \
  O (PmWebRtcStats, dtls), O (PmWebRtcStats, local), \
  O (PmWebRtcStats, remote), O (PmWebRtcStats, protocol), \
  O (PmWebRtcStats, rtt_ms), O (PmWebRtcStats, n_streams), \
  O (PmWebRtcStats, streams), \
  S (PmState), \
  S (PmMetaField), O (PmMetaField, key), O (PmMetaField, state), \
  O (PmMetaField, value), \
  S (PmMetaItem), O (PmMetaItem, kind), O (PmMetaItem, count), \
  O (PmMetaItem, recent), O (PmMetaItem, recent_of), \
  O (PmMetaItem, last_seen), O (PmMetaItem, n_fields), \
  O (PmMetaItem, fields), O (PmMetaItem, source), \
  S (PmMetaItems), O (PmMetaItems, n_items), O (PmMetaItems, items), \
  S (PmAddonInfo), O (PmAddonInfo, api_version), O (PmAddonInfo, name), \
  O (PmAddonInfo, version), O (PmAddonInfo, pad_providers), \
  O (PmAddonInfo, element_providers)
