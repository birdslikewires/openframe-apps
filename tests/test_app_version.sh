#!/bin/bash
# test_app_version.sh tests ci/app-version.sh and ci/news.sh, which give each app's package its version and its owners' notes: a recipe's commits count, and ci/build-app.sh's, but not one of ci/build-app.sh's saying "Rebuild: none", except for an app whose recipe it changes too, and each note goes with the version its commit made. In a throwaway repository, with git, the commits all dated in December 2026:
#   bash tests/test_app_version.sh
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
FAILS=0
W=$(mktemp -d)
cd "$W" || exit 1
git init -q
mkdir -p ci apps/demo apps/other
cp "$HERE/ci/app-version.sh" "$HERE/ci/news.sh" ci/
echo "summary=Demo" > apps/demo/shop.txt
echo "summary=Other" > apps/other/shop.txt
export GIT_AUTHOR_DATE=2026-12-15T12:00:00Z GIT_COMMITTER_DATE=2026-12-15T12:00:00Z

# commit <message> <file>...: changes the files and commits them
commit() {
	local message=$1; shift
	for f in "$@"; do echo "$RANDOM" >> "$f"; done
	git add -A && git -c user.name=test -c user.email=test@example.org commit -q -m "$message"
}
# expect <name> <id> <version>
expect() {
	local got
	got=$(bash ci/app-version.sh "$2" 2>&1)
	if [ "$got" = "$3" ]; then echo "ok   $1 ($2 $3)"; else echo "FAIL $1: $2 is $got, not $3"; FAILS=$((FAILS + 1)); fi
}

commit "Both apps" ci/build-app.sh apps/demo/build.sh apps/other/build.sh
expect "the first commit" demo 26.12.1
commit "How every app is built" ci/build-app.sh
expect "a change to build-app.sh" demo 26.12.2
expect "a change to build-app.sh, another app" other 26.12.2
commit "Something only a recipe that asks gets

Rebuild: none" ci/build-app.sh
expect "Rebuild: none" demo 26.12.2
expect "Rebuild: none, another app" other 26.12.2
commit "Demo: faster

News: Demo is faster." apps/demo/build.sh
expect "a recipe's change after Rebuild: none" demo 26.12.3
expect "another app, unchanged" other 26.12.2

notes=$(bash ci/app-version.sh demo --news)
if [ "$notes" = "$(printf '26.12.3\tDemo is faster.')" ]; then echo "ok   the note goes with its version"; else
	echo "FAIL the note goes with its version: got"; sed 's/^/       /' <<< "$notes"; FAILS=$((FAILS + 1)); fi

commit "A key documented, for a recipe that asks for it

Rebuild: none" ci/build-app.sh apps/README.md
expect "Rebuild: none with the recipes' README" demo 26.12.3
expect "Rebuild: none with the recipes' README, another app" other 26.12.2

commit "Other: what it asks for, and how it's built

News: Other is better.
Rebuild: none" ci/build-app.sh apps/other/build.sh
expect "Rebuild: none with a recipe's change: that app counts it" other 26.12.3
expect "Rebuild: none with a recipe's change: the others don't" demo 26.12.3
notes=$(bash ci/app-version.sh other --news)
if [ "$notes" = "$(printf '26.12.3\tOther is better.')" ]; then echo "ok   that app's note goes with its version"; else
	echo "FAIL that app's note goes with its version: got"; sed 's/^/       /' <<< "$notes"; FAILS=$((FAILS + 1)); fi

rm -rf "$W"
echo
[ "$FAILS" -eq 0 ] && echo "All passed." || { echo "$FAILS failed."; exit 1; }
