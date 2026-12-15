#!/bin/sh
# Where the functions used by src/snap_hook.c are in a given anyka_ipc:
#   build/addresses.sh anyka_ipc > build/addresses/<vendor version>.h
# A new vendor version also needs patches in build/patches/<version>/ and its md5 in assemble.sh.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd); READELF=${CROSS:-arm-linux-musleabi-}readelf
"$READELF" -W --dyn-syms "$1" | awk '$4=="FUNC" && $7!="UND" {sub(/@.*/,"",$8); print $8, "0x"$2}' > "${TMPDIR:-/tmp}/sym.$$"
echo "/* anyka_ipc md5 $(md5sum < "$1" | cut -c1-32), made by build/addresses.sh */"
grep -oE '\bA\([A-Za-z0-9_]+\)' "$ROOT/src/snap_hook.c" | sed 's/^A(//; s/)$//' | grep -vx function | sort -u | while read -r f; do
	a=$(awk -v f="$f" '$1==f {print $2; exit}' "${TMPDIR:-/tmp}/sym.$$")
	if [ -n "$a" ]; then echo "#define ADDR_$f $a"; else echo "#error this anyka_ipc has no $f"; fi
done
rm -f "${TMPDIR:-/tmp}/sym.$$"
