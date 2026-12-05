# The program has everything it links against, and its typeface and icons are there.
missing=$(ldd /usr/lib/ofapp-photos/photos | awk '/not found/ { print $1 }')
[ -z "$missing" ] || { echo "photos is missing: $missing"; exit 1; }
[ -s /usr/share/ofapp-photos/Montserrat-Medium.ttf ] && [ -s /usr/share/ofapp-photos/lucide.ttf ]
