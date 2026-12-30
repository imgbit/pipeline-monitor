# A/V sync

pipeline-monitor measures how far apart audio and video play, with a test
signal: a white frame and a beep made at the same moment, again and again at
irregular gaps (1 to 2.5 s). Found again at the sinks, the difference between
the flash and the beep is the offset: what the timestamps say and what the
pipeline does with them, all of it.

## In your own pipeline

Put the test signal, `pmsyncsrc` (it comes with the plugin), where your
audio and video come from, and turn the measurement on with `sync-test=on`:

```sh
GST_TRACERS="pipeline-monitor(sync-test=on)" gst-launch-1.0 \
  pmsyncsrc name=s is-live=true \
  s.video ! videoconvert ! autovideosink \
  s.audio ! audioconvert ! autoaudiosink
```

Pin the video sink's input: its card has an **A/V sync** row, for example
"audio 60 ms late · speakers" (the audio sink it is paired with). It can be
charted, recordings keep it, and `pipeline-monitor status` prints it. Each
video sink is paired with each audio sink of the same pipeline.

Without `sync-test=on` nothing is looked for. With it, nothing is said until
the signal itself is recognised (four gaps in a row that fit its sequence):
an ordinary film, cuts and loud sounds included, shows "no test signal",
never a number.

## Testing another system

Anything GStreamer can receive can be tested this way: an encoder, FFmpeg,
OBS, a media server, an SRT or RTMP relay, a CDN. Give it the test signal,
then measure what comes out.

```sh
# The test signal as a file (H.264 and AAC in MP4, 120 s)…
pipeline-monitor sync-source --file sync-test.mp4
# …or live: SRT and UDP as MPEG-TS, RTMP as FLV.
pipeline-monitor sync-source "srt://encoder.local:7001"

# What the system gives out, measured:
pipeline-monitor watch "srt://:7002?mode=listener" --sync-test
```

`watch --sync-test` decodes into ordinary memory so that every picture can
be read, and opens the page with the A/V sync row on the pinned video.

## Reading the numbers

- **Audio late / early.** Audio minus video, as played: each frame and sound
  at its timestamp plus the pipeline's latency and the sink's `ts-offset`; a
  frame drawn after that (it came late) counts when it was drawn. Hover for
  the average of the last ten and its spread, and, when they differ, the
  offset in the timestamps alone and how late video was drawn. On a chart,
  above 0 is audio late.
- **In the timestamps.** When a sink does not wait for the clock (an appsink
  handing frames on), there is no "as played": the timestamps are what the
  next system will play by, and that is what is measured.
- **A problem** when the mean is beyond the tolerance, `sync-tolerance`:
  `itu` (ITU-R BT.1359: audio up to 45 ms late, 125 ms early; the default),
  `ebu` (EBU R37: 40 ms late, 60 ms early), or your own, `30ms/50ms`.
- **21 ms or more late through AAC.** An AAC encoder starts at least 1024
  samples (21 ms at 48 kHz) late, some encoders and muxers more (33 ms is
  seen); GStreamer's own chain, and some players, do not take that off. A
  file or stream from `sync-source` played back reads that much: it is the
  codec, and what such a player does. Measure your chain once with a known
  good player to know its own figure.

## What it does not see

- What happens after the sinks: a display's lag, a sound device's own delay
  (Bluetooth headphones add 150–250 ms). Only a capture of the screen and
  the sound measures those.
- Video kept on a GPU it cannot read (Vulkan or CUDA memory) in your own
  pipeline: no flash is found there. `watch --sync-test` avoids this.
- Offsets beyond 56 s (half of the 112 s the gaps take to repeat).
- Without the test signal, no number: on ordinary content there is no way to
  tell where the lips are.
