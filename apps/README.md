# Recipes

Each app has a folder here named for its id, `apps/<id>/`, using lower-case letters, digits and `-` (at most 40, starting and ending with a letter or digit). The id becomes its package name, `ofapp-<id>`. [hamclock](hamclock/) is a full example.

| File | |
|---|---|
| `app.txt` | The manifest, which tells the OpenFrame's interface how to show and run the app. It's installed as `/usr/share/sprite/apps/<id>.app`. |
| `shop.txt` | What the Shop says about the app. |
| `build.sh` | Fetches and builds the app, and puts its files in place. |
| `copyright` | Who wrote it and its licence, in [Debian's format](https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/), unless `build.sh` writes it. |
| `build-depends.txt` | Debian packages needed to build it (optional). |
| `depends.txt` | Debian packages it needs to run, beyond the shared libraries its programs link against, which are found automatically (optional). A package can depend on nothing else. |
| `test.sh` | A check that it works once installed (optional). |
| `update.sh` | Finds the newest upstream release, so the app is kept up to date (optional, see below). |

## app.txt

The manifest is made of `key=value` lines, and a line starting with `#` is a comment.

```
name=HamClock
exec=/usr/lib/ofapp-hamclock/hamclock -t 10
icon=radio
color=b8860b
display=x11
allow=network
```

- `name` goes on its tile, and can be up to 40 characters.
- `exec` is what to run, either a program in the package (in `/usr/lib/ofapp-<id>/`) or one from a Debian package listed in `depends.txt`.
- `icon` is one of the interface's glyphs, listed in its [src/icons.txt](https://github.com/birdslikewires/openframe-sprite/blob/main/src/icons.txt), or up to two letters. `color` is the tile's colour, as `RRGGBB`.
- `display=x11` is for an X11 or SDL program, which runs through Xwayland. Otherwise the app is expected to use Wayland. An SDL program links against the SDL the interface brings (SDL 1.2 through sdl12-compat, or SDL2), which is built without Mesa, so the package doesn't depend on Debian's, which brings Mesa with it. [squeezeplay](squeezeplay/) builds SDL's add-on libraries into its program, from Debian's static ones, for the same reason.
- `kind=screensaver` makes it a screensaver, which has no tile and is chosen in Settings under Display. An app can be one as well as having its tile, with `screensaver=yes`, as [trmnl](trmnl/) is: chosen as the screensaver, it runs the same way as one, and the touch that ends it doesn't reach it. While an app's screensaver starts, the screen fades to black over whatever was showing, and the black lifts once the app's window is up, so it should draw its first frame quickly (black, if it has more to come). `screensaver.args=` gives arguments added to `exec=` when it's started as the screensaver, checked as `exec=` is, so it can show something other than its usual screen, as [photos](photos/)' `--screensaver` slideshow does. An app with `screensaver.args=` that's already running when the screensaver's due isn't started again: it's sent SIGUSR1 to show its screensaver, and SIGUSR2 when that's over, to go back to where it was.
- `kind=service` makes it a service, which runs in the background whatever's on the screen, such as a music server. It has no tile: it starts at boot, and is switched on and off in Settings under Services. `web=` gives the port of its own web page, which Services shows as an address and a QR code while it runs, and `memory=` the memory it needs, in MB, from 64 to 320 (otherwise 192, as an app has). [lyrion](lyrion/) is one.
- `allow` lists what it may reach beyond the screen, from `network`, `sound` (to play), `microphone` (to record as well) `music` (to read the USB drives and network shares the OpenFrame mounts under `/media/music`, read-only) and `media` (the owner's files in `/media/internal`, read-write, and the drives and shares as `music` gives them, with the group media, so it may also ask `/run/openframe-usb-write.sock` to make a USB drive writable for a while, as [photos](photos/) does to export). Folders made in `/media/internal` get the setgid bit, and so the group media, from the folder they're in: the sandbox won't let an app set it, so a `mkdir` asking for it fails, and an app should ask for 0775 with a umask of 002 instead. A service may also ask for `lowports`, to open network ports below 1024 (as [shairport-sync](shairport-sync/)'s nqptp does, for AirPlay 2's clock on 319 and 320), the one capability it's then given. A service may ask for `name` too, to set the OpenFrame's name for services: it puts the name in a file named `rename` in its own folder, and the interface sets it, as [squeezelite](squeezelite/) does when the player's renamed in Lyrion. It gets none of these unless it asks.
- An app with `sound` that sets the OpenFrame's volume from someone else's (a phone's slider, say) maps it onto a fixed range below the top, not the whole range of the card's control, which differs from codec to codec (46.5 dB on an OpenFrame 1's, 95 on an OpenFrame 2's), as [shairport-sync](shairport-sync/) does with 45 dB. Otherwise the same setting is a different level on each model. An app that turns its own sound down ([squeezelite](squeezelite/), say) needn't.
- `handle` (`normal`, `faint` or `hidden`) and `bar=yes` set how the home handle and the status bar show over it.
- `touch=yes` gives the app the touchscreen as touch (Wayland's wl_touch), for an app that does more with a finger than a mouse could, as [terminal](terminal/)'s foot scrolls with a drag. Otherwise the touchscreen reaches it as a mouse with its left button, which is what SDL, X11 and most programs expect. A USB mouse is always a mouse.
- `option.<name>=<label>` gives an app a switch of its own, up to two, in the sheet that holding its tile opens, under Open at startup. `option.<name>.note=` is a line or two under it, up to 120 characters, and `option.<name>.default=` is `on` or `off` (off if it isn't given) until the owner changes it. `option.<name>.on=` and `option.<name>.off=` are arguments added to `exec=` while it's on or off, checked as `exec=` is. An app running when its switch changes is started again. [hamclock](hamclock/)'s Allow remote control turns its web servers off:

  ```
  option.remote=Allow remote control
  option.remote.note=Anyone on your network can use HamClock in a browser, on port 8081, and through its web API, on 8080.
  option.remote.default=on
  option.remote.off=-w -1 -r -1 -e -1
  ```

- A service can have options too, set from the cog beside its switch in Settings, Services, and it's started again when one changes. Its options can be switches, as above, or something typed, with `option.<name>.type=text`. With `type=name` it's a name, and empty means the OpenFrame's own name. A service can have three options, where an app has two switches. Something typed can be up to 120 characters, or 40 for a name, and `option.<name>.empty=` is what its row shows while it's empty, in place of None, up to 40 characters. A typed option reaches the service as the environment variable `SPRITE_OPTION_<NAME>`, its name in capitals, and not at all while it's empty. Whether a service is on, and its options, are kept in `settings/services.txt` on OF-BOOT, as `<id>=on` and `<id>.<name>=`, so they can be edited from a computer too. One the service keeps itself, because something else can change it, has `option.<name>.live=<file>`, a file in the service's folder. Settings shows what's in it and writes it there, and the service gets no environment variable for it. [shairport-sync](shairport-sync/)'s name on AirPlay is a typed option:

  ```
  option.name=Name on AirPlay
  option.name.type=name
  option.name.note=As iPhones, iPads and Macs list it. Leave it empty to use the OpenFrame's name.
  ```

  [squeezelite](squeezelite/) has the Lyrion server it plays from, and a line of its own options for anyone who wants to tune it further:

  ```
  option.server=Lyrion server
  option.server.type=text
  option.server.empty=Found on the network
  ```

  Its name is one Lyrion can change, so squeezelite keeps it in its folder, and Settings shows and sets that file:

  ```
  option.name=Name in Lyrion
  option.name.type=name
  option.name.live=player-name
  ```

Every app runs in a sandbox, as a user of its own. It can't write to the system, can't see `/home` or OF-BOOT, and has one folder of its own to keep things in, its `$HOME` at `/var/lib/sprite-apps/<id>`. Its memory and processes are limited too.

## shop.txt

A few `key=value` lines, then a blank line, then a paragraph or two describing the app. Each paragraph goes on one line, however long, and the Shop wraps it to fit. Blank lines between paragraphs are fine, to make the file easier to read.

```
summary=Amateur radio clock and propagation maps
version=4.33
author=Elwood Downey and the openhamclock contributors
licence=MIT
source=https://github.com/openhamclock/hamclock
community=https://discord.gg/wb8ATjVn6M

HamClock shows the time where you are and in UTC, ...
```

- `summary` is a line the Shop shows under the app's name, and is required.
- `version` is the version of what it's built from, if it has one. The package's version is that followed by `-<year.month.N>`, where N counts the commits to the recipe that month.
- `author` and `licence` say who made it and on what terms.
- `source` is where its source code lives.
- `changes`, for an app that follows upstream's releases (`update.sh`), is where to see what changed between two of them, with `{old}` and `{new}` for their versions, such as `https://github.com/openhamclock/hamclock/compare/v{old}.0...v{new}.0`. The testing issue links to it when the version waiting differs from the one released, so an ok isn't given blind.
- `category=games` lists it under Games in the Shop, rather than with the other apps. It's for an app (not a screensaver or a service), and games is the only category so far. A game is an app in every other way, with a tile, run as any other.
- `community` is where people can ask about the app and get help with it, as an `https://` address, and is required. We only bring apps to the OpenFrame and don't support them ourselves, so this should be the place the app's own makers and users answer questions, such as a forum, a chat server or the project's issues.

## build.sh

It runs with `bash -eu`, as root in a throwaway i386 Debian Trixie container, in an empty folder and with the network available. These are set for it.

| | |
|---|---|
| `$RECIPE` | the recipe's folder, read-only |
| `$DESTDIR` | the package's root, so files go in `$DESTDIR$APPDIR` and so on |
| `$APPDIR` | `/usr/lib/ofapp-<id>`, for programs and libraries |
| `$SHAREDIR` | `/usr/share/ofapp-<id>`, for data |
| `$DOCDIR` | `/usr/share/doc/ofapp-<id>`, for `copyright` and licences |
| `$SOURCES` | for source that a licence such as the GPL says must go with it, which is published beside the package at `apps.openbeak.net/source/ofapp-<id>/<version>/` |
| `$UPSTREAM` | `shop.txt`'s `version` |
| `$ID`, `$PKG`, `$VERSION` | the app's id, its package and the package's version |

Fetch a release rather than a branch, and check it against its SHA-256 in `build.sh`, so the recipe says exactly what's built. Files go only in the app's own places. The build writes the package's control file itself, so there are no maintainer scripts and nothing else to fill in.

## update.sh

An app built from someone else's releases can keep itself current. `update.sh` prints the newest release's version and the SHA-256 of what `build.sh` fetches, as `<version> <sha256>`, and runs in a throwaway container with `curl`, `git` and `jq`. Every 6 hours, `upstream.yml` runs it, and when the release is newer than `shop.txt`'s `version`, it updates that and the `SHA256=` line in `build.sh` (which must have exactly one), commits the change and publishes it to testing. From there it needs an ok on the testing issue, like any other change. Ignore betas and pre-releases, so owners only get stable versions.

The app's own updater, if it has one, should be left out of the build, as an app can't write over its own files.

## What every package is checked for

Before it's published, `ci/check-app.sh` and `ci/test-app.sh` make sure that

- it holds files only, with no maintainer scripts, triggers or conffiles, no relations to other packages beyond its dependencies (shared libraries, and what `depends.txt` names), and the version CI meant it to have, newer than any published
- its files are only in `/usr/lib/ofapp-<id>/`, `/usr/share/ofapp-<id>/`, `/usr/share/doc/ofapp-<id>/` and its manifest, as plain files, folders and symlinks that stay inside them (followed as installed, and never by way of another of its symlinks), with nothing setuid and nothing anyone else can write, and each only once
- its manifest is one the interface reads, as plain text, with a glyph it has, asking for nothing beyond network, sound, microphone and music (and lowports or name, for a service), as the Shop shows it, and its category, if it has one, is games, for an app
- it installs on a clean Trixie with only Debian's packages, pulls in no Mesa, has i386 programs with every library they link against (but the interface's SDL), has what `exec` runs, passes its own `test.sh`, and leaves nothing behind when it's removed
