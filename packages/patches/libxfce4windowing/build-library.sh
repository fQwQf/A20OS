#!/bin/sh
set -eu
cd /build
tar -xf /input/libxfce4windowing-4.20.3.tar.bz2
cd libxfce4windowing-4.20.3
patch -p1 < /input/0001-defer-workspace-manager.patch
meson setup output --prefix=/usr --buildtype=minsize -Dx11=enabled -Dwayland=enabled \
    -Dintrospection=false -Dtests=false
lib=libxfce4windowing/libxfce4windowing-0.so.0.0.0
ninja -C output -j4 "$lib"
install -m755 -s "output/$lib" /out/
cp COPYING /out/
