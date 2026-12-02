# Freedoom for the OpenFrame: Chocolate Doom, with openframe.patch's touch controls and its savings for the Atom, playing Freedoom: Phase 1. Each is a release, checked against its SHA-256, changed by hand (the package's own version is 26.12.N, as it was first published, as there are two upstreams, so it has no version= for update.sh to follow).
CHOCOLATE=3.1.1 CHOCOLATE_SHA256=1edcc41254bdc194beb0d33e267fae306556c4d24110a1d3d3f865717f25da23
MIXER=2.8.2 MIXER_SHA256=938dff531d00ace2296557a6599abe6f34599e2f34f0a4a08a397e2ccac8b8f7
FREEDOOM=0.13.0 FREEDOOM_SHA256=3f9b264f3e3ce503b4fb7f6bdcb1f419d93c7b546f4df3e874dd878db9688f59
get() { # file url sha256
	curl -fsSL -o "$1" "$2"
	echo "$3  $1" | sha256sum -c - > /dev/null
}
get chocolate-doom-$CHOCOLATE.tar.gz "https://github.com/chocolate-doom/chocolate-doom/archive/refs/tags/chocolate-doom-$CHOCOLATE.tar.gz" "$CHOCOLATE_SHA256"
get SDL2_mixer-$MIXER.tar.gz "https://github.com/libsdl-org/SDL_mixer/releases/download/release-$MIXER/SDL2_mixer-$MIXER.tar.gz" "$MIXER_SHA256"
get freedoom-$FREEDOOM.zip "https://github.com/freedoom/freedoom/releases/download/v$FREEDOOM/freedoom-$FREEDOOM.zip" "$FREEDOOM_SHA256"
tar -xzf chocolate-doom-$CHOCOLATE.tar.gz && mv chocolate-doom-chocolate-doom-$CHOCOLATE chocolate-doom
tar -xzf SDL2_mixer-$MIXER.tar.gz
unzip -q freedoom-$FREEDOOM.zip
patch -d chocolate-doom -p1 --no-backup-if-mismatch < "$RECIPE/openframe.patch" > patch.log || { cat patch.log; exit 1; }

# SDL2_mixer, built into the game, with none of its decoders: Doom only mixes its own sounds with it, and the music, which comes from Chocolate Doom's OPL emulator. Debian's brings five codecs' libraries with it, and Debian's SDL2, which brings Mesa. SDL2 itself is the interface's, built without Mesa, which every app is given. (Its install goes where it's told, not into the package, so not with build-app.sh's DESTDIR.)
cmake -S SDL2_mixer-$MIXER -B mixer -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PWD/mixer-root" -DBUILD_SHARED_LIBS=OFF \
	-DSDL2MIXER_SAMPLES=OFF -DSDL2MIXER_CMD=OFF -DSDL2MIXER_FLAC=OFF -DSDL2MIXER_GME=OFF -DSDL2MIXER_MOD=OFF -DSDL2MIXER_MP3=OFF \
	-DSDL2MIXER_MIDI=OFF -DSDL2MIXER_OPUS=OFF -DSDL2MIXER_VORBIS=OFF -DSDL2MIXER_WAVE=OFF -DSDL2MIXER_WAVPACK=OFF > mixer.log 2>&1 || { tail -30 mixer.log; exit 1; }
cmake --build mixer -j"$(nproc)" >> mixer.log 2>&1 && env -u DESTDIR cmake --install mixer >> mixer.log 2>&1 || { tail -30 mixer.log; exit 1; }

# Chocolate Doom, Doom alone, tuned for the Atom's in-order core (-mtune changes only the order of instructions, not which: 4% faster on an OpenFrame 1), without the network game (SDL2_net), libsamplerate, PNG screenshots or FluidSynth, none of which an OpenFrame needs. Its own find module for SDL2_mixer, rather than SDL2_mixer's CMake files, which name the static library differently.
cmake -S chocolate-doom -B doom -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS=-mtune=atom -DCMAKE_PREFIX_PATH="$PWD/mixer-root" -DCMAKE_FIND_PACKAGE_PREFER_CONFIG=OFF -DENABLE_SDL2_NET=OFF \
	-DCMAKE_DISABLE_FIND_PACKAGE_SampleRate=ON -DCMAKE_DISABLE_FIND_PACKAGE_PNG=ON -DCMAKE_DISABLE_FIND_PACKAGE_FluidSynth=ON > doom.log 2>&1 || { tail -30 doom.log; exit 1; }
cmake --build doom -j"$(nproc)" --target chocolate-doom >> doom.log 2>&1 || { tail -40 doom.log; exit 1; }
[ "$(readelf -d doom/src/chocolate-doom | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p' | sort | paste -sd' ')" = "libSDL2-2.0.so.0 libc.so.6" ] || { echo "chocolate-doom links against more than SDL2 and libc:"; readelf -d doom/src/chocolate-doom | grep NEEDED; exit 1; }

# It plays: the first demo, all the way through, as on an OpenFrame, in a window the panel's shape (so with its touch controls' buttons either side of the picture, and drawn into the window's surface), with its sound effects and music (the OPL emulator), here through SDL's dummy drivers, against Debian's SDL2.
mkdir home
HOME="$PWD/home" SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy doom/src/chocolate-doom -iwad freedoom-$FREEDOOM/freedoom1.wad -timedemo demo1 -window -geometry 800x480 > demo.log 2>&1 || true
grep -q 'timed [0-9]* gametics in [0-9]* realtics' demo.log || { tail -20 demo.log; echo "it didn't play the first demo through"; exit 1; }

install -D -m 755 -s doom/src/chocolate-doom "$DESTDIR$APPDIR/chocolate-doom"
install -D -m 644 freedoom-$FREEDOOM/freedoom1.wad "$DESTDIR$SHAREDIR/freedoom1.wad"

# Who wrote what, and their licences, with the recipe's own
{
	cat "$RECIPE/copyright"
	printf '\nFiles: chocolate-doom\nCopyright: 1993-1996 Id Software, Inc.\n 1993-2008 Raven Software\n 2005-2025 Simon Howard and the Chocolate Doom contributors\n 2013-2018 Alexey Khokholov (Nuke.YKT), the OPL emulator\n 2006 Ben Ryves, mus2mid\n 1998-2001 Free Software Foundation, Inc., SHA-1\n 2002 Brian Gladman, AES (by way of Linux, under the GPL, as its notice allows)\n 2026 Andrew Davison, openframe.patch\nLicense: GPL-2.0-or-later\nComment: Chocolate Doom %s, with SDL2_mixer %s built into it (Copyright 1997-2025 Sam Lantinga, under the Zlib licence, below).\n' "$CHOCOLATE" "$MIXER"
	printf '\nLicense: Zlib\n'; sed 's/^/ /; s/^ $/ ./' SDL2_mixer-$MIXER/LICENSE.txt
	printf '\nFiles: freedoom1.wad\nCopyright: 2001-2024 Contributors to the Freedoom project\nLicense: BSD-3-Clause\n'; sed 's/^\xef\xbb\xbf//; s/^/ /; s/^ $/ ./' freedoom-$FREEDOOM/COPYING.txt
	printf '\nLicense: GPL-2.0-or-later\n On Debian systems, the full text of the GNU General Public License version 2 is in /usr/share/common-licenses/GPL-2.\n'
} > "$DESTDIR$DOCDIR/copyright"
install -m 644 freedoom-$FREEDOOM/CREDITS.txt "$DESTDIR$DOCDIR/freedoom-credits.txt"
install -m 644 freedoom-$FREEDOOM/CREDITS-MUSIC.txt "$DESTDIR$DOCDIR/freedoom-credits-music.txt"

# Chocolate Doom is under the GPL, so its source goes with it, all of it that's built into the game: its release, the patch that makes it this one, SDL2_mixer's release, and this, which builds them
cp chocolate-doom-$CHOCOLATE.tar.gz SDL2_mixer-$MIXER.tar.gz "$RECIPE/openframe.patch" "$RECIPE/build.sh" "$SOURCES/"
