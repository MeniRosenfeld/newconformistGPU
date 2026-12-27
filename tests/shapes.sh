#!/bin/bash
# Map a set of test shapes: tests/shapes.sh <nconf binary> <output directory> [options, e.g. -solver cholmod]
# Compare the results of two solvers with tests/compare_maps.py. Joins are off in the maze, because their
# locations depend on rounding errors (via the scale computed by "measure").
set -e
repo=$(cd "$(dirname "$0")/.." && pwd)
nconf=$(realpath "$1"); out=$2; shift 2
mkdir -p "$out"; cd "$out"
export SDL_VIDEODRIVER=dummy OPENBLAS_NUM_THREADS=1

run() {
  local name=$1; shift
  "$nconf" -q "$@" > "$name.log" 2>&1 || { echo "$name failed"; exit 1; }
  }

pids=
start() { run "$@" & pids="$pids $!"; }
finish() { for p in $pids; do wait "$p"; done; pids=; }

start rect    "$@" -rectangle 300 151 -cm -sm rect.map
start hilbert "$@" -hilbert 3 32 2 -cm -sm hilbert.map
start maze    "$@" -joinoff -scale 0.05 -margin 0 -mim "$repo/maze.png" -mapall -sma maze.maps
start ring    "$@" -scale 2 -mim "$repo/letter-p.png" -mapat 189 378 -sma ring.maps
finish
start outer   "$@" -scale 2 -mim "$repo/letter-p.png" -cbo 20 230 -cm -sm outer.map
start inner   "$@" -scale 2 -mim "$repo/letter-e.png" -cbi 516 487 522 225 -cm -sm inner.map
start branch  "$@" -scale 2 -joinoff -mim "$repo/letter-e.png" -mapat 185 229 -sma branch.maps
finish
