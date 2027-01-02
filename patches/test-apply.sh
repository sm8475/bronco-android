#!/bin/bash
# Two patches edit the same line. Re-running must recognize the entire series.
set -euo pipefail
tmp=$(mktemp -d)
trap 'rm -r -- "$tmp"' EXIT
cp "$(dirname "$0")/apply.sh" "$tmp/"
cd "$tmp"
mkdir -p example patches/example
mv apply.sh patches/
echo original >example/file
write_patch() {
	printf '%s\n' '--- a/file' '+++ b/file' '@@ -1 +1 @@' "-$2" "+$3" >"patches/example/$1.patch"
}
write_patch 01 original middle
bash patches/apply.sh
grep -qx middle example/file
write_patch 02 middle final
bash patches/apply.sh
bash patches/apply.sh
grep -qx final example/file

# Applying a series to a changed checkout must not leave the first hunk behind.
echo original >example/file
write_patch 02 conflict final
if bash patches/apply.sh 2>"$tmp/errors"; then
	exit 1
fi
grep -qx original example/file
test ! -e example/file.rej
