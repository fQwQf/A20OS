#!/usr/bin/env python3
"""Update a detached Surface XFCE ext4 image with the complete WCN firmware.

The input must be a regular staging file, never a mounted filesystem or device.
Every inserted file is dumped back and compared with its source before success.
"""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import stat
import subprocess
import tarfile
import tempfile
import zlib

ROOT=Path(__file__).resolve().parents[2]
BOARD = ROOT / "kernel/arch/aarch64/boards/surface-laptop-7"
SURFACE_BOARD_NAME = (
    "bus=pci,vendor=17cb,device=1107,subsystem-vendor=17cb,"
    "subsystem-device=1107,qmi-chip-id=2,qmi-board-id=255"
)

def sha(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source,"sha256").hexdigest()

def quote(value):
    text=str(value)
    if any(c in text for c in ('\n','\r','\0')):
        raise ValueError("invalid path")
    return '"'+text.replace('\\','\\\\').replace('"','\\"')+'"'

def board_entries(path):
    """Check the same exact calibration and regulatory records as the driver."""
    if path.stat().st_size > 8 * 1024 * 1024:
        raise ValueError(f"{path} exceeds the driver's board file size limit")
    image = path.read_bytes()
    with tempfile.TemporaryDirectory(prefix="a20-wcn-board-") as temporary:
        library = Path(temporary) / "board.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-DCONFIG_SURFACE_DRIVERS",
                        "-I" + str(ROOT / "kernel/include"), "-I" + str(BOARD),
                        str(BOARD / "drivers/surface_wcn_board.c"), "-o", str(library)], check=True)
        find = ctypes.CDLL(str(library)).surface_wcn_board_find
        find.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint, ctypes.c_char_p,
                         ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_size_t))
        find.restype = ctypes.c_int
        entries = {}
        for label, kind, name in (("calibration", 0, SURFACE_BOARD_NAME), ("regdb", 1, "bus=pci")):
            data, size = ctypes.c_void_p(), ctypes.c_size_t()
            rc = find(image, len(image), kind, name.encode("ascii"), ctypes.byref(data), ctypes.byref(size))
            if rc or not 0 < size.value <= 256 * 1024:
                raise ValueError(f"{path} lacks usable {label} data for {name} (parser result {rc})")
            payload = ctypes.string_at(data, size.value)
            entries[label] = {"name": name, "size": size.value, "sha256": hashlib.sha256(payload).hexdigest()}
        return entries

def main():
    parser=argparse.ArgumentParser(__doc__)
    destination=parser.add_mutually_exclusive_group(required=True)
    destination.add_argument("--world",type=Path)
    destination.add_argument("--bundle",type=Path,help="create an EFI + rootfs update bundle without a desktop disk")
    parser.add_argument("--firmware-root",type=Path,required=True)
    parser.add_argument("--board-data", type=Path, help="board-2.bin with the Surface Laptop 7 calibration entry")
    parser.add_argument("--efi",type=Path,required=True)
    parser.add_argument("--manifest",type=Path,required=True)
    parser.add_argument("--module", type=Path, action="append", required=True)
    parser.add_argument("--station", type=Path, required=True)
    parser.add_argument("--phy", type=Path, required=True)
    parser.add_argument("--station-notices", type=Path, required=True)
    args=parser.parse_args()
    world=args.world.resolve() if args.world else None
    if world and not stat.S_ISREG(world.stat().st_mode):parser.error("world must be a detached regular image file")
    prefix="ath12k/WCN7850/hw2.0"
    files=[(args.firmware_root/prefix/name,"/lib/firmware/"+prefix+"/"+name,0o100644)
           for name in ("amss.bin","m3.bin","Notice.txt")]
    board_data = args.board_data or args.firmware_root / prefix / "board-2.bin"
    files.append((board_data, "/lib/firmware/" + prefix + "/board-2.bin", 0o100644))
    files.extend(((args.firmware_root/"LICENSES/LICENSE.QualcommAtheros_ath10k",
                   "/lib/firmware/"+prefix+"/LICENSE.QualcommAtheros_ath10k",0o100644),
                  (ROOT/"packages/overlay/xfce/etc/init.d/a20-wifi","/etc/init.d/a20-wifi",0o100755)))
    modules = {module.name for module in args.module}
    if "surface-wcn7850.a20drv" not in modules or len(modules) != len(args.module):
        parser.error("include surface-wcn7850.a20drv and provide each kernel module once")
    files.extend((module, "/lib/drivers/" + module.name, 0o100644)
                 for module in args.module)
    files.extend((
        (args.station, "/lib/drivers/wcn7850-station.a20drv", 0o100755),
        (args.phy, "/lib/firmware/" + prefix + "/wcn7850-phy.bin", 0o100644),
        (args.station_notices, "/lib/firmware/" + prefix + "/wcn7850-station-notices", 0o100644),
    ))
    for source,dest,mode in files:
        if not source.is_file():parser.error("missing payload: "+str(source))
    try:
        entries = board_entries(board_data)
    except ValueError as error:
        parser.error(str(error))
    with (args.firmware_root / prefix / "amss.bin").open("rb") as image:
        first_stage = image.read(512 * 1024)
    if len(first_stage) != 512 * 1024 or not first_stage.startswith(b"\x7fELF"):
        parser.error("AMSS lacks a complete WCN7850 BHI first stage")
    manifest={"efi_sha256":sha(args.efi),"wifi":"WCN7850 station service",
              "bhi_first_stage_crc32":f"{zlib.crc32(first_stage):08x}",
              "firmware_git":subprocess.check_output(["git","-C",str(args.firmware_root),"rev-parse","HEAD"],text=True).strip(),
              "board_data":{"source":str(board_data.resolve()), **entries},
              "files":{dest:{"sha256":sha(source),"size":source.stat().st_size} for source,dest,mode in files},
              "hardware_internet_verified":False}
    args.manifest.parent.mkdir(parents=True,exist_ok=True)
    args.manifest.write_text(json.dumps(manifest,indent=2)+"\n")
    files.append((args.manifest.resolve(),"/etc/a20-wcn7850-build.json",0o100644))
    if args.bundle:
        payloads=[(args.efi.resolve(),"EFI/BOOT/BOOTAA64.EFI",0o644)]
        payloads.extend((source,"rootfs"+dest,mode&0o777) for source,dest,mode in files)
        args.bundle.parent.mkdir(parents=True,exist_ok=True)
        with tarfile.open(args.bundle,"w:gz") as archive:
            for source,dest,mode in payloads:
                info=tarfile.TarInfo(dest)
                info.size=source.stat().st_size
                info.mode=mode
                with source.open("rb") as content:archive.addfile(info,content)
        with tarfile.open(args.bundle,"r:gz") as archive:
            if archive.getnames()!=[dest for _,dest,_ in payloads]:raise RuntimeError("bundle member mismatch")
            for source,dest,mode in payloads:
                info=archive.getmember(dest)
                with archive.extractfile(info) as content:
                    if hashlib.file_digest(content,"sha256").hexdigest()!=sha(source):
                        raise RuntimeError("bundle readback failed: "+dest)
                if info.uid or info.gid or info.mode!=mode:raise RuntimeError("bundle ownership or mode mismatch")
        print("PASS: EFI, driver packages, firmware and desktop service bundle read back exactly")
        return
    def debug(command):
        return subprocess.run(["debugfs","-w","-R",command,str(world)],check=True,capture_output=True,text=True)
    required = {"/etc/a20-openrc": "regular", "/etc/runlevels/default/a20-wifi": "symlink"}
    for path, kind in required.items():
        result = debug("stat " + quote(path))
        if f"Type: {kind}" not in result.stdout:
            raise RuntimeError(f"desktop image lacks {path}")
    directories = sorted({directory for _, dest, _ in files
                          for directory in Path(dest).parents if directory != Path("/")})
    for directory in directories:
        result = debug("stat " + quote(directory))
        if "Type: directory" in result.stdout:
            continue
        if "File not found" not in result.stderr:
            raise RuntimeError(f"{directory} is not a directory")
        debug("mkdir " + quote(directory))
        if "Type: directory" not in debug("stat " + quote(directory)).stdout:
            raise RuntimeError(f"could not create {directory}")
    with tempfile.TemporaryDirectory(prefix="a20-wcn-readback-") as temporary:
        for index,(source,dest,mode) in enumerate(files):
            debug("rm "+quote(dest))
            result=debug("write "+quote(source)+" "+quote(dest))
            if "Allocated inode:" not in result.stdout:raise RuntimeError(result.stdout+result.stderr)
            debug("set_inode_field "+quote(dest)+" mode 0"+format(mode,"o"))
            debug("set_inode_field "+quote(dest)+" uid 0")
            debug("set_inode_field "+quote(dest)+" gid 0")
            dumped=Path(temporary)/str(index)
            debug("dump "+quote(dest)+" "+quote(dumped))
            if not dumped.is_file() or sha(dumped)!=sha(source):raise RuntimeError("readback failed: "+dest)
    subprocess.run(["e2fsck","-f","-n",str(world)],check=True)
    print("PASS: driver packages, WCN firmware, notices and desktop service read back exactly")

if __name__=="__main__":main()
