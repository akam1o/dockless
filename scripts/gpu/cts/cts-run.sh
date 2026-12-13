#!/bin/bash
# Usage: cts-run.sh LIST OUTDIR. Resume CTS from OUTDIR using CTS (default /cts).
set -eu
export LC_ALL=C

list=${1:?Specify a case list}
out=${2:?Specify an output directory}
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
if [ ! -f "$out/todo" ]; then
    cp "$list" "$out/todo.tmp"
    touch "$out/results.txt"
    mv "$out/todo.tmp" "$out/todo"
fi

# A cap on one deqp-vk invocation (the rest of the list), not on a case; deqp's watchdog
# catches a hung case. Through gfxstream a case can take seconds, so allow hours.
limit=${CTS_TIMEOUT:-21600}
if command -v timeout >/dev/null; then
    timer=(timeout -k 10 "$limit")
elif command -v gtimeout >/dev/null; then
    timer=(gtimeout -k 10 "$limit")
else
    timer=(perl -e '
        my ($loader, $seconds) = splice @ARGV, 0, 2;
        $ENV{DYLD_LIBRARY_PATH} = $loader if length $loader;
        alarm $seconds;
        exec @ARGV or die "exec: $!";
    ' "${DYLD_LIBRARY_PATH:-}" "$limit")
fi

advance() {
    # Parse one invocation, including the open case of an interrupted invocation.
    awk '
        BEGIN {
            status = "Pass|Fail|NotSupported|QualityWarning|CompatibilityWarning"
            status = "^(" status "|InternalError|ResourceError|Crash|Timeout)$"
        }
        /^Test case \047/ {
            name = $0
            sub(/^Test case \047/, "", name)
            sub(/\047\.\..*$/, "", name)
            next
        }
        /^[[:space:]]/ && $1 ~ status {
            if (name != "") print name, $1
            name = ""
        }
        END { if (name != "") print name, "Crash" }
    ' "$out/cur.log" > "$out/batch.tmp"
    # Publish complete results before removing the recovery log.
    cat "$out/results.txt" "$out/batch.tmp" > "$out/results.tmp"
    mv "$out/results.tmp" "$out/results.txt"
    if [ "$1" != 0 ]; then
        printf '%s rc=%s at %s\n' "$(date -u +%FT%TZ)" "$1" "$(tail -n 1 "$out/batch.tmp")" |
            tee -a "$out/crashes.txt"
    fi
    rm -f "$out/cur.log" "$out/batch.tmp"
}

update_todo() {
    awk 'FILENAME == ARGV[1] { done[$1] = 1; next } !($0 in done)' \
        "$out/results.txt" "$out/todo" > "$out/todo.tmp"
    mv "$out/todo.tmp" "$out/todo"
}

if [ -f "$out/cur.log" ]; then
    advance lost
fi
update_todo

cd "${CTS:-/cts}"
archive=$PWD
while [ -s "$out/todo" ]; do
    before=$(wc -l < "$out/todo")
    rc=0
    # CTS_BATCH > 0 runs that many cases per process. The gfxstream guest driver leaks a render
    # node per VkInstance, and dockless has 1024 of them, so a long run must restart deqp-vk.
    if [ "${CTS_BATCH:-0}" -gt 0 ]; then
        head -n "$CTS_BATCH" "$out/todo" > "$out/batch.list"
    else
        cp "$out/todo" "$out/batch.list"
    fi
    "${timer[@]}" ./deqp-vk --deqp-caselist-file="$out/batch.list" --deqp-log-filename=/dev/null \
        --deqp-log-images=disable --deqp-log-shader-sources=disable \
        --deqp-archive-dir="$archive" --deqp-watchdog=enable > "$out/cur.log" 2>&1 || rc=$?
    advance "$rc"
    update_todo
    if [ "$rc" -ne 0 ] && [ "${ONE_CRASH_EXIT:-0}" = 1 ]; then
        exit 75
    fi
    if [ "$(wc -l < "$out/todo")" -ge "$before" ]; then
        echo "No CTS progress (deqp-vk exit $rc)" >&2
        exit 1
    fi
done
awk '{status[$1] = $2} END {for (name in status) counts[status[name]]++
    for (s in counts) print counts[s], s}' "$out/results.txt" | sort -k2
