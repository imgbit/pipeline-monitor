# Video stutters: frames dropped before the sink

**Symptom.** A live 4K picture, converted and scaled for the screen,
stutters. The video sink says it dropped some frames, but far fewer than
the stutter suggests:

```sh
gst-launch-1.0 videotestsrc is-live=true pattern=smpte horizontal-speed=8 ! \
  video/x-raw,format=I420,width=3840,height=2160,framerate=60/1 ! \
  videoconvert ! videoscale ! \
  video/x-raw,format=BGRA,width=2560,height=1440 ! autovideosink
```

**Why.** One thread makes each 4K frame, converts it and scales it, and
cannot do that 60 times a second. The frames reach the sink late. A video
sink then sends QoS events upstream: "I am late, skip what you can".
videoconvert and videoscale act on them and drop frames before the sink
ever sees them. Those drops are not in the sink's own count, so the sink
shows only part of what is lost.

**What pipeline-monitor shows.** Turn it on with
`GST_TRACERS=pipeline-monitor` and open the page:

- **Problems:** *videoconvert0 dropped 279 of 611 buffers in the last
  10 s*: about half the frames, dropped before the sink. The sink itself
  *gets its buffers 312 ms after their time, and dropped 314*.
- **videoconvert0's details**, under **QoS**: what it dropped in total.
- **Pinned pads:** click the source's pad and the sink's (the pad of
  autovideosink0): about 60 frames a second leave the source, about 30
  reach the sink.
- **threads**: one thread, from the source to the sink, uses 98 % of a
  core, and the problems say which elements it runs.

**Fix.** Let the conversion and the scaling use all cores:

```sh
... ! videoconvert n-threads=0 ! videoscale n-threads=0 ! ...
```

Measured again on the same machine: 60 frames a second on screen,
nothing dropped by the sink or before it, and no problems. Making less
work also helps: scale down before converting, or convert where the frames
are made, in hardware or on the GPU.

**More ways to see it.**

- The sink's details, under **Timing**: how late its buffers arrive, the
  latest in the last second, and how many it dropped.
- In the terminal: `pipeline-monitor status --element videoconvert0
  --for 10` prints what it dropped in those 10 s.
- **Performance**: the thread's CPU over the last minute.

**See it yourself.** Open
[the recording of this pipeline](../#file=episodes/video-stutters-frames-dropped.jsonl)
in the viewer, no install needed: videoconvert0 is selected, with its QoS
drops, and the two pads are pinned; click the sink for its timing. Or
watch the [video](https://www.youtube.com/watch?v=XPYeAaU0GUg).
