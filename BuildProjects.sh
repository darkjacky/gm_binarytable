#!/usr/bin/env sh
set -eu

./premake5 --os=linux gmake
make -C projects/linux -j"$(getconf _NPROCESSORS_ONLN)" config=release

echo "Built Linux x86 and x64 modules in build/"
