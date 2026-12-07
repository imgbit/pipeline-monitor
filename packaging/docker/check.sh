#!/bin/sh
# SPDX-FileCopyrightText: 2026 Łukasz Huńczak
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Runs the image's demo as a user would and checks the page answers on the
# host, the demo pipeline plays, and pipeline-monitor status works inside.
# Usage: packaging/docker/check.sh IMAGE
set -eu

image=$1
name=pm-check-$$
port=${PORT:-8765}
docker run -d --rm --name "$name" -p "127.0.0.1:$port:8765" "$image" > /dev/null
trap 'docker stop "$name" > /dev/null 2>&1 || true' EXIT

for i in $(seq 1 60); do
  graph=$(curl -fsS "http://127.0.0.1:$port/api/graph" 2> /dev/null) && break
  sleep 1
done
if [ -z "${graph:-}" ]; then
  echo "no page on the host"
  docker logs "$name"
  exit 1
fi
curl -fsS "http://127.0.0.1:$port/" | grep -q '<title>pipeline-monitor</title>'
for element in videotestsrc0 x264enc0 mux avenc_aac0; do
  echo "$graph" | grep -q "\"name\":\"$element\"" ||
    { echo "the demo has no $element"; exit 1; }
done
docker exec "$name" pipeline-monitor status | tee /dev/stderr |
  grep -q "pipeline0  PLAYING"
# Only LGPL inside: not the add-on module header (GPL-2.0-or-later).
docker exec "$name" sh -c '! ls /usr/include/pipeline-monitor 2>/dev/null' ||
  { echo "the image has the GPL add-on header"; exit 1; }
echo "docker check passed: $image"
