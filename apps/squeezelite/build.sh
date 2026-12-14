# Squeezelite for the OpenFrame, from Ralph Irving's repository. It has no releases, so it's pinned to a commit, fetched as GitHub's archive of it and checked against its SHA-256. To update, change the commit and its SHA-256 together, and shop.txt's version= to the one its squeezelite.h gives (MAJOR_VERSION.MINOR_VERSION.MICRO_VERSION), which test.sh checks.
SQUEEZELITE=b02a9ac77794c9914fa2b70caa98010e9f23cc2d
SQUEEZELITE_SHA256=aaba1edae29a5ac2722fd71945aaa97d4406b424d4e710a6eaae0e99ef7c3f33

curl -fsSL -o squeezelite.tar.gz "https://github.com/ralph-irving/squeezelite/archive/$SQUEEZELITE.tar.gz"
echo "$SQUEEZELITE_SHA256  squeezelite.tar.gz" | sha256sum -c - > /dev/null
tar -xzf squeezelite.tar.gz && mv "squeezelite-$SQUEEZELITE" squeezelite

# The version shop.txt gives is the one in the source
V=$(sed -n 's/^#define \(MAJOR\|MINOR\|MICRO\)_VERSION "\(.*\)"$/\2/p' squeezelite/squeezelite.h | paste -sd.)
[ "$V" = "$UPSTREAM" ] || { echo "squeezelite at $SQUEEZELITE is $V, and shop.txt says $UPSTREAM"; exit 1; }

# (the upstream Makefile runs without this build's own settings in its environment)
umake() { env -u SOURCES -u DESTDIR -u APPDIR -u SHAREDIR -u DOCDIR make "$@"; }

# squeezelite, linked to the libraries for each format it plays (FLAC, Ogg Vorbis, Opus, MP3, AAC, DSD), rather than loading them as it finds them, so the package depends on them. It shares its sound for SqueezePlay's visualisers (VISEXPORT, shared memory any user may read), resamples when asked to (RESAMPLE, with Debian's soxr, which picks its SSE code as it starts), and plays https streams (USE_SSL). There's no ffmpeg, for ALAC and WMA, and Lyrion here doesn't convert them either (Debian's faad, which it uses, decodes AAC alone), so they don't play: what they'd need brings in too much.
umake -C squeezelite -j"$(nproc)" \
	CFLAGS="-O2 -Wall -fPIC -fcommon -std=gnu99 $(pkg-config --cflags opusfile)" \
	OPTS="-DLINKALL -DRESAMPLE -DDSD -DOPUS -DVISEXPORT -DUSE_SSL -DNO_SSLSYM" \
	> squeezelite.log 2>&1 || { tail -40 squeezelite.log; exit 1; }

# what Lyrion's playing, for the interface's Now Playing (nowplaying.c, ours)
cc -O2 -Wall -Wextra -o squeezelite-nowplaying "$RECIPE/nowplaying.c"

install -s -m 755 squeezelite/squeezelite squeezelite-nowplaying "$DESTDIR$APPDIR/"
install -m 755 "$RECIPE/squeezelite-service" "$DESTDIR$APPDIR/"
{
	cat "$RECIPE/copyright"
	printf '\nLicense: GPL-3.0-or-later\n'; sed 's/^/ /; s/^ $/ ./' squeezelite/LICENSE.txt
	printf ' .\n On Debian systems, the full text of the GPL is in /usr/share/common-licenses/GPL-3.\n'
} > "$DESTDIR$DOCDIR/copyright"
# squeezelite is GPL-3.0, so its source goes with it
cp squeezelite.tar.gz "$SOURCES/"
