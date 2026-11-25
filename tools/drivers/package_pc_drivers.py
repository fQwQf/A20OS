"""Install a PC desktop DriverStore and its optional supervised RTL8852BE service."""
import argparse
from pathlib import Path

from ext4_payload import install


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--world", required=True, type=Path)
    parser.add_argument("--station", type=Path)
    parser.add_argument("--notices", type=Path)
    parser.add_argument("--module", type=Path, action="append", default=[])
    args = parser.parse_args()
    modules = {module.name for module in args.module}
    if len(modules) != len(args.module):
        parser.error("duplicate kernel module")
    if bool(args.station) != bool(args.notices) or bool(args.station) != ("rtw89-pci.a20drv" in modules):
        parser.error("rtw89-pci requires the station and its notices")
    files = [(module, "/lib/drivers/" + module.name, 0o100644) for module in args.module]
    required = {"/etc/a20-distro": "regular"}
    if args.station:
        init = Path(__file__).resolve().parents[2] / "packages/overlay/xfce/etc/init.d/a20-wifi"
        files.extend([
            (args.station, "/lib/drivers/rtw89-station.a20drv", 0o100755),
            (args.notices, "/usr/share/licenses/rtw89-station/NOTICE", 0o100644),
            (init, "/etc/init.d/a20-wifi", 0o100755),
        ])
        required.update({"/etc/a20-openrc": "regular", "/etc/runlevels/default/a20-wifi": "symlink"})
    install(args.world, files, required, replace_driver_store=True)


if __name__ == "__main__":
    main()
