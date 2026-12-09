#!/bin/sh
# Unit-test coverage: the unit test bundles' line, function and region counts per source file, from
# the profile `swift test --enable-code-coverage` left (run by `make coverage`). The integration tests
# are not counted: they test bin/dockless as it ships, not instrumented.
set -eu
cd "$(dirname "$0")/.."
data=$(dirname "$(swift test --show-codecov-path --disable-automatic-resolution)")
products=$(dirname "$data")
first=""
objects=""
for t in "$products"/*Tests.xctest; do
  name=$(basename "$t" .xctest)
  [ "$name" = IntegrationTests ] && continue
  if [ -z "$first" ]; then first="$t/Contents/MacOS/$name"; else objects="$objects -object $t/Contents/MacOS/$name"; fi
done
# shellcheck disable=SC2086
report=$(xcrun llvm-cov report -instr-profile "$data/default.profdata" "$first" $objects -ignore-filename-regex '(Tests/|checkouts/|\.build/)')
printf '%s\n' "$report" | sed "s|$PWD/||"
