# FFmpeg 7.1 headers (third-party, LGPL-2.1-or-later) - Linux test backend only

Headers of libavcodec 61, libavutil 59, libswscale 8 and libswresample 5 from Debian trixie's
`lib{avcodec,avutil,swscale,swresample}-dev 7:7.1.5-0+deb13u1` (arm64; `avconfig.h` is the aarch64 one).

They are used by exactly one file, `platform/linux/media_linux.cpp`: the Linux implementation of the
runtime's media decoder interface (`platform/include/platform/media.hpp`), which exists so the AvPlayer/Ajm
unit tests run in the Linux sandbox. That file `dlopen`s the system's `libavcodec.so.61` / `libswscale.so.8`
at run time (nothing links against FFmpeg). The macOS runtime never uses FFmpeg: `platform/macos/
media_macos.cpp` decodes with AudioToolbox and VideoToolbox.

License: FFmpeg's headers are LGPL-2.1-or-later (see the copyright headers in each file;
https://ffmpeg.org/legal.html).
