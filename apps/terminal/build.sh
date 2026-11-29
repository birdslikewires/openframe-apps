# Terminal for the OpenFrame: Debian's foot (depends.txt), with the settings, shell start-up and launcher here in the recipe.
install -D -m 755 "$RECIPE/terminal" "$DESTDIR$APPDIR/terminal"
install -m 644 "$RECIPE/foot.ini" "$RECIPE/bashrc" "$DESTDIR$APPDIR/"
