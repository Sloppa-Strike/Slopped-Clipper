#!/usr/bin/env bash
# Builds and runs the clip-writer test on Linux (needs libavcodec/libavformat dev packages + libx264).
# Checks keyframe-aligned cutting, timestamp rebasing and A/V sync using a synthetic flash + beep.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/src"
cp "$here"/../src/{clip_writer,packet_ring}.{h,cpp} "$work/src/"
cp "$here/shim/common.h" "$work/src/"   # replaces the Windows-only common.h
g++ -std=c++20 -O1 -I"$work/src" "$here/test_writer.cpp" "$work/src/clip_writer.cpp" "$work/src/packet_ring.cpp" \
    -o "$work/test_writer" $(pkg-config --cflags --libs libavcodec libavformat libavutil)
"$work/test_writer"
