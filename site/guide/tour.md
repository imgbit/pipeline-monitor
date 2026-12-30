# Tour


- **Header:** the pipeline and its state, the number of elements, its
  running time, position and latency (its clock in the tooltip), the whole
  program's CPU and memory; the buttons **Performance**, **Recordings**,
  **Problems** and **Log** with their counts, **Charts**, and the
  connection.
- **Graph:** every element and bin with its pads and links. Click a bin's
  corner to collapse it. Zoom with the wheel or + and −; **auto-fit**
  keeps it fitted. **caps** shows the caps on every link; hover a link or
  a pad for its caps and details. Queues and multiqueues show their level
  on each pad's row: how full, and the limit it is nearest (bytes, time or
  buffers). **.dot** saves GStreamer's own `.dot` of the pipeline shown.
- **Threads:** **threads** colours every element and link by the thread
  that runs it. A queue starts a thread, so it shows two colours: the one
  that brings data in and its own. The legend lists the threads with their
  CPU; hover an element for its threads by name.
![The threads view: each thread in its own colour, queues in two, the legend with each thread's CPU](images/threads.png)

- **Details:** click an element: its factory, state and path, a queue's
  level, its pads and what they link to, its errors and warnings, its
  latency, and all its properties (live when pinned).
- **appsrc and appsink:** their details add their own queue and the
  segment each sends or receives. **Data from appsink** names the appsink
  that feeds an appsrc, found from the data, with the same buffer at both
  ends: PTS, segment, running time, each pipeline's clock and base time,
  and when each plays it. When the program copies the data, choose an
  appsink to compare with.
- **Explanations:** what is underlined with dots has one: hover it, or tap
  it on a phone.
![Pinned pad and pinned properties: their cards, live](images/pins.png)

- **Pinned pads:** click a pad to pin it: a card with buffers per second,
  gaps, the last buffer's age and timestamps, its delay against the
  clock. Fold, move or close the card. **time** in the header switches how
  times are shown (auto, ns, ms, s).
- **Events and queries:** the card's **events** tab lists what passed the
  pad since it was pinned, newest first: caps, segments, seeks and
  flushes, QoS, tags, EOS, and queries with their answers (caps,
  accept-caps, allocation, latency…). A query refused shows in red. A seek
  with its flush and new segment, and the formats agreed at the start,
  show as one entry each; repeats are counted. Click an entry for all of
  it, with **copy**. Filters: events, queries, refused, no QoS. Pin two
  pads to compare them side by side.

![A pinned video pad with its picture, and a pinned audio pad with its level meter](images/media.png)

- **Pictures and levels:** pin a pad of raw video for a small picture of
  it once a second, with its brightness, black frames, and how long the
  picture has stayed exactly the same (a frozen source or a stuck
  decoder). Pin a pad of raw audio for its level meters: peak and RMS in
  dBFS, clipped samples and silence, for every channel. Stereo shows a
  bar and a row per channel; 3 to 16 channels vertical bars, in pairs; more
  one dot per channel. Channels are named from the caps' channel mask (FL,
  FR, C, LFE…), else numbered. With 3 or more, the **channels** tab lists
  every channel with a bar and its values (click a column to sort); a
  channel with a problem (silent while its pair plays, clipping) has a
  border, and clicking its bar or dot opens its row.
- **Pinned properties:** in the details, pin a property: a card with its
  value, live; counters show their rate.
- **Sinks:** a sink's details have **Timing**: how early or late its
  buffers arrive against the pipeline clock (the average, and the closest
  or the latest one in the last second), how many were late, rendered and
  dropped, and the settings that shift its time.
- **QoS:** decoders, converters and encoders drop frames that would be
  late, before the sink sees them, so the sink's own counts miss them.
  Such an element's details have **QoS**: how many it dropped.
- **SRT and RTP:** an SRT source or sink, or an RTP jitter buffer (also
  inside rtpbin and webrtcbin), shows what it counts itself: packets lost,
  recovered and dropped, late, RTT, rate and latency; an SRT listener, per
  caller.
- **Latency:** **Measure** in an element's details, or **latency** under
  the graph for every element: how long data takes through it
  (processing included), next to the latency it reports (what it holds on
  purpose, as GStreamer's latency query answers). Over a whole chain: pin
  its last pad, then **Measure from…** on the card (it stays marked) and
  click its first pad; the time can be charted. Click it again to stop.
- **Performance:** the program's CPU and memory over the last minute, and
  each GStreamer thread: its CPU (100 % is one core kept busy) and the
  elements it runs; click one to select it. Other threads (an element's
  own helpers, such as an encoder's, and the program's) are added up, or
  listed one by one. In a recording, the moment shown and the minute
  before it.
![The Performance panel: the program's CPU and memory, its threads, each GStreamer thread with its CPU and the elements it runs](images/performance.png)

- **Charts:** hover a value and click the chart button next to it: it is
  added to the chart in the **Charts** panel. Most numbers can be charted:
  a queue's fill (or how full against its limit), a sink's timing, SRT and
  RTP numbers, a pinned pad's rate, gaps, delay, PTS and DTS (to see them
  go backwards), buffer size, a picture's brightness and audio levels,
  measured latency, the pipeline's latency, a pinned property, the CPU and
  memory. Where a value holds several numbers (min / avg / max), choose
  one or all. Values with the same unit share a lane; counters (lost,
  dropped, rendered) are shown per second. Live, a chart shows everything
  since the value was charted (up to a day), following now; **−** and
  **+**, or the mouse wheel, show more or less time, still following.
  Drag across the chart to look at a stretch: it holds still (the values
  keep coming) until **live**; double click for all again. Zoomed in, a
  drag moves along the time instead (Shift+drag picks a stretch again). Where the
  values stopped for a while, the line breaks. **clear** starts the
  values again; **axis** switches the time axis between the time of day
  and the time elapsed. In a recording, the whole recording, with the
  slider's moment marked; click the chart to go there, drag to zoom in.
  Zoomed in far enough, each measured point is a dot, and hovering shows
  its value. **PNG** and **SVG** save the picture (SVG stays sharp at any
  size), with the names of its lines; **CSV** every value. **+** next to the tabs adds a
  chart and names it; double click a name to change it. The charts are
  kept in this browser, not in recordings: open another recording and the
  same values are charted from it. For a whole night, see
  [overnight](options.html#overnight).
![Charts in a recording of an SRT feed: the round trip climbing to over 300 ms, packets per second falling to zero when the link is cut, the losses, and the slider's moment](images/charts.png)

- **Problems:** what pipeline-monitor finds: data that stopped and where,
  pipelines not reaching their state, sinks with no data, leaky queues dropping,
  formats that do not match, sinks behind their time or dropping late
  buffers, frames dropped before the sink, SRT packets dropped, RTP
  packets lost, a thread that uses a whole core where the pipeline must
  keep up, elements still alive after leaving their pipeline, a frozen
  or black picture, silence, a silent channel, clipping, audio
  dropouts and drift. Each names its element. **mute** hides one in this browser,
  **all …** every one of its kind; the recordings still have them.
- **Log:** the program's errors and warnings, per element; mute an
  element's.
- **Recordings:** **Record** (or Space) saves everything the page shows
  over time, **Snapshot** one moment. Files you can play back here, or send with a
  bug report. **Add file…** opens one from your computer, or a GStreamer
  `.dot` file.
![A demo in the viewer: its question and answer, play, the steps, the slider, the time and the step; the list of recordings](images/viewer.png)

- **Viewer:** a recording opens read-only at its start, with ▶ (or Space), the speed
  and a slider to any moment. Marks under the slider show where each
  problem starts (hover for which); click one to go there. ◂ and ▸ (or the arrow keys) step from one
  recorded moment to the next; click the time or the step to type where to
  go. Where the recording has no pipeline, the page says when it appears and
  takes you there. Its pins show the recorded values.
- **Sharing a recording:** put the file where anyone can read it, a gist or
  a file in a GitHub repository (compressed as `.jsonl.gz` too, which most
  sites take), and **Share** on its row gives a link that opens it in the
  viewer on this site, for anyone, with nothing to install:
  `imaginarybit.com/pipeline-monitor/#file=` and the file's raw link. Some
  sites do not let other pages read their files: the page says so.
- **A .dot file:** a pipeline graph your program dumped
  (`GST_DEBUG_DUMP_DOT_DIR`), drawn like a live pipeline, with states, caps
  and properties; where a link failed, what each side accepts. It is one
  moment without live data, so Performance, Problems and Log are hidden.
  Element factories are looked up from the type, and say so.
- **When the program ends or is killed:** the page keeps the last state
  and connects again by itself when the program runs again.
