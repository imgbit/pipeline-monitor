# Options

Options go in brackets after the tracer's name, separated by commas:

```sh
GST_TRACERS="pipeline-monitor(port=9000,record=on)" ./my-program
```

| Option | Default | |
|---|---|---|
| `port=N` | `8765` | the page's port; if taken, the next free one is used |
| `log=false` | on | do not collect errors and warnings (the program still gets them) |
| `flow=false` | on | no data flow tracking: where data stopped, which thread runs each element (saves about 10 ns per push; any GStreamer tracer costs about 90 ns per push on its own) |
| `wait=true` | off | hold the program at start until a page is open |
| `record=on` | off | record from the start, also without a page, until the program ends |
| `record=problems` | off | keep the last seconds in memory; when a problem appears, save them and up to 10 s more ([below](#problems)) |
| `record-last=30s` | `30s` | with `record=problems`: how much before the problem is kept (`5s` to `10m`) |
| `record-problems-max=N` | `20` | with `record=problems`: the most files in one run |
| `record-problems-size=SIZE` | `200M` | with `record=problems`: the most they take together in one run |
| `stalled-after=5s` | `5s` | a stream that was flowing and gets no data this long is a problem ("stalled"); `off` for none (`1s` to `10m`) |
| `frozen-after=10s` | `10s` | frames keep coming but the picture stopped changing this long at a sink; `off` for none |
| `black-after=5s` | off | a black picture this long at a sink is a problem (off by default: dark scenes and fades are black too); `black-after=0` for every black frame |
| `silence-after=30s` | `30s` | sound gone this long at a sink, or one side of a channel pair (left/right, the surround pair…) silent while the other plays; `off` for none |
| `clipping=off`, `dropouts=off` | on | no clipping or audio dropout problems |
| `sync-test=on` | off | look for the A/V sync test signal (`pmsyncsrc`) at every sink: how far apart a video sink and an audio sink of one pipeline play it, and a problem when too far ([A/V sync](av-sync.html)) |
| `sync-tolerance=itu` | `itu` | how far apart is a problem with `sync-test`: `itu` (audio up to 45 ms late, 125 ms early: ITU-R BT.1359), `ebu` (40 ms late, 60 ms early: EBU R37), or `LATE/EARLY` such as `30ms/50ms` |
| `ignore=frozen:display+clipping` | – | problems not to report: a kind everywhere (`clipping`), or at one element (`frozen:display`: its name, or its path such as `pipeline0/display`), joined by `+`. They are not shown, counted, or recorded; a kind it does not know (a typo) is reported when the program starts |
| `frame-readers=system+gl` | all | where video frames are read for frozen and black pictures and the pictures of pinned pads: `system` (normal memory), `gl`, `d3d11`, `d3d12`, `dmabuf`, joined by `+` |
| `pin=pipeline0/display:sink+pipeline0/sound:sink` | – | pads the page pins when it opens, as if clicked: their paths, joined by `+` (`pipeline-monitor watch` sets it) |
| `recordings=PATH` | `~/.local/share/pipeline-monitor/recordings` (Windows: `%LOCALAPPDATA%\pipeline-monitor\recordings`) | where recordings go (on Windows write the path with `/`) |
| `record-file-max=SIZE` | `100M` | a recording ends at this size |
| `record-total-max=SIZE` | `1G` | above this, the oldest recordings are deleted |
| `address=0.0.0.0` | `127.0.0.1` | where the page listens: this machine only, or another address so the page can be opened from elsewhere ([below](#remote)) |
| `token=…` | random | the token the page needs when it listens beyond this machine; `token=none` for none ([below](#remote)) |
| `secrets=show` | hidden | show passwords in addresses and secret properties (`password`, `…-pw`, `…-key`, …) in the page and `status`; recordings always hide them |
| `ui-dir=PATH` | – | for working on the page itself: serve its files from this folder |

Sizes take `K`, `M` or `G`.

**The `pipeline-monitor` command** opens recordings without a program:

| | |
|---|---|
| `pipeline-monitor` | the recordings in the folder |
| `pipeline-monitor open FILE.jsonl` | that recording |
| `--recordings DIR` | another folder |
| `--port N` | the port (default 8766, or the next free one) |
| `--no-browser` | only print the address |
| `pipeline-monitor status` | what the page shows, as text ([below](#status)) |
| `pipeline-monitor watch URI --sync-test` | a stream or a file, with A/V sync measured ([A/V sync](av-sync.html)) |
| `pipeline-monitor sync-source URI` or `--file FILE` | the A/V sync test signal, live or as an MP4 file ([A/V sync](av-sync.html)) |
| `--version` | the version |

<h3 id="problems">Saving the seconds before a problem</h3>

For a program that runs for hours with no one watching:
`GST_TRACERS="pipeline-monitor(record=problems)"`. It keeps the last 30 s
in memory and writes nothing until a problem appears: an error, or data
that stops moving (a full queue, a blocked push, a stuck or starved
pipeline, a stream that stalled, a frozen or black picture, silence, a
silent channel, audio dropouts, audio drift). Then it saves those seconds
and 10 s more as a recording (longer while more problems follow: one
incident, one file), and prints where:

```
pipeline-monitor: saved 35 s around "pipeline0/queue1 has been full for 5 s": …/pipeline-monitor-my-program-20261201-031502-problem-full.jsonl
```

It opens like any recording. A problem that comes back after it was gone
for 10 s is saved again, so a pipeline that fails now and then gets one
file each time; up to `record-problems-max` files and
`record-problems-size` in a run. A crash is not saved: for that, use the
system's crash dump.

<h3 id="overnight">A whole night, charted</h3>

To see how values change over hours (a queue filling, the round trip
rising, memory growing) with no one watching, record everything and chart
the recording the next morning:
`GST_TRACERS="pipeline-monitor(record=on,record-file-max=1G,record-total-max=2G)"`.
A busy program writes about 10 kB a second, so the default 100M lasts
about 3 hours. With the page open instead, a chart shows everything since its value was
charted, up to a day (zoom in with + or a drag).

<h3 id="remote">On another machine</h3>

The page listens on this machine only, by default. To watch a program
that runs on a board, a server or in a container:

- **SSH tunnel** (encrypted, nothing to change): leave the program as it
  is, run `ssh -L 8765:127.0.0.1:8765 that-machine` here, and open
  `http://127.0.0.1:8765/`.
- **On your network:** start the program with
  `GST_TRACERS="pipeline-monitor(address=0.0.0.0)"`. It prints a link with
  a token, e.g. `http://jetson.local:8765/?token=4f9c…`; only that link
  opens the page. The browser keeps the token, so it is needed once. With
  `token=…` you choose it, and it stays the same across restarts.
- **Docker:** `address=0.0.0.0` in the container, `docker run -p 8765:8765
  …`, and the printed link with the host's address.

With `address=0.0.0.0` it prints the link with the address the machine
uses by default, and a second one with its name. A machine with several
networks (Ethernet, Wi-Fi, a VPN) can be reached on each. To listen on one
only, give its address, e.g. a VPN's: `address=10.8.0.5`; it must be an
address of this machine. `port=N` sets the port, as without it.

The connection is not encrypted: on a network you do not trust, use the
SSH tunnel or a VPN. Do not open the port to the internet: anyone on the
way could read the token. On a public address the program warns at start. `token=none` opens the page to anyone who can reach
the machine; it warns at every start. `pipeline-monitor status --url`
takes the printed link, token included.

<h3 id="status">In the terminal: <code>pipeline-monitor status</code></h3>

With your program running with the tracer, `pipeline-monitor status`
prints what the page shows: each program, its pipelines and states, queue
fill, its sinks against the clock, CPU, the problems found with their
hints, and errors and warnings.

```
appsrc-scenarios (pid 27033) at http://127.0.0.1:8765/
  GStreamer 1.28.8, pipeline-monitor 0.22.0
camera0  PLAYING  live  running 0:00:08.205  latency 0 ns  clock GstSystemClock
  3 elements; queues, fullest first: out0 0 %
display  PLAYING  live  running 0:00:08.205  latency 0 ns  clock GstSystemClock
  3 elements; queues, fullest first: in 8582 % bytes
Process: CPU 1 % of a core, memory 42.8 MiB, 6 threads
Problems
  warning  display/in has held more than its max-bytes for 7 s (86×), and keeps queueing
           More is pushed into it than leaves it. Past its limits
           appsrc only emits enough-data; to stop there, set
           block=true (the push waits) or leaky-type (it drops).
  warning  display/in sends camera0/out0's buffers in a segment from 0:00:00.000, not the one they arrived in (from 0:00:05.000)
           Their timestamps are read against another start, so they
           play at another time. appsrc keeps its own segment
           unless samples are pushed (push-sample) with
           handle-segment-change=true and format=time.
Log: no errors or warnings
```

Every line is something pipeline-monitor observed in the running
program: states, levels, the formats negotiated, what elements reported.
Hints explain what an observation means; none is a guess.

| | |
|---|---|
| `--element NAME` | one element: its pads with their caps and links, its queue, a sink's timing, what it dropped for QoS, an SRT element's or jitter buffer's counts, the latency it reports, the properties changed from their defaults, its problems and log entries |
| `--for 30` | follows the program for 30 s (or `1:30`), then prints what happened meanwhile: problems seen, also those gone by the end, the errors and warnings logged, each queue's highest fill, a sink's latest buffer, what was dropped or lost. With any of the others but `--watch` |
| `--pad ELEMENT:PAD` | one pad, each second until Ctrl+C, or once over `--for` seconds: buffers per second, bytes, gaps, the last buffer; for raw audio the peak and RMS level of each channel in dBFS, clipped samples and silence; for raw video the picture's brightness, whether it is black, and how long it has not changed |
| `--pad ELEMENT:PAD --events` | the events and queries that passed the pad, oldest first, with what was on it already |
| `--graph` | every element, link and negotiated format |
| `--log` (`--last N`) | errors and warnings with GStreamer's details |
| `--watch` | again every second |
| `FILE.jsonl` (`--at 12.5`) | a recording, or the moment 12.5 s in |
| `--json` | the plugin's own messages, one per line ([format](https://github.com/imgbit/pipeline-monitor/blob/main/docs/protocol.md)) |
| `--ignore frozen:display+clipping` | leaves out these problems, also from the exit code; as the `ignore` option |

It exits with 1 when it finds an error (warnings do not count; with
`--for`, an error problem or logged error at any moment of that time), 3
when no program is running with the tracer, so scripts can use it as it
is: `pipeline-monitor status --for 30` checks a program in CI.

Some problems can be right and still expected: a muted call microphone is
silence, a screen capture that goes idle or a still slide after motion is a
frozen picture, a film whose own mix is very loud can clip. Turn them off
with the `-after` options or `ignore`.

Frozen and black pictures are seen at sinks that get the picture in normal
memory (`fakesink`, `appsink`, `xvimagesink`, …) and on the GPU: OpenGL
(`glimagesink`, `autovideosink` on macOS and Linux), Direct3D 11 and 12 on
Windows (`d3d11videosink`, `d3d12videosink`), and DMABuf in a linear
layout. A GPU picture is copied down at most five times a second.
`frame-readers=system` reads normal memory only; the names are `system`,
`gl`, `d3d11`, `d3d12` and `dmabuf`, joined by `+`. Other memory (Vulkan,
CUDA, VA, NVMM, a tiled DMABuf) is not looked at; a pinned pad says so.

To ignore or mute a problem at one element, name your pipelines and
elements (`name=camera2`): unnamed ones are numbered in the order they are
made (`pipeline0`, `fakesink1`), which can change from one run to the
next.
