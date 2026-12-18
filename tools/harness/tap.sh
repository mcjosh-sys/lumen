#!/system/bin/sh
# usage: tap.sh x y  (root). Taps only while Lumen is the focused window. The first mCurrentFocus
# line on this phone is another display's (null), so the first non-null one is used.
f=$(dumpsys window | grep mCurrentFocus | grep -v =null | head -1)
case "$f" in
  *com.mcjosh.lumen/*) input tap "$1" "$2"; exit 0 ;;
esac
echo "not tapping, focus: $f" >&2
exit 1
