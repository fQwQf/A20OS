"""Install and verify driver payloads in a detached ext4 staging image."""
import hashlib
from pathlib import Path
import subprocess
import tempfile


def sha(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def quote(value):
    text = str(value)
    if any(c in text for c in ('\n', '\r', '\0')):
        raise ValueError("invalid debugfs path")
    return '"' + text.replace('\\', '\\\\').replace('"', '\\"') + '"'


def install(world, files, required, *, replace_driver_store=False):
    if not world.is_file():
        raise ValueError(f"expected a detached regular image file: {world}")
    for source, _, _ in files:
        if not source.is_file():
            raise FileNotFoundError(source)

    def debug(command):
        return subprocess.run(["debugfs", "-w", "-R", command, str(world)],
                              check=True, capture_output=True, text=True)

    for path, kind in required.items():
        if f"Type: {kind}" not in debug("stat " + quote(path)).stdout:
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

    def packages():
        names = set()
        for row in debug("ls -p /lib/drivers").stdout.splitlines():
            fields = row.split("/")
            if len(fields) > 5 and fields[5].endswith(".a20drv"):
                names.add(fields[5])
        return names

    if replace_driver_store:
        selected = {Path(dest).name for _, dest, _ in files if dest.startswith("/lib/drivers/")}
        for name in packages() - selected:
            debug("rm " + quote("/lib/drivers/" + name))

    with tempfile.TemporaryDirectory(prefix="a20-driver-readback-") as temporary:
        for index, (source, dest, mode) in enumerate(files):
            debug("rm " + quote(dest))
            result = debug("write " + quote(source) + " " + quote(dest))
            if "Allocated inode:" not in result.stdout:
                raise RuntimeError(result.stdout + result.stderr)
            debug(f"set_inode_field {quote(dest)} mode 0{mode:o}")
            debug(f"set_inode_field {quote(dest)} uid 0")
            debug(f"set_inode_field {quote(dest)} gid 0")
            metadata = debug("stat " + quote(dest)).stdout.splitlines()[0].split()
            if int(metadata[metadata.index("Mode:") + 1], 8) != (mode & 0o7777):
                raise RuntimeError("mode readback failed: " + dest)
            dumped = Path(temporary) / str(index)
            debug("dump " + quote(dest) + " " + quote(dumped))
            if not dumped.is_file() or sha(dumped) != sha(source):
                raise RuntimeError("readback failed: " + dest)
    if replace_driver_store and packages() != selected:
        raise RuntimeError("runtime DriverStore differs from instance selection")
    subprocess.run(["e2fsck", "-f", "-n", str(world)], check=True)
