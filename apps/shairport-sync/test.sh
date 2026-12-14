# shairport-sync from the package is this version, with AirPlay 2 and metadata over UDP; the run script's settings (written to a throwaway home by its --config, for a name with all that needs escaping in it: a quote, a backslash, ${ and %h) are ones shairport-sync reads and doesn't stop at; and nqptp from it starts and opens AirPlay 2's clock ports, as root here (on the OpenFrame, with lowports).
export HOME=$(mktemp -d)
P=/usr/lib/ofapp-shairport-sync
# ... built with metadata over UDP (metadata-multicast), which the interface's Now Playing reads: without it, metadata= is quietly ignored
grep -qa 'Could not malloc metadata multicast socket buffer' "$P/shairport-sync" || { echo "shairport-sync was built without metadata over UDP (--with-metadata-multicast)"; exit 1; }
# (a release tag doesn't always carry its version into the program: 5.8.1 still calls itself 5.8)
V=$("$P/shairport-sync" -V)
case "$V" in *-AirPlay2-*) ;; *) echo "shairport-sync isn't built with AirPlay 2: $V"; exit 1 ;; esac
case "${VERSION%%-*}" in "${V%%-AirPlay2-*}"|"${V%%-AirPlay2-*}".*) ;; *) echo "shairport-sync isn't ${VERSION%%-*}: $V"; exit 1 ;; esac
# (as openframe-scripts' name-settings writes it: in double quotes, with \, ", $ and ` escaped)
printf '%s\n' 'PRETTY_HOSTNAME="Andy\"s \\ \${den} %h Kitchen"' > "$HOME/machine-info"
OF_MACHINE_INFO="$HOME/machine-info" "$P/shairport-sync-service" --config
grep -qF 'name = "Andy\"s \\ $${den} %' "$HOME/shairport-sync.conf" || { echo "name not as expected:"; cat "$HOME/shairport-sync.conf"; exit 1; }
# a name that's a hostname already has no PRETTY_HOSTNAME: the hostname's used; and a unit never named, OpenFrame
rm "$HOME/machine-info"; echo kitchen > "$HOME/hostname"
OF_MACHINE_INFO="$HOME/machine-info" OF_HOSTNAME="$HOME/hostname" "$P/shairport-sync-service" --config
grep -qF 'name = "kitchen"' "$HOME/shairport-sync.conf" || { echo "hostname not used as the name:"; cat "$HOME/shairport-sync.conf"; exit 1; }
echo openframe > "$HOME/hostname"
OF_MACHINE_INFO="$HOME/machine-info" OF_HOSTNAME="$HOME/hostname" "$P/shairport-sync-service" --config
grep -qF 'name = "OpenFrame"' "$HOME/shairport-sync.conf" || { echo "an unnamed OpenFrame isn't OpenFrame:"; cat "$HOME/shairport-sync.conf"; exit 1; }
# the OpenFrame's name for music, from openframe-scripts, whatever the OpenFrame's called
echo OpenFrame-C3F3 > "$HOME/player-name"
OF_PLAYER_NAME="$HOME/player-name" OF_MACHINE_INFO="$HOME/machine-info" OF_HOSTNAME="$HOME/hostname" "$P/shairport-sync-service" --config
grep -qF 'name = "OpenFrame-C3F3"' "$HOME/shairport-sync.conf" || { echo "the name for music not used:"; cat "$HOME/shairport-sync.conf"; exit 1; }
# without it (older openframe-scripts), the OpenFrame's name always, even with a name of its own given the old way (everything that plays music here goes by one name)
SPRITE_OPTION_NAME='Kitchen "AirPlay"' OF_MACHINE_INFO="$HOME/machine-info" OF_HOSTNAME="$HOME/hostname" "$P/shairport-sync-service" --config
grep -qF 'name = "OpenFrame"' "$HOME/shairport-sync.conf" || { echo "a name of its own used:"; cat "$HOME/shairport-sync.conf"; exit 1; }
# (back to the awkward name, for shairport-sync to read)
printf '%s\n' 'PRETTY_HOSTNAME="Andy\"s \\ \${den} %h Kitchen"' > "$HOME/machine-info"
OF_MACHINE_INFO="$HOME/machine-info" "$P/shairport-sync-service" --config
# (--displayConfig shows the settings, then carries on till there's no avahi to announce it: so the timeout)
out=$(timeout 10 "$P/shairport-sync" -c "$HOME/shairport-sync.conf" --displayConfig 2>&1) || true # (it stops for want of avahi, or the timeout)
if ! grep -q 'Kitchen' <<< "$out" || grep -qi 'environment-variable\|is not set\|configuration file.*error' <<< "$out"; then
	echo "shairport-sync didn't read its settings:"
	head -40 <<< "$out"
	exit 1
fi
"$P/nqptp" & pid=$!
open=no
for _ in $(seq 40); do
	grep -qiE '^ *[0-9]+: [0-9A-F:]+:013F ' /proc/net/udp /proc/net/udp6 2>/dev/null && { open=yes; break; }
	sleep 0.25
done
kill "$pid" 2>/dev/null
[ "$open" = yes ] || { echo "nqptp didn't open port 319"; exit 1; }
