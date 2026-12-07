"""Backport Xfce's output/workspace ordering fix to the Alpine 3.23 desktop."""
import subprocess

from alpine_desktop_patch import ROOT, build, source_archive

SOURCE = 'libxfce4windowing-4.20.3.tar.bz2'
URL = f'https://archive.xfce.org/src/xfce/libxfce4windowing/4.20/{SOURCE}'
SHA512 = ('88c6681e5e9c13248bf49ba8b5482dcd2b4a5d3891ca722b29e66b94becee932'
          '6faa965d5469c01c6748dfbe4380afd02e94f3a6d55c4deafb67469208fe6812')
PATCH = ROOT / 'packages/patches/libxfce4windowing/0001-defer-workspace-manager.patch'
RECIPE = PATCH.with_name('build-library.sh')
LIB = 'libxfce4windowing-0.so.0.0.0'
DEPS = ('build-base meson ninja pkgconf glib-dev gtk+3.0-dev libdisplay-info-dev '
        'libwnck3-dev libxrandr-dev wayland-dev wayland-protocols wlr-protocols '
        'xfce4-dev-tools gettext-dev').split()


def install(root, arch, sudo):
    entries = (root / 'lib/apk/db/installed').read_text().split('\n\n')
    if not any('P:libxfce4windowing' in entry.splitlines() and
               'V:4.20.3-r1' in entry.splitlines() for entry in entries):
        # Later Alpine packages carry the upstream fix and own their own ABI.
        return
    archive = source_archive(SOURCE, URL, SHA512)
    lib = build(arch, archive, component='libxfce4windowing', filename=LIB,
                deps=DEPS, patch=PATCH, recipe=RECIPE)
    subprocess.run([*sudo, 'install', '-m755', lib, root / 'usr/lib' / LIB], check=True)
    src = root / 'usr/share/a20/libxfce4windowing'
    subprocess.run([*sudo, 'install', '-d', src], check=True)
    subprocess.run([*sudo, 'install', '-m644', PATCH, RECIPE, archive,
                    lib.parent / 'COPYING', lib.parent / 'manifest.json', src], check=True)
