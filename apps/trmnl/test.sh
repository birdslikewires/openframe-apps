# The program has everything it links against but SDL, which the interface brings (it isn't installed here, so it can't start), and its own screens are there, at the OpenFrame's size.
missing=$(ldd /usr/lib/ofapp-trmnl/trmnl | awk '/not found/ { print $1 }')
[ "$missing" = libSDL2-2.0.so.0 ] || { echo "trmnl is missing: $missing"; exit 1; }
for f in setup unclaimed no-mac offline; do
	head -c 24 "/usr/share/ofapp-trmnl/$f.png" | od -An -tu1 -w24 | awk -v f="$f" '{ w = $17 * 16777216 + $18 * 65536 + $19 * 256 + $20; h = $21 * 16777216 + $22 * 65536 + $23 * 256 + $24; if (w != 800 || h != 480) { print f ".png is " w "x" h; exit 1 } }'
done
[ -s /usr/share/ofapp-trmnl/mac-chars.png ] && [ -s /usr/share/ofapp-trmnl/note-offline.png ] && [ -s /usr/share/ofapp-trmnl/note-trouble.png ]
