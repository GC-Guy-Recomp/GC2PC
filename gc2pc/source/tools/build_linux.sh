#!/bin/sh
# Build the headless test binary on Linux.  usage: build_linux.sh <gendir> [-O0|-O1]
# Layout: <gendir> holds generated C (funcs_*.c, func_table.c, modules.c, protos.h, hle_stubs.c, image.bin)
set -e
G="$1"; OPT="${2:--O0}"; R="$(cd "$(dirname "$0")/.." && pwd)"
cp "$R/recomp/rt.h" "$G/"; mkdir -p "$G/obj" "$G/rtobj"
python3 "$R/recomp/gen_hle_stubs.py" "$G" "$R/runtime" $( [ "$GX" = mock ] || echo --null-gx )
( cd "$G" && ls funcs_*.c func_table.c modules.c hle_stubs.c | xargs -P3 -I{} sh -c "o=obj/\$(basename {} .c).o; [ \$o -nt {} ] || gcc -std=gnu11 $OPT -g -w -I. -c {} -o \$o" )
for f in "$R"/runtime/*.c "$R"/runtime/hle/*.c; do
  [ "$GX" = mock ] && [ "$(basename "$f")" = gx_null.c ] && continue
  gcc -std=gnu11 $OPT -g -w -I"$G" -I"$R/runtime/hle" -c "$f" -o "$G/rtobj/$(basename "$f" .c).o"
done
for f in "$R"/runtime/hle/*.cpp; do
  g++ -std=gnu++20 $OPT -g -w -c "$f" -o "$G/rtobj/$(basename "$f" .cpp).o"
done
if [ "$GX" = mock ]; then
  AI="${AURORA_INC:-$R/../aurora/include}"
  gcc -std=gnu11 $OPT -g -w -DTARGET_PC -I"$AI" -c "$R/runtime/gx/mock_gx.c" -o "$G/rtobj/mock_gx.o"
  g++ -std=gnu++20 $OPT -w -DTARGET_PC -DTTYD_MOCK_GX -I"$AI" -I"$R/runtime/gx" -I"$G" -I"$R/runtime/hle" -c "$R/runtime/gx/gx_wrap.cpp" -o "$G/rtobj/gx_wrap.o"
  g++ -std=gnu++20 $OPT -w -DTTYD_MOCK_GX -I"$R/runtime/gx" -c "$R/runtime/gx/hd_tex.cpp" -o "$G/rtobj/hd_tex.o"
fi
for o in "$G"/obj/*.o; do [ -f "$G/$(basename "$o" .o).c" ] || rm -f "$o"; done   # objects of a previous translation
gcc "$G"/obj/*.o "$G"/rtobj/*.o -o "$G/ttyd_headless" -lm -lpthread -lstdc++
echo built "$G/ttyd_headless"
