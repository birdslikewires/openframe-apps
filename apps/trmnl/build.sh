# TRMNL for the OpenFrame: a program of its own, here in the recipe (trmnl.c), so there's nothing to fetch. It tells TRMNL the package's own version (26.11.N) as its firmware. Its own screens are drawn now (render.py, Pillow and DejaVu), so it needs no fonts as it runs, and the header it's compiled with says where their parts go. It links against SDL2 (the interface's, given to every app), libcurl, libwebp, libpng and jansson, which an OpenFrame has already.
install -d "$DESTDIR$SHAREDIR"
python3 "$RECIPE/render.py" "$DESTDIR$SHAREDIR" screens.h
chmod 644 "$DESTDIR$SHAREDIR"/*.png
gcc -O2 -Wall -Wextra -Werror -I. -DFW_VERSION="\"${VERSION#*-}\"" "$RECIPE/trmnl.c" -o trmnl $(pkg-config --cflags --libs sdl2 libcurl libwebp libpng jansson) -lpthread
install -D -m 755 trmnl "$DESTDIR$APPDIR/trmnl"
