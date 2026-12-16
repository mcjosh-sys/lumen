#!/bin/sh
# Fails unless every library is fit to ship in the APK: 64-bit ARM, no RUNPATH/RPATH (Termux
# paths do not exist for an app), and only NEEDED libraries an app can load (NDK public system
# libraries plus the ones bundled next to it). Warns when LOAD segments are not 16 KB aligned.
set -e
ALLOWED=" libc.so libm.so libdl.so liblog.so libandroid.so libnativewindow.so libz.so libc++_shared.so liblumen.so "
fail=0
for so in "$@"; do
    name=$(basename "$so")
    readelf -h "$so" | grep -q "AArch64" || { echo "check-elf: $name is not AArch64"; fail=1; }
    if readelf -d "$so" | grep -qE "\((RUNPATH|RPATH)\)"; then
        echo "check-elf: $name has a RUNPATH/RPATH: $(readelf -d "$so" | grep -E 'RUNPATH|RPATH')"
        fail=1
    fi
    for lib in $(readelf -d "$so" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); do
        case "$ALLOWED" in
            *" $lib "*) ;;
            *) echo "check-elf: $name needs $lib, which an app cannot load"; fail=1 ;;
        esac
    done
    if readelf -lW "$so" | awk '$1 == "LOAD" { print $NF }' | grep -qv '^0x4000$'; then
        echo "check-elf: note: $name has LOAD segments below 16 KB alignment (fine on 4 KB-page devices)"
    fi
done
[ $fail = 0 ] && echo "check-elf: ok ($*)"
exit $fail
