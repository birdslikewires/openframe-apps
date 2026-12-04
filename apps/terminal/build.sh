# Terminal for the OpenFrame: foot, built from its release with only what the OpenFrame's terminal uses, so it brings next to nothing with it. Debian's foot depends on ncurses-term (4.4 MB of terminal descriptions, where ours sets TERM=xterm-256color, which ncurses-base has), HarfBuzz and utf8proc (text shaping and grapheme clusters a terminal in DejaVu Sans Mono doesn't need), and fontconfig with DejaVu's fonts (4.7 MB): about 12 MB on an OpenFrame, against 1.6 here. So: foot, fcft (its font library) and tllist, each a release checked against its SHA-256, changed by hand together (the package's own version is 26.11.N, as it was first published, so it has no upstream version= for update.sh to follow), fcft built into foot without shaping or SVG, no terminfo, themes, docs or graphemes; fontconfig built in too, from Debian's static library, reading only the package's own fonts.conf (the launcher names it), which lists only the two fonts here, DejaVu Sans Mono and its bold.
FOOT=1.28.0 FOOT_SHA256=4296be402b5684d049534598e69db92b918f92beac9dab76b585207045f0b037
FCFT=3.3.3 FCFT_SHA256=b0c0f4a599f43723736c8565b8b84337c4195077f07f1bb8bb3252bb13a2306a
TLLIST=1.1.0 TLLIST_SHA256=0e7b7094a02550dd80b7243bcffc3671550b0f1d8ba625e4dff52517827d5d23
get() { # name version sha256
	curl -fsSL -o "$1-$2.tar.gz" "https://codeberg.org/dnkl/$1/archive/$2.tar.gz"
	echo "$3  $1-$2.tar.gz" | sha256sum -c - > /dev/null
}
get foot "$FOOT" "$FOOT_SHA256"
get fcft "$FCFT" "$FCFT_SHA256"
get tllist "$TLLIST" "$TLLIST_SHA256"
tar -xzf "foot-$FOOT.tar.gz"
mkdir -p foot/subprojects
tar -xzf "fcft-$FCFT.tar.gz" -C foot/subprojects
tar -xzf "tllist-$TLLIST.tar.gz" -C foot/subprojects

# fontconfig as its static library: a pkg-config file of our own, ahead of Debian's, naming it
mkdir pc
sed -e 's#^Libs:.*#Libs: /usr/lib/i386-linux-gnu/libfontconfig.a -lexpat#' -e '/^Libs.private/d' -e '/^Requires.private/d' -e 's#^Requires:.*#Requires: freetype2#' /usr/lib/i386-linux-gnu/pkgconfig/fontconfig.pc > pc/fontconfig.pc
export PKG_CONFIG_PATH="$PWD/pc"

cd foot
meson setup build --buildtype=release --default-library=static -Db_lto=true \
	-Ddocs=disabled -Dterminfo=disabled -Ddefault-terminfo=xterm-256color -Dgrapheme-clustering=disabled -Dtests=false -Dthemes=false -Dutmp-backend=none \
	-Dfcft:docs=disabled -Dfcft:grapheme-shaping=disabled -Dfcft:run-shaping=disabled -Dfcft:svg-backend=none -Dfcft:test-text-shaping=false > ../setup.log 2>&1 || { tail -30 ../setup.log; exit 1; }
ninja -C build foot > ../build.log 2>&1 || { tail -30 ../build.log; exit 1; }
! ldd build/foot | grep -q libfontconfig || { echo "foot links fontconfig's shared library"; exit 1; }
install -D -m 755 -s build/foot "$DESTDIR$APPDIR/foot"
cd ..

install -m 755 "$RECIPE/terminal" "$DESTDIR$APPDIR/terminal"
install -m 644 "$RECIPE/foot.ini" "$RECIPE/bashrc" "$DESTDIR$APPDIR/"
install -D -m 644 "$RECIPE/fonts.conf" "$DESTDIR$SHAREDIR/fonts.conf"
install -m 644 /usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf /usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf "$DESTDIR$SHAREDIR/"

# Who wrote what, and their licences, with the recipe's own
{
	cat "$RECIPE/copyright"
	printf '\nfoot %s (MIT):\n' "$FOOT"; sed 's/^/ /; s/^ $/ ./' foot/LICENSE
	printf '\nfcft %s (MIT):\n' "$FCFT"; sed 's/^/ /; s/^ $/ ./' foot/subprojects/fcft/LICENSE
	printf '\ntllist %s (MIT):\n' "$TLLIST"; sed 's/^/ /; s/^ $/ ./' foot/subprojects/tllist/LICENSE
	printf '\nfontconfig, built into foot (Debian'"'"'s copyright file for it):\n'; sed 's/^/ /; s/^ $/ ./' /usr/share/doc/libfontconfig-dev/copyright
	printf '\nDejaVu Sans Mono (Debian'"'"'s copyright file for it):\n'; sed 's/^/ /; s/^ $/ ./' /usr/share/doc/fonts-dejavu-mono/copyright
} > "$DESTDIR$DOCDIR/copyright"
