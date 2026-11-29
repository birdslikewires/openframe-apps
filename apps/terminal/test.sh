# foot reads the package's settings without complaint, its font is there, and the launcher and the shell's start-up are where the launcher looks.
foot --check-config --config=/usr/lib/ofapp-terminal/foot.ini
[ -f /usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf ] || { echo "no DejaVu Sans Mono"; exit 1; }
[ -x /usr/lib/ofapp-terminal/terminal ] && [ -f /usr/lib/ofapp-terminal/bashrc ]
bash -n /usr/lib/ofapp-terminal/bashrc
