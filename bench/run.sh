#!/bin/sh
# Compares the proxy with different thread counts, and with and without its cache.
# Usage: bench/run.sh [build folder]
set -e
build=${1:-build}
port=18080

measure() {
    label=$1; threads=$2; cache=$3
    "$build/proxy" --port $port --threads "$threads" --queue 1024 --cache-mb "$cache" > /dev/null &
    pid=$!
    sleep 0.5
    printf '%-28s' "$label"
    "$build/load_test" $port 64 "$4" 20 100 || true
    kill $pid
    wait $pid || true
}

echo "64 clients, 100 pages of 10 KB, origin answers after 20 ms"
measure "1 thread, no cache" 1 0 300
measure "16 threads, no cache" 16 0 5000
measure "64 threads, no cache" 64 0 10000
measure "64 threads, 64 MB cache" 64 64 50000
