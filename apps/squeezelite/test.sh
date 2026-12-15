# squeezelite runs, is the version shop.txt gives, and was built with the formats and features the recipe asks for; and the run script starts it with the settings and the name as it should (--args, in a throwaway home, as there's no sound card here to start it with).
P=/usr/lib/ofapp-squeezelite
set +e; "$P/squeezelite" -? > usage.txt 2>&1; set -e
# (shop.txt's 2.0.0.1613 is squeezelite's 2.0.0-1613: a version there can't have a dash)
V=$(sed 's/\.\([0-9]*\)$/-\1/' <<< "${VERSION%%-*}")
grep -q "^Squeezelite $V, " usage.txt || { echo "squeezelite isn't $V:"; head -2 usage.txt; exit 1; }
for o in LINKALL RESAMPLE DSD OPUS VISEXPORT; do grep -q "^Build options:.* $o\b" usage.txt || { echo "squeezelite isn't built with $o"; exit 1; }; done

export HOME=$(mktemp -d) OF_MACHINE_INFO=$(mktemp) OF_HOSTNAME=$(mktemp) OF_PLAYER_NAME=$HOME/no-player-name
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
printf '%s\n' 'PRETTY_HOSTNAME="Sam\"s \\ \${den} Kitchen"' > "$OF_MACHINE_INFO"
expect "-v -C 5 -N $HOME/player-name" 'Sam"s \ ${den} Kitchen'
# a name that's a hostname already
: > "$OF_MACHINE_INFO"; echo kitchen > "$OF_HOSTNAME"
expect "-v -C 5 -N $HOME/player-name" kitchen
# the OpenFrame's name for music, from openframe-scripts, whatever the OpenFrame's called
export OF_PLAYER_NAME=$(mktemp); echo OpenFrame-C3F3 > "$OF_PLAYER_NAME"
expect "-v -C 5 -N $HOME/player-name" OpenFrame-C3F3
# renamed in Lyrion (squeezelite writes the file, without a newline): kept, and the name for music asked to match, once
printf 'Den' > "$HOME/player-name"
expect "-v -C 5 -N $HOME/player-name" Den
[ "$(cat "$HOME/rename")" = Den ] || { echo "the name for music wasn't asked to be Den"; exit 1; }
rm "$HOME/rename"
# the helper sets it: the player follows, with no second request
echo Den > "$OF_PLAYER_NAME"
expect "-v -C 5 -N $HOME/player-name" Den
[ ! -e "$HOME/rename" ] || { echo "asked to rename again"; exit 1; }
# renamed in Lyrion to a name that isn't taken: kept in Lyrion while it's waited for, asked once, then the name for music again
printf '  Far\tAway  ' > "$HOME/player-name"
expect "-v -C 5 -N $HOME/player-name" $'  Far\tAway  '
[ "$(cat "$HOME/rename")" = FarAway ] || { echo "not asked for FarAway: $(cat "$HOME/rename")"; exit 1; }
rm "$HOME/rename"
expect "-v -C 5 -N $HOME/player-name" $'  Far\tAway  '
[ ! -e "$HOME/rename" ] || { echo "asked for FarAway twice"; exit 1; }
touch -d '-3 min' "$HOME/rename.asked"
expect "-v -C 5 -N $HOME/player-name" Den
[ ! -e "$HOME/rename" ] && [ ! -e "$HOME/rename.asked" ] || { echo "the request left behind"; exit 1; }
# and the OpenFrame renamed: the player keeps its name for music
echo bench-3 > "$OF_HOSTNAME"
expect "-v -C 5 -N $HOME/player-name" Den
# set in Settings, Services: the player follows
echo Study > "$OF_PLAYER_NAME"
expect "-v -C 5 -N $HOME/player-name" Study
export OF_PLAYER_NAME=$HOME/no-player-name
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

# squeezelite-nowplaying is given squeezelite's -m and -s (the last of each), and our name file, and nothing else; not the name file when the player's named in extra settings
[ "$("$P/squeezelite-service" --np-args | paste -sd' ')" = "-N $HOME/player-name" ] || { echo "squeezelite-nowplaying given arguments it shouldn't have: $("$P/squeezelite-service" --np-args | paste -sd' ')"; exit 1; }
got=$(SPRITE_OPTION_SERVER=192.168.1.91 SPRITE_OPTION_ARGS='-m 00:11:22:33:44:55 -s 10.0.0.2 -C 1' "$P/squeezelite-service" --np-args | paste -sd' ')
[ "$got" = "-m 00:11:22:33:44:55 -s 10.0.0.2 -N $HOME/player-name" ] || { echo "squeezelite-nowplaying given: $got"; exit 1; }
[ -z "$(SPRITE_OPTION_ARGS='-n Mine' "$P/squeezelite-service" --np-args)" ] || { echo "squeezelite-nowplaying given our name file, with the player named in extra settings"; exit 1; }

# and tells the interface what Lyrion says, as Lyrion says it (each line URL-encoded, the track's details after "playlist index"): a track starting, then the next with artwork, a pause and carrying on, told to stop for something newer (a status still playing, on its way before the pause, not a new start; paused, and left so) and started again from Lyrion, a station, one with only its name for a title, a podcast (an episode from the start, its length only the player's, once known), and stopping, with the player renamed in Lyrion (said once, not for the first status)
M=02:0e:8e:24:cd:0a
st() { # mode time [track fields...]; PD: the player's own duration
	local l="02%3A0e%3A8e%3A24%3Acd%3A0a status - 1 tags%3AadlcKNx subscribe%3A0 player_name%3A${PN:-Kitchen} player_connected%3A1 power%3A1 mode%3A$1 time%3A$2${PD:+ duration%3A$PD}"
	shift 2
	[ $# -gt 0 ] && l+=" playlist%20index%3A0 $*"
	echo "$l"
}
{
	st play 0.5 "id%3A4 title%3ABehold artist%3AHudson%20Mohawke album%3ACry%20Sugar duration%3A140.013 remote%3A0"
	echo "02%3A0e%3A8e%3A24%3Acd%3A0a pause 1"
	st play 0 "id%3A5 title%3AIntentions artist%3AHudson%20Mohawke album%3ACry%20Sugar duration%3A201.5 coverid%3Aab12cd34 remote%3A0"
	st pause 12.25 "id%3A5 title%3AIntentions artist%3AHudson%20Mohawke album%3ACry%20Sugar duration%3A201.5 coverid%3Aab12cd34 remote%3A0"
	st play 12.25 "id%3A5 title%3AIntentions artist%3AHudson%20Mohawke album%3ACry%20Sugar duration%3A201.5 coverid%3Aab12cd34 remote%3A0"
	echo "told stop"
	st play 19.5 "id%3A5 title%3AIntentions artist%3AHudson%20Mohawke album%3ACry%20Sugar duration%3A201.5 coverid%3Aab12cd34 remote%3A0"
	st pause 20 "id%3A5 title%3AIntentions artist%3AHudson%20Mohawke album%3ACry%20Sugar duration%3A201.5 coverid%3Aab12cd34 remote%3A0"
	st play 20 "id%3A5 title%3AIntentions artist%3AHudson%20Mohawke album%3ACry%20Sugar duration%3A201.5 coverid%3Aab12cd34 remote%3A0"
	st play 3 "id%3A-9 title%3AThe%20Gloaming artist%3ARadiohead remote%3A1 remote_title%3ABBC%20Radio%206%20Music artwork_url%3Ahttp%3A%2F%2Fexample.org%2Flogo.png"
	st play 3 "id%3A-9 title%3AVirgin%20Radio%20UK artist%3A remote%3A1 remote_title%3AVirgin%20Radio%20UK%20(Top%2040)"
	st play 0 "id%3A-7 title%3AFather%20Christmas artist%3ARevisionist%20History duration%3A0 remote%3A1 remote_title%3AFather%20Christmas%20(1h%2C%205m) type%3ARadio"
	PD=2510.135 st play 30.5 "id%3A-7 title%3AFather%20Christmas artist%3ARevisionist%20History duration%3A0 remote%3A1 remote_title%3AFather%20Christmas%20(37m) type%3ARadio"
	PN=Den st stop 0
} | "$P/squeezelite-nowplaying" --replay "$M" > np.txt
cat > np-expected.txt <<'END'
sprt srce squeezelite
sprt name
core minm Behold
core asar Hudson Mohawke
core asal Cry Sugar
sprt time 0.500 140.013
ssnc PICT
core minm Intentions
sprt time 0.000 201.500
ssnc PICT ab12cd34
ssnc paus
sprt time 12.250 201.500
ssnc pres
sprt time 12.250 201.500
> 02:0e:8e:24:cd:0a pause 1
sprt srce squeezelite
sprt name
core minm Intentions
core asar Hudson Mohawke
core asal Cry Sugar
sprt time 20.000 201.500
ssnc PICT ab12cd34
ssnc aend
sprt srce squeezelite
sprt name BBC Radio 6 Music
sprt live
core minm The Gloaming
core asar Radiohead
core asal
sprt time 3.000 0.000
ssnc PICT http://example.org/logo.png
sprt name Virgin Radio UK (Top 40)
core minm Virgin Radio UK
core asar
sprt time 3.000 0.000
ssnc PICT
ssnc aend
sprt srce squeezelite
sprt name
core minm Father Christmas
core asar Revisionist History
core asal
sprt time 0.000 0.000
ssnc PICT
sprt time 30.500 2510.135
name Den
ssnc aend
END
diff np-expected.txt np.txt || { echo "squeezelite-nowplaying didn't say what it should"; exit 1; }
