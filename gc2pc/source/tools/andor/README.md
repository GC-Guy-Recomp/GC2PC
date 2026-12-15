# "And/or" compare: translated code vs a reference PowerPC CPU

Runs one game function two ways from the same starting state and compares what each wrote to memory:
1. our translated C (inside the headless build, captured with gdb), and
2. Unicorn's PowerPC emulator (independent of our translator), started from the same registers and RAM.

Any byte that differs points at a translation or HLE bug in that function (or something it calls).

## Use (Linux, headless build with -g)
```
pip install unicorn numpy
# capture state at entry/exit of the Nth call of a translated function (and per-loop-step snapshots if CMP_LINE is set)
CMP_FN=f_80016d80 CMP_NTH=700 CMP_OUT=out TTYD_ROOT=<disc>/files gdb -batch -x capture_gdb.py --args ./ttyd_headless ttyd.img
python3 compare.py out 80016d80            # whole-call diff
# optional: CMP_LINE=funcs_001.c:502 CMP_BASE=8017be80 CMP_SIZE=1000 CMP_MAX=64 during capture, then
python3 compare_steps.py out 80016d80 80016dd8 8017be80 1000   # first loop step where they diverge
```
Notes: HLE (host) functions the translated code calls run as the game's original PowerPC code in the reference.
Found with it (r43): DCZeroRange did not zero memory -> Animal Crossing's growing loud tone.
