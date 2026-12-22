# Get started

pipeline-monitor shows a running GStreamer pipeline live in your browser:
its graph, problems, errors and warnings, queue levels, latency, its
threads and their CPU, the values flowing through pads, how its sinks keep
time, SRT and RTP losses, and the elements' properties. It is a GStreamer tracer: your program needs no changes.

**Try it first, without installing:** open a demo recording in the
[viewer](../) on this site.

![pipeline-monitor measuring a pipeline in the threads view: each element in the colour of its thread, latency under every element, a pinned pad, the audio queue's details](images/overview.png)

### Install

**Ubuntu 24.04, Debian 12 and 13** (amd64, arm64):

```sh
curl -LO https://github.com/imgbit/pipeline-monitor/releases/download/v0.20.0/pipeline-monitor_0.20.0-1.ubuntu24.04_amd64.deb
sudo apt install ./pipeline-monitor_0.20.0-1.ubuntu24.04_amd64.deb \
  gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good
```

On Debian, `debian12` or `debian13` instead of `ubuntu24.04`; on ARM,
`arm64` instead of `amd64`.

**macOS with Homebrew** (Apple Silicon):

```sh
brew tap imgbit/tap
brew trust imgbit/tap        # Homebrew 7 and newer
brew install pipeline-monitor
export GST_PLUGIN_PATH="$(brew --prefix)/lib/gstreamer-1.0"
```

On an Intel Mac, use the zip below: Homebrew no longer supports Intel Macs.

**Windows** (x86_64), in PowerShell:

```powershell
winget install gstreamerproject.gstreamer
Invoke-WebRequest https://github.com/imgbit/pipeline-monitor/releases/download/v0.20.0/pipeline-monitor-0.20.0-windows-msvc-x86_64.zip -OutFile pipeline-monitor.zip
Expand-Archive pipeline-monitor.zip $env:LOCALAPPDATA
```

**macOS with the official GStreamer.framework** (1.28 or newer): download
the macOS zip from the latest release, unpack it, set `GST_PLUGIN_PATH` to
its folder.

The zips are not signed: on macOS run `xattr -d com.apple.quarantine
libgstpipelinemonitor.dylib pipeline-monitor` in the folder; on Windows use
`Unblock-File` or Properties → Unblock if the files are blocked.

**Anything else:** build from source (see the README).

Check: `gst-inspect-1.0 pipeline-monitor` lists the tracer.

### Run

```sh
GST_TRACERS=pipeline-monitor gst-launch-1.0 videotestsrc ! autovideosink
```

On Windows, in a new PowerShell window:

```powershell
$env:PATH = "$env:GSTREAMER_1_0_ROOT_MSVC_X86_64\bin;$env:PATH"
$env:GST_PLUGIN_PATH = "$env:LOCALAPPDATA\pipeline-monitor-0.20.0-windows-msvc-x86_64"
$env:GST_TRACERS = "pipeline-monitor"
gst-launch-1.0 videotestsrc ! autovideosink
```

The program prints an address, by default `http://127.0.0.1:8765/`. Open it.
For your own program, set `GST_TRACERS=pipeline-monitor` in its
environment, or with `setenv()` before `gst_init()`.

### Or watch a stream or a file

No pipeline of your own? `pipeline-monitor watch` plays a stream or a file
with pipeline-monitor on and opens its page, with the video and sound
pinned:

```sh
pipeline-monitor watch srt://encoder.local:7001
pipeline-monitor watch "srt://:7001?mode=listener"
pipeline-monitor watch rtsp://camera.local/stream1
pipeline-monitor watch video.mp4 --show
```

It only looks at the stream; `--show` also shows and plays it. A stream
that stops is started again; the seconds around each problem are saved.
On Windows, add GStreamer's `bin` folder to `PATH` first, as above.

### Your first problem

Open **Problems** in the header. pipeline-monitor names what it finds in
plain words, for example "pipeline0 has not reached PLAYING for 4 s (it
is READY)", with the element it is about. Click the place to select the
element in the graph.

![The Problems panel: a pipeline that does not reach PLAYING, and its sink with no data](images/problems.png)

Next: [a tour of the page](tour.html).
