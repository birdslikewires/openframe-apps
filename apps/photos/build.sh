# Photos for the OpenFrame: a program of our own (photos.c and its parts, here in the recipe), a Wayland client drawn in software. It brings its typeface, Montserrat Medium (the interface's, from Debian's fonts-montserrat), and Lucide's icon font, the release the interface's own glyphs come from, for its few icons; it links against libwayland-client, libjpeg-turbo, libpng and FreeType, which an OpenFrame has already.
LUCIDE=1.72.0
SHA256=3d3b3a42e4c5498d2161c86c9f3e97808b0aa3a1b8e54429890b212096902e0c
curl -fsSL -o lucide.tgz "https://registry.npmjs.org/lucide-static/-/lucide-static-$LUCIDE.tgz"
echo "$SHA256  lucide.tgz" | sha256sum -c -
tar xzf lucide.tgz package/font/lucide.ttf package/font/info.json package/LICENSE
# The glyphs it uses, by name, to their codepoints (the build stops if one's gone from Lucide)
python3 -I - package/font/info.json > icons.h <<'PY'
import json, sys
info = json.load(open(sys.argv[1]))
print("static const struct { const char *name; uint32_t cp; } icons[] = {")
for n in ["chevron-left", "image", "images", "image-off", "usb"]:
    print('\t{ "%s", 0x%s },' % (n, info[n]["encodedCode"].lstrip("\\")))
print("};")
PY
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-protocol.c
gcc -O2 -march=atom -Wall -Wextra -Werror -Wno-unused-parameter -std=gnu11 -I. -I"$RECIPE" -DSHAREDIR="\"$SHAREDIR\"" \
	"$RECIPE"/photos.c "$RECIPE"/wl.c "$RECIPE"/draw.c "$RECIPE"/image.c "$RECIPE"/library.c "$RECIPE"/usb.c xdg-shell-protocol.c \
	-o photos $(pkg-config --cflags --libs wayland-client libjpeg libpng freetype2) -lpthread -lm
install -D -m 755 photos "$DESTDIR$APPDIR/photos"
install -D -m 644 /usr/share/fonts/truetype/montserrat/Montserrat-Medium.ttf "$DESTDIR$SHAREDIR/Montserrat-Medium.ttf"
install -D -m 644 package/font/lucide.ttf "$DESTDIR$SHAREDIR/lucide.ttf"
