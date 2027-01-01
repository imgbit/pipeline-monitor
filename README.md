# <img src=".github/icon.svg" width="32" height="32" alt=""> pipeline-monitor

See a running GStreamer pipeline live in your browser.

![pipeline-monitor recording a pipeline: a pinned video pad showing its picture (colour bars with an orange ball), a pinned audio pad with its 5.1 level meter, one channel silent, and latency under every element](.github/screenshot.png)

Short videos: [Fix your GStreamer pipeline](https://www.youtube.com/playlist?list=PLHYOr70akpmI)
on YouTube, one problem per episode.

Try it without installing: [imaginarybit.com/pipeline-monitor](https://imaginarybit.com/pipeline-monitor/)
plays demo recordings in your browser, and the
[guide](https://imaginarybit.com/pipeline-monitor/guide/) shows how to start.

pipeline-monitor is a GStreamer tracer plugin. Enable it with one environment
variable, without changing your application, and open http://127.0.0.1:8765/.

- Your pipeline as a live graph: every element, link and state
- Problems found and named in plain words: a stream that stopped, a frozen
  or black picture, silence, clipping, leaky queues dropping, dropped frames, losses
  on SRT, RTP and WebRTC, and more
- A look inside: pin any pad to see its picture, sound levels (every
  channel, mono to 22.2 and beyond), timestamps and metadata; latency and
  CPU per element
- A/V sync measured with a test signal: in your pipeline, or in any system
  that gives out a stream or a file (an encoder, a relay, a WebRTC server)
- Charts of any value over time, saved as PNG, SVG or CSV
- Recordings of a run, or only of the moments around each problem, to play
  back later or send to someone
- `pipeline-monitor status`: the same as text, for terminals, scripts and CI
- Local by default; on another machine with a token or an SSH tunnel. The
  page loads nothing from the internet

Everything in the [tour](https://imaginarybit.com/pipeline-monitor/guide/tour.html).

## Install

Packages are attached to every [release](https://github.com/imgbit/pipeline-monitor/releases/latest).

On Ubuntu 24.04:

```sh
curl -LO https://github.com/imgbit/pipeline-monitor/releases/download/v0.23.0/pipeline-monitor_0.23.0-1.ubuntu24.04_amd64.deb
sudo apt install ./pipeline-monitor_0.23.0-1.ubuntu24.04_amd64.deb \
  gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good
```

On Debian 12 or 13, use `debian12` or `debian13` instead of `ubuntu24.04`;
on 64-bit ARM, `arm64` instead of `amd64`. The other packages are
GStreamer's `gst-launch-1.0` and the plugins the example below uses. The
plugin goes where the system's GStreamer finds it. To update, install a
newer `.deb` the same way.

On macOS with Homebrew (Apple Silicon):

```sh
brew tap imgbit/tap
brew trust imgbit/tap        # Homebrew 7 and newer
brew install pipeline-monitor
export GST_PLUGIN_PATH="$(brew --prefix)/lib/gstreamer-1.0"
```

Homebrew's GStreamer finds plugins only through `GST_PLUGIN_PATH`. Update
with `brew upgrade`. Installed before Homebrew 7? Run `brew trust
imgbit/tap` once, then `brew upgrade`. On an Intel Mac, use the zip
below: Homebrew no longer supports Intel Macs.

On Windows (x86_64), in PowerShell: GStreamer from winget, then
pipeline-monitor next to it.

```powershell
winget install gstreamerproject.gstreamer
Invoke-WebRequest https://github.com/imgbit/pipeline-monitor/releases/download/v0.23.0/pipeline-monitor-0.23.0-windows-msvc-x86_64.zip -OutFile pipeline-monitor.zip
Expand-Archive pipeline-monitor.zip $env:LOCALAPPDATA
```

It unpacks into `%LOCALAPPDATA%\pipeline-monitor-0.23.0-windows-msvc-x86_64`.
To update, unpack a newer zip the same way.

On macOS with the official GStreamer.framework (Apple Silicon and Intel),
1.28 or newer: download the macOS zip from the release, unpack it and set
`GST_PLUGIN_PATH` to its folder.

The zips are not signed. On macOS, remove the quarantine mark after
unpacking: `xattr -d com.apple.quarantine libgstpipelinemonitor.dylib
pipeline-monitor`. On Windows, if the files are blocked, run `Unblock-File`
on them or use Properties → Unblock.

For anything else (other distributions, an older GStreamer, a GStreamer
built yourself, e.g. with Cerbero), build from source.

### Try it in Docker

```sh
docker build -t pipeline-monitor -f packaging/docker/Dockerfile \
  https://github.com/imgbit/pipeline-monitor.git#v0.23.0
docker run --rm -p 127.0.0.1:8765:8765 pipeline-monitor
```

Then open http://127.0.0.1:8765/: a demo pipeline with video and audio
runs inside. To see your own, add it to the command:
`docker run --rm -p 127.0.0.1:8765:8765 pipeline-monitor gst-launch-1.0 …`.

## Build from source

Requires GStreamer 1.22 or newer, libsoup 3, json-glib and Meson.

On Ubuntu 24.04, Debian 12 or Debian 13:

```sh
sudo apt install meson ninja-build pkg-config libgstreamer1.0-dev \
  libgstreamer-plugins-base1.0-dev \
  libsoup-3.0-dev libjson-glib-dev gstreamer1.0-plugins-base \
  gstreamer1.0-plugins-good gstreamer1.0-plugins-bad
```

On macOS with Homebrew:

```sh
brew install meson ninja pkgconf gstreamer libsoup json-glib
```

On Windows, install the official GStreamer MSVC package from
[gstreamer.freedesktop.org](https://gstreamer.freedesktop.org/download/)
with the development files, and Meson with `pip install meson ninja`. Then,
in a command prompt (adjust `GST` if you installed GStreamer elsewhere):

```bat
set GST=C:\Program Files\gstreamer\1.0\msvc_x86_64
set PATH=%GST%\bin;%PATH%
set PKG_CONFIG_PATH=%GST%\lib\pkgconfig
```

Then:

```sh
meson setup build
meson compile -C build
meson test -C build
```

On Windows, use `meson setup build --vsenv` so that Meson finds the Visual
Studio compiler.

## Use

```sh
GST_TRACERS=pipeline-monitor \
  gst-launch-1.0 videotestsrc is-live=true ! videoconvert ! autovideosink
```

On Windows, in a new PowerShell window (GStreamer's installer sets
`GSTREAMER_1_0_ROOT_MSVC_X86_64`, not `PATH`):

```powershell
$env:PATH = "$env:GSTREAMER_1_0_ROOT_MSVC_X86_64\bin;$env:PATH"
$env:GST_PLUGIN_PATH = "$env:LOCALAPPDATA\pipeline-monitor-0.23.0-windows-msvc-x86_64"
$env:GST_TRACERS = "pipeline-monitor"
gst-launch-1.0 videotestsrc is-live=true ! videoconvert ! autovideosink
```

If you built it yourself, also set `GST_PLUGIN_PATH` to the `build/src`
folder (`GST_PLUGIN_PATH=$PWD/build/src`, on Windows
`set GST_PLUGIN_PATH=%CD%\build\src`).

Then open the address it prints, by default http://127.0.0.1:8765/.

- In your own application, set `GST_TRACERS=pipeline-monitor` in the
  environment or with `setenv()` before `gst_init()`.
- Options go in brackets, e.g. `pipeline-monitor(port=9000,record=on)`:
  the port, recording from the start, holding the program until the page
  is open, and more; see [Options](https://imaginarybit.com/pipeline-monitor/guide/options.html).
- Problems you expect (a still picture on purpose, a muted channel) can be
  left out with `ignore=frozen:display`, or muted in the page.
- Add-on modules can add more: e.g. decoders for metadata the plugin
  shows only as bytes. It loads them from `pipeline-monitor/addons` next
  to its plugin folder and from `PM_ADDONS_PATH`; `addons=none` loads none.
- Try the example, with video, audio, subtitles and a branch added and
  removed every two seconds: `./examples/run-example.sh --serve` (on
  Windows, run `build\examples\serve.exe` with `GST_PLUGIN_PATH` set as
  above).

By default the page is open only on this machine, and only to its own page.
To open it from elsewhere (a board, a server, a container), see
[On another machine](https://imaginarybit.com/pipeline-monitor/guide/options.html#remote):
an SSH tunnel, or `address=0.0.0.0` with a link that holds a token.
Passwords in addresses and secret properties are hidden in the page
(`secrets=show` shows them) and always in recordings.

### Watch a stream or a file

No pipeline of your own? `pipeline-monitor watch` plays a stream or a file
with pipeline-monitor on and opens its page:

```sh
pipeline-monitor watch srt://encoder.local:7001
pipeline-monitor watch "srt://:7001?mode=listener"
pipeline-monitor watch rtsp://camera.local/stream1
pipeline-monitor watch video.mp4 --show
```

Each video and sound goes to a sink of its own (`video-0`, `audio-0`, …),
which only looks at it; `--show` shows and plays it. The first video and
sound are pinned. The seconds around each problem are saved
(`--record=problems`, the default). A stream that stops is started again;
a file ends the command. `watch --help` has the rest.

To measure a system's A/V sync, feed it the test signal and watch what it
gives out:

```sh
pipeline-monitor sync-source srt://encoder.local:7001
pipeline-monitor watch "srt://:7002?mode=listener" --sync-test
```

The [A/V sync guide](https://imaginarybit.com/pipeline-monitor/guide/av-sync.html)
has the rest.

### In the terminal

`pipeline-monitor status` prints what the page shows, as text: each
running program with the tracer, its pipelines and states, queue fill,
CPU, problems with their hints, and errors and warnings.

```sh
pipeline-monitor status                  # every program found
pipeline-monitor status --element queue0 # one element: pads, caps, queue, properties
pipeline-monitor status --for 30         # 30 s: problems seen, errors meanwhile, highest queue fill
pipeline-monitor status --ignore frozen  # leave out problems you expect
pipeline-monitor status --pad mixer:src  # one pad each second: flow, audio levels, picture, metadata
pipeline-monitor status --pad mixer:src --events  # the events and queries that pass it
pipeline-monitor status --graph          # every element, link and caps
pipeline-monitor status --log            # the errors and warnings logged
pipeline-monitor status rec.jsonl --at 12.5  # a recording, at 12.5 s
```

It exits with 1 when it finds an error (with `--for`, at any moment of
that time), so scripts and CI can use it as it is.
`--json` gives the plugin's own messages, and the same data is on HTTP,
e.g. `curl -s http://127.0.0.1:8765/api/findings`; see
[docs/protocol.md](docs/protocol.md).

### Recordings

- **Record** in the page saves what it shows over time, **Snapshot** one
  moment; `pipeline-monitor(record=on)` records from the start, also
  without a page. `record=problems` keeps the last 30 s in memory and saves
  them each time a problem appears, for programs no one watches. Nothing is
  recorded unless you ask.
- Recordings keep pinned pads' meters and metadata;
  `record-pictures=on` keeps their pictures too (a second each, about
  200 MB an hour per video pad).
- A recording plays back read-only, with a slider and steps, in the page,
  with `pipeline-monitor open FILE.jsonl`, or on
  [imaginarybit.com/pipeline-monitor](https://imaginarybit.com/pipeline-monitor/)
  (read in your browser, not uploaded). GStreamer `.dot` files open the
  same way.
- The files are JSON Lines in `~/.local/share/pipeline-monitor/recordings`
  (Windows: `%LOCALAPPDATA%\pipeline-monitor\recordings`); the format is in
  [docs/protocol.md](docs/protocol.md#recording-files).
- Passwords in addresses (`rtsp://user:password@host`) and properties named
  like secrets (`password`, `token`, `…-pw`, `…-key`, …) are hidden in the files.
  Element names, caps, file paths and messages are kept: check a file
  before you share it.

## Tested on

macOS (Apple Silicon) with GStreamer 1.28.8, a Raspberry Pi 2 (Raspberry
Pi OS 13, 32-bit, GStreamer 1.26.2), and in CI on Ubuntu 24.04 (GStreamer
1.24), Debian 12 (GStreamer 1.22), Debian 13 (GStreamer 1.26), macOS
(Homebrew) and Windows (official GStreamer 1.28.8, MSVC). The interface the page uses is
documented for other tools: [docs/protocol.md](docs/protocol.md),
protocol 1.

## Feedback

Questions, ideas, and pipelines it got wrong are welcome in
[Discussions](https://github.com/imgbit/pipeline-monitor/discussions).
Found a bug? [Open an issue](https://github.com/imgbit/pipeline-monitor/issues/new/choose);
a recording of it helps most.

## License

LGPL-2.1-or-later, see [LICENSE](LICENSE).

The header add-on modules are built with,
`src/addon/pipeline-monitor/addon.h`, and the test files that use it
(`tests/addon_dummy.c`, `tests/addon_layout.c`) are GPL-2.0-or-later, see
[LICENSES/GPL-2.0-or-later.txt](LICENSES/GPL-2.0-or-later.txt). Nothing of
them is in the plugin or the command. `-Dlgpl_only=true` builds and installs
only LGPL code; the packages are built that way.

The pipeline-monitor and imaginarybit names and logos are not covered by the
LGPL: all rights reserved.

A commercial license, support and GStreamer consulting are available from the
author, Łukasz Huńczak: lukasz.hunczak@imaginarybit.com,
[imaginarybit.com](https://imaginarybit.com)

<a href="https://imaginarybit.com"><picture>
  <source media="(prefers-color-scheme: dark)" srcset=".github/imaginarybit-logo-dark.svg">
  <img src=".github/imaginarybit-logo-light.svg" height="32" alt="imaginarybit">
</picture></a>

The web page includes [elkjs](https://github.com/kieler/elkjs) for graph
layout, under the Eclipse Public License 2.0. See
[web/vendor/elkjs](web/vendor/elkjs).
