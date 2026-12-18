# Sourced by the harness scripts (root). Installs an experiment file where the app can read it.
D=/sdcard/Android/data/com.mcjosh.lumen/files
H=$(cd "$(dirname "$0")" && pwd)
install_exp() {
  cp "$1" $D/experiment.txt
  # A root-created file is unreadable to the app (EACCES): give it to the app's user.
  chown $(stat -c %u:%g $D) $D/experiment.txt; chmod 660 $D/experiment.txt
}
disable_exp() { mv $D/experiment.txt $D/experiment.off 2>/dev/null; }
