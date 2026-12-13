#!/bin/bash
# Usage: compare.sh MAC_OUT DKL_OUT. Compare last results by case and write detailed lists.
set -eu
export LC_ALL=C

mac=${1:?Specify the Mac output directory}/results.txt
dkl_out=${2:?Specify the dockless output directory}
dkl=$dkl_out/results.txt
test -r "$mac"
test -r "$dkl"
out=$dkl_out/compare
mkdir -p "$out"
for file in mac-counts dockless-counts transitions differences mac-problems dockless-problems; do
    : > "$out/$file.txt"
done

awk -v out="$out" '
    side == "mac" && NF >= 2 { mac[$1] = $2; cases[$1] = 1; next }
    NF >= 2 { dkl[$1] = $2; cases[$1] = 1 }
    END {
        problem = "^(Fail|Crash|Timeout|InternalError|ResourceError)$"
        for (c in cases) {
            m = c in mac ? mac[c] : "Missing"
            d = c in dkl ? dkl[c] : "Missing"
            if (c in mac) mc[m]++
            if (c in dkl) dc[d]++
            if (m ~ problem) print c, m > (out "/mac-problems.txt")
            if (d ~ problem) print c, d > (out "/dockless-problems.txt")
            if (m != d) {
                transition = m " -> " d
                transitions[transition]++
                print transition, c > (out "/differences.txt")
            }
        }
        for (s in mc) print s, mc[s] > (out "/mac-counts.txt")
        for (s in dc) print s, dc[s] > (out "/dockless-counts.txt")
        for (t in transitions) print t, transitions[t] > (out "/transitions.txt")
    }
' side=mac "$mac" side=dkl "$dkl"
for file in mac-counts dockless-counts transitions differences mac-problems dockless-problems; do
    sort "$out/$file.txt" -o "$out/$file.txt"
done
for side in mac dockless; do
    printf '%s status counts\n' "$side"
    cat "$out/$side-counts.txt"
done
printf '\nStatus transitions (Mac -> dockless)\n'
cat "$out/transitions.txt"
printf '\nProblem case lists\n'
wc -l "$out/mac-problems.txt" "$out/dockless-problems.txt"
printf '\nFull comparison in %s\n' "$out"
