#!/usr/bin/env bash
set -eu
export PATH=/ucrt64/bin:/usr/bin
test "$(cygpath -am /)" = 'E:/VN-Upscaler/work/sunshine-windows-toolchain/alternate-base/msys64'
pacman-key --init
pacman-key --populate msys2
pacman -Sy --noconfirm
packages=(
    mingw-w64-ucrt-x86_64-gcc
    mingw-w64-ucrt-x86_64-cmake
    mingw-w64-ucrt-x86_64-ninja
    mingw-w64-ucrt-x86_64-cppwinrt
    mingw-w64-ucrt-x86_64-curl-winssl
    mingw-w64-ucrt-x86_64-miniupnpc
    mingw-w64-ucrt-x86_64-onevpl
    mingw-w64-ucrt-x86_64-openssl
    mingw-w64-ucrt-x86_64-opus
    mingw-w64-ucrt-x86_64-MinHook
    mingw-w64-ucrt-x86_64-pkgconf
    mingw-w64-ucrt-x86_64-zlib
    mingw-w64-ucrt-x86_64-boost
)
pacman -S --needed --noconfirm "${packages[@]}"
pacman -Q > /e/VN-Upscaler/work/sunshine-windows-toolchain/installed-package-receipt.txt
