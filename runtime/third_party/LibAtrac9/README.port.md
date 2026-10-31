# LibAtrac9 (third-party, MIT)

ATRAC9 decoder used by libSceAjm (AT9 instances) and libSceNgs2 (ATRAC9 waveform voices).

* Source: https://github.com/shadps4-emu/ext-LibAtrac9 at `946e05a9212976626a9f5e52f29c0a7202871f29`
  ("Prevent bitstream overruns (#4)") - the submodule commit AnyPS5 pins (`3rdparty/LibAtrac9`).
* `C/src/*.c, *.h` copied unchanged into `src/`, except the one bounds fix AnyPS5 applies at configure time
  (`core/libs/prx/libSceAjm.native/PatchLibAtrac9.cmake`): in `unpack.c` the gradient guard
  `block->GradientEndUnit >= 48` is `block->GradientEndUnit > 31` (the gradient table has 32 entries).
* Port fix (UBSan, found by the libSceNgs2 ATRAC9 tests): `utility.c` BitReverse32 with `bitCount == 0` shifted
  a 32-bit value by 32 (undefined); it now returns 0, the value the reversal of zero bits has. SignExtend32 shifted a
  signed int left into the sign bit (undefined); it shifts as unsigned (same result on two's complement).
* Built by `prx/tools/gen_ninja.py` as C (variable `PRX_THIRDPARTY_ATRAC9` in `prx/tools/sources.sh`), with
  warnings off (third-party code, not -Werror).
