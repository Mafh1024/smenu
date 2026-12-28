#!/bin/sh
set -eu
cd "$(dirname "$0")"
root=$PWD
# 虚拟机优先使用解压的 ncurses，新环境使用系统库。
if [ -d "$root/local/usr/include" ]; then
    export CPPFLAGS="-I$root/local/usr/include ${CPPFLAGS:-}"
    export LDFLAGS="-L$root/local/usr/lib/$(cc -dumpmachine) ${LDFLAGS:-}"
fi
# 沿用原版的时间戳处理，避免要求安装特定版本的 Automake。
touch upstream/aclocal.m4
touch upstream/Makefile.in upstream/configure upstream/config.h.in
mkdir -p build
cd build
../upstream/configure "$@"
make smenu
cp smenu ../smenu.new
mv ../smenu.new ../smenu
