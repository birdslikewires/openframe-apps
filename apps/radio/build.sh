# Radio for the OpenFrame: a program of our own (radio.c and its parts, here in the recipe), a Wayland client drawn in software, as Photos is, with its typeface (Montserrat Medium, the interface's, from Debian's fonts-montserrat) and Lucide's icon font for its few icons. It plays with FFmpeg, built into it with only what radio needs (the HTTP, HTTPS and HLS it reads stations with; MPEG-TS, MP3, AAC, Ogg, FLAC and MP4 streams; their decoders; its resampler; and the PNG, JPEG and WebP decoders and scaler for stations' logos): 2.5 MB, where Debian's libavcodec brings 150 MB of codecs with it. FFmpeg's release goes with the package ($SOURCES), as its LGPL asks, being built in. Logos that are SVG are drawn with nanosvg, two header files built in. It links against libwayland-client, FreeType, ALSA's libasound, GnuTLS and zlib, which an OpenFrame has already.
LUCIDE=1.72.0
SHA256=3d3b3a42e4c5498d2161c86c9f3e97808b0aa3a1b8e54429890b212096902e0c
FFMPEG=7.1.5 FFMPEG_SHA256=de668509caf9e35e3cd162473441fdb29538c6d96ed080292b3cf9e6fc5d558f
NANOSVG=239e102ec2c691f2902e20ace2ed36ee4a35cfe6 # (its main branch: it has no releases)
NANOSVG_SHA256="e34fd5d084be106cea972d19ce5d27fd96d17ba89f8d06bdceee058420c8b2b0  nanosvg.h
79a9c5f4db19debf9f3a648a1589e96d92854f245a5cb4f3d823f263785234d8  nanosvgrast.h
e82bc3dd03400aecabe12201219ba14750dbc4b36faab58663a7a6068548d372  LICENSE.txt"
for f in src/nanosvg.h src/nanosvgrast.h LICENSE.txt; do curl -fsSL -o "$(basename $f)" "https://raw.githubusercontent.com/memononen/nanosvg/$NANOSVG/$f"; done
echo "$NANOSVG_SHA256" | sha256sum -c -
curl -fsSL -o lucide.tgz "https://registry.npmjs.org/lucide-static/-/lucide-static-$LUCIDE.tgz"
echo "$SHA256  lucide.tgz" | sha256sum -c -
tar xzf lucide.tgz package/font/lucide.ttf package/font/info.json package/LICENSE
curl -fsSL -o "ffmpeg-$FFMPEG.tar.xz" "https://ffmpeg.org/releases/ffmpeg-$FFMPEG.tar.xz"
echo "$FFMPEG_SHA256  ffmpeg-$FFMPEG.tar.xz" | sha256sum -c -
cp "ffmpeg-$FFMPEG.tar.xz" "$SOURCES/"
log() { "$@" >> build.log 2>&1 || { tail -40 build.log; exit 1; }; }
# (FFmpeg's make install would put itself in the package, under DESTDIR, without this)
umake() { env -u SOURCES -u DESTDIR -u APPDIR -u SHAREDIR -u DOCDIR make "$@"; }

# FFmpeg: no GPL parts (LGPL-2.1 or later), and nothing found by itself
tar -xJf "ffmpeg-$FFMPEG.tar.xz"
FF="$PWD/ff"
( cd "ffmpeg-$FFMPEG" && log ./configure --prefix="$FF" --enable-static --disable-shared --enable-pic --disable-autodetect \
	--disable-everything --disable-programs --disable-doc --disable-avdevice --disable-avfilter \
	--enable-network --enable-gnutls --enable-zlib \
	--enable-protocol=http,https,tcp,tls,hls,crypto,file \
	--enable-demuxer=mpegts,mp3,aac,hls,ogg,flac,mov,wav \
	--enable-parser=mpegaudio,aac,aac_latm,flac,opus,vorbis \
	--enable-decoder=mp2,mp2float,mp3,mp3float,aac,aac_latm,flac,opus,vorbis,png,mjpeg,webp \
	--enable-swresample --enable-swscale && log umake -j"$(nproc)" && log umake install )

# The glyphs it uses, by name, to their codepoints (the build stops if one's gone from Lucide)
python3 -I - package/font/info.json > icons.h <<'PY'
import json, sys
info = json.load(open(sys.argv[1]))
print("static const struct { const char *name; uint32_t cp; } icons[] = {")
for n in ["chevron-left", "chevron-right", "plus", "check", "boom-box", "antenna", "search", "link", "volume-2", "volume-x", "arrow-big-up", "arrow-big-up-dash", "delete"]:
    print('\t{ "%s", 0x%s },' % (n, info[n]["encodedCode"].lstrip("\\")))
print("};")
PY
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-protocol.c
# (not a PIE: FFmpeg's 32-bit x86 assembly isn't position-independent, and would leave text relocations)
PKG_CONFIG_PATH="$FF/lib/pkgconfig" gcc -O2 -march=atom -no-pie -Wall -Wextra -Werror -Wno-unused-parameter -std=gnu11 -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I. -I"$RECIPE" -DSHAREDIR="\"$SHAREDIR\"" \
	"$RECIPE"/radio.c "$RECIPE"/player.c "$RECIPE"/net.c "$RECIPE"/nowplaying.c "$RECIPE"/logo.c "$RECIPE"/wl.c "$RECIPE"/draw.c xdg-shell-protocol.c \
	-o radio $(PKG_CONFIG_PATH="$FF/lib/pkgconfig" pkg-config --cflags --libs --static libavformat libavcodec libswscale libswresample libavutil) \
	$(pkg-config --cflags --libs wayland-client freetype2 alsa) -lpthread -lm
install -D -s -m 755 radio "$DESTDIR$APPDIR/radio"
install -D -m 644 /usr/share/fonts/truetype/montserrat/Montserrat-Medium.ttf "$DESTDIR$SHAREDIR/Montserrat-Medium.ttf"
install -D -m 644 package/font/lucide.ttf "$DESTDIR$SHAREDIR/lucide.ttf"
{
	cat "$RECIPE/copyright"
	printf '\nLicense: LGPL-2.1+\n'; sed 's/^/ /; s/^ $/ ./' "ffmpeg-$FFMPEG/COPYING.LGPLv2.1"
	printf '\nLicense: Zlib\n'; sed 's/^/ /; s/^ $/ ./' LICENSE.txt
} > "$DESTDIR$DOCDIR/copyright"
