# Random SRT freezes: the network, or a listener that does not take the sender back

**Symptom.** A live SRT feed freezes now and then: the picture stops, and
usually comes back by itself. Once, it does not come back at all, although
the sender is running again. The receiver, an application that keeps its
pipeline playing, runs on, and its log says little more than
`Error on SRT socket`. Its pipeline:

```sh
srtsrc uri="srt://:7811?mode=listener" latency=200 ! \
  tsdemux ! h264parse ! avdec_h264 ! videoconvert ! queue ! autovideosink
```

(gst-launch-1.0 with this pipeline stops at that error instead, when the
sender leaves.)

**Why.** Two freezes that look the same on screen can have two different
causes:

- **The network.** The round trip jumps and packets are lost. SRT asks for
  them again, but what does not arrive within its latency is dropped; the
  decoder gets broken data, waits for the next keyframe, and the picture
  stops. If the link is cut, nothing comes at all, until it is back and SRT
  carries on by itself.
- **The receiver.** srtsrc in listener mode takes one sender. With
  `keep-listening=false`, the default, it does not take another one after
  that sender has left: when the encoder restarts and connects again, the
  receiver no longer accepts it, and the pipeline goes on playing with no
  data.

**What pipeline-monitor shows.** Turn it on with
`GST_TRACERS="pipeline-monitor(record=problems)"`: it keeps the last
30 seconds in memory, and saves them, with a few seconds after, each time a
problem appears. One freeze, one recording; open them later from
**Recordings**.

- **The network freeze**, under Problems: *srtsrc0 dropped 39 packets in
  the last 10 s* (they did not get through within its 200 ms latency), then
  *No video at the sink for 5 s: tsdemux0 gets data but has sent nothing*.
- **The receiver freeze**: *srtsrc0 ended its stream 5 s ago; the pipeline
  is still playing, with no data*, and the hint says why: it is an SRT
  listener with keep-listening=false.
- **Charts:** in srtsrc0's details, chart its **RTT**, **packets** and
  **lost**. The network freeze shows the round trip jumping (from 3 to over
  300 ms here) and packets lost, then packets dropping to zero when the
  link is cut. At the receiver freeze the round trip stays low and the
  lines just stop.

**Fix.**

- For the network: nothing to fix in the pipeline. On a link like that,
  give SRT more latency, a few times the round trip:
  `srtsrc ... latency=1000`.
- For the receiver: let it take the sender back.

```sh
... srtsrc uri="srt://:7811?mode=listener" latency=200 keep-listening=true ! ...
```

Measured again: the encoder restarts, and the video comes back after a
short gap (still saved as a problem: it was a real one).

**More ways to see it.**

- srtsrc0's details, under **SRT**: packets, lost, retransmitted and
  dropped, RTT, rate and the agreed latency.
- In the terminal: `pipeline-monitor status FILE` prints a saved
  recording's problems, and `pipeline-monitor status FILE --element
  srtsrc0` its SRT numbers at the end.

**See it yourself.** Open the recordings in the viewer, no install needed:
[the network freeze](../#file=episodes/srt-network-trouble.jsonl) and
[the freeze that never came back](../#file=episodes/srt-never-came-back.jsonl).
Or watch the [video](https://www.youtube.com/watch?v=Ulz0wh8rX0g).
