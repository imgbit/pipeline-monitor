# SPDX-FileCopyrightText: 2026 Łukasz Huńczak
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# pipeline-monitor with GStreamer, to try it without installing anything.
#   docker build -f packaging/docker/Dockerfile -t pipeline-monitor .
#   (or straight from GitHub: docker build -f packaging/docker/Dockerfile
#    -t pipeline-monitor https://github.com/imgbit/pipeline-monitor.git#vX.Y.Z)
#   docker run --rm -p 127.0.0.1:8765:8765 pipeline-monitor
#   docker run --rm -p 127.0.0.1:8765:8765 pipeline-monitor \
#     gst-launch-1.0 videotestsrc is-live=true ! queue ! fakesink sync=true

FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
      meson ninja-build pkg-config gcc libglib2.0-dev-bin \
      libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
      libsoup-3.0-dev libjson-glib-dev python3 \
    && rm -rf /var/lib/apt/lists/*
COPY . /src
# Where Debian and Ubuntu's GStreamer looks: /usr/lib/<multiarch>.
RUN meson setup /build /src --prefix=/usr --libdir lib/$(gcc -print-multiarch) \
      --buildtype=release -Dlgpl_only=true \
    && meson compile -C /build \
    && DESTDIR=/out meson install -C /build

FROM ubuntu:24.04
LABEL org.opencontainers.image.source="https://github.com/imgbit/pipeline-monitor" \
      org.opencontainers.image.description="See a running GStreamer pipeline live in your browser" \
      org.opencontainers.image.licenses="LGPL-2.1-or-later"
RUN apt-get update && apt-get install -y --no-install-recommends \
      gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
      gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav \
      libsoup-3.0-0 libjson-glib-1.0-0 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/ /
COPY packaging/docker/start.sh /usr/local/bin/pipeline-monitor-start
# Inside the container the page must listen on all addresses to be reached
# through -p; publish it on the host as 127.0.0.1:8765 only (no token then).
ENV GST_TRACERS="pipeline-monitor(address=0.0.0.0,token=none)"
EXPOSE 8765
ENTRYPOINT ["pipeline-monitor-start"]
