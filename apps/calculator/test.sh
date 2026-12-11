# The program has everything it links against, its sums come out right, and its typeface and icons are there.
missing=$(ldd /usr/lib/ofapp-calculator/calculator | awk '/not found/ { print $1 }')
[ -z "$missing" ] || { echo "calculator is missing: $missing"; exit 1; }
/usr/lib/ofapp-calculator/calculator --check
[ -s /usr/share/ofapp-calculator/Montserrat-Medium.ttf ] && [ -s /usr/share/ofapp-calculator/lucide.ttf ]
