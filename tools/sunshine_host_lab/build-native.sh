#!/usr/bin/env bash
set -eu

export PATH="/ucrt64/bin:/usr/bin:/c/Program Files/Git/cmd"
export MSYSTEM=UCRT64
export MINGW_PREFIX=/ucrt64
export PROCESSOR_ARCHITECTURE=AMD64
test "$(cygpath -am /)" = 'E:/VN-Upscaler/work/sunshine-windows-toolchain/alternate-base/msys64'

source_dir='E:/VN-Upscaler/work/sunshine-windows-pinned-source'
build_dir='E:/VN-Upscaler/work/cmake-build-sunshine-vn-windows-lab'
build_temp="$(cygpath -u "$build_dir")/temp"
mkdir -p "$build_temp"
export TMPDIR="$build_temp"
export TEMP="$(cygpath -w "$build_temp")"
export TMP="$TEMP"
export GIT_CONFIG_COUNT=4
export GIT_CONFIG_KEY_0=safe.directory
export GIT_CONFIG_VALUE_0="$source_dir"
export GIT_CONFIG_KEY_1=safe.directory
export GIT_CONFIG_VALUE_1="$source_dir/*"
export GIT_CONFIG_KEY_2=safe.directory
export GIT_CONFIG_VALUE_2="$build_dir/*"
export GIT_CONFIG_KEY_3=safe.directory
export GIT_CONFIG_VALUE_3='E:/VN-Upscaler/work/sunshine-windows-toolchain/cpm/*'
test "$(git -C "$source_dir" rev-parse HEAD)" = 63d35f702ee9e362e43263742981836ec0710384
export BRANCH=windows-vn-lab
export BUILD_VERSION=2026.914.233613
export COMMIT=63d35f702ee9e362e43263742981836ec0710384
export TAG=v2026.914.233613
export CLONE_URL=https://github.com/SunshineStream/Sunshine
cd "$(cygpath -u "$source_dir")"

pointer_source=
case "${1-}:$#" in
    :0) ;;
    --pointer:1) pointer_source='E:/VN-Upscaler/tools/sunshine_host_lab' ;;
    *) printf 'Usage: %s [--pointer]\n' "$0" >&2; exit 2 ;;
esac

cmake_arguments=(
  -S "$source_dir" -B "$build_dir" -G Ninja
  -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5
  -DCPM_SOURCE_CACHE=E:/VN-Upscaler/work/sunshine-windows-toolchain/cpm
  -DFFMPEG_RELEASE_ASSET_NAME=Windows-AMD64-ffmpeg.tar.gz
  -DSUNSHINE_VN_PORTABLE_LAB=ON
  -DVN_SHARED_CORE=E:/VN-Upscaler/src/Magpie.Core
  "-DVN_POINTER_SOURCE=$pointer_source"
  -DSUNSHINE_ENABLE_TRAY=OFF
  -DBUILD_DOCS=OFF
  -DBUILD_TESTS=OFF
  '-DNPM=C:/Program Files/nodejs/npm.cmd'
)
cmake "${cmake_arguments[@]}"
cmake --build "$build_dir" --target sunshine --parallel 4
