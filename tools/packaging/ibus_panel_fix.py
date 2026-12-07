"""Build the patched IBus Wayland panel."""
import subprocess

from alpine_desktop_patch import ROOT, build, source_archive

VERSION = '1.5.33'
SOURCE = f'ibus-{VERSION}.tar.gz'
URL = f'https://github.com/ibus/ibus/releases/download/{VERSION}/{SOURCE}'
# Alpine v3.23 community/ibus/APKBUILD.
SHA512 = ('33de8c607c4bdcbf1ef3b596151008b33216f3f37e720de0c378f2730099464d'
          'a800d95dd9bcded10752d689f3480f111962eab507539e239113f0f422053c63')
RECIPE = ROOT / 'packages/patches/ibus/build-panel.sh'
PATCH = RECIPE.with_name('0001-wayland-candidate-focus.patch')
DEPS = ('build-base pkgconf bash dconf-dev gtk+3.0-dev gtk-layer-shell-dev libnotify-dev '
        'iso-codes-dev gobject-introspection-dev vala wayland-dev wayland-protocols '
        'dbus-x11 unicode-character-database cldr-emoji-annotation libdbusmenu-glib-dev '
        'libdbusmenu-gtk3-dev python3 gettext-dev ibus-dev libxkbcommon-dev').split()


def install(root, arch, sudo):
    installed = (root / 'lib/apk/db/installed').read_text().split('\n\n')
    if not any('P:ibus' in entry.splitlines() and f'V:{VERSION}-r0' in entry.splitlines()
               for entry in installed):
        raise RuntimeError('Review the Wayland candidate patch for the installed IBus version')
    archive = source_archive(SOURCE, URL, SHA512)
    binary = build(arch, archive, component='ibus-panel', filename='ibus-ui-gtk3',
                   deps=DEPS, patch=PATCH, recipe=RECIPE)
    subprocess.run([*sudo, 'install', '-m755', binary, root / 'usr/lib/ibus/ibus-ui-gtk3'], check=True)
    source = root / 'usr/share/a20/ibus-panel'
    subprocess.run([*sudo, 'install', '-d', source], check=True)
    subprocess.run([*sudo, 'install', '-m644', PATCH, RECIPE, archive, binary.parent / 'COPYING',
                    binary.parent / 'manifest.json', source], check=True)
