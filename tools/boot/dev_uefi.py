"""Build reusable UEFI development media and refresh an explicitly selected ESP."""
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PACKER = ROOT/'tools/boot/mk_uefi_fat_image.sh'
ESP_OFFSET = 1 << 20  # media created by PACKER
LOADERS = {'x86_64': ('BOOTX64.EFI', 'bootx64_sha256'),
           'aarch64': ('BOOTAA64.EFI', 'bootaa64_sha256')}


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def identity(path):
    st = path.stat()
    return [st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns]


@contextmanager
def locked(directory):
    fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        os.close(fd)


@contextmanager
def staging(directory):
    # Called under the build lock. A killed packager may leave a large world
    # in its temporary directory, so reclaim that staging space on retry.
    for abandoned in directory.glob('.a20-assemble-*'):
        if abandoned.is_dir() and not abandoned.is_symlink():
            shutil.rmtree(abandoned)
    with tempfile.TemporaryDirectory(prefix='.a20-assemble-', dir=directory) as path:
        yield Path(path)


def read_manifest(data):
    fields = {}
    for line in data.decode().splitlines():
        k, sep, value = line.partition('=')
        if not sep or k in fields:
            raise ValueError('invalid A20OS.MANIFEST')
        fields[k] = value
    return fields


def write_manifest(fields):
    return ''.join(f'{k}={v}\n' for k, v in fields.items()).encode()


def fat_file(image, name):
    return subprocess.check_output(['mtype', '-i', f'{image}@@{ESP_OFFSET}', '::/'+name])


def put(image, source, name):
    subprocess.run(['mcopy', '-o', '-i', f'{image}@@{ESP_OFFSET}', source, '::/'+name], check=True)
    if hashlib.sha256(fat_file(image, name)).hexdigest() != sha(source):
        raise ValueError(f'ESP readback failed for {name}')


def copy_image(source, dest, pass_fds=()):
    subprocess.run(['cp', '--reflink=auto', '--sparse=always', source, dest],
                   pass_fds=pass_fds, check=True)
    dest.chmod(0o644)


def make_disk(loader, output, fat, world, log_mb, session, layout="boot"):
    subprocess.run([PACKER, loader, output, fat or '-', loader.name, world or '',
                    str(log_mb), str(session), layout], check=True,
                   env={**os.environ, 'A20_STAGING_IMAGE': '1',
                        'PATH': os.environ['PATH']+':/usr/sbin:/sbin'})


def data_inputs(a, finish, fingerprints):
    # Retain the resolver's actual dependencies, including virtual providers.
    # Board installers also consume payloads outside the APK world.
    def fingerprint(path):
        stamp = identity(path)
        key = str(path.resolve())
        previous = fingerprints.get(key)
        if previous and previous[0] == stamp:
            return previous[1]
        value = sha(path)
        if stamp != identity(path):
            raise ValueError(f'input changed while reading {path}')
        fingerprints[key] = [stamp, value]
        return value

    parts = [a.dev_dir.name, a.arch, a.with_world, a.split, a.log_mb, a.log_session, sha(PACKER),
             sha(Path(__file__))]
    for path in [a.prebuilt, a.fat_root, *a.data_input]:
        if path is not None:
            parts.append((path.name, fingerprint(path)))
    for arg in finish:
        path = Path(arg)
        parts.append((path.name, fingerprint(path)) if path.is_file() else arg)
    if finish:
        parts.append(sha(ROOT/'tools/drivers/ext4_payload.py'))
        if '--station' in finish:
            parts.append(fingerprint(ROOT/'packages/overlay/xfce/etc/init.d/a20-wifi'))
    if '--firmware-root' in finish:
        firmware = finish[finish.index('--firmware-root')+1]
        parts.append(subprocess.check_output(['git', '-C', firmware, 'rev-parse', 'HEAD'], text=True).strip())
    return hashlib.sha256(json.dumps(parts).encode()).hexdigest()


def data_key(board, inputs, selected):
    if inputs is None:
        return board
    packages = inputs.payloads if selected is None else selected
    return hashlib.sha256((board + inputs.key(packages)).encode()).hexdigest()


def world_inputs(a, image_key):
    if not a.with_world or a.prebuilt:
        return None
    from pkg import cmd_pkg_key
    # apk repository preparation and first-time key generation use
    # this same lock in cached_base. Read a consistent input set.
    cache = ROOT/'build/cache/world-images'
    cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    with (cache/'store.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if a.sign_key:
            cmd_pkg_key(a)
        return image_key(ROOT, a)


def prepare_world(a, work, finish, cached_base, image_key, inputs, board):
    selected = None
    world = work/'world.img'
    if a.prebuilt:
        copy_image(a.prebuilt, world)
    else:
        # An empty installed set is a valid result, also on a private,
        # over-quota disk. Only a missing package database means "all".
        def record_selection(installed):
            nonlocal selected
            selected = installed

        with cached_base(a, record_selection) as base:
            fd = base.fileno()
            copy_image(f'/proc/self/fd/{fd}', world, (fd,))
            if not base.writable():
                selected = json.loads(Path(base.name).with_suffix('.json').read_bytes())
    if finish:
        paths = {'@WORLD_IMAGE@': str(world), '@WORLD_MANIFEST@': str(work/'board.json')}
        subprocess.run([paths.get(v, v) for v in finish], check=True,
                       env={**os.environ, 'PATH': os.environ['PATH']+':/usr/sbin:/sbin'})
    current = world_inputs(a, image_key)
    if inputs and current.local != inputs.local:
        raise ValueError('world inputs changed during assembly')
    if inputs and current.payloads != inputs.payloads:
        raise ValueError('local packages changed during assembly')
    return world, selected, data_key(board, current, selected)


def stamp_esp(image, loader, field, instance, data, work):
    if fat_file(image, f'EFI/BOOT/{loader.name}') != loader.read_bytes():
        raise ValueError(f'EFI readback failed for {image}')
    manifest = work/'A20OS.MANIFEST'
    fields = read_manifest(fat_file(image, manifest.name))
    fields.update({field: sha(loader), 'dev_instance': instance, 'dev_data': data})
    manifest.write_bytes(write_manifest(fields))
    put(image, manifest, manifest.name)


def publish_bytes(path, content):
    if path.is_file() and path.read_bytes() == content:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
        staged = Path(f.name)
        try:
            f.write(content)
            f.flush()
            staged.chmod(0o644)
            staged.replace(path)
        finally:
            staged.unlink(missing_ok=True)


def checksum_line(output, digest):
    # Keep GNU sha256sum -c compatible filenames, including escaped newlines.
    name = str(output)
    escaped = name.replace('\\', '\\\\').replace('\n', '\\n').replace('\r', '\\r')
    prefix = '\\' if escaped != name else ''
    return f'{prefix}{digest}  {escaped}\n'.encode()


def build_release(a, work, state, state_path, loader, loader_sha, field,
                  finish, cached_base, image_key, inputs, board, fingerprints):
    output = a.output
    checksum = Path(str(output) + '.sha256')
    if output.is_symlink() or (output.exists() and not output.is_file()):
        raise ValueError(f'expected a regular image output: {output}')
    selected = state.get('packages')
    data = data_key(board, inputs, selected)
    reuse = (data == state.get('data')
             and output.is_file() and identity(output) == state.get('image'))
    board_manifest = state.get('board_manifest')
    manifest_output = getattr(a, 'board_manifest_output', None)
    if manifest_output and board_manifest is None:
        reuse = False
    if reuse and state.get('loader') == loader_sha and state.get('sha256'):
        if manifest_output:
            publish_bytes(manifest_output, board_manifest.encode())
        publish_bytes(checksum, checksum_line(output, state['sha256']))
        print(f'[package] up to date: {output}')
        return 0

    staged = work/'release.img'
    if reuse:
        # Preserve the published image for readers until the new ESP and
        # checksum have been verified. cp falls back on non-reflink filesystems.
        copy_image(output, staged)
        put(staged, loader, f'EFI/BOOT/{loader.name}')
    else:
        world = None
        if a.with_world:
            world, selected, data = prepare_world(a, work, finish, cached_base,
                                                  image_key, inputs, board)
        make_disk(loader, staged, a.fat_root, world, a.log_mb, a.log_session)
        if world:
            world.unlink()
    stamp_esp(staged, loader, field, a.dev_dir.name, data, work)
    digest = sha(staged)
    if board != data_inputs(a, finish, fingerprints):
        raise ValueError('board or filesystem inputs changed during assembly')
    if reuse and identity(output) != state['image']:
        raise ValueError('published image changed during assembly; retry')
    if manifest_output and not reuse:
        board_manifest = (work/'board.json').read_text()
    staged_sum = work/'release.sha256'
    staged_sum.write_bytes(checksum_line(output, digest))
    # A failure or kill between renames can leave a missing sidecar, never
    # the old digest beside the new disk. A retry repairs a missing sidecar.
    checksum.unlink(missing_ok=True)
    staged.replace(output)
    staged_sum.replace(checksum)
    if manifest_output:
        publish_bytes(manifest_output, board_manifest.encode())
    state = dict(data=data, packages=selected, loader=loader_sha, sha256=digest,
                 image=identity(output), fingerprints=fingerprints, board_manifest=board_manifest)
    stamp = work/'state.json'
    stamp.write_text(json.dumps(state)+'\n')
    stamp.replace(state_path)
    print(f'[package] {"updated EFI in" if reuse else "assembled"} complete image: {output}')
    return 0


def build_media(a, finish, cached_base, image_key):
    output = getattr(a, 'output', None)
    if output and a.split:
        raise ValueError('a complete release image requires a single disk')
    directory = (output.parent / ('.' + output.name + '.a20') if output else a.dev_dir).resolve()
    directory.mkdir(parents=True, exist_ok=True)
    loader_name, loader_field = LOADERS[a.arch]
    if a.efi.name != loader_name:
        raise ValueError(f'expected {loader_name} for {a.arch}')
    with locked(directory), staging(directory) as work:
        state_path = directory/'state.json'
        try:
            state = json.loads(state_path.read_text())
        except (FileNotFoundError, ValueError):
            state = {}
        provision = directory/('data.img' if a.split else 'provision.img')
        boot = directory/'boot.img'
        fingerprints = state.get('fingerprints', {})
        selected = state.get('packages')
        inputs = world_inputs(a, image_key)
        before = data_inputs(a, finish, fingerprints)
        loader = work/loader_name
        shutil.copyfile(a.efi, loader)
        loader_sha = sha(loader)
        if output:
            return build_release(a, work, state, state_path, loader, loader_sha, loader_field,
                                 finish, cached_base, image_key, inputs, before, fingerprints)
        data = data_key(before, inputs, selected)
        if (a.with_world and provision.exists() and state.get('provision')
                and identity(provision) != state['provision']
                and identity(provision)[:4] != state.get('publishing')):
            raise ValueError(f'{provision} was modified outside the packager; '
                             'move it to your VM storage before rebuilding')
        reuse = data == state.get('data') and (not a.with_world or
                (provision.is_file() and identity(provision) == state.get('provision')))
        boot_ok = reuse and boot.is_file() and identity(boot) == state.get('boot')
        published = directory/loader_name
        if (boot_ok and loader_sha == state.get('loader') and published.is_file()
                and sha(published) == loader_sha):
            print(f'[dev-media] up to date: {directory}')
            return 0
        if a.with_world and not reuse:
            world, selected, data = prepare_world(a, work, finish, cached_base,
                                                  image_key, inputs, before)
            make_disk(loader, work/provision.name, None, world, a.log_mb, a.log_session,
                      "data" if a.split else "boot")
            world.unlink()
        staged_boot = work/boot.name
        if boot_ok:
            copy_image(boot, staged_boot)
            put(staged_boot, loader, f'EFI/BOOT/{loader_name}')
        else:
            make_disk(loader, staged_boot, a.fat_root, None, 0 if a.with_world else a.log_mb, a.log_session)
        images = [staged_boot]
        if (work/provision.name).exists() and not a.split:
            images.append(work/provision.name)
        for image in images:
            stamp_esp(image, loader, loader_field, directory.name, data, work)
        if before != data_inputs(a, finish, fingerprints):
            raise ValueError('board or filesystem inputs changed during assembly')
        if a.split and (work/provision.name).exists():
            images.append(work/provision.name)
        stamp = work/'state.json'
        if (work/provision.name).exists() and state.get('provision'):
            # rename changes ctime. Journal the other four identity fields so
            # the next build can distinguish an interrupted publish from a VM write.
            stamp.write_text(json.dumps({**state, 'publishing': identity(work/provision.name)[:4]}))
            stamp.replace(state_path)
        for image in reversed(images):
            image.replace(directory/image.name)
        loader.replace(directory/loader_name)
        state = dict(arch=a.arch, data=data, loader=loader_sha, packages=selected,
                     fingerprints=fingerprints, boot=identity(boot),
                     provision=identity(provision) if a.with_world else None)
        stamp.write_text(json.dumps(state)+'\n')
        stamp.replace(state_path)
        if a.with_world:
            print(f'[dev-media] {"reused" if reuse else "created"} provisioning/data disk {provision}')
        print(f'[dev-media] boot disk {boot}\n[dev-media] EFI {directory/loader_name}')
    return 0


def install_esp(directory, esp):
    # Only files in a matching, operator-selected ESP are replaced. The raw
    # disk, GPT, live distro and persistent logs are never opened for writing.
    if directory == esp:
        raise ValueError("select the ESP root, not the build directory")
    with locked(directory), locked(esp):
        state = json.loads((directory/'state.json').read_bytes())
        name, field = LOADERS[state['arch']]
        loader = directory/name
        target = esp/'EFI/BOOT'/name
        manifest = esp/'A20OS.MANIFEST'
        for path in (manifest, target):
            if path.resolve() != path or not path.is_file():
                raise ValueError(f'expected regular ESP file {path}')
        fields = read_manifest(manifest.read_bytes())
        if (fields.get('dev_instance') != directory.name or fields.get('dev_data') != state['data']
                or fields.get('format') != f'a20os-vbox-{state["arch"]}-gpt-v1' or field not in fields):
            raise ValueError('ESP belongs to a different build or its system data changed; provision the matching media first')
        if sha(loader) != state['loader']:
            raise ValueError('development EFI changed after packaging')
        if sha(target) not in (fields[field], state['loader']):
            raise ValueError('installed loader does not match the ESP manifest')
        fields[field] = state['loader']
        for path, content in [(target, loader.read_bytes()), (manifest, write_manifest(fields))]:
            if path.read_bytes() == content:
                continue
            with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
                staged = Path(f.name)
                try:
                    f.write(content)
                    f.flush()
                    os.fsync(f.fileno())
                    if staged.read_bytes() != content:
                        raise ValueError(f'failed to verify {staged}')
                    staged.replace(path)
                    parent = os.open(path.parent, os.O_DIRECTORY)
                    try:
                        os.fsync(parent)
                    finally:
                        os.close(parent)
                finally:
                    staged.unlink(missing_ok=True)
        print(f'[dev-media] verified {target}')


if __name__ == '__main__':
    try:
        install_esp(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
    except (OSError, ValueError, KeyError) as exc:
        sys.exit(f'[dev-media] {exc}')
