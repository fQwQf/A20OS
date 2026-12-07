#!/bin/sh
set -eu
cd /build
tar -xzf /input/ibus-1.5.33.tar.gz
cd ibus-1.5.33
patch -p1 < /input/0001-wayland-candidate-focus.patch
./configure --prefix=/usr --libexecdir=/usr/lib/ibus --sysconfdir=/etc \
    --disable-gtk-doc --disable-memconf --disable-python2 --disable-systemd-services \
    --enable-emoji-dict --enable-dconf --disable-gtk4 --disable-gtk2 \
    --enable-introspection --enable-surrounding-text --enable-ui --enable-wayland \
    --with-ucd-dir=/usr/share/unicode/ CFLAGS=-Os
make -j4 -C src libibus-1.0.la
make -j4 -C client/wayland libibuswaylandim.la
cp /usr/share/vala/vapi/ibus-1.0.vapi bindings/vala/
make -j4 -C ui/gtk3 ibus-ui-gtk3 VALAFLAGS="--pkg gtk-layer-shell-0" \
    CPPFLAGS="$(pkg-config --cflags gtk-layer-shell-0)" LIBS="$(pkg-config --libs gtk-layer-shell-0)"
install -m755 -s ui/gtk3/.libs/ibus-ui-gtk3 /out/ibus-ui-gtk3
cp COPYING /out/
