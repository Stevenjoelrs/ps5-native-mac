#!/bin/bash
# compile+run selected metal core unit tests against a built gfx core lib (build/e4c-gfx). usage: unit.sh test_guest_image [test_render_targets ...]
W=${W:-$(cd "$(dirname "$0")/../.." && pwd)}; B=$W/build/e4c-gfx
cd $B
cmd=$(ninja -t commands libanyps5_metal_core.a | grep 'core/GuestImage.cpp' | head -1 | sed -E 's/ -o [^ ]+/ /; s/ -c [^ ]+/ /; s/ -MD//; s/ -MT [^ ]+//; s/ -MF [^ ]+//')
cmd="${cmd%% *} -I $W/gfx/metal/tests/anyps5_shim ${cmd#* }"
mkdir -p ${UT:-/tmp/fz/ut} && cd $W/gfx/metal
objs="${UT:-/tmp/fz/ut}/main.o ${UT:-/tmp/fz/ut}/shim.o"
eval "$cmd -I tests -c tests/anyps5_shim/TextureFormatShim.cpp -o ${UT:-/tmp/fz/ut}/shim.o" || exit 1
eval "$cmd -I tests -c tests/TestMain.cpp -o ${UT:-/tmp/fz/ut}/main.o" || exit 1
for t in "$@"; do eval "$cmd -I tests -c tests/$t.cpp -o ${UT:-/tmp/fz/ut}/$t.o" || exit 1; objs="$objs ${UT:-/tmp/fz/ut}/$t.o"; done
${cmd%% *} -o ${UT:-/tmp/fz/ut}/tests $objs $B/libanyps5_metal_core.a $B/libanyps5_metal_driver.a -fsanitize=address,undefined 2>&1 | tail -5
${UT:-/tmp/fz/ut}/tests 2>&1 | tail -12
