# Calculator for the OpenFrame: a program of our own (calculator.c and its parts, here in the recipe), a Wayland client drawn in software, as Radio and Photos are, with its typeface (Montserrat Medium, the interface's, from Debian's fonts-montserrat) and Lucide's icon font for its keys. Its sums are done in decimal by mpdecimal's libmpdec, built into it from Debian's libmpdec-dev. It links against libwayland-client and FreeType, which an OpenFrame has already.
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
for n in ["delete", "percent", "divide", "x", "minus", "plus", "equal", "scissors", "undo-2"]:
    print('\t{ "%s", 0x%s },' % (n, info[n]["encodedCode"].lstrip("\\")))
print("};")
PY
wayland-scanner client-header /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-client-protocol.h
wayland-scanner private-code /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml xdg-shell-protocol.c
gcc -O2 -march=atom -Wall -Wextra -Werror -Wno-unused-parameter -std=gnu11 -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -I. -I"$RECIPE" -DSHAREDIR="\"$SHAREDIR\"" \
	"$RECIPE"/calculator.c "$RECIPE"/calc.c "$RECIPE"/wl.c "$RECIPE"/draw.c xdg-shell-protocol.c \
	-o calculator -l:libmpdec.a $(pkg-config --cflags --libs wayland-client freetype2) -lm
./calculator --check
install -D -s -m 755 calculator "$DESTDIR$APPDIR/calculator"
install -D -m 644 /usr/share/fonts/truetype/montserrat/Montserrat-Medium.ttf "$DESTDIR$SHAREDIR/Montserrat-Medium.ttf"
install -D -m 644 package/font/lucide.ttf "$DESTDIR$SHAREDIR/lucide.ttf"
