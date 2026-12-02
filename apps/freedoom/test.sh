# The game, built with openframe.patch, and Freedoom: Phase 1 as it was released, are where the manifest says, and the game has everything it links against but SDL2, which the interface brings (SDL2 isn't installed here, so the game can't start: build.sh plays a demo through it instead).
D=/usr/lib/ofapp-freedoom
[ -x "$D/chocolate-doom" ] || { echo "no chocolate-doom"; exit 1; }
missing=$(ldd "$D/chocolate-doom" | awk '/not found/ { print $1 }')
[ "$missing" = libSDL2-2.0.so.0 ] || { echo "chocolate-doom is missing: $missing"; exit 1; }
grep -a -q -- '-notouch' "$D/chocolate-doom" || { echo "chocolate-doom isn't built with openframe.patch"; exit 1; }
echo "7323bcc168c5a45ff10749b339960e98314740a734c30d4b9f3337001f9e703d  /usr/share/ofapp-freedoom/freedoom1.wad" | sha256sum -c - > /dev/null
