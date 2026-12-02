# Freedoom

Chocolate Doom 3.1.1, changed for the OpenFrame by `openframe.patch`, playing Freedoom: Phase 1. `build.sh` fetches the releases, applies the patch and builds it. The patch is the only copy of the changes, so a change to the game is a change to the patch.

## What the patch changes, and why

Measured on an OpenFrame 1 (Atom Z520): `-timedemo demo1` with sound and music went from 42.6 frames a second to 102, and from a tap to the title screen went from about 9 seconds to 2.5. The game's threads took 107% of the Atom's two before (sampled during the demos), with the sound breaking up, and about 50% after (sampled in play), and about 1% in the background.

- **Touch controls** (`src/doom/d_touch.c`, through `src/i_touch.h`). The OpenFrame 1's panel is resistive and knows one touch at a time, so the buttons sit in the columns either side of the 4:3 picture, never over the game. A drag on the picture walks and turns, measured from where it began, so the panel's calibration doesn't matter, and a tap is Use. Fire turns as it's slid along, to keep the aim while firing. A touch has to move 14 pixels to be a drag, as the panel wavers under a still finger, and buttons act as they're pressed, not as they're let go. In the menus an item is chosen by touching it (`src/doom/m_menu.c`), and walking and turning go into each tic's command as the mouse's would (`src/doom/g_game.c`). Everything else a touch does is a key the game already knows.
- **The background.** When the window loses the focus (going home), the game pauses with its menu, goes quiet and isn't drawn, and nothing more happens till it's back: no demos play and no songs start, and its clock stops, so it has nothing to catch up (`src/i_video.c`). Music paused with the Pause key stays paused.
- **Clocks.** The game's clocks work in 64 bits, as in 32 they overflowed after 17 hours, and the game stopped (`src/d_loop.c`, `src/i_timer.c`).
- **Saving.** A game saved by touch is named for its level, over a used slot too, as there's no keyboard to name it (`src/doom/m_menu.c`).
- **Drawing.** The picture goes straight into the window's surface, a palette lookup and a scale in one pass, and only the picture is sent to the X server each frame (`src/i_video.c`), rather than through SDL's software renderer, which took three passes and sent the whole window.
- **Music.** Chocolate Doom's OPL emulator, Nuked OPL3, works out all 36 of the chip's slots at 49,716 samples a second, which was 40% of the CPU. It now skips slots that are silent, and the whole chip when it would only make silence or the music's paused (`opl/`).
- **Starting.** Sound effects are expanded simply, as the cards of the time played them (`src/i_sdlsound.c`), as SDL2's resampler took 7 seconds over them at every start, and there's no second's delay at the start or ENDOOM at the end.
- **Waiting.** Alone, the game sleeps until the next tic, rather than waking every millisecond to look (`src/d_loop.c`).

## Changing the patch

Make a working tree of the release, with the patch on top, from wherever you like (a folder of its own, outside this repository):

```
mkdir chocolate-doom && cd chocolate-doom
curl -fsSL https://github.com/chocolate-doom/chocolate-doom/archive/refs/tags/chocolate-doom-3.1.1.tar.gz | tar -xz --strip-components=1
git init -q && git add -A && git commit -q -m "3.1.1 as released"
git apply <this folder>/openframe.patch
```

Change what you need to, then make the patch again, keeping its description (everything before its first `diff --git`), which should say what's changed:

```
P=<this folder>/openframe.patch
git add -A && { sed '/^diff --git/,$d' "$P"; git diff --cached HEAD; } > "$P.new" && mv "$P.new" "$P"
```

New files are included, as they're added first. Each change to the recipe gives the package a new version, as any change to a recipe does.

## Trying it

Build, check and test it as CI does, from the repository's root, with `bash ci/build-apps.sh <out> freedoom` once it's committed (the version counts commits). `build.sh` plays the first demo through the patched game, in a window the panel's shape and with its music, through SDL's dummy drivers, so a change that breaks the game stops the build. On an OpenFrame, install the package from `<out>/freedoom/` with `sudo apt install ./ofapp-freedoom_*.deb`, and its tile appears.

The touch controls can only be tried on an OpenFrame, or with openframe-sprite's `scripts/touchsim.py` on one, as can how fast it is. `-timedemo demo1` in the manifest's `exec=`, for a moment, gives the frame rate in the journal (`sudo journalctl -u sprite-app-freedoom`) when the demo ends.
