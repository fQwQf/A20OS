"""Bounded immutable raw bases for packaging and ephemeral runs (one store per checkout)."""
from contextlib import ExitStack
from dataclasses import dataclass
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import time

from mkrootfs import host_can_exec_arch, resolve_mkfs_ext4
from mka20pkg import load_recipe, recipe_placeholders, resolve_files

WINE_ONLY_TOOLS = frozenset({
    'build_wine.py',
    'build_mesa_venus.py',
    'fetch_dxvk.py',
    'fetch_fex.py',
})
WINE_ONLY_APK_PREFIXES = (
    'a20-wine-',
    'a20-mesa-venus-',
    'a20-dxvk-',
    'a20-fex-wine-',
)


@dataclass
class ImageInputs:
    local: str
    upstream: str
    payloads: dict[str, str]

    def key(self, installed):
        used = [(name, value) for name, value in sorted(self.payloads.items())
                if name in installed]
        return hashlib.sha256(json.dumps([self.upstream, used]).encode()).hexdigest()


def world_overlays(root, a):
    for path in (root/'packages/overlay'/a.world, root/'build'/f'overlay-{a.world}-{a.arch}'):
        if path.is_dir():
            yield path
    for path in a.extra_overlay.split():
        yield root/path


def image_key(root, a):
    digest = hashlib.sha256()

    def record(*fields):
        digest.update(json.dumps(fields, separators=(',', ':')).encode() + b'\n')

    def include(path, *, follow=False, target=digest):
        info = path.stat() if follow else path.lstat()
        target.update(json.dumps([str(path), info.st_mode, info.st_uid, info.st_gid]).encode())
        if stat.S_ISLNK(info.st_mode):
            target.update(json.dumps(os.readlink(path)).encode())
        elif stat.S_ISDIR(info.st_mode):
            for child in sorted(path.iterdir()):
                include(child, follow=follow, target=target)
        elif stat.S_ISREG(info.st_mode):
            with path.open('rb') as f:
                target.update(hashlib.file_digest(f, 'sha256').digest())
        else:
            raise ValueError(f'unsupported image input: {path}')

    record(a.arch, a.variant, a.world, a.size_mb, a.alpine, a.embedded_drivers,
           a.media_dir, a.key_name, bool(a.sign_key), os.geteuid(),
           os.getenv('SOURCE_DATE_EPOCH'), os.getenv('A20_XFSETTINGSD_IMAGE'),
           'native' if host_can_exec_arch(a.arch) else 'noscripts')
    include(root/'packages/world'/f'{a.world}.world')
    addons = getattr(a, 'world_addon', '').split()
    if addons:
        record('world-addons', addons)
        for addon in addons:
            include(root/addon)
    for overlay in world_overlays(root, a):
        include(overlay)
    recipe_names = a.recipes.split()
    has_wine = 'a20-wine' in recipe_names
    patches_root = root/'packages/patches'
    if patches_root.is_dir():
        for child in sorted(patches_root.iterdir()):
            if child.name == 'wine' and not has_wine:
                continue
            include(child)
    tools = root/'tools'
    for path in [tools/'pkg.py', tools/'img.py', *sorted((tools/'packaging').glob('*.py')),
                 *sorted((tools/'packaging').glob('*.sh'))]:
        if not has_wine and path.name in WINE_ONLY_TOOLS:
            continue
        include(path)
    if a.media:
        include(tools/'packaging/a20-fortify.c')
        include(tools/'packaging/a20-fortify.map')
    for path in (a.media.split() + a.drivers.split() + a.ssh_pubkey.split()):
        include(Path(path), follow=True)

    generated = set()
    payloads = {}
    for name in recipe_names:
        path = root/'packages/recipes'/f'{name}.toml'
        include(path)
        recipe = load_recipe(path)
        ph = recipe_placeholders(recipe, root, a.arch, a.variant, a.build_dir)
        payload = hashlib.sha256()
        for entry in resolve_files(recipe, ph):
            payload.update(
                json.dumps([entry.dest, entry.kind, entry.mode, entry.link_target],
                           separators=(',', ':')).encode() + b'\n'
            )
            if entry.kind == 'inline' and entry.content is not None:
                payload.update(hashlib.sha256(entry.content).digest())
            elif entry.src is not None:
                include(entry.src, follow=True, target=payload)
        pkg = recipe.package
        payloads[pkg['name']] = payload.hexdigest()
        generated.add(f"{pkg['name']}-{pkg['version']}-r{int(pkg.get('release', 0))}.apk")
    # pkg-repo adds pre-existing APKs alongside the ones built from recipes.
    # Ignore optional Wine addon APKs when Wine is disabled so off -> on -> off
    # builds keep identical default XFCE cache keys.
    extra = {}
    for directory in (Path(a.repo_dir)/a.arch, Path(a.out_dir)):
        for path in directory.glob('*.apk'):
            if not has_wine and path.name.startswith(WINE_ONLY_APK_PREFIXES):
                continue
            if path.name not in generated:
                extra[path.name] = path
    for name in sorted(extra):
        include(extra[name])
    for path in sorted(Path(a.keys_dir).glob('*.rsa.pub')):
        include(path, follow=True)
    if a.sign_key:
        include(Path(a.sign_key), follow=True)
    for name in (os.getenv('APK_STATIC'), shutil.which('fakeroot'), resolve_mkfs_ext4()):
        record(name)
        if name:
            include(Path(name).resolve())
    # Local inputs must stay unchanged throughout assembly. apk itself can
    # refresh repository indexes and install trust keys during that assembly.
    local = digest.hexdigest()
    if a.alpine != '0':
        # Give apk a normal opportunity to refresh upstream even on an idle tree.
        record(int(time.time() // 86400))
        for path in sorted((root/'build/cache/apk'/a.arch).glob('APKINDEX.*')):
            include(path)
        for path in sorted((root/'build/cache/alpine-keys').glob('*.rsa.pub')):
            include(path)
    return ImageInputs(local, digest.hexdigest(), payloads)


def make_room(entries, keep, new_size, max_bytes, max_images):
    # Charge the full logical raw size, including the incoming image, before
    # creating it. Sparse files cannot silently grow past the reservation.
    total = sum(p.stat().st_size for p in entries) + new_size
    count = len(entries) + int(new_size != 0)
    with ExitStack() as locks:
        victims = []
        # Prefer a requested hit, but a newly lowered quota can evict it too.
        for path in sorted(entries, key=lambda p: (p == keep, p.stat().st_mtime_ns, p.name)):
            if total <= max_bytes and count <= max_images:
                break
            f = locks.enter_context(path.open('rb'))
            try:
                fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                continue
            total -= os.fstat(f.fileno()).st_size
            count -= 1
            victims.append(path)
        fits = total <= max_bytes and count <= max_images
        if new_size and not fits:
            return False  # A private run needs none of the proposed evictions.
        for path in victims:
            print(f'[world-cache] evict {path.name}', flush=True)
            path.unlink()
            path.with_suffix('.json').unlink(missing_ok=True)
        return fits


def acquire_base(directory, key_fn, build, size, max_bytes, max_images, run_dir, prepare=None, *, retain_allowed=True):
    """Return a leased read-only base or an unlinked writable disk for one VM."""
    if size <= 0 or max_images < 1 or max_bytes <= 0:
        raise ValueError('image size and world cache limits must be positive')
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (directory/'store.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if prepare is not None:
            prepare()
        pending = directory/'pending.img'
        private = run_dir/'pending.img'
        for path in (pending, private):
            path.unlink(missing_ok=True)
            path.with_suffix('.img.tmp').unlink(missing_ok=True)
        entries = [p for p in directory.iterdir() if re.fullmatch(r'[0-9a-f]{64}\.img', p.name)]
        # Each sidecar lists the local packages actually selected by apk,
        # including transitive dependencies and virtual providers.
        for metadata in directory.glob('*.json'):
            if re.fullmatch(r'[0-9a-f]{64}', metadata.stem) and not metadata.with_suffix('.img').exists():
                metadata.unlink()
        dest = None
        if retain_allowed and size <= max_bytes:
            inputs = key_fn()
            for candidate in entries:
                if candidate.stat().st_size != size:
                    continue
                try:
                    installed = json.loads(candidate.with_suffix('.json').read_bytes())
                except (FileNotFoundError, ValueError):
                    continue
                if (isinstance(installed, list) and all(isinstance(n, str) for n in installed)
                        and inputs.key(installed) == candidate.stem):
                    dest = candidate
                    break
        # A reduced quota also applies when the next miss cannot be admitted.
        if retain_allowed:
            make_room(entries, dest, 0, max_bytes, max_images)
        if dest is None or not dest.exists():
            retain = retain_allowed and size <= max_bytes and make_room(
                [p for p in entries if p.exists()], None, size, max_bytes, max_images)
            if retain:
                print('[world-cache] miss', flush=True)
            else:
                reason = 'image exceeds byte limit' if size > max_bytes else 'cached bases in use'
                if not retain_allowed:
                    reason = 'cache disabled'
                print(f'[world-cache] private disk ({reason}); released after use', flush=True)
                run_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
                pending = private
            try:
                installed = build(pending, lock.fileno())
                if pending.stat().st_size != size:
                    raise ValueError('unexpected world image size')
                if not retain:
                    # The finally block unlinks the disk before handing it to QEMU.
                    return pending.open('r+b')
                current = key_fn()
                # Fall back to all recipe payloads if the installed DB is unavailable.
                installed = sorted(current.payloads if installed is None else
                                   set(installed).intersection(current.payloads))
                if (current.local != inputs.local or
                        any(current.payloads[n] != inputs.payloads[n] for n in installed)):
                    raise ValueError('world inputs changed during assembly; retry')
                dest = directory / (current.key(installed) + '.img')
                if dest.exists():
                    # An entry with missing/damaged metadata or an invalid length
                    # must be replaced, even if its filename matches the new key.
                    with dest.open('rb') as damaged:
                        fcntl.flock(damaged, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        dest.unlink()
                dest.with_suffix('.json').write_text(json.dumps(installed))
                pending.chmod(0o444)
                pending.replace(dest)
            finally:
                pending.unlink(missing_ok=True)
                pending.with_suffix('.img.tmp').unlink(missing_ok=True)
        else:
            print(f'[world-cache] hit {dest.stem[:12]}', flush=True)
        base = dest.open('rb')
        fcntl.flock(base, fcntl.LOCK_SH)
        os.utime(base.fileno())
        return base
