#!/bin/bash
# Usage: lists.sh MUSTPASS_DIR OUT_DIR. Generate the core and quick CTS lists.
set -eu
set -o pipefail
export LC_ALL=C

mustpass=${1:?Specify the vk-default directory}
out=${2:?Specify an output directory}
mkdir -p "$out"
{
    cat "$mustpass/memory.txt"
    grep -vE '^dEQP-VK\.api\.(copy_and_blit|image_clearing|external)\.' "$mustpass/api.txt"
    sync='basic|smoke|internally_synchronized_objects|implicit|timeline_semaphore'
    grep -E "^dEQP-VK\.synchronization\.($sync)\." "$mustpass/synchronization.txt"
    sync2='basic|smoke|implicit|timeline_semaphore|none_stage'
    sync2+='|internally_synchronized_queues|layout_transition'
    grep -E "^dEQP-VK\.synchronization2\.($sync2)\." "$mustpass/synchronization2.txt"
    grep -E '^dEQP-VK\.synchronization2\.op\.' "$mustpass/synchronization2.txt" | awk 'NR%4==1'
    grep -E '^dEQP-VK\.compute\.pipeline\.' "$mustpass/compute.txt" | awk 'NR%2==1'
} > "$out/core.tmp"
awk '/^dEQP-VK\.api\.info\.(instance|device)([._]|$)/ ||
     /^dEQP-VK\.[^.]+\.smoke\./' "$out/core.tmp" > "$out/quick.tmp"
test -s "$out/quick.tmp"
mv "$out/core.tmp" "$out/core.txt"
mv "$out/quick.tmp" "$out/quick.txt"
wc -l "$out/core.txt" "$out/quick.txt"
