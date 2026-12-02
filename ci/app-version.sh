#!/bin/bash
# ci/app-version.sh <id>: prints the version of app <id>'s package, ofapp-<id>, from the repository's root with its full history. It's <upstream>-<year.month.N> when its shop.txt gives version= (what it's built from, e.g. 4.33-26.11.1), else <year.month.N>. N counts this month's commits that changed the recipe (apps/<id>/) or how every app is built (ci/build-app.sh), as for OpenBeak's other packages, so any change to what goes into the package gives it a new version. A commit to ci/build-app.sh that changes no app's package as it's built now (something only a recipe that asks for it gets, say) says so with a "Rebuild: none" line, and isn't counted for the apps whose recipes it leaves alone, so they aren't all built and offered again unchanged; a recipe it changes counts it, as ever. With --news after the id, the owners' notes for every version instead (ci/news.sh), each version with the upstream release shop.txt gave at its commit.
set -eu
id=$1
dir=apps/$id
[ -f "$dir/shop.txt" ] || { echo "No app $id here (no $dir/shop.txt)." >&2; exit 1; }
paths=("$dir" ci/build-app.sh)
# the commits not counted: build-app.sh's saying Rebuild: none, but those that change this recipe too
skipped=$(comm -23 <(git log --grep='^Rebuild: none$' --format=%H -- ci/build-app.sh | sort) <(git log --format=%H -- "$dir" | sort) | paste -sd' ' -)
[ "${2:-}" = --news ] && exec bash ci/news.sh --upstream "$dir/shop.txt" --skip "$skipped" "${paths[@]}"
months=$(TZ=UTC git log --format='%H %cd' --date=format-local:%y.%m -- "${paths[@]}" | awk -v skip="$skipped" 'BEGIN { n = split(skip, a, " "); for (i = 1; i <= n; i++) s[a[i]] = 1 } !($1 in s) { print $2 }')
month=$(head -1 <<< "$months")
count=$(grep -cx "${month}" <<< "$months" || true)
[ -n "$month" ] && [ "$count" -gt 0 ] || { echo "Can't work out $id's version: not committed yet?" >&2; exit 1; }
upstream=$(sed -n 's/^version=//p' "$dir/shop.txt" | tail -1 | tr -d '[:space:]')
case "$upstream" in
	"") ;;
	[0-9]*) ;;
	*) echo "$dir/shop.txt: version=$upstream must start with a digit." >&2; exit 1 ;;
esac
[[ "$upstream" =~ ^[0-9A-Za-z.+~]*$ ]] || { echo "$dir/shop.txt: version=$upstream: letters, digits and . + ~ only." >&2; exit 1; }
echo "${upstream:+${upstream}-}${month%.*}.$((10#${month#*.})).${count}"
