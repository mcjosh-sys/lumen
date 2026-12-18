#!/system/bin/sh
# usage: nbench.sh <experiment file> [wait]  (root). Opens Lumen with the file (native.bench = on),
# never taps, prints the native report.
. "$(dirname "$0")/lib.sh"
L=/data/local/tmp/lumen_nb.log
install_exp "$1"
am force-stop com.mcjosh.lumen; logcat -c
logcat -v time > $L 2>/dev/null & LP=$!
am start -n com.mcjosh.lumen/.MainActivity >/dev/null; sleep ${2:-10}
kill $LP
disable_exp
grep -E "native|NativeCore|liblumen|experiment active|UnsatisfiedLink" $L | sed -E 's/^[0-9-]+ //' | head -60
