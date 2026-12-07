"""Build desktop backports against the target Alpine userland."""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import urllib.request

from xfsettingsd_fix import MACHINES, PLATFORMS, ROOT, digest

IMAGE = 'alpine:3.23@sha256:85fe1e81d6758c208f3e1eed4338a1997e19d4be002d4dd32d3100c9a8c010a0'


def source_archive(name, url, sha512):
    path = ROOT / 'build/downloads' / name
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        with tempfile.NamedTemporaryFile(dir=path.parent) as tmp:
            with urllib.request.urlopen(url, timeout=90) as response:
                shutil.copyfileobj(response, tmp)
            tmp.flush()
            if hashlib.sha512(Path(tmp.name).read_bytes()).hexdigest() != sha512:
                raise RuntimeError(f'Source checksum mismatch for {name}')
            try:
                os.link(tmp.name, path)
            except FileExistsError:
                pass
    if hashlib.sha512(path.read_bytes()).hexdigest() != sha512:
        raise RuntimeError(f'Source checksum mismatch in {path}')
    return path


def compile_in_alpine(arch, work, inputs, products, deps, recipe, log):
    native = os.uname().machine == arch and shutil.which('bwrap')
    if native:
        from mkrootfs import ensure_alpine_keys
        mirror = 'https://dl-cdn.alpinelinux.org/alpine'
        keys = ROOT / 'build/cache/alpine-keys'
        ensure_alpine_keys(mirror, keys)
        apk = subprocess.check_output([Path(__file__).with_name('ensure-apk-static.sh')],
                                      text=True).strip().splitlines()[-1]
        sdk = work / 'sdk'
        (sdk / 'build').mkdir(parents=True)
        cache = ROOT / 'build/cache/apk' / arch
        cache.mkdir(parents=True, exist_ok=True)
        subprocess.run([apk, '--arch', arch, '--root', sdk, '--initdb', '--usermode',
                        '--no-scripts', '--keys-dir', keys, '--cache-dir', cache, '--cache-packages',
                        '-X', mirror + '/v3.23/main', '-X', mirror + '/v3.23/community',
                        'add', 'alpine-base', *deps], stdout=log, stderr=subprocess.STDOUT, check=True)
        command = ['bwrap', '--unshare-all', '--die-with-parent', '--uid', '0', '--gid', '0',
                   '--bind', sdk, '/', '--ro-bind', inputs, '/input', '--bind', products, '/out',
                   '--dev', '/dev', '--proc', '/proc', '--tmpfs', '/tmp', '--clearenv',
                   '--setenv', 'PATH', '/usr/bin:/bin:/usr/sbin:/sbin', '--setenv', 'HOME', '/root',
                   '/bin/sh', '-ec', f'/bin/busybox --install -s; exec sh /input/{recipe}']
    else:
        command = ['docker', 'run', '--rm', '--platform', PLATFORMS[arch],
                   '-v', f'{inputs}:/input:ro', '-v', f'{products}:/out', IMAGE, 'sh', '-ec',
                   'apk add --no-cache ' + shlex.join(deps) +
                   f'; mkdir /build; sh /input/{recipe}; chown {os.getuid()}:{os.getgid()} /out/*']
    subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=True)


def build(arch, archive, *, component, filename, deps, patch, recipe):
    output = ROOT / 'build/upstream' / component / arch
    output.mkdir(parents=True, exist_ok=True)
    binary = output / filename
    manifest = output / 'manifest.json'
    key = {'arch': arch, 'source_sha512': hashlib.sha512(archive.read_bytes()).hexdigest(), 'patch': digest(patch),
           'recipe': digest(recipe), 'deps': list(deps), 'builder': digest(Path(__file__))}
    with (output / 'build.lock').open('w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if binary.exists() and manifest.exists():
            previous = json.loads(manifest.read_text())
            if previous == {'inputs': key, 'elf_sha256': digest(binary)}:
                return binary
        print(f'Building {component} for {arch}', flush=True)
        with tempfile.TemporaryDirectory(dir=output) as temp:
            work = Path(temp)
            inputs, products = work / 'input', work / 'out'
            inputs.mkdir()
            products.mkdir()
            for path in (patch, recipe, archive):
                shutil.copy2(path, inputs)
            with (output / 'build.log').open('w') as log:
                try:
                    compile_in_alpine(arch, work, inputs, products, deps, recipe.name, log)
                except subprocess.CalledProcessError as error:
                    raise RuntimeError(f'{component} build failed, see {log.name}') from error
            elf = (products / binary.name).read_bytes()
            if elf[:6] != b'\x7fELF\x02\x01' or int.from_bytes(elf[18:20], 'little') != MACHINES[arch]:
                raise RuntimeError(f'{component} ELF architecture mismatch')
            for path in products.iterdir():
                path.replace(output / path.name)
            new_manifest = work / manifest.name
            new_manifest.write_text(json.dumps({'inputs': key, 'elf_sha256': digest(binary)}, indent=2) + '\n')
            new_manifest.replace(manifest)
    return binary
