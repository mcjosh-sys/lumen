#!/system/bin/sh
# usage: mshot.sh [shots] [wait s]  (root). Switches Lumen's saved mode to Merge, opens Lumen,
# presses the shutter <shots> times (focus-checked taps, <wait> s apart for the merge, default 12),
# restores the saved mode and prints the merge lines. No experiment file is involved.
. "$(dirname "$0")/lib.sh"
P=/data/data/com.mcjosh.lumen/shared_prefs/lumen.xml
L=/data/local/tmp/lumen_merge.log
T=/data/local/tmp/lumen_prefs.xml
am force-stop com.mcjosh.lumen
OLD=$(sed -n 's/.*<string name="mode">\([A-Z0-9]*\)<.*/\1/p' $P)
# cat into the existing file keeps its owner and SELinux label.
sed "s/<string name=\"mode\">$OLD</<string name=\"mode\">MERGE</" $P > $T && cat $T > $P
logcat -c
logcat -v time > $L 2>/dev/null & LP=$!
am start -n com.mcjosh.lumen/.MainActivity >/dev/null; sleep 6
i=0
while [ $i -lt ${1:-1} ]; do
  sh $H/tap.sh 540 2214 || echo "shot $i skipped"
  i=$((i+1)); sleep ${2:-12}
done
kill $LP
am force-stop com.mcjosh.lumen
sed "s/<string name=\"mode\">MERGE</<string name=\"mode\">$OLD</" $P > $T && cat $T > $P; rm -f $T
echo "mode restored to $OLD"
grep -E "LumenExp|Lumen  " $L | grep -iE "merg|ring pool|FAIL|rror" | sed -E 's/^[0-9-]+ [0-9:.]+ //' | head -30
grep -E "Camera3-Device|CameraDeviceClient|has died|DEAD_OBJECT|FATAL" $L | grep -v "Process com\." | head -6
