#!/bin/sh
# Builds visuals.so (engine module, native x86-64) on Linux. Needs clang (or gcc: CC=gcc ./build.sh) and the Vulkan headers
# (Debian, Ubuntu: libvulkan-dev; Arch: vulkan-headers).
#   ./build.sh                                  builds next to the source
#   ./build.sh ~/MHGURecomp/engine_modules      also installs it there
set -e
cd "$(dirname "$0")"
${CC:-clang} -O2 -s -Wall -Wextra -std=gnu11 -fPIC -fvisibility=hidden -shared -Wl,--no-undefined -o visuals.so visuals.c \
    -lm -ldl -lpthread
if [ -n "$1" ]; then
    mkdir -p "$1/visuals"
    cp visuals.so "$1/visuals/"
    [ -d grass ] && cp -r grass "$1/visuals/"
    [ -f "$1/visuals/visuals.ini" ] || cp visuals.ini "$1/visuals/"
    echo "installed; it loads only when $1/enabled.txt has the line: visuals"
fi
