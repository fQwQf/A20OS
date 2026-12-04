"""Build and compare a Linux fsync recovery fixture with a read-only snapshot."""
import hashlib
import json
import os
from pathlib import Path
import stat
import sys


def fsync(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def seed(root):
    live = root / "live"
    (live / "message").write_bytes(b"committed\n")
    (live / "blob").write_bytes(os.urandom(64 * 4096))
    os.setxattr(live / "blob", "user.before", b"before snapshot")
    os.link(live / "blob", live / "alias")
    names = live / "names"
    names.mkdir()
    for name in ("remove", "destination", "source"):
        (names / name).write_text(name)


def log(root):
    live = root / "live"
    names = live / "names"
    (names / "remove").unlink()
    (names / "source").replace(names / "destination")
    (names / "nested").mkdir()
    (names / "nested" / "child").write_bytes(b"child")
    fsync(names / "nested" / "child")
    fsync(names / "nested")
    fsync(names)
    blob = live / "blob"
    os.link(blob, live / "extra-link")
    os.removexattr(blob, "user.before")
    os.setxattr(blob, "user.after", b"replayed attribute")
    with blob.open("r+b") as f:
        f.truncate(48 * 4096 + 123)
        f.seek(7 * 4096)
        f.write(bytes(8 * 4096))
    fsync(blob)
    with (live / "sparse").open("wb") as f:
        f.seek(16 * 4096)
        f.write(os.urandom(3 * 4096))
    fsync(live / "sparse")
    (live / "message").write_bytes(b"logged\n")
    fsync(live / "message")
    (root / "marker").write_bytes(b"logged from top level\n")
    fsync(root / "marker")


def manifest(root):
    for p in sorted(root.rglob("*")):
        s = p.lstat()
        attributes = {k: os.getxattr(p, k, follow_symlinks=False).hex()
                      for k in sorted(os.listxattr(p, follow_symlinks=False))}
        content = hashlib.sha256(p.read_bytes()).hexdigest() if stat.S_ISREG(s.st_mode) else None
        print(json.dumps([str(p.relative_to(root)), s.st_ino, s.st_nlink, s.st_mode,
                          s.st_uid, s.st_gid, s.st_size, s.st_blocks, attributes, content]))


if __name__ == "__main__":
    {"seed": seed, "log": log, "manifest": manifest}[sys.argv[1]](Path(sys.argv[2]))
