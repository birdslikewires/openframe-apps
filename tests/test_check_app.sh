#!/bin/bash
# test_check_app.sh tests ci/check-app.sh, which stands between a recipe and every OpenFrame. A plain app's package passes, and each way a package could do more than an app should is refused. Packages made by hand here (not by ci/build-app.sh, which wouldn't make them), in an i386 Debian Trixie container (Docker) unless it's root in one already:
#   bash tests/test_check_app.sh
# (SHOW=1 shows what the check said for every case, passed or not)
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd)
if [ "$(id -u)" -ne 0 ] || [ ! -e /.dockerenv ]; then
	exec docker run --rm --network none --platform linux/386 -v "$HERE:/src:ro" -e SHOW="${SHOW:-}" \
		i386/debian:trixie bash /src/tests/test_check_app.sh
fi
FAILS=0
W=$(mktemp -d)
printf 'clock radio\nhome = house\n' > "$W/icons.txt"
# its recipe, for depends.txt
mkdir -p "$W/recipe"
printf '# what it runs\nperl libz-dev\n' > "$W/recipe/depends.txt"

# A plain app, "demo", in $W/pkg; each case changes a copy of it
mkdir -p "$W/pkg/DEBIAN" "$W/pkg/usr/lib/ofapp-demo" "$W/pkg/usr/share/sprite/apps" "$W/pkg/usr/share/doc/ofapp-demo"
printf '#!/bin/sh\necho hi\n' > "$W/pkg/usr/lib/ofapp-demo/run"; chmod 755 "$W/pkg/usr/lib/ofapp-demo/run"
printf 'name=Demo\nexec=/usr/lib/ofapp-demo/run\nicon=clock\ncolor=2a6f97\nallow=network\n' > "$W/pkg/usr/share/sprite/apps/demo.app"
echo copyright > "$W/pkg/usr/share/doc/ofapp-demo/copyright"
cat > "$W/pkg/DEBIAN/control" <<'EOF'
Package: ofapp-demo
Version: 26.11.1
Architecture: all
Maintainer: OpenFrame Project <noreply@openbeak.net>
Description: A demo
X-Sprite-Name: Demo
X-Sprite-Kind: app
X-Sprite-Allow: network
X-Sprite-Community: https://example.org/demo
EOF
touch "$W/pkg/DEBIAN/md5sums"

# case <name> <expect pass|fail> <shell to change the copy, run in it> [<shell to change the package built, run with $DEB>]
case_() {
	local name=$1 want=$2 change=$3 after=${4:-} d="$W/case" got
	rm -rf "$d"; cp -a "$W/pkg" "$d"
	(cd "$d" && eval "$change")
	owner=--root-owner-group; [[ "$change" == *chown* ]] && owner=""
	dpkg-deb $owner --build "$d" "$W/t.deb" > /dev/null 2>&1 || { echo "FAIL $name: couldn't build the test package"; FAILS=$((FAILS + 1)); return; }
	[ -z "$after" ] || (DEB=$W/t.deb; cd "$W" && eval "$after") || { echo "FAIL $name: couldn't change the test package"; FAILS=$((FAILS + 1)); return; }
	if out=$(bash "$HERE/ci/check-app.sh" "$W/t.deb" demo "$W/icons.txt" "$W/recipe" 2>&1); then got=pass; else got=fail; fi
	if [ "$got" = "$want" ]; then echo "ok   $name ($want)"; [ -z "${SHOW:-}" ] || sed 's/^/       /' <<< "$out"; else
		echo "FAIL $name: expected $want, got $got"; sed 's/^/       /' <<< "$out"; FAILS=$((FAILS + 1)); fi
}

case_ "a plain app" pass ':'
case_ "touch" pass 'echo touch=yes >> usr/share/sprite/apps/demo.app'
case_ "touch, not yes or no" fail 'echo touch=multi >> usr/share/sprite/apps/demo.app'
case_ "an icon alias" pass 'sed -i s/icon=clock/icon=home/ usr/share/sprite/apps/demo.app'
case_ "two letters for an icon" pass 'sed -i s/icon=clock/icon=HC/ usr/share/sprite/apps/demo.app'
case_ "a symlink inside its places" pass 'mkdir -p usr/share/ofapp-demo && ln -s ../../lib/ofapp-demo/run usr/share/ofapp-demo/run'
case_ "a screensaver" pass 'echo kind=screensaver >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ screensaver/ DEBIAN/control'
case_ "accents, dashes and curly quotes" pass 'sed -i "s/^Description: .*/Description: A café’s demo – “nice”…/" DEBIAN/control; sed -i "s/^name=.*/name=Démo/; s/^X-Sprite-Name: .*/X-Sprite-Name: Démo/" usr/share/sprite/apps/demo.app DEBIAN/control'
case_ "a minus sign in the description" fail 'sed -i "s/^Description: .*/Description: 200 $(printf "\342\210\222") 10%/" DEBIAN/control'
case_ "an emoji in the manifest" fail 'sed -i "s/^name=.*/name=Demo \xf0\x9f\x90\xa6/; s/^X-Sprite-Name: .*/X-Sprite-Name: Demo \xf0\x9f\x90\xa6/" usr/share/sprite/apps/demo.app DEBIAN/control'
case_ "a minus sign only in a manifest comment" pass 'printf "# 2 \342\210\222 1\n" >> usr/share/sprite/apps/demo.app'
case_ "no community" fail 'sed -i /^X-Sprite-Community/d DEBIAN/control'
case_ "a community not https" fail 'sed -i s/https:/http:/ DEBIAN/control'
case_ "a postinst" fail 'printf "#!/bin/sh\n" > DEBIAN/postinst; chmod 755 DEBIAN/postinst'
case_ "a preinst" fail 'printf "#!/bin/sh\n" > DEBIAN/preinst; chmod 755 DEBIAN/preinst'
case_ "triggers" fail 'echo "interest /usr" > DEBIAN/triggers'
case_ "conffiles" fail 'mkdir -p usr/share/ofapp-demo && echo x > usr/share/ofapp-demo/x && echo /usr/share/ofapp-demo/x > DEBIAN/conffiles'
case_ "a file in /usr/bin" fail 'mkdir -p usr/bin && cp usr/lib/ofapp-demo/run usr/bin/demo'
case_ "a file in /etc" fail 'mkdir -p etc/sudoers.d && echo x > etc/sudoers.d/demo'
case_ "another app's manifest" fail 'cp usr/share/sprite/apps/demo.app usr/share/sprite/apps/settings.app'
case_ "another app's places" fail 'mkdir -p usr/lib/ofapp-demo2 && echo x > usr/lib/ofapp-demo2/x'
case_ "a prefix of its places" fail 'mkdir -p usr/lib/ofapp-demox && echo x > usr/lib/ofapp-demox/x'
case_ "setuid" fail 'chmod 4755 usr/lib/ofapp-demo/run'
case_ "setgid" fail 'chmod 2755 usr/lib/ofapp-demo/run'
case_ "world-writable" fail 'chmod 666 usr/share/doc/ofapp-demo/copyright'
case_ "a sticky folder" fail 'mkdir -p usr/share/ofapp-demo && chmod 1777 usr/share/ofapp-demo'
case_ "not root's" fail 'chown -R 1000:1000 usr/lib/ofapp-demo'
case_ "a symlink up and out" fail 'ln -s ../../../../etc/shadow usr/lib/ofapp-demo/shadow'
case_ "an absolute symlink out" fail 'ln -s /etc/shadow usr/lib/ofapp-demo/shadow'
case_ "a symlink to its sibling" fail 'ln -s ../ofapp-demo2 usr/lib/ofapp-demo/x'
case_ "a symlinked folder out" fail 'mkdir -p usr/share/ofapp-demo && ln -s /etc usr/share/ofapp-demo/etc'
case_ "the manifest a symlink" fail 'mv usr/share/sprite/apps/demo.app usr/lib/ofapp-demo/demo.app && ln -s ../../../lib/ofapp-demo/demo.app usr/share/sprite/apps/demo.app'
case_ "a device" fail 'mknod usr/lib/ofapp-demo/mem c 1 1'
case_ "a fifo" fail 'mkfifo usr/lib/ofapp-demo/fifo'
case_ "a name with a space" fail 'echo x > "usr/lib/ofapp-demo/a b"'
case_ "a name with a space, then a path" fail 'mkdir -p "usr/lib/ofapp-demo/a usr/lib/ofapp-demo" && echo x > "usr/lib/ofapp-demo/a usr/lib/ofapp-demo/b"'
case_ "a symlink with a space" fail 'ln -s "/etc/shadow x" usr/lib/ofapp-demo/l'
case_ "a name with a quote" fail "echo x > \"usr/lib/ofapp-demo/a'b\""
case_ "a name with a tab" fail 'echo x > "usr/lib/ofapp-demo/a	b"'
case_ "no manifest" fail 'rm usr/share/sprite/apps/demo.app'
case_ "Conflicts" fail 'echo "Conflicts: openframe-scripts" >> DEBIAN/control'
case_ "Breaks" fail 'echo "Breaks: openframe-sprite" >> DEBIAN/control'
case_ "Replaces" fail 'echo "Replaces: openframe-scripts" >> DEBIAN/control'
case_ "Provides" fail 'echo "Provides: openframe-scripts" >> DEBIAN/control'
case_ "Pre-Depends" fail 'echo "Pre-Depends: openframe-scripts" >> DEBIAN/control'
case_ "Essential" fail 'echo "Essential: yes" >> DEBIAN/control'
case_ "Breaks, a space before its colon" fail 'echo "Breaks : openframe-sprite" >> DEBIAN/control'
case_ "Essential, a space before its colon" fail 'echo "Essential : yes" >> DEBIAN/control'
case_ "Breaks, in lower case" fail 'echo "breaks: openframe-sprite" >> DEBIAN/control'
case_ "another package's name" fail 'sed -i s/^Package:.*/Package:\ openframe-scripts/ DEBIAN/control'
case_ "builtin=" fail 'echo builtin=settings >> usr/share/sprite/apps/demo.app'
case_ "an unknown manifest key" fail 'echo sudo=yes >> usr/share/sprite/apps/demo.app'
case_ "an icon it doesn't have" fail 'sed -i s/icon=clock/icon=skull/ usr/share/sprite/apps/demo.app'
case_ "allow= something else" fail 'sed -i "s/allow=network/allow=network root/" usr/share/sprite/apps/demo.app'
case_ "exec= with arguments" pass 'sed -i "s|^exec=.*|exec=/usr/lib/ofapp-demo/run -t 100 -b host.example:80 --x=y|" usr/share/sprite/apps/demo.app'
case_ "exec= two commands" fail 'sed -i "s|^exec=.*|exec=/usr/lib/ofapp-demo/run \\&\\& /usr/lib/ofapp-demo/run|" usr/share/sprite/apps/demo.app'
case_ "exec= with a semicolon" fail 'sed -i "s|^exec=.*|exec=/usr/lib/ofapp-demo/run; /usr/lib/ofapp-demo/run|" usr/share/sprite/apps/demo.app'
case_ "exec= with a pipe" fail 'sed -i "s/^exec=.*/exec=\/usr\/lib\/ofapp-demo\/run | cat/" usr/share/sprite/apps/demo.app'
case_ "exec= with a variable" fail 'sed -i "s|^exec=.*|exec=/usr/lib/ofapp-demo/run \\\$HOME|" usr/share/sprite/apps/demo.app'
case_ "exec= after VAR=value" fail 'sed -i "s|^exec=.*|exec=FOO=1 /usr/lib/ofapp-demo/run|" usr/share/sprite/apps/demo.app'
case_ "exec= with quotes" fail "sed -i 's|^exec=.*|exec=/usr/lib/ofapp-demo/run \"a b\"|' usr/share/sprite/apps/demo.app"
case_ "no exec=" fail 'sed -i /^exec=/d usr/share/sprite/apps/demo.app'
case_ "a name not the Shop's" fail 'sed -i s/X-Sprite-Name:.*/X-Sprite-Name:\ Other/ DEBIAN/control'
case_ "a kind not the Shop's" fail 'echo kind=screensaver >> usr/share/sprite/apps/demo.app'
case_ "a game" pass 'echo "X-Sprite-Category: games" >> DEBIAN/control'
case_ "a category not the Shop's" fail 'echo "X-Sprite-Category: puzzles" >> DEBIAN/control'
case_ "a service that's a game" fail 'echo kind=service >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control; echo "X-Sprite-Category: games" >> DEBIAN/control'
case_ "a colour that isn't one" fail 'sed -i s/color=2a6f97/color=blue/ usr/share/sprite/apps/demo.app'
case_ "a symlink by way of another" fail 'mkdir -p usr/lib/ofapp-demo/d1/d2/d3/d4 && ln -s /usr/lib/ofapp-demo usr/lib/ofapp-demo/d1/d2/d3/d4/b && ln -s d1/d2/d3/d4/b/../../../../etc usr/lib/ofapp-demo/a'
case_ "a symlink to a symlink" pass 'ln -s run usr/lib/ofapp-demo/run2 && ln -s run2 usr/lib/ofapp-demo/run3'
case_ "an app that's a screensaver too" pass 'echo screensaver=yes >> usr/share/sprite/apps/demo.app'
case_ "screensaver= neither yes nor no" fail 'echo screensaver=maybe >> usr/share/sprite/apps/demo.app'
case_ "screensaver=yes on a service" fail 'printf "kind=service\nscreensaver=yes\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "screensaver.args on an app that's a screensaver too" pass 'printf "screensaver=yes\nscreensaver.args=--slideshow\n" >> usr/share/sprite/apps/demo.app'
case_ "screensaver.args without screensaver=yes" fail 'echo screensaver.args=--slideshow >> usr/share/sprite/apps/demo.app'
case_ "screensaver.args with more than arguments" fail 'printf "screensaver=yes\nscreensaver.args=--slideshow;reboot\n" >> usr/share/sprite/apps/demo.app'
case_ "a service" pass 'printf "kind=service\nweb=9000\nmemory=320\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "web= for an app" fail 'echo web=9000 >> usr/share/sprite/apps/demo.app'
case_ "memory= past 320" fail 'printf "kind=service\nmemory=512\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "allow=music" pass 'sed -i "s/allow=network/allow=network music/" usr/share/sprite/apps/demo.app; sed -i "s/X-Sprite-Allow:.*/X-Sprite-Allow: network music/" DEBIAN/control'
case_ "allow=media" pass 'sed -i "s/allow=network/allow=network media/" usr/share/sprite/apps/demo.app; sed -i "s/X-Sprite-Allow:.*/X-Sprite-Allow: network media/" DEBIAN/control'
case_ "allow=lowports, an app's" fail 'sed -i "s/allow=network/allow=network lowports/" usr/share/sprite/apps/demo.app; sed -i "s/X-Sprite-Allow:.*/X-Sprite-Allow: network lowports/" DEBIAN/control'
case_ "allow=lowports, a screensaver's" fail 'echo kind=screensaver >> usr/share/sprite/apps/demo.app; sed -i "s/allow=network/allow=network lowports/" usr/share/sprite/apps/demo.app; sed -i "s/X-Sprite-Allow:.*/X-Sprite-Allow: network lowports/; s/X-Sprite-Kind:.app/X-Sprite-Kind: screensaver/" DEBIAN/control'
case_ "allow=lowports, a service's" pass 'echo kind=service >> usr/share/sprite/apps/demo.app; sed -i "s/allow=network/allow=network lowports/" usr/share/sprite/apps/demo.app; sed -i "s/X-Sprite-Allow:.*/X-Sprite-Allow: network lowports/; s/X-Sprite-Kind:.app/X-Sprite-Kind: service/" DEBIAN/control'
case_ "an Allow not the manifest's" fail 'sed -i "s/X-Sprite-Allow:.*/X-Sprite-Allow: sound/" DEBIAN/control'
case_ "an option" pass 'printf "option.remote=Allow remote control\noption.remote.note=Anyone on the network can.\noption.remote.default=on\noption.remote.off=-e -1 -r -1\n" >> usr/share/sprite/apps/demo.app'
case_ "an option with no label" fail 'echo "option.remote.off=-e -1" >> usr/share/sprite/apps/demo.app'
case_ "an option's arguments, two commands" fail 'printf "option.remote=Remote\noption.remote.off=-e -1; reboot\n" >> usr/share/sprite/apps/demo.app'
case_ "an option's default neither on nor off" fail 'printf "option.remote=Remote\noption.remote.default=yes\n" >> usr/share/sprite/apps/demo.app'
case_ "an option's note past 120" fail 'printf "option.remote=Remote\noption.remote.note=%0121d\n" 0 >> usr/share/sprite/apps/demo.app'
case_ "an option something else" fail 'printf "option.remote=Remote\noption.remote.colour=red\n" >> usr/share/sprite/apps/demo.app'
case_ "an option's name in capitals" fail 'echo "option.Remote=Remote" >> usr/share/sprite/apps/demo.app'
case_ "three options" fail 'printf "option.a=A\noption.b=B\noption.c=C\n" >> usr/share/sprite/apps/demo.app'
case_ "three options on a service" pass 'printf "kind=service\noption.a=A\noption.b=B\noption.c=C\noption.c.type=text\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "four options on a service" fail 'printf "kind=service\noption.a=A\noption.b=B\noption.c=C\noption.d=D\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "an option on a service" pass 'printf "kind=service\noption.remote=Remote\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "an option on a screensaver" fail 'printf "kind=screensaver\noption.remote=Remote\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ screensaver/ DEBIAN/control'
case_ "a typed option on a service" pass 'printf "kind=service\noption.name=Name on AirPlay\noption.name.type=name\noption.name.note=As phones list it.\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "a typed option with a default" pass 'printf "kind=service\noption.room=Room\noption.room.type=text\noption.room.default=Kitchen\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "a typed option on an app" fail 'printf "option.name=Name\noption.name.type=text\n" >> usr/share/sprite/apps/demo.app'
case_ "a typed option with arguments" fail 'printf "kind=service\noption.name=Name\noption.name.type=text\noption.name.on=-n\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "an option of no known type" fail 'printf "kind=service\noption.name=Name\noption.name.type=number\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "a typed option, what it shows while empty" pass 'printf "kind=service\noption.server=Server\noption.server.type=text\noption.server.empty=Found on the network\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "what an option shows while empty, past 40" fail 'printf "kind=service\noption.server=Server\noption.server.type=text\noption.server.empty=%041d\n" 0 >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "what a switch shows while empty" fail 'printf "kind=service\noption.remote=Remote\noption.remote.empty=Off\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "a typed option the service keeps itself" pass 'printf "kind=service\noption.name=Name\noption.name.type=name\noption.name.live=player-name\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "an option kept in a file up and out" fail 'printf "kind=service\noption.name=Name\noption.name.type=name\noption.name.live=../../etc/shadow\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "a switch the service keeps itself" fail 'printf "kind=service\noption.remote=Remote\noption.remote.live=remote\n" >> usr/share/sprite/apps/demo.app; sed -i s/X-Sprite-Kind:.app/X-Sprite-Kind:\ service/ DEBIAN/control'
case_ "Depends on packages" pass 'echo "Depends: libc6 (>= 2.38), perl, zlib1g (>= 1:1.1.4) | libz-dev, libssl3t64 (>= 3.0.0), libluajit-5.1-2" >> DEBIAN/control'
case_ "an odd Depends" fail 'echo "Depends: libc6:amd64" >> DEBIAN/control'
case_ "Depends on a server" fail 'echo "Depends: libc6 (>= 2.38), openssh-server" >> DEBIAN/control'
case_ "Depends on a server, as an alternative" fail 'echo "Depends: libc6 (>= 2.38), nonesuch1 | openssh-server" >> DEBIAN/control'
case_ "Depends on a PAM module" fail 'echo "Depends: libpam-script1" >> DEBIAN/control'
case_ "Depends on a program depends.txt doesn't name" fail 'echo "Depends: python3" >> DEBIAN/control'
case_ "a manifest line past 500" fail 'printf "#%0600d\nbuiltin=settings\n" 0 >> usr/share/sprite/apps/demo.app'
case_ "a manifest line, NULs past 500" fail '{ printf "#"; head -c 766 /dev/zero; printf "builtin=settings\n"; } >> usr/share/sprite/apps/demo.app'
case_ "a carriage return in the manifest" fail 'printf "icon=clock\r\n" >> usr/share/sprite/apps/demo.app'
case_ "a description's lines and UTF-8" pass 'printf " Its first paragraph, by Zoë.\n .\n Its second.\n" > /tmp/d; sed -i "/^Description:/r /tmp/d" DEBIAN/control'
# mkdeb <deb> <debian-binary> <control.tar.gz> <data.tar.gz>: a package from its members, as ar would make it (there's no binutils here)
mkdeb() {
	local out=$1 f size; shift
	{
		printf '!<arch>\n'
		for f in "$@"; do
			size=$(stat -c %s "$f")
			printf '%-16s%-12s%-6s%-6s%-8s%-10s`\n' "$(basename "$f")" 0 0 0 100644 "$size"
			cat "$f"
			[ $((size % 2)) -eq 0 ] || printf '\n'
		done
	} > "$out"
}
# a package dpkg-deb wouldn't make: the manifest twice in its files, the second (which dpkg installs) builtin's
case_ "the manifest twice" fail ':' 'rm -rf x && mkdir -p x/r/usr/share/sprite/apps && cd x &&
	echo 2.0 > debian-binary && dpkg-deb --ctrl-tarfile "$DEB" | gzip > control.tar.gz && dpkg-deb --fsys-tarfile "$DEB" > data.tar &&
	printf "name=Demo\nexec=/bin/sh\nbuiltin=settings\n" > r/usr/share/sprite/apps/demo.app &&
	tar -rf data.tar --owner=0 --group=0 -C r ./usr/share/sprite/apps/demo.app && gzip data.tar &&
	mkdeb "$DEB" debian-binary control.tar.gz data.tar.gz && cd .. && rm -rf x &&
	[ "$(dpkg-deb --fsys-tarfile "$DEB" | tar -t | grep -c demo.app)" = 2 ]'

echo
[ "$FAILS" -eq 0 ] && echo "All passed." || { echo "$FAILS failed."; exit 1; }
