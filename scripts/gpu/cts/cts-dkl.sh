#!/bin/bash
# Usage: cts-dkl.sh LIST OUTDIR. Run through the dockless test DOCKER_HOST.
set -eu
export LC_ALL=C
: "${DOCKER_HOST:?Set DOCKER_HOST to the isolated dockless test socket}"
unset DOCKER_CONTEXT

list=${1:?Specify a case list}
out=${2:?Specify an output directory}
test -f "$list"
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
list_dir=$(cd -- "$(dirname -- "$list")" && pwd -P)
list_name=$(basename -- "$list")
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
cts=$(cd "$here/../../../.build/gpu-cts/linux" && pwd -P)
test -x "$cts/deqp-vk"
if [ -f "$out/todo" ] && [ ! -s "$out/todo" ] && [ ! -f "$out/cur.log" ]; then
    exit 0
fi

progress() {
    if [ -f "$out/todo" ]; then
        wc -l < "$out/todo"
    else
        wc -l < "$list_dir/$list_name"
    fi
}

watch_output() {
    local line killed=0
    while IFS= read -r line || [ -n "$line" ]; do
        printf '%s\n' "$line"
        if [ "$killed" = 0 ] && [[ $line == *"[dockless gpu] renderer lost"* ]]; then
            killed=1
            docker kill "$1" </dev/null || echo "Could not kill $1" >&2
        fi
    done
}

# A newly opened case in cur.log can still represent progress after a container dies.
for ((attempt = 1; attempt <= 50; attempt++)); do
    before=$(progress)
    name=dockless-cts-$$-$attempt
    echo "Starting $name" | tee -a "$out/container.log"
    docker run --rm --gpus all --name "$name" -e ONE_CRASH_EXIT=1 -e CTS_BATCH="${CTS_BATCH:-500}" -e CTS_TIMEOUT \
        -v "$cts:/cts:ro" -v "$list_dir:/lists:ro" -v "$here/cts-run.sh:/cts-run.sh:ro" \
        -v "$out:/out" dockless-cts bash /cts-run.sh "/lists/$list_name" /out 2>&1 |
        watch_output "$name" 2>&1 | tee -a "$out/container.log"
    codes=("${PIPESTATUS[@]}")
    if [ "${codes[1]}" -ne 0 ] || [ "${codes[2]}" -ne 0 ]; then
        exit 1
    fi
    if [ -f "$out/todo" ] && [ ! -s "$out/todo" ] && [ ! -f "$out/cur.log" ]; then
        exit 0
    fi
    if [ "$(progress)" -ge "$before" ] &&
        { [ ! -f "$out/cur.log" ] || ! grep -q '^Test case ' "$out/cur.log"; }; then
        echo "No CTS progress (docker exit ${codes[0]})" | tee -a "$out/container.log" >&2
        exit 1
    fi
done
echo "CTS stopped after 50 container attempts" | tee -a "$out/container.log" >&2
exit 1
