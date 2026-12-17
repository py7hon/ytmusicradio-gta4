#!/bin/sh
# Rebuild YTMusicRadio.asi (32-bit) + ytm-helper.exe (64-bit) on Linux.
# Needs: x86_64-w64-mingw32-gcc (helper) and a 32-bit i686 mingw toolchain
# for the ASI. If i686-w64-mingw32-gcc is not installed system-wide, this
# script looks for an extracted toolchain under tools/i686 (see README in
# source folder / project notes: apt-get download gcc-mingw-w64-i686-posix
# binutils-mingw-w64-i686 mingw-w64-i686-dev, dpkg-deb -x into tools/i686).
set -e
cd "$(dirname "$0")"
mkdir -p build
CFLAGS="-O2 -Wall -Wextra"

echo "== helper (x86-64) =="
x86_64-w64-mingw32-gcc $CFLAGS -o build/ytm-helper.exe src/helper.c \
    -static-libgcc -lmfplat -lmf -lmfreadwrite -lmfuuid -lole32 -luuid -lwinmm

echo "== ASI (i386) =="
if command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
    i686-w64-mingw32-gcc $CFLAGS -shared -o build/YTMusicRadio.asi src/asi.c \
        -static-libgcc -ld3d9 -lgdi32 -luser32 -lkernel32
elif [ -x tools/i686/usr/bin/i686-w64-mingw32-gcc-posix ]; then
    R="$PWD/tools/i686"
    PATH="$R/usr/bin:$PATH" i686-w64-mingw32-gcc-posix $CFLAGS -shared \
        -o build/YTMusicRadio.asi src/asi.c \
        -isystem /usr/share/mingw-w64/include \
        -B"$R/usr/lib/gcc/i686-w64-mingw32/13-posix/" \
        -B"$R/usr/i686-w64-mingw32/lib/" \
        -L"$R/usr/i686-w64-mingw32/lib" \
        -static-libgcc -ld3d9 -lgdi32 -luser32 -lkernel32
else
    echo "ERROR: no i686 mingw toolchain found" >&2
    exit 1
fi

file build/YTMusicRadio.asi build/ytm-helper.exe
echo "OK"
