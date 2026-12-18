# Device test harness

Root shell scripts that drive Lumen with an experiment file (`Experiment.java` grammar). Run them
with `su -c "sh <path>/<script> ..."`. Every tap goes through `tap.sh`, which taps only while Lumen
has focus: the owner uses the phone between and during runs.

| Script | Use |
|---|---|
| `tap.sh x y` | tap only while Lumen is the focused window (exit 1 otherwise) |
| `run.sh <file> [wait]` | open Lumen with the file, press the shutter once, print the key log lines |
| `tier.sh <dir> "<name>:<wait> ..."` | `run.sh` for each `<dir>/<name>.txt`, then turn the experiment off |
| `ring.sh <file> <seconds>` | E23 ring run without taps, with meminfo samples |
| `bshot.sh <file> <shots> [gap]` | open Lumen, press the shutter `<shots>` times (bursts with `ring.burst = on`) |
| `nbench.sh <file> [wait]` | open Lumen with `native.bench = on`, print the native report |
| `mshot.sh [shots] [wait]` | Merge mode without an experiment file: switch the saved mode to Merge, press the shutter, restore the mode, print the merge lines |

Experiment files used by the docs live in `exp/`. Never run `dumpsys media.camera` while camera 0
or 4 streams (it kills the camera provider).
