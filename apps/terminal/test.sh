# foot reads the package's settings without complaint, its font is there, and the launcher and the shell's start-up are where the launcher looks.
FONTCONFIG_FILE=/usr/share/ofapp-terminal/fonts.conf XDG_CACHE_HOME=$(mktemp -d) /usr/lib/ofapp-terminal/foot --check-config --config=/usr/lib/ofapp-terminal/foot.ini
/usr/lib/ofapp-terminal/foot --version | grep -q "^foot version: 1\."
[ -f /usr/share/ofapp-terminal/DejaVuSansMono.ttf ] && [ -f /usr/share/ofapp-terminal/DejaVuSansMono-Bold.ttf ] || { echo "no DejaVu Sans Mono"; exit 1; }
[ -x /usr/lib/ofapp-terminal/terminal ] && [ -f /usr/lib/ofapp-terminal/bashrc ]
bash -n /usr/lib/ofapp-terminal/bashrc
