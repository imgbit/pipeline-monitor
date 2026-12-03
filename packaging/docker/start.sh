#!/bin/sh
# SPDX-FileCopyrightText: 2026 Łukasz Huńczak
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# The container's command: a demo pipeline, or the command given. The
# addresses the tracer prints are the container's own; this one is the
# host's.
set -e
echo "pipeline-monitor in Docker: open http://127.0.0.1:8765/" \
  "(run with -p 127.0.0.1:8765:8765)" >&2
if [ $# -gt 0 ]; then
  exec "$@"
fi
exec gst-launch-1.0 -q \
  videotestsrc is-live=true pattern=ball ! \
  video/x-raw,width=640,height=360,framerate=30/1 ! queue name=video ! \
  videoconvert ! x264enc tune=zerolatency speed-preset=ultrafast ! \
  h264parse ! queue name=encoded ! mpegtsmux name=mux ! fakesink sync=true \
  audiotestsrc is-live=true wave=ticks ! audio/x-raw,channels=2 ! \
  queue name=audio ! audioconvert ! avenc_aac ! aacparse ! mux.
