#!/bin/bash
# Run from the Android tree after repo sync. Later patches can change lines
# added by earlier ones, so check each project's series as one diff.
set -euo pipefail
export LC_ALL=C
here=$(cd "$(dirname "$0")" && pwd)

series() {
	local file
	for file in "$@"; do
		cat "$file"
		printf '\n'
	done
}

apply_project() {
	local dir=$1 project=${1#"$here"/} n file
	local -a patches=("$dir"/*.patch)
	local -a apply=(git apply --directory="$project" --whitespace=nowarn)

	# Accept a previously installed prefix when a sync adds new patches.
	for ((n=${#patches[@]}; n>0; n--)); do
		if series "${patches[@]:0:n}" | "${apply[@]}" --check --reverse 2>/dev/null; then
			break
		fi
	done
	for file in "${patches[@]:0:n}"; do
		echo "already there: ${file#"$here"/}"
	done
	if ((n < ${#patches[@]})); then
		series "${patches[@]:n}" | "${apply[@]}"
		for file in "${patches[@]:n}"; do
			echo "applied: ${file#"$here"/}"
		done
	fi
}

find "$here" -name '*.patch' -printf '%h\n' | sort -u | while IFS= read -r dir; do
	apply_project "$dir"
done
