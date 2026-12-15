#!/bin/bash
# ci/check-app.sh <deb> <id> <icons.txt> <recipe> [<version>]: checks an app's package, as built, can do no more than an app should, whatever its recipe did. Needs dpkg-deb; doesn't install it (ci/test-app.sh does that). <icons.txt> is the interface's list of tile glyphs (openframe-sprite's src/icons.txt), <recipe> the app's folder (apps/<id>/, for its depends.txt), and <version> the version ci/build-apps.sh meant it to have. Prints each problem and exits 1 if there are any.
#
#   - files only, with no maintainer scripts, triggers or conffiles (control and md5sums only)
#   - a control file of plain "Field: value" lines (and a description's indented ones), with only the fields ci/build-app.sh writes, so no Pre-Depends, Conflicts, Breaks, Replaces, Provides, Essential and so on, and Depends only packages by name (and version): shared libraries, which a build's programs link against, and what the recipe's depends.txt names
#   - files only in the app's own places, /usr/lib/ofapp-<id>/, /usr/share/ofapp-<id>/, /usr/share/doc/ofapp-<id>/ and its manifest, /usr/share/sprite/apps/<id>.app
#   - only plain files, folders and symlinks that stay in those places (never by way of another of its symlinks); all root's, nothing setuid, setgid or sticky, nothing anyone else can write; plain names, each once
#   - text the interface shows (the control file, which the Shop's page is made from, and the manifest) only in characters its fonts have
#   - its manifest one the interface reads, as text (no control characters), with no builtin=, a glyph the interface has, and only network, sound, microphone, music and media to ask for (and lowports, a service's) (what the Shop shows, X-Sprite-Allow, the same), and a category, X-Sprite-Category, only games, and only for an app
set -uo pipefail
DEB=$1 ID=$2 ICONS=$3 RECIPE=$4 VERSION=${5:-}
PKG=ofapp-$ID
FAILS=0
bad() { echo "$PKG: $*"; FAILS=$((FAILS + 1)); }

[[ "$ID" =~ ^[a-z0-9]([a-z0-9-]{0,38}[a-z0-9])?$ ]] || bad "id $ID: lower-case letters, digits and - only, at most 40, starting and ending with a letter or digit"

# Control files
members=$(dpkg-deb --ctrl-tarfile "$DEB" | tar -t | sed 's|^\./||' | grep -v '^$' | sort | tr '\n' ' ')
[ "$members" = "control md5sums " ] || bad "control files other than control and md5sums: $members"

# bytes that aren't text: control characters (but tab and newline), which a line-by-line reading here could miss and a program's reading wouldn't
odd_bytes() { LC_ALL=C tr -d '\n\t\040-\176\200-\377' | wc -c; }
# characters the interface has no glyph for, each once, as U+XXXX: its fonts have ASCII, U+00A0 to U+017F, dashes, curly quotes, the bullet and the ellipsis, and nothing else (openframe-sprite's scripts/make-fonts.sh, which this must follow), so the minus sign U+2212, say, would show as nothing
undrawable() { perl -CS -ne 'while (/([^\t\n\x{20}-\x{7e}\x{a0}-\x{17f}\x{2013}\x{2014}\x{2018}\x{2019}\x{201c}\x{201d}\x{2022}\x{2026}])/g) { $u{sprintf "U+%04X", ord $1} = 1 } END { print join " ", sort keys %u }' 2>/dev/null; }

# Control fields, from the control file as it is: dpkg reads "Breaks : x" and "breaks: x" as Breaks, so every line must be "Field: value", a field's name as written here, or a description's line, indented
control=$(dpkg-deb --ctrl-tarfile "$DEB" | tar -xO ./control) || bad "no control file"
[ "$(dpkg-deb --ctrl-tarfile "$DEB" | tar -xO ./control | odd_bytes)" -eq 0 ] || bad "control: control characters"
u=$(undrawable <<< "$control"); [ -z "$u" ] || bad "control: characters the interface can't show, in the Shop: $u (the recipe's shop.txt, perhaps)"
odd=$(grep -nvE '^([A-Z][A-Za-z0-9-]*: [^[:space:]].*| [^[:space:]].*)$' <<< "$control" | head -3)
[ -z "$odd" ] || bad "control: lines that aren't \"Field: value\" or a description's: $(echo $odd)"
fields=$(sed -n 's/^\([A-Z][A-Za-z0-9-]*\): .*/\1/p' <<< "$control")
dup=$(sort <<< "$fields" | uniq -d)
[ -z "$dup" ] || bad "control: fields twice: $(echo $dup)"
for f in $fields; do
	case "$f" in
		Package|Version|Architecture|Section|Priority|Maintainer|Installed-Size|Depends|Homepage|Description) ;;
		X-Sprite-Name|X-Sprite-Kind|X-Sprite-Category|X-Sprite-Icon|X-Sprite-Color|X-Sprite-Allow|X-Sprite-Author|X-Sprite-Licence|X-Sprite-Community) ;;
		*) bad "control field $f isn't one an app has" ;;
	esac
done
[ "$(dpkg-deb -f "$DEB" Package)" = "$PKG" ] || bad "Package is $(dpkg-deb -f "$DEB" Package), not $PKG"
case "$(dpkg-deb -f "$DEB" Architecture)" in i386|all) ;; *) bad "Architecture isn't i386 or all" ;; esac
[ -z "$VERSION" ] || [ "$(dpkg-deb -f "$DEB" Version)" = "$VERSION" ] || bad "Version is $(dpkg-deb -f "$DEB" Version), not $VERSION"
# Depends: packages by name, each perhaps with a version, or alternatives of them (whatever they are is Debian's, which test-app.sh installs from). Each is a shared library (named for its soname, as Debian names them: lib<name><version>, perhaps with t64, -turbo and the like after it, but PAM's, NSS's and Apache's modules, which change the system as they're installed) or a package the recipe's depends.txt names, as build-app.sh has them, so a build can't bring in a server or anything else of Debian's that the recipe doesn't show.
listed=" $( [ -f "$RECIPE/depends.txt" ] && sed 's/#.*//' "$RECIPE/depends.txt" | tr -s ' \t\n' ' ') "
deps=$(dpkg-deb -f "$DEB" Depends | tr '\n' ' ')
if [ -n "${deps// }" ]; then
	IFS=, read -ra items <<< "$deps"
	for it in "${items[@]}"; do
		IFS='|' read -ra alts <<< "$it"
		for a in "${alts[@]}"; do
			a=$(sed 's/^[[:space:]]*//; s/[[:space:]]*$//' <<< "$a")
			[[ "$a" =~ ^[a-z0-9][a-z0-9+.-]+(:any)?( \((<<|<=|=|>=|>>) [A-Za-z0-9.+~:-]+\))?$ ]] || { bad "Depends: $a isn't a package's name (and version)"; continue; }
			n=${a%% *}; n=${n%:any}
			[[ " $listed " == *" $n "* ]] && continue
			[[ "$n" =~ ^(lib[a-z0-9+.-]*[0-9](t64|-turbo|-gnutls|-openssl|-heimdal)?|zlib1g)$ && ! "$n" =~ ^lib(pam|nss|apache2)- ]] ||
				bad "Depends: $n isn't a shared library, or a package the recipe's depends.txt names"
		done
	done
fi
[[ "$(dpkg-deb -f "$DEB" X-Sprite-Community)" =~ ^https://[^[:space:]]+$ ]] || bad "X-Sprite-Community, where to ask about the app, isn't an https:// address"

# Its files, from tar's listing with numeric owners. An odd name (a space, a quote) comes quoted, so the check on names below refuses it, and anything after a name but a symlink's target is refused.
listing=$(dpkg-deb --fsys-tarfile "$DEB" | tar -tv --numeric-owner --quoting-style=shell-escape) ||
	bad "its files can't be listed"
ok_place() {   # a path (no leading ./ or /) in the app's own places
	case "$1" in
		usr/lib/$PKG|usr/lib/$PKG/*|usr/share/$PKG|usr/share/$PKG/*|usr/share/doc/$PKG|usr/share/doc/$PKG/*) return 0 ;;
		usr/share/sprite/apps/$ID.app) return 0 ;;
	esac
	return 1
}
# its symlinks, by name, so a symlink's target can't go by way of another of them (which the text of the target doesn't show: a/../.. through a link a goes wherever a does)
declare -A LINKS=()
while read -r perms _ _ _ _ name _; do
	[ "${perms:0:1}" = l ] || continue
	name=${name#./}; LINKS["${name%/}"]=1
done <<< "$listing"
manifest=no
declare -A SEEN=()
while read -r perms owner _size _date _time name rest; do
	[ -n "$perms" ] || continue
	name=${name#./}; name=${name%/}
	type=${perms:0:1}
	[ -n "$name" ] || continue
	if [ "$type" = l ]; then
		[[ "$rest" =~ ^-\>\ [^\ ]+$ ]] || { bad "$name: an odd symlink ($rest)"; continue; }
	elif [ -n "$rest" ]; then
		bad "$name $rest: an odd name"; continue
	fi
	[[ "$name" =~ ^[A-Za-z0-9._+@,=/-]+$ ]] || { bad "$name: names letters, digits and ._+@,=- only"; continue; }
	# (dpkg installs the last of two, and a check reading the first would see another)
	[ -z "${SEEN[$name]:-}" ] || { bad "$name: in the package twice"; continue; }
	SEEN["$name"]=1
	[[ "/$name/" != */../* && "/$name/" != */./* ]] || { bad "$name: . or .. in its path"; continue; }
	[ "$owner" = 0/0 ] || bad "$name: owned by $owner, not root"
	[[ "$perms" =~ [sStT] ]] && bad "$name: setuid, setgid or sticky ($perms)"
	if [ "$type" != l ] && [[ "${perms:5:1}${perms:8:1}" == *w* ]]; then bad "$name: others can write it ($perms)"; fi
	if [ "$type" = d ]; then
		case "$name" in usr|usr/lib|usr/share|usr/share/doc|usr/share/sprite|usr/share/sprite/apps) continue ;; esac
	fi
	ok_place "$name" || { bad "$name: not in the app's own places"; continue; }
	case "$type" in
		d) ;;
		-) [ "$name" = "usr/share/sprite/apps/$ID.app" ] && manifest=yes ;;
		l)
			target=${rest#-> }
			[ "$name" != "usr/share/sprite/apps/$ID.app" ] || bad "$name: the manifest is a symlink"
			[[ "$target" =~ ^[A-Za-z0-9._+@,=/-]+$ ]] || { bad "$name: symlink to an odd name"; continue; }
			# where it points, resolved from the link's folder, must be in the app's places too
			if [ "${target:0:1}" = / ]; then path=${target#/}; else path="$(dirname "$name")/$target"; fi
			resolved=""
			IFS=/ read -ra parts <<< "$path"
			through=""
			for ((j = 0; j < ${#parts[@]}; j++)); do
				p=${parts[j]}
				case "$p" in
					""|.) ;;
					..) if [[ "$resolved" == */* ]]; then resolved=${resolved%/*}; else resolved=""; fi ;;
					*) resolved="${resolved:+$resolved/}$p" ;;
				esac
				# a folder on the way that's one of its symlinks (the last part may be one: that one's checked itself)
				(( j < ${#parts[@]} - 1 )) && [ -n "$resolved" ] && [ -n "${LINKS[$resolved]:-}" ] && through=$resolved
			done
			if [ -n "$through" ]; then bad "$name: symlink by way of another, $through"
			else ok_place "$resolved" || bad "$name: symlink out of the app's places, to $target"; fi
			;;
		h) bad "$name: a hard link" ;;
		*) bad "$name: not a plain file, folder or symlink ($perms)" ;;
	esac
done <<< "$listing"
[ "$manifest" = yes ] || bad "no manifest, usr/share/sprite/apps/$ID.app"

# The manifest, as the interface reads it (key=value, the last one for a key, # lines skipped)
if [ "$manifest" = yes ]; then
	m=$(dpkg-deb --fsys-tarfile "$DEB" | tar -xO "./usr/share/sprite/apps/$ID.app" | tr -d '\0')
	# (a NUL, which bash drops from $m, could make a line longer to the interface than here, and split it where this doesn't see)
	[ "$(dpkg-deb --fsys-tarfile "$DEB" | tar -xO "./usr/share/sprite/apps/$ID.app" | odd_bytes)" -eq 0 ] || bad "manifest: control characters (a NUL, say), which isn't text"
	# (the interface reads a line at a time into 768 bytes, so a longer one would be two lines to it and one here)
	awk 'length($0) > 500 { exit 1 }' <<< "$m" || bad "manifest: a line longer than 500 bytes"
	u=$(grep -v '^#' <<< "$m" | undrawable); [ -z "$u" ] || bad "manifest: characters the interface can't show: $u"
	val() { sed -n "s/^$1=//p" <<< "$m" | tail -1 | sed 's/[[:space:]]*$//'; }
	keys=$(grep -v '^#' <<< "$m" | grep '=' | sed 's/=.*//' | sort -u)
	for k in $keys; do
		case "$k" in
			name|exec|icon|color|display|handle|bar|touch|kind|allow|web|memory|screensaver|screensaver.args|option.*) ;;
			builtin) bad "manifest: builtin= is the interface's own" ;;
			*) bad "manifest: $k= isn't something the interface reads" ;;
		esac
	done
	name=$(val name) exec=$(val exec) icon=$(val icon)
	[ -n "$name" ] || bad "manifest: no name="
	[ "${#name}" -le 40 ] || bad "manifest: name= longer than 40"
	[ "$name" = "$(dpkg-deb -f "$DEB" X-Sprite-Name)" ] || bad "X-Sprite-Name isn't the manifest's name="
	[ -n "$exec" ] || bad "manifest: no exec="
	[ "${#exec}" -lt 500 ] || bad "manifest: exec= too long"
	# one command and its arguments, which the interface runs with exec: nothing a shell reads as more (no ; & | < > $ ` quotes, globs, ( ) { } ~ or #), and no VAR=value before it
	[[ "$exec" =~ ^[A-Za-z0-9_@%+=:,./-]+(\ [A-Za-z0-9_@%+=:,./-]+)*$ ]] && [[ "${exec%% *}" != *=* ]] || bad "manifest: exec= isn't one command and its arguments (put anything more in a script)"
	if [ -n "$icon" ]; then
		glyphs=$(sed 's/#.*//; s/=/ /' "$ICONS" | tr -s ' \t' '\n' | grep -v '^$')
		grep -qxF "$icon" <<< "$glyphs" || [[ "$icon" =~ ^[A-Za-z0-9]{1,2}$ ]] ||
			bad "manifest: icon=$icon isn't one of the interface's glyphs (src/icons.txt), or two letters"
	fi
	c=$(val color); [ -z "$c" ] || [[ "$c" =~ ^[0-9A-Fa-f]{6}$ ]] || bad "manifest: color=$c isn't RRGGBB"
	v=$(val display); case "$v" in ""|x11|wayland) ;; *) bad "manifest: display=$v (x11 or wayland)" ;; esac
	v=$(val handle); case "$v" in ""|normal|faint|hidden) ;; *) bad "manifest: handle=$v (normal, faint or hidden)" ;; esac
	v=$(val bar); case "$v" in ""|yes|no) ;; *) bad "manifest: bar=$v (yes or no)" ;; esac
	v=$(val touch); case "$v" in ""|yes|no) ;; *) bad "manifest: touch=$v (yes or no)" ;; esac
	kind=$(val kind); case "$kind" in ""|app|screensaver|service) ;; *) bad "manifest: kind=$kind (app, screensaver or service)" ;; esac
	[ "${kind:-app}" = "$(dpkg-deb -f "$DEB" X-Sprite-Kind)" ] || bad "X-Sprite-Kind isn't the manifest's kind="
	# (the Shop lists an app in a category of its own, if it has one: games, for now)
	v=$(dpkg-deb -f "$DEB" X-Sprite-Category); [ -z "$v" ] || { [ "${kind:-app}" = app ] && [ "$v" = games ]; } || bad "X-Sprite-Category: $v (games, for an app)"
	# an app that can be the screensaver too
	v=$(val screensaver); [ -z "$v" ] || { [ "${kind:-app}" = app ] && { [ "$v" = yes ] || [ "$v" = no ]; }; } || bad "manifest: screensaver=$v (yes or no, for an app)"
	# and what it's given to start as the screensaver, arguments as exec='s are (an app that has them must take SIGUSR1 and SIGUSR2 too, which the interface sends it when it's running already)
	v=$(val screensaver.args); [ -z "$v" ] || { [ "$(val screensaver)" = yes ] && [ "${#v}" -lt 200 ] && [[ "$v" =~ ^[A-Za-z0-9_@%+=:,./-]+(\ [A-Za-z0-9_@%+=:,./-]+)*$ ]]; } || bad "manifest: screensaver.args=$v (arguments, for an app with screensaver=yes)"
	# a service's own: the port of its web page, and the memory it needs (MB; the interface's sandbox allows 64 to 320)
	v=$(val web); [ -z "$v" ] || { [ "$kind" = service ] && [[ "$v" =~ ^[0-9]{1,5}$ ]] && [ "$v" -ge 1 ] && [ "$v" -le 65535 ]; } || bad "manifest: web=$v (a port, for a service)"
	v=$(val memory); [ -z "$v" ] || { [ "$kind" = service ] && [[ "$v" =~ ^[0-9]{2,3}$ ]] && [ "$v" -ge 64 ] && [ "$v" -le 320 ]; } || bad "manifest: memory=$v (64 to 320, for a service)"
	for a in $(val allow); do
		case "$a" in network|sound|microphone|music|media) ;; lowports|name) [ "$kind" = service ] || bad "manifest: allow=$a is for a service" ;; *) bad "manifest: allow=$a (network, sound, microphone, music, media, or lowports or name for a service)" ;; esac
	done
	[ "$(echo $(val allow))" = "$(echo $(dpkg-deb -f "$DEB" X-Sprite-Allow))" ] || bad "X-Sprite-Allow, which the Shop shows, isn't the manifest's allow="
	# an app's own switches, in its tile's sheet, up to two, or a service's, in its settings, up to three: option.<name>=<label> (up to 40 characters), a note under it (.note=, up to 120), on or off to begin with (.default=), and the arguments added to exec= while it's on (.on=) or off (.off=), as exec='s are; or, a service's only, something typed (.type=text, or name for a name that's the OpenFrame's own while it's empty), which the service is given as SPRITE_OPTION_<NAME>, with what its row shows while it's empty (.empty=, up to 40, in place of None), and, for one the service keeps itself as something else can change it, the file in its folder it's in (.live=, which Settings shows and sets, in place of services.txt)
	opts=$(grep -v '^#' <<< "$m" | sed -nE 's/^option\.([^=]*)=.*/\1/p' | sed -E 's/\.(note|default|on|off|type|empty|live)$//' | sort -u)
	for o in $opts; do
		[[ "$o" =~ ^[a-z0-9_]{1,23}$ ]] || { bad "manifest: option.$o isn't an option's name (a-z, 0-9 and _, up to 23) and what it has (=, .note=, .default=, .on=, .off=, .type=, .empty=, .live=)"; continue; }
		[ "$kind" != screensaver ] || bad "manifest: option.$o, for an app or a service (a screensaver has nowhere to set it)"
		v=$(val "option\.$o"); [ -n "$v" ] && [ "${#v}" -le 40 ] || bad "manifest: option.$o= (its label, up to 40 characters)"
		v=$(val "option\.$o\.note"); [ "${#v}" -le 120 ] || bad "manifest: option.$o.note= longer than 120"
		t=$(val "option\.$o\.type")
		case "$t" in
			""|switch)
				v=$(val "option\.$o\.default"); case "$v" in ""|on|off) ;; *) bad "manifest: option.$o.default=$v (on or off)" ;; esac
				[ -z "$(val "option\.$o\.empty")$(val "option\.$o\.live")" ] || bad "manifest: option.$o.empty= or .live= for a switch (they're for something typed)"
				for w in on off; do
					v=$(val "option\.$o\.$w"); [ -z "$v" ] || [[ "$v" =~ ^[A-Za-z0-9_@%+=:,./-]+(\ [A-Za-z0-9_@%+=:,./-]+)*$ ]] || bad "manifest: option.$o.$w= isn't arguments, as exec='s are"
				done
				;;
			text|name)
				[ "$kind" = service ] || bad "manifest: option.$o.type=$t, for a service (an app's sheet has only switches)"
				v=$(val "option\.$o\.default"); [ "${#v}" -le 40 ] || bad "manifest: option.$o.default= longer than 40"
				v=$(val "option\.$o\.empty"); [ "${#v}" -le 40 ] || bad "manifest: option.$o.empty= longer than 40"
				v=$(val "option\.$o\.live"); [ -z "$v" ] || [[ "$v" =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$ ]] || bad "manifest: option.$o.live=$v isn't a file's name in the service's folder (letters, digits, . _ and -, up to 64)"
				[ -z "$(val "option\.$o\.on")$(val "option\.$o\.off")" ] || bad "manifest: option.$o.on= or .off= for a typed option (it's given as SPRITE_OPTION_${o^^})"
				;;
			*) bad "manifest: option.$o.type=$t (switch, text or name)" ;;
		esac
	done
	if [ "$kind" = service ]; then
		[ "$(wc -w <<< "$opts")" -le 3 ] || bad "manifest: more than three options (a service's settings take three)"
	else
		[ "$(wc -w <<< "$opts")" -le 2 ] || bad "manifest: more than two options (an app's sheet takes two)"
	fi
fi

[ "$FAILS" -eq 0 ] || { echo "$PKG: $FAILS problem(s)"; exit 1; }
echo "$PKG: package checks pass"
