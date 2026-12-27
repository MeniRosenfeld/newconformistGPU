#!/bin/bash
# Render a long animation with the Bad Apple maker, in parts. If it is interrupted, run the same command
# again: the finished parts are kept, and there is no jump between the parts.
#
# usage: badapple-render.sh <nconf binary> <input video> <output directory> [options for nconf]
# The output directory has to contain badapple-black.png and badapple-white.png.
# environment: PART (frames per part, default 600), FROM and TO (default: the whole video)

set -e
if [ $# -lt 3 ]; then sed -n '2,8s/^# \?//p' "$0"; exit 1; fi
binary=$(realpath "$1"); input=$(realpath "$2"); cd "$3"; shift 3

probe() { ffprobe -v error -select_streams v:0 -of default=nw=1:nk=1 "$@"; }
width=$(probe -show_entries stream=width "$input")
height=$(probe -show_entries stream=height "$input")
fps=$(probe -show_entries stream=r_frame_rate "$input")
frames=$(probe -count_packets -show_entries stream=nb_read_packets "$input")
from=${FROM:-0}; to=${TO:-$frames}; part=${PART:-600}
echo "${width}x$height, $fps FPS, frames $from to $((to-1)) of $frames"

export SDL_VIDEODRIVER=dummy
list=parts-$from-$to.txt; : > "$list"
state=
for ((a = from; a < to; a += part)); do
  b=$((a + part < to ? a + part : to))
  name=part-$a-$b
  echo "file '$name.mkv'" >> "$list"
  if [ ! -f "$name.done" ]; then
    echo "$(date +%T) frames $a to $((b-1)), see $name.log"
    "$binary" -q "$@" -badapple-in "$input" "$width" "$height" "$fps" -badapple-nopng \
      ${state:+-badapple-load-state "$state"} -badapple-save-state "$name.state" \
      -badapple-i "$a" "$b" "$name.mkv" > "$name.log" 2>&1 < /dev/null || { tail -5 "$name.log"; exit 1; }
    got=$(probe -count_packets -show_entries stream=nb_read_packets "$name.mkv")
    if [ "$got" != $((b-a)) ]; then echo "$name.mkv has $got frames, not $((b-a))"; exit 1; fi
    touch "$name.done"
  fi
  state=$name.state
done
ffmpeg -v error -y -f concat -i "$list" -c copy "video-$from-$to.mkv" < /dev/null
echo "$(date +%T) created video-$from-$to.mkv"
