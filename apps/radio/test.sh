# The program has everything it links against, and its typeface and icons are there.
missing=$(ldd /usr/lib/ofapp-radio/radio | awk '/not found/ { print $1 }')
[ -z "$missing" ] || { echo "radio is missing: $missing"; exit 1; }
[ -s /usr/share/ofapp-radio/Montserrat-Medium.ttf ] && [ -s /usr/share/ofapp-radio/lucide.ttf ]
