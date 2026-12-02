#!/bin/bash
# ci/build-apps.sh <out> [<id>...]: builds, checks and tests apps' packages, each in its own throwaway i386 Debian Trixie containers (Docker), from the repository's root with its full history, as versions count commits (ci/app-version.sh).
#
# With ids, those apps. Without, every app in apps/ whose version isn't in the apt repository yet (apt-repo/pool, either suite, when the repo branch is checked out there), so only what's changed since it was last published.
#
# For each, ci/build-app.sh builds it (the recipe's build.sh runs there, with the network, and nothing of the runner's), ci/check-app.sh checks the package as built (no network), and ci/test-app.sh installs it on a clean Trixie and runs the recipe's test.sh. What passes is left in <out>/<id>/ (its .deb, and source-ofapp-<id>/ if it has any) and listed in <out>/built.txt, a line each with its id and package file (from <out>). An app that fails, saying why, is listed in <out>/failed.txt instead, and the others go on (so one app's broken build doesn't hold back the rest), and then it exits 1. Anything else that fails stops it.
#
# What the containers print (a recipe's build.sh, and what it fetched) can't be taken as GitHub's workflow commands (::add-mask:: and so on), which are stopped while they run.
#
# ICONS=<file> uses that list of the interface's glyphs instead of openframe-sprite's src/icons.txt on GitHub.
set -euo pipefail
OUT=$(mkdir -p "$1" && cd "$1" && pwd); shift
ROOT=$(pwd)
[ -d apps ] && [ -f ci/build-app.sh ] || { echo "Run from the repository's root."; exit 1; }
RUN=(docker run --rm --security-opt seccomp=unconfined --platform linux/386)
IMAGE=i386/debian:trixie

if [ $# -gt 0 ]; then
	ids=("$@")
else
	ids=()
	for d in apps/*/; do
		id=$(basename "$d")
		[ -f "$d/shop.txt" ] || continue
		v=$(bash ci/app-version.sh "$id")
		if compgen -G "apt-repo/pool/*/ofapp-${id}_${v}_*.deb" > /dev/null; then
			echo "ofapp-$id $v is published already"
		else
			ids+=("$id")
		fi
	done
fi
: > "$OUT/built.txt"; : > "$OUT/failed.txt"
[ ${#ids[@]} -gt 0 ] || { echo "Nothing to build."; exit 0; }

if [ -z "${ICONS:-}" ]; then
	ICONS="$OUT/icons.txt"
	curl -fsSL -o "$ICONS" https://raw.githubusercontent.com/birdslikewires/openframe-sprite/main/src/icons.txt
fi
ICONS=$(cd "$(dirname "$ICONS")" && pwd)/$(basename "$ICONS")

# run <docker run's arguments>: a container, with GitHub's workflow commands stopped while it runs (and started again, whatever it did)
run() {
	local token status
	token=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
	echo "::stop-commands::$token"
	"${RUN[@]}" "$@" && status=0 || status=$?   # (so -e can't end it before they're started again)
	echo "::$token::"
	return $status
}
# one <id>: builds, checks and tests the app (run in a subshell, with -e: any failure ends it)
one() {
	local id=$1
	[[ "$id" =~ ^[a-z0-9]([a-z0-9-]{0,38}[a-z0-9])?$ ]] || { echo "$id: an app's id is lower-case letters, digits and - (at most 40, starting and ending with a letter or digit)"; exit 1; }
	for f in app.txt shop.txt build.sh; do
		[ -f "apps/$id/$f" ] || { echo "apps/$id has no $f"; exit 1; }
	done
	version=$(bash ci/app-version.sh "$id")
	# newer than any version published (a version= added later, or lowered by hand, can sort lower, and units would never take it)
	for f in apt-repo/pool/*/ofapp-"$id"_*.deb; do
		[ -e "$f" ] || continue
		v=${f##*/}; v=${v#ofapp-"$id"_}; v=${v%_*}
		dpkg --compare-versions "$version" gt "$v" || { echo "$id: $version isn't newer than $v, which is published (OpenFrames wouldn't take it)"; exit 1; }
	done
	o="$OUT/$id"
	rm -rf "$o"; mkdir -p "$o"
	echo "::group::Build ofapp-$id $version"
	run -v "$ROOT/apps/$id:/recipe:ro" -v "$ROOT/ci:/ci:ro" -v "$o:/out" "$IMAGE" \
		bash /ci/build-app.sh /recipe "$id" "$version" /out
	echo "::endgroup::"
	# The build's container wrote <out>/<id>/, so only what build-app.sh makes is taken from it: one package, named for this app and version, and its source, plain files in a folder of their own. Anything else, a second package say, stops it here, before the check, as publish signs what's listed.
	deb=""
	for f in "$o"/* "$o"/.[!.]* "$o"/..?*; do
		[ -e "$f" ] || [ -L "$f" ] || continue
		n=${f##*/}
		if { [ "$n" = "ofapp-${id}_${version}_i386.deb" ] || [ "$n" = "ofapp-${id}_${version}_all.deb" ]; } && [ -f "$f" ] && [ ! -L "$f" ] && [ -z "$deb" ]; then
			deb=$f
		elif [ "$n" = "source-ofapp-$id" ] && [ -d "$f" ] && [ ! -L "$f" ] && [ -z "$(find "$f" -mindepth 1 \( ! -type f -o -links +1 \) -print -quit)" ]; then
			:
		else
			echo "$id: the build left $n, which isn't its package or its source (plain files)"; exit 1
		fi
	done
	[ -n "$deb" ] || { echo "$id: no package ofapp-${id}_${version}_(i386|all).deb"; exit 1; }
	echo "::group::Check ofapp-$id $version"
	run --network none -v "$ROOT/apps/$id:/recipe:ro" -v "$ROOT/ci:/ci:ro" -v "$o:/out:ro" -v "$ICONS:/icons.txt:ro" "$IMAGE" \
		bash /ci/check-app.sh "/out/$(basename "$deb")" "$id" /icons.txt /recipe "$version"
	run -v "$ROOT/apps/$id:/recipe:ro" -v "$ROOT/ci:/ci:ro" -v "$o:/out:ro" "$IMAGE" \
		bash /ci/test-app.sh "/out/$(basename "$deb")" "$id" /recipe
	echo "::endgroup::"
	echo "$id $id/$(basename "$deb")" >> "$OUT/built.txt"
}
for id in "${ids[@]}"; do
	# (not "one || ...", which would turn -e off inside it)
	set +e
	( set -e; one "$id" )
	status=$?
	set -e
	if [ "$status" -ne 0 ]; then
		echo "::endgroup::"
		echo "::error::ofapp-$id didn't build, check or test (above), so isn't published"
		echo "$id" >> "$OUT/failed.txt"
		rm -rf "${OUT:?}/$id"
	fi
done
echo "Built: $(cut -d' ' -f1 "$OUT/built.txt" | tr '\n' ' ')"
[ ! -s "$OUT/failed.txt" ] || { echo "Failed: $(tr '\n' ' ' < "$OUT/failed.txt")"; exit 1; }
