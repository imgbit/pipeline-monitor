# pipeline-monitor protocol

This is how the pipeline-monitor plugin and its page talk. Scripts, tests
and other tools can use it too: the plugin serves the state of one
program's pipelines over HTTP and a WebSocket.

Protocol version: **1** (pipeline-monitor 0.9.0 and later).

## Overview

The plugin listens on `127.0.0.1:<port>` (8765 by default; the `port` and
`address` options change it):

- `GET` endpoints under `/api/` answer with the current state, one request
  at a time;
- the WebSocket at `/ws` sends updates as they happen and takes commands.

Both carry the same messages: an HTTP answer and the WebSocket message of
the same type have the same shape.

Access, by default from this machine only: requests need a `Host` header
of `127.0.0.1:<port>` or `localhost:<port>`; a browser must also send an
`Origin` of that address. Only `GET` and `HEAD` are accepted. Other
requests get `403` or `405`.

Since 0.16, with `address` other than this machine, every request (the
WebSocket too) needs the token: a cookie `pm_token=<token>` (set when the
page is opened with `/?token=<token>`, which then redirects to `/`), an
`Authorization: Bearer <token>` header, or `?token=<token>` on the request.
Without it, `403`. A browser's `Origin` must be the page's own. With
`token=none`, no token, and `Host` must be an address or the name of the
machine.

Passwords in addresses (`scheme://user:password@`) and the values of
properties named like secrets (`password`, `passwd`, `passphrase`, `pw`,
`secret`, `token`, `credential(s)`, `auth`, or ending in `key`) are
`(hidden)` in `properties`, `log` and `findings` messages and in
`/api/dot`, unless the `secrets=show` option is set. Recordings always
hide them.

## Versioning

- Every message has `"protocol": 1`.
- New message types, fields, commands and endpoints can be added without a
  new version. Readers ignore what they do not know.
- Removing or renaming something, or changing a field's meaning or unit,
  raises the version.

## Conventions

### Envelope

Every message starts with the same three fields, followed by its own:

```json
{"type":"levels","protocol":1,"time":1794073709530508, ...}
```

| Field | Meaning |
|---|---|
| `type` | which message it is (see Messages) |
| `protocol` | the protocol version, 1 |
| `time` | when the plugin made the message, µs since 1970 |

### Times

| What | Unit |
|---|---|
| Moments on the wall clock: `time`, `first`, `last` | µs since 1970 |
| Every other time: durations, latencies, PTS, DTS, running time, clock and base time, segment values, gaps, ages | ns |
| Rates, named `…_per_s` | per second |

Times in ns go above 2^53 after about 104 days (for example the clock time
of a machine that has been up that long); in JavaScript they then lose
their last few ns.

### Missing values

`null` means unknown or none (no buffer yet, no maximum). A field that does
not apply can be left out; read a missing field as `null`.

### Ids and paths

- Elements and pads have an `id`: a number unique within one run of the
  program. A new run gives new ids.
- They also have a `path`: the names from the top-level pipeline down,
  `pipeline0/decodebin0/queue0`; for a pad the element's path and the pad
  name, `pipeline0/decodebin0/queue0:src`. A path stays the same across
  runs as long as the names do.
- Every reference carries both: `"element"` with `"path"`, `"pad"` with
  `"pad_path"`, `"from"` with `"from_path"`, `"to"` with `"to_path"`. Use the
  id within a run, the path to find the same thing again in another run.
  (Entries for something that is gone may lack the path.)

### Names of values

GStreamer's own names are written as GStreamer writes them: states
(`PLAYING`), flow results (`not-linked`), formats (`time`), caps. Values
that are pipeline-monitor's own are lowercase (`warning`, `queue2`).

## Connecting

1. Open `ws://127.0.0.1:<port>/ws`.
2. The plugin sends `hello`, then `graph`, the whole `log`, and `findings`
   if there are any. `levels` follow within 250 ms.
3. From then on it sends updates, and answers commands.
4. When the program ends normally it sends `bye` and closes. A connection
   that just drops means the program stopped some other way.

What a connection asked for (watched pads and properties, measurements)
belongs to that connection only. A new connection starts with nothing.

## Messages

| type | Sent | To | Over HTTP |
|---|---|---|---|
| `hello` | first, on every connection | that connection | `GET /api/hello` |
| `graph` | when the graph changes, at most every 100 ms | all | `GET /api/graph` |
| `log` | new or repeated errors and warnings, at most every 100 ms | all | `GET /api/log` (whole log) |
| `findings` | when the list changes, at most once per second | all | `GET /api/findings` |
| `levels` | every 250 ms, and with each graph | all | `GET /api/levels` |
| `pads` | every 250 ms, for watched pads | that connection | – |
| `audio` | every 50 ms, for watched pads of raw audio (since 0.14; recorded once a second since 0.17) | that connection | – |
| `video` | about once a second, for watched pads of raw video (since 0.14; recorded with `record-pictures=on` since 0.17) | that connection | – |
| `metadata` | up to 4 times a second, for watched pads whose buffers carry metadata (since 0.17; recorded once a second) | that connection | – |
| `properties` | every 250 ms, for watched properties | that connection | `GET /api/properties?element=ID` |
| `latency` | every 250 ms, while measuring | that connection | – |
| `performance` | once per second | all | `GET /api/performance` (since 0.13) |
| `recordings` | on connecting, when the list changes, every second while recording | all | `GET /api/recordings` |
| `error` | a command failed | that connection | – |
| `bye` | the program is ending | all | – |
| `watched-pads` | – | – | `GET /api/pads` |

### hello

```json
{"type":"hello","protocol":1,"time":1794073709321187,
 "version":"0.9.0","gstreamer":"1.28.8","program":"serve","pid":86677}
```

`version` is pipeline-monitor's, `program` the program's name (or `null`).
When the `pipeline-monitor` command serves recordings without a program,
hello also has `"viewer":true`, and the graph is empty.

Since 0.21, with the tracer's `pin=` option, `pin` lists the pads (paths)
a page pins when it connects, as if clicked: `"pin":["watch/video-0:sink"]`.

Since 0.17, `providers` says what fills each kind of data, built in or
from an add-on module (`module`: its name and version, or `null`); kinds
filled by several side by side (`metadata`) have a list:

```json
"providers":{"audio":{"provider":"levels-stereo","version":"1.0.0","module":null},
 "metadata":[{"provider":"metadata","version":"1.0.0","module":null}],…}
```

### graph

```json
{"type":"graph","protocol":1,"time":…,
 "pipelines":[ELEMENT],
 "links":[{"src":2,"sink":4}],
 "threads":[{"id":1,"os":12417,"name":"queue0:src","task":true,
   "alive":true}]}
```

ELEMENT:

| Field | |
|---|---|
| `id`, `name`, `path` | |
| `factory` | the factory name, e.g. `queue` |
| `type` | the GType name, e.g. `GstQueue` |
| `bin` | whether it is a bin |
| `state` | `NULL`, `READY`, `PAUSED`, `PLAYING` |
| `pending` | the state it is changing to, if any |
| `preroll` | for sinks and bins with sinks, if known: `waiting`, `done`, `eos` (prerolled on end of stream), `live`, `no-wait` |
| `errors`, `warnings` | how many it posted, if any |
| `pads` | [PAD] |
| `children` | [ELEMENT] |

PAD: `id`, `name`, `path`, `direction` (`src`, `sink`), `presence`
(`always`, `sometimes`, `request`), `mode` (`push`, `pull`, `none` when not
active; since 0.11), `caps` (once negotiated; a pulled pad usually has
none), `ghost`, `thread` (the id in `threads` of the thread that pushes
out of it, or pulls through it; since 0.12), `threads` (`[first,second]`
when two push at the same time, as into a funnel's output; a thread that
has not pushed for a second is dropped), and
`flow` when the last push or pull did not return ok:
`{"result":"not-linked","count":12,"first":…,"last":…}`.

`links` connect pad ids. A link is listed once both its pads are known.

`threads` (since 0.12): the threads a pad names, and GStreamer tasks still
running. `id` is the model's (from 1), `os` the operating system's thread
id, `name` the task's name (`element:pad`) or the name the thread has
(may be `""`), `task` whether it runs a GStreamer task, `alive` false once
the task has ended.

### log

```json
{"type":"log","protocol":1,"time":…,"enabled":true,"seq":42,
 "entries":[{"id":7,"level":"warning","source":"message","element":3,
   "path":"pipeline0/tee0","text":"…","debug":"…",
   "domain":"gst-core-error-quark","code":1,
   "count":3,"first":…,"last":…}]}
```

- `level`: `error` or `warning`; `source`: `message` (a bus message),
  `state-change` (a failed state change), `link` (a failed link).
- `debug`, `domain` and `code` only when the message has them.
- A repeat of the same entry counts up and updates `last`.
- On the WebSocket only entries that are new or repeated since the last
  `log` message; `seq` is the latest change. Over HTTP, the whole log (at
  most 500 entries).
- `enabled` is false when the `log=false` option is set.

### findings

```json
{"type":"findings","protocol":1,"time":…,
 "findings":[{"id":"flow:pipeline0/queue1:src","severity":"warning",
   "element":12,"path":"pipeline0/queue1","pad":14,
   "pad_path":"pipeline0/queue1:src",
   "text":"Data stopped at pipeline0/queue1:src: not-linked",
   "hint":"Pushing from this pad returned not-linked: …",
   "count":1,"first":…,"last":…}]}
```

- `severity`: `error`, `warning`, `info`. Most severe first.
- `id`: the kind and the place, the same in every run. Kinds: `flow`,
  `blocked`, `stuck`, `starved`, `link`, `missing`, `silent`, `full`
  (until 0.22: a queue full for 5 s; since 0.23 not reported),
  `dropping`, `late`; since 0.12 `busy` (a streaming thread at 90 % of a
  core or more for 5 s, where the pipeline keeps time; at the first element
  it runs) and `leftovers` (elements taken out of a pipeline and still
  alive after 30 s, at that pipeline; a warning when their number keeps
  growing). Since 0.13, at an appsrc or appsink: `app-bytes` (appsrc sends
  a segment in bytes with audio or video caps), `app-latency` (a sink in
  its pipeline warned it has no room for its processing deadline, and the
  appsrc is live without `min-latency`), `app-grows` (appsrc past a limit
  for 5 s without `block` or `leaky-type`), `app-full` (appsink at a limit
  for 5 s in a live pipeline, without `drop` or `leaky-type`; its level is
  read since GStreamer 1.28), `app-segment` (an appsink's buffers, seen in
  the last 5 s, leave the appsrc in a segment with another start than the
  one they arrived in). Since 0.15 `behind`: for 5 s most of a sink's
  buffers arrived after their time (see `sinks` in `levels`), since 0.18.1
  by 20 ms or more on average; its drops are then in its text, and `late`
  is not also shown. `qos`: an element
  dropped buffers in the last 10 s and said so in QoS messages (see `qos`
  in `levels`). `srt-dropped`: an SRT element dropped packets in the last
  10 s. `rtp-lost`: a jitter buffer lost packets, or got them late, in the
  last 10 s (see `transport` in `levels`). Since 0.17, for a webrtcbin:
  `webrtc-failed` (error: the connection or ICE failed),
  `webrtc-disconnected` (for more than 5 s), `webrtc-loss` (the far end
  reports losing over 2 % of what is sent, on average over 10 s; loss of
  received streams is their jitter buffers' `rtp-lost`),
  `webrtc-keyframes` (more than 10 keyframe requests, PLI and FIR, in
  10 s). Since 0.18 `stalled`: at a source in PLAYING, whose data stopped
  after flowing for `stalled-after` (5 s), with no push held; a live
  source that ended its stream (EOS) while its pipeline plays on counts
  too, a source that is not live ending its stream does not. Also at the
  element nearest a sink that still gets data but has given none towards
  it while the sink, which had data, got none for that time (not a valve
  set to drop, not an output-selector). Subtitle, text and metadata
  streams are left out. Since 0.18, from what reaches every sink (raw
  video or audio in system memory, looked at on each buffer), while it
  plays and gets data: `frozen` (frames keep coming but the picture stopped
  changing as it did before, for `frozen-after`: 10 s), `black` (only with
  `black-after`), `silence` (it had sound, then nothing above -60 dBFS for
  `silence-after`: 30 s; the text says whether every sample is 0),
  `channel-silent` (one side of a channel pair silent that long while the
  other has sound: left or right in stereo; with more channels FL/FR,
  RL/RR, SL/SR…, or 1-2, 3-4… without positions; single channels such as C
  and LFE are not reported), `clipping` (flat tops: 3 or more samples in a row at full
  scale, 20 or more a second, in at least 2 of the last 3 s; S16 and F32), `dropouts` (3 or more in the last 10 s: samples missing or
  doubled between buffers, or 2 to 60 ms of exact zeros inside sound),
  `drift` (an audio sink's timestamps run 0.2 % or more faster or slower
  than its samples, over the last 10 s). Problems
  left out with the tracer's `ignore` option (since 0.18) are not sent.
- `text` says what was found, `hint` what it means; both state only what
  was observed.
- `count`, `first`, `last` when the problem repeats.
- Since 0.23, with the tracer's `sync-test=on`: `av-sync` (a video sink
  and an audio sink of one pipeline playing the A/V sync test signal
  further apart than `sync-tolerance`, over the last pairs; the id is
  `av-sync:VIDEO+AUDIO`, the two sinks' paths).
- Since 0.22, `channel-silent` and `clipping` have `channels`: the audio
  channels it is about, numbers from 0 (`"channels":[5]`). A silent
  channel is one side of a pair (FL/FR, RL/RR, SL/SR…, or 1-2, 3-4… without
  positions) quiet while the other has sound; channels without a pair
  (C, LFE) are not reported alone.
- For format problems: `"caps":{"upstream":"…","downstream":"…",
  "common":false}`, what each side can handle and whether they share a
  format.

### levels

```json
{"type":"levels","protocol":1,"time":…,
 "queues":[{"element":8,"path":"pipeline0/decodebin3-0/multiqueue0",
   "kind":"multiqueue","limits":{"buffers":0,"bytes":10485760,"time":100000000},
   "overruns":0,"underruns":81,
   "levels":[{"pad":69,"pad_path":"pipeline0/decodebin3-0/multiqueue0:sink_0",
     "buffers":0,"bytes":0,"time":0}]}],
 "sinks":[{"element":31,"path":"pipeline0/fakesink0","sync":true,
   "pulls":false,"ts_offset":0,"render_delay":0,"max_lateness":-1,
   "margin":{"avg":35000000,"min":4000000,"buffers":30,"late":0},
   "rendered":1500,"dropped":0}],
 "qos":[{"element":14,"path":"pipeline0/videoconvert0","processed":1200,
   "dropped":37}],
 "transport":[{"element":20,"path":"pipeline0/srtsrc0","kind":"srt-receive",
   "links":[{"packets":8354,"lost":0,"retransmitted":0,"dropped":0,
     "rtt_ms":0.4,"rate_mbps":2.56,"latency_ms":125}]}],
 "pipelines":[{"element":45,"path":"pipeline0","state":"PLAYING",
   "clock":"GstSystemClock","clock_type":"GstSystemClock",
   "clock_provider":null,"clock_time":…,"base_time":…,"running_time":…,
   "position":…,"duration":null,
   "latency":{"live":true,"min":61333333,"max":null}}]}
```

- `kind`: `queue`, `queue2`, `multiqueue`. `leaky` (`no`, `upstream`,
  `downstream`) for queues that have it; `buffering` (percent) for queues
  that post buffering messages.
- `levels`: one entry for a queue; one per sink pad, with `pad`, for a
  multiqueue.
- Since 0.13, also `appsrc` and `appsink` (their own queue):
  `{"element":12,"path":"display/in","kind":"appsrc","at_limit":"signals",
  "leaky":"none","limits":{"buffers":0,"bytes":200000,"time":0},
  "counts":{"in":105,"out":1,"dropped":0},"levels":[{"buffers":104,
  "bytes":11980800,"time":3466666667}]}`. `at_limit`: what reaching a limit
  does, from the element's settings: `blocks` (appsrc with `block`, or an
  appsink that does not drop: it waits), `drops` (`leaky-type` or `drop`),
  `signals` (appsrc: only `enough-data`, it keeps queueing). A limit 0 is
  no limit; a limit, a count or a level this GStreamer cannot read is
  `null` (counts and appsink's level since 1.28), and `levels` is empty
  without a level. No `overruns`, `underruns` or `buffering`. `segment`:
  the segment appsrc last sent or appsink last received
  (`{"format","start","base","rate"}`, or `null` before one); appsink
  also has `last_pts`, its last buffer's PTS (`null` without one, or when
  the program turned `enable-last-sample` off).
- An appsrc fed by an appsink of the same program has `fed_by`: each
  appsink whose buffers were seen leaving it, found from the data (about
  every 100 ms a buffer going into an appsink is marked; a marked buffer
  leaving an appsrc links the two; copied data links nothing):
  `{"element","path","samples","last","in_pts","out_pts","delay",
  "in_segment","out_segment"}`. `last`: when the last marked buffer left
  (µs, as `time`); the rest is about that buffer: its PTS and segment
  into the appsink and out of the appsrc, and the time between. Absent
  until one is seen. In the same programs an appsrc also has
  `last_out_pts`, the PTS of its last buffer out (`null` before one, and
  on 32-bit systems), for comparing with an appsink by hand.
- `clock_provider`: the path of the element that gives the clock, or
  `null`.
- Since 0.15, `sinks`: every sink (GstBaseSink, also inside bins), timed
  against the pipeline clock. `sync`, `ts_offset`, `render_delay`,
  `max_lateness` (`-1`: no limit) are the sink's settings (ns); `rendered`
  and `dropped` its own counts. `margin`, over about the last second: how
  long before its time each buffer arrived, where its time is base time +
  running time + latency + `ts_offset` - `render_delay` (positive: early,
  the sink waits; negative: late): the average `avg`, the smallest `min`,
  how many `buffers`, how many `late`. Buffers with the same running time
  as the one before (the packets of one frame) are shown together and
  count once; each buffer of a buffer list counts. `null` when there is nothing to
  time: `sync` is off, no clock yet (not PLAYING), no buffers, or `pulls`
  is true (the sink pulls its data: not timed).
- Since 0.23, with the tracer's `sync-test=on` only, `sync`: every video
  sink with every audio sink of the same pipeline, and how far apart they
  play the A/V sync test signal (`pmsyncsrc`: a white frame and a beep at
  the same moments, at irregular gaps): `video`, `audio` (the sinks'
  paths), `status` (`no-signal`: not the test signal on one side, or none
  for 6 s; `unpaired`: the signal on both, no flash and beep of the same
  moment within 56 s of each other; `measured`). When measured: `offset`,
  audio minus video as played (ns, positive: audio late), where an
  event is played at its running time + latency + the sink's `ts_offset`,
  video drawn late (it came after that) when it came, a sink not syncing
  when it came; `stamped`, the same in the timestamps alone;
  `video_late`, how late the video of that pair was drawn; `mean` and
  `spread` (largest minus smallest) over the last `pairs` (up to 10).
  Delays after the sinks (a display, a sound device) are not seen.
- Since 0.15, `qos`: elements other than sinks that posted QoS messages
  counted in buffers (decoders, filters, encoders, video mixers), with the
  totals of their last one: buffers passed on (`processed`, `null` if the
  element does not count them) and dropped instead (`dropped`). The
  element resets them on a flush.
- Since 0.15, `transport`: SRT elements and RTP jitter buffers, with the
  totals they report in their `stats`. `kind` `srt-receive` or
  `srt-send`: `links`, one per connection (a listener: one per caller,
  none before one connects), each with `packets` (received or sent),
  `lost` (missing on arrival, or reported missing to the sender),
  `retransmitted`, `dropped` (not through within the latency),
  `rtt_ms`, `rate_mbps`, `latency_ms` (agreed with the other side).
  `kind` `rtp`: `pushed`, `lost`, `late`, `duplicates`, `jitter` (average,
  ns), `rtx_requests`, `rtx_success`, `rtx_rtt` (ns). Since 0.17, `kind`
  `webrtc` (a webrtcbin, from its `get-stats`, at most one update old):
  `connection`, `ice`, `dtls` (their states), `route` (the selected
  candidate pair: `local` and `remote` `host`, `srflx`, `prflx` or
  `relay`, and `protocol`), `rtt_ms`, and `streams`, one per stream and
  direction: `media`, `direction` (`send` or `receive`), `codec`,
  `packets`, `bytes`, `bitrate` (bits a second), `lost`, `fraction_lost`
  (sent streams: the far end's last report, 0 to 1), `jitter_ms`,
  `rtt_ms` (sent streams), `nack`, `pli`, `fir` (requests: received for
  sent streams, sent for received ones), `discarded`, `duplicated`. A
  value the element does not give is `null`.

### pads

```json
{"type":"pads","protocol":1,"time":…,
 "pads":[{"pad":11,"pad_path":"pipeline0/queue0:src",
   "buffers":7,"bytes":806400,"lists":0,"list_buffers":0,
   "last":{"pts":3236724333,"dts":null,"duration":33333333,
     "running_time":3236724333,"delay":6455500,"size":115200,
     "offset":null,"offset_end":null,"flags":["tag-memory"],"age":1137750},
   "segment":{"format":"time","rate":1.0,"start":0,"stop":null,"base":0},
   "window":{"seconds":0.209,"buffers_per_s":33.52,"bytes_per_s":3861500.282,
     "gap_min":29927334,"gap_avg":33424375,"gap_max":35871833},
   "events":{"segment":0,"flush":0,"eos":0,"caps":0,"gap":0}}]}
```

- Counts since watching started; `last` is the last buffer (`null` before
  the first), `delay` how late it was on the clock (negative: early),
  `age` how long ago it passed.
- `window`: rates and gaps between buffers over about the last second
  (longer for sparse streams, up to 10 s).
- A pad that is gone: `{"pad":11,"pad_path":"…","gone":true}`, once.

### pad-events

Since 0.16. The events and queries that passed the watched pads: only the
entries new or changed since the last message (all of them to a new
page), at most 200 per pad.

```json
{"type":"pad-events","protocol":1,"time":…,
 "pads":[{"pad":11,"pad_path":"pipeline0/queue0:src","entries":[
   {"id":7,"what":"query","type":"accept-caps","dir":"up","ok":false,
    "first":…,"last":…,"running":3236724333,"count":3,
    "info":{"caps":"video/x-raw, format=(string)RGB","result":false},
    "text":"video/x-raw, format=(string)RGB"}]}]}
```

- `what`: `event` or `query`; `type`: GStreamer's name of it (`caps`,
  `segment`, `seek`, `qos`, `flush-start`, `allocation`, `latency`…);
  `dir`: `down` (downstream) or `up`.
- `ok` (queries): `true` when answered; `false` when not answered, or an
  `accept-caps` answered "no". A query is listed once answered, or refused
  after 1 s without an answer.
- `sticky`: it was on the pad already when watching started.
- `first`, `last`: when (µs since 1970); `running`: the pipeline's running
  time then (`null` if unknown); `count`: how many times in a row (QoS:
  also with other entries between, its latest values).
- `info`: the values for a summary, by type: caps (`caps`), segment and
  seek (`format`, `rate`, `start`, `stop`, …), QoS (`type`, `proportion`,
  `diff`), caps query (`filter`, `caps`), allocation (`caps`, `need_pool`,
  `pools`, `metas`), latency query (`live`, `min`, `max`), and others.
- `text`: all of it as GStreamer writes it (caps, or the structure), at
  most 16 kB.
- An entry changes when it repeats (`count`, `last`); pages replace it by
  `id`. Queries pipeline-monitor itself makes (position, latency) are left
  out.

### audio

Since 0.14. Levels of the watched pads that carry raw audio, measured over
the last 50 ms; only pads with something new are listed. Recordings keep
one a second (since 0.17): the loudest of that second's windows, the
clipped samples added up.

```json
{"type":"audio","protocol":1,"time":…,
 "audio":[{"pad":5,"pad_path":"pipeline0/audioconvert0:src",
   "format":"S16LE","rate":48000,"channels":2,"interleaved":true,
   "positions":["FL","FR"],"shown":2,
   "levels":[{"peak":[-6.02],"rms":[-9.03],"clipped":0,"clipped_total":0,
     "silent_for":null,"digital_silence":false},
    {"peak":[-12.04],"rms":[-15.05],"clipped":0,"clipped_total":0,
     "silent_for":null,"digital_silence":false}]}]}
```

- `levels`: one entry for each of the first `shown` channels (since 0.22
  every channel, up to 256: `shown` is `channels`; before, 2); `peak` and
  `rms` in dBFS (a full-scale sine: peak 0, RMS -3.01), `null` for no
  signal at all. They are lists, one value per 50 ms window: one in
  messages sent live.
- `levels` is `null` when no samples arrived since the last message; the
  format is sent again when it changes and to a page that starts watching.
- `positions`: every channel, from the caps (`FL`, `FR`, `C`, `LFE`, …), or
  numbers when the caps give none.
- `clipped`: samples at full scale in this window; `clipped_total` since
  watching started.
- `silent_for`: nanoseconds the channel has been below -60 dBFS, once that
  is 2 s or more, else `null`; `digital_silence` when every sample in that
  time was exactly 0.
- `unavailable`: why a pad of raw audio has no levels (its samples are
  not in system memory), sent with the format rules above. Compressed
  audio is not listed.

### video

Since 0.14. A small picture of the watched pads that carry raw video, at
most one a second, sent within 50 ms of being taken. Recorded (once a
second, when new) only with `record-pictures=on` (since 0.17): each is
about 58 KB.

```json
{"type":"video","protocol":1,"time":…,
 "video":[{"pad":7,"pad_path":"pipeline0/videoconvert0:src",
   "format":"I420","width":1920,"height":1080,
   "picture":{"width":160,"height":90,"pts":3236724333,
     "brightness_avg":0.471,"brightness_max":1.000,"black":false,
     "unchanged_for":12000000000,"rgb":"…"}}]}
```

- `format`, `width`, `height`: the frames' own; `picture` their copy, its
  longest side 160 pixels, shaped with the pixel aspect ratio.
- `rgb`: the picture's pixels, base64, 3 bytes (R, G, B) each, row by row.
- `brightness_avg`, `brightness_max`: luma from 0 to 1 over the picture;
  `black` when it is below 0.1 everywhere.
- `unchanged_for`: nanoseconds the picture has been exactly the same
  (pictures are compared once a second).
- `picture` is `null` until the first one is taken; the format and the
  newest picture are sent again when the caps change and to a page that
  starts watching.
- `unavailable`: why a pad of raw video has no picture (its frames are in
  GPU or other device memory). Compressed video is not listed.

### metadata

Since 0.17. What the buffers of watched pads carry besides the media
(GStreamer's buffer metadata: timecodes, captions, AFD, SEI user data,
the sender's address, …), one item per kind, sent when buffers came, at
most 4 times a second. Recordings keep the newest once a second.

```json
{"type":"metadata","protocol":1,"time":…,
 "metadata":[{"pad":7,"pad_path":"pipeline0/h264parse0:src",
   "items":[{"kind":"timecode","count":1520,"recent":8,"recent_of":8,
     "seen_ago":12000000,
     "fields":{"timecode":"00:00:50;20","rate":"30000/1001",
       "drop_frame":"yes"}},
    {"kind":"sei-unregistered","count":1,"recent":0,"recent_of":8,
     "seen_ago":50660000000,
     "fields":{"uuid":"dc45e9bd-e6d9-48b7-962c-d820d923eeef",
       "bytes":"680","text":"x264 - core 164 r14 979674b - H.264/MPEG…"}}]}]}
```

- `kind`: `timecode`, `captions`, `afd`, `bar`, `sei-unregistered`,
  `reference-timestamp`, `net-address`, `region-of-interest`,
  `protection`, a custom meta's name, or another meta's name (without
  `Gst` and `MetaAPI`); add-on modules may add kinds.
- A stream that is metadata itself has one item for the stream: `klv`,
  `id3`, `onvif`, `captions-stream` or `subtitles`, with `format`, `rate`
  (buffers a second), `bytes` (the newest buffer's) and `start` (its first
  16 bytes in hex) or, for text, `text` (its first 200 bytes); KLV also
  `key`: a well-known key's name (MISB ST 0601, 0806, 0102, 0903, EG
  0104), or that it is another SMPTE label (`null`: not one).
- `source`: where it was read: the meta's type (`GstVideoTimeCodeMeta`),
  `custom meta`, or for a stream `stream` and its caps (`stream
  meta/x-klv`); may be missing.
- `count`: buffers with it since watching started; `recent` of
  `recent_of`: since the previous message; `seen_ago`: nanoseconds since
  the last buffer with it. An item stays when it stops coming.
- `fields`: its newest values, as text. A field that was looked at and is
  not there is `null`; one that cannot be told is left out.
- Captions: their type and size, not the text. Protection: the scheme and
  system, never keys. A custom meta: its first four fields, by name.
- Pads whose buffers carry nothing are not listed.

### properties

```json
{"type":"properties","protocol":1,"time":…,
 "elements":[{"element":20,"path":"pipeline0/fakesink0",
   "properties":[{"name":"stats","type":"GstStructure",
     "blurb":"Sink Statistics","writable":false,
     "value":{"structure":"application/x-gst-base-sink-stats",
       "fields":{"average-rate":-1,"dropped":0,"rendered":98}}}]}]}
```

PROPERTY: `name`, `type` (GType name), `blurb`, `writable`, `value`, and
where they apply `default`, `changed` (whether the value differs from the
default), `min`, `max`.

`value` by type: numbers, strings and booleans as JSON; enums
`{"nick":"paused","value":3}`; flags `{"flags":["discont"]}`; caps
`{"caps":"…"}`; structures `{"structure":"name","fields":{…}}`; fractions
`"30/1"`; arrays and lists as JSON arrays; samples
`{"type":"GstSample","caps":"…"}`; since 0.17 a webrtcbin's session
descriptions `{"type":"GstWebRTCSessionDescription","sdp_type":"offer",
"sdp":"v=0…"}` (`a=ice-pwd` hidden unless `secrets=show`; `null` when
there is none); other types `{"type":"GType name"}`.
Text that is not valid UTF-8 is repaired with replacement characters.

A getter that does not return within 300 ms: the property has
`"not_answering":true` instead of `value`, and is not asked again until
that call has returned. If the whole read stops at it, the element has
`"not_answering":"name"` instead of `properties`. An element that is gone: `{"element":20,"gone":true}`, once.

`GET /api/properties?element=ID` answers with all properties of that one
element, plus `reported`: the latency the element reports
(`{"live":true,"min":…,"max":…}`), when it answers a latency query. Unknown
element: `404`.

### latency

```json
{"type":"latency","protocol":1,"time":…,
 "elements":[{"element":9,"path":"pipeline0/queue0","inputs":true,
   "outputs":true,"measured":{"min":13458,"avg":17220,"max":24542,
     "last":14417,"matched":7,"unmatched":0},
   "reported":{"live":true,"min":0,"max":null}}],
 "paths":[{"from":10,"from_path":"pipeline0/queue0:sink","to":11,
   "to_path":"pipeline0/queue0:src","measured":{…}}],
 "all":{"on":false,"buffers_per_s":0,"stopped_rate":null}}
```

- `measured`: over about the last second. Buffers are matched by running
  time: an output to the input that starts at the same time (within 2 ms),
  else to the one whose time it falls in (an input without a duration lasts
  until the next one at its pad); about 100 outputs a second are looked
  up. `unmatched` counts outputs whose input was not seen (an element that
  makes new timestamps). Elements that move timestamps (videorate) and
  inputs with only a DTS can be off by about a frame; audio by about one
  buffer. Buffers already inside an element when measuring starts are not
  counted for up to 2 s.
- `inputs`, `outputs`: whether the element has sink and src pads; without
  both there is nothing in between to measure.
- `reported`: the latency the element reports, or `null`.
- `all`: "measure all". `stopped_rate` is the buffers per second at which it
  stopped itself to protect the program, or `null`.
- A connection gets only what it measures; when its last measurement ends
  it gets one message with empty lists.

### performance

Since 0.12.

```json
{"type":"performance","protocol":1,"time":…,"cores":8,
 "process":{"cpu":1.2,"memory":210000000,"threads":23},
 "threads":[{"os":12417,"id":1,"task":true,"name":"queue0:src","cpu":0.98},
   {"os":12420,"name":"","cpu":0.12}]}
```

- `threads`: every thread of the process, busiest first; `null` where the
  platform cannot list them.
- `cpu`: the share of one core it used since the previous message (1 = a
  whole core), `null` in the first message it appears in.
- `id`, `task`: for a thread in the graph's `threads`.
- `main`: `true` on the program's main thread (since 0.13): on Linux the
  thread whose id is the process id, on macOS the system's main thread, on
  Windows the thread that began at the program's entry point. Absent where
  it cannot be told.
- `name`: the task's name for a GStreamer task, otherwise the name the
  operating system has for the thread (often `""`).
- `process`: the whole program; `null` where it cannot be read. `cpu`: as
  for a thread, so up to `cores` (`null` at first); `memory`: bytes, as the
  operating system counts them (resident on Linux, footprint on macOS,
  working set on Windows); `threads`: how many it has.
- `cores`: the processors the system has.

### error

```json
{"type":"error","protocol":1,"time":…,"command":"watch-pad",
 "reason":"\"pad\" must be a positive whole number."}
```

The answer to a command that failed. `command` is the command's `type`, or
`null` when the message could not be read as a command.

### recordings

The recordings in the folder (see [Recording files](#recording-files)),
the latest started first.

```json
{"type":"recordings","protocol":1,"time":…,
 "folder":"/home/me/.local/share/pipeline-monitor/recordings",
 "file_max":104857600,"total_max":1073741824,"failure":null,
 "recordings":[{"name":"pipeline-monitor-serve-20261108-143322.jsonl",
   "kind":"recording","started":…,"last":…,"size":160768,
   "running":true}]}
```

`kind`: `recording`, `snapshot` or, since 0.16, `problem` (saved around a
problem with `record=problems`; then `reason` says which), or `null` for a
file whose header cannot be read; `started` when it began, `last` the last write (µs since 1970);
`size` in bytes; `running` while it is being written. `failure`: why the
last recording ended early (it could not be written, e.g. the disk is
full), until the next one starts; otherwise `null`.
`GET /api/recordings/<name>` downloads a file.

### bye

```json
{"type":"bye","protocol":1,"time":…}
```

### watched-pads (HTTP only)

`GET /api/pads`: the pads any connection watches, how many connections
watch each, and the buffers counted.

```json
{"type":"watched-pads","protocol":1,"time":…,
 "pads":[{"pad":11,"pad_path":"pipeline0/queue0:src","viewers":1,"buffers":7}]}
```

## Commands

Sent over the WebSocket as JSON text, at most 64 KiB:

```json
{"type":"watch-pad","pad":12}
```

| Command | Fields | Effect |
|---|---|---|
| `watch-pad` / `unwatch-pad` | `pad` | that pad in `pads` and `pad-events` messages |
| `watch-property` / `unwatch-property` | `element`, `property` | that property in `properties` messages |
| `measure-element` / `unmeasure-element` | `element` | that element's latency in `latency` messages |
| `measure-path` / `unmeasure-path` | `from`, `to` (pads) | the time from one pad to another in `latency` messages |
| `measure-all` / `unmeasure-all` | – | every element in `latency` messages, while the load allows |
| `record-start` | `view` (optional object) | starts a recording; `view` is saved in its header |
| `record-stop` | – | ends the running recording |
| `snapshot` | `view` (optional object) | saves the state of this moment |
| `record-delete` | `name` | deletes a recording that is not running |
| `view` | `view` (object) | the page's pins and charts, kept for the recordings the program makes by itself (`record=problems`, `record=on`), also after the page closes; the last one sent wins (since 0.21) |

- Ids are positive whole numbers. Property names are letters, digits, `-`
  and `_`.
- A command that fails is answered with `error`: binary or too long
  messages, invalid JSON, not an object, a missing or unknown `type`, a
  field of the wrong type, an element, pad, property or recording that
  does not exist; for recordings also: one is already running, none is
  running, or the folder cannot be written (the reason names it).
- Stopping something whose element or pad is gone always succeeds.
- Watching a pad that does not exist is answered in `pads` with
  `"gone":true`, not with an error.

## Endpoints

| Endpoint | Answer |
|---|---|
| `GET /` and the page's files | the page |
| `GET /api/hello` | `hello` |
| `GET /api/graph` | `graph` |
| `GET /api/log` | `log`, the whole log |
| `GET /api/findings` | `findings` |
| `GET /api/levels` | `levels` |
| `GET /api/properties?element=ID` | `properties` with that element and `reported` |
| `GET /api/performance` | `performance`, the last sample; 404 before the first (since 0.13) |
| `GET /api/pads` | `watched-pads` |
| `GET /api/recordings` | `recordings` |
| `GET /api/recordings/<name>` | the recording file (JSON Lines), as an attachment; 404 if there is none |
| `GET /api/opened` | the file given to `pipeline-monitor open`; 404 if there is none |
| `GET /api/dot?pipeline=ID` | GStreamer's own `.dot` of that pipeline (or any bin), as an attachment named `<name>_<STATE>_<YYYYMMDD-HHMMSS>.dot`; 404 if there is none (since 0.12) |
| `/ws` | the WebSocket |

JSON answers are sent with `Cache-Control: no-store`.

## Recording files

A recording (or a snapshot, a recording of one moment) is a JSON Lines
file (`.jsonl`): one JSON object per line. Its format has its own version,
1; like the protocol, it may gain fields and message types without a new
version, and readers ignore what they do not know.

1. The header:

   ```json
   {"format":"pipeline-monitor-recording","version":1,"protocol":1,
    "kind":"recording","started":1794139542123456,
    "hello":{"version":"0.10.0","gstreamer":"1.28.8","program":"serve","pid":4242},
    "view":{"pins":[...],"measuring":[...],"selected":"pipeline0/queue0",...}}
   ```

   `kind` is `recording`, `snapshot` or `problem`; `started` is µs since
   1970; a `problem` file has `reason`, the problem's text;
   `hello` is the program's [hello](#hello); `view` is what the page that
   started it showed (pins, measurements, the selected element, collapsed
   bins, and since 0.21 its charts: `charts`, a list of
   `{"name":…,"series":[…]}`), or `null`. A `problem` file has the last
   view a page sent with the `view` command (since 0.21), or `null`.
2. Then messages in the order they were made, as above, each with its
   `type` and `time`: `graph`, `log`, `findings`, `levels`, `properties`,
   `pads`, `pad-events`, `audio`, `metadata`, `video`, `latency`,
   `performance`, and since 0.21 `view` (`{"type":"view",…,"view":{…}}`,
   a page's view sent while it recorded; a reader uses the last one when
   the header has none). At the start: the
   graph, the whole log, the findings, the levels and every element's
   properties; then changes to the graph, new log entries and findings as
   they come, and once a second the levels, pipeline times, performance
   and what pages watch or measure (with watched pads' meters and
   metadata, and pictures with `record-pictures=on`). Each graph is followed by the levels of its moment.
   An element added later gets its properties once it is in its pipeline.
   A `problem` file starts with that state once or twice (the seconds kept
   are in two parts), and its properties come a little after each.
3. The last line, `{"type":"end",…,"reason":…}`: `stopped`, `limit` (the
   file reached its size), `snapshot` (a snapshot is complete), `problem`,
   `program-ended` or `error` (it could not be written; see `failure` in
   [recordings](#recordings)). After a crash it is missing and the last
   line may be cut off; readers skip lines they cannot read.

Passwords in URIs (`rtsp://user:password@host` becomes
`rtsp://(hidden)@host`) and the values of properties whose name has a part
`password`, `passwd`, `passphrase`, `pw`, `secret`, `token`,
`credential(s)` or `auth`, or ends in `key`, are replaced by `(hidden)` before writing.

Names: `pipeline-monitor-<program>-<YYYYMMDD-HHMMSS>[-snapshot|-problem][-N].jsonl`;
since 0.18 a problem recording's name also ends with the kind of problem
(`-problem-stalled`, `-problem-full`, `-problem-error` for a logged error).

## Example

```sh
curl -s http://127.0.0.1:8765/api/findings
```
