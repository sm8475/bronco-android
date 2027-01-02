#!/bin/bash
# Get the closed files that the build needs, checked against files.txt, into files/.
# They belong to Qualcomm, Motorola and Egis and are not part of this repository.
# fetch.sh [DIR]: DIR holds copies of both repositories, instead of a download.
set -euo pipefail
cd "$(dirname "$0")"
declare -A commit=(
	[sm8475-common]=acfb93d69a8aa207b808912a557a034d1f854df2
	[bronco]=ecf4c00d9338974fc4a8b3f596bac5b264c47fa0
)
while read -r sum repo path; do
	[ "$sum" != "#" ] || continue
	out=files/${path##*/}
	if ! echo "$sum  $out" | sha256sum -c --status 2>/dev/null; then
		mkdir -p files
		if [ $# -gt 0 ]; then
			cp "$1/$repo/proprietary/$path" "$out"
		else
			curl -fsSL --retry 3 -o "$out" "https://raw.githubusercontent.com/TheMuppets/proprietary_vendor_motorola_$repo/${commit[$repo]}/proprietary/$path"
		fi
		echo "$sum  $out" | sha256sum -c --quiet
	fi
done < files.txt
echo "All closed files are in place."
