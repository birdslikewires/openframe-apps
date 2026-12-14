# squeezelite runs, is the version shop.txt gives, and was built with the formats and features the recipe asks for; and the run script starts it with the settings and the name as it should (--args, in a throwaway home, as there's no sound card here to start it with).
P=/usr/lib/ofapp-squeezelite
set +e; "$P/squeezelite" -? > usage.txt 2>&1; set -e
# (shop.txt's 2.0.0.1613 is squeezelite's 2.0.0-1613: a version there can't have a dash)
V=$(sed 's/\.\([0-9]*\)$/-\1/' <<< "${VERSION%%-*}")
grep -q "^Squeezelite $V, " usage.txt || { echo "squeezelite isn't $V:"; head -2 usage.txt; exit 1; }
for o in LINKALL RESAMPLE DSD OPUS VISEXPORT; do grep -q "^Build options:.* $o\b" usage.txt || { echo "squeezelite isn't built with $o"; exit 1; }; done

export HOME=$(mktemp -d) OF_MACHINE_INFO=$(mktemp) OF_HOSTNAME=$(mktemp)
args() { "$P/squeezelite-service" --args | paste -sd' '; }
expect() { # what it's started with, and the name in its file (or - for none)
	local got; got=$(args)
	[ "$got" = "$1" ] || { echo "started with: $got"; echo "expected:     $1"; exit 1; }
	if [ "$2" = - ]; then [ ! -e "$HOME/player-name" ] || { echo "a name file left: $(cat "$HOME/player-name")"; exit 1; }
	else [ "$(cat "$HOME/player-name")" = "$2" ] || { echo "named $(cat "$HOME/player-name"), not $2"; exit 1; }; fi
}
# never named: OpenFrame, in the file Lyrion can change
echo openframe > "$OF_HOSTNAME"
expect "-v -C 5 -N $HOME/player-name" OpenFrame
# named on the OpenFrame (as name-settings writes it: in double quotes, with \, ", $ and ` escaped), and the player follows
printf '%s\n' 'PRETTY_HOSTNAME="Andy\"s \\ \${den} Kitchen"' > "$OF_MACHINE_INFO"
expect "-v -C 5 -N $HOME/player-name" 'Andy"s \ ${den} Kitchen'
# a name that's a hostname already
: > "$OF_MACHINE_INFO"; echo kitchen > "$OF_HOSTNAME"
expect "-v -C 5 -N $HOME/player-name" kitchen
# renamed in Lyrion (squeezelite writes the file, without a newline), or in Settings (the helper writes it): kept, whatever the OpenFrame's called
printf 'Den' > "$HOME/player-name"
echo study > "$OF_HOSTNAME"
expect "-v -C 5 -N $HOME/player-name" Den
# and taken away in Settings (the helper removes the file): the OpenFrame's again, followed
rm "$HOME/player-name"
expect "-v -C 5 -N $HOME/player-name" study
echo den > "$OF_HOSTNAME"
expect "-v -C 5 -N $HOME/player-name" den
echo study > "$OF_HOSTNAME"
# the server, and extra settings after ours, split at spaces only (no globbing, no quotes)
SPRITE_OPTION_SERVER=192.168.1.91 SPRITE_OPTION_ARGS='-e dsd  -u hLE -C 1 *' expect "-v -C 5 -N $HOME/player-name -s 192.168.1.91 -e dsd -u hLE -C 1 *" study
# extra settings naming it: in place of ours (squeezelite refuses -n with -N)
SPRITE_OPTION_ARGS='-n digi-sig -s 10.0.0.2' expect "-v -C 5 -n digi-sig -s 10.0.0.2" study
# and squeezelite takes what it's started with, and a line an owner uses (-l lists the sound cards and ends, before any is opened)
SPRITE_OPTION_SERVER=192.168.1.91 SPRITE_OPTION_ARGS='-e dsd -u hLE -C 1' "$P/squeezelite-service" --args > args.txt
mapfile -t A < args.txt
"$P/squeezelite" "${A[@]}" -l > list.txt 2>&1 || { echo "squeezelite didn't take its arguments:"; cat list.txt; exit 1; }
grep -q "Output devices:" list.txt || { echo "squeezelite didn't list the sound cards:"; cat list.txt; exit 1; }
