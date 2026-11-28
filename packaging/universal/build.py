#!/usr/bin/env python3
"""Source-first universal amd64 candidate builder. Never installs anything."""
import argparse
import fcntl
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import urllib.request

HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent.parent
NAME = 'garantdevlab-linux-hw-monitor'
KERNELS = ('7.0.0-43-generic', '7.0.0-44-generic')
IDENTITY = 'ubuntu-7.0.0-43.43-amdgpu-renoir-stapm.1'
SMALL = {
    'it8665': ('packaging/it8665', ('Makefile', 'lhm_it8665_wmi.c'), 'lhm_it8665_wmi', []),
    'svi2': ('docs/diagnostics/pinnacle-ridge/svi2', ('Makefile', 'lhm_pinnacle_svi2_probe.c'), 'lhm_pinnacle_svi2_probe', []),
    'umc': ('packaging/umc', ('Makefile', 'lhm_umc_word_probe.c', 'snapshot.h'), 'lhm_umc_pinnacle_probe', ['LHM_UMC_PINNACLE_RESEARCH=1']),
    'ryzen_smu': ('third_party/ryzen_smu', ('Makefile', 'drv.c', 'smu.c', 'smu.h', 'COPYING.upstream'), 'ryzen_smu', []),
}
# Explicit additions to CMake's runtime install components. No test/replay data.
EXTRAS = {
    'packaging/it8665/lhm-b350f-hwmon': 'usr/libexec/linux-hw-monitor/lhm-b350f-hwmon',
    'packaging/vid/collect.py': 'usr/libexec/linux-hw-monitor/vid/collect.py',
    'packaging/umc/collect.py': 'usr/libexec/linux-hw-monitor/umc/collect.py',
    'packaging/umc/availability.py': 'usr/libexec/linux-hw-monitor/umc/availability.py',
    'packaging/umc/lhm-renoir-umc-snapshot': 'usr/sbin/lhm-renoir-umc-snapshot',
    'packaging/renoir-amdgpu/lhm-renoir-amdgpu-overlay': 'usr/sbin/lhm-renoir-amdgpu-overlay',
}
UNITS = ('lhm-b350f-hwmon.service', 'lhm-pinnacle-power.service', 'lhm-pinnacle-umc-snapshot.service',
         'lhm-renoir-bclk.service', 'lhm-renoir-bclk.timer', 'lhm-renoir-cpu-vid.service', 'lhm-renoir-umc-snapshot.service')


def runtime_notices():
    manifest = json.loads((SOURCE / 'docs/legal/runtime-notices.json').read_text())
    base = 'usr/share/doc/' + NAME
    if manifest.get('schema_version') != 1 or manifest.get('destination_base') != base:
        raise RuntimeError('invalid runtime notice manifest')
    mappings = []
    for entry in manifest['files']:
        src, dest = entry['source'], entry['destination']
        for name in (src, dest):
            path = Path(name)
            if path.is_absolute() or '..' in path.parts:
                raise RuntimeError('unsafe runtime notice path: ' + name)
        if not (SOURCE / src).is_file() or (SOURCE / src).is_symlink():
            raise RuntimeError('missing runtime notice: ' + src)
        mappings.append((src, base + '/' + dest))
    if len({dst for _, dst in mappings}) != len(mappings):
        raise RuntimeError('duplicate runtime notice destination')
    return mappings


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open('rb') as source:
        for block in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def checked_input(cache, entry, fetch=False):
    path = cache / entry['file']
    if not path.is_file():
        if not fetch:
            raise RuntimeError('missing pinned input: ' + entry['file'])
        temporary = path.with_suffix(path.suffix + '.partial')
        print('Fetching ' + entry['url'], flush=True)
        with urllib.request.urlopen(entry['url'], timeout=120) as source, temporary.open('wb') as target:
            shutil.copyfileobj(source, target, 1024 * 1024)
        if sha256(temporary) != entry['sha256']:
            raise RuntimeError('SHA-256 mismatch: ' + entry['file'])
        temporary.replace(path)
    if sha256(path) != entry['sha256']:
        raise RuntimeError('SHA-256 mismatch: ' + entry['file'])
    return path


class Builder:
    def __init__(self, args):
        self.work = args.work.resolve()
        if self.work.is_relative_to(SOURCE):
            raise RuntimeError('work directory must be outside the source tree')
        self.work.mkdir(parents=True, exist_ok=True)
        self.lock_file = (self.work / '.lhm-build.lock').open('a')
        fcntl.flock(self.lock_file, fcntl.LOCK_EX)
        marker = self.work / '.lhm-builder'
        if (self.work / 'package').exists() and not marker.is_file():
            raise RuntimeError('refusing to replace an unowned package staging directory')
        marker.write_text('Linux Hardware Monitor universal builder\n')
        self.cache = args.cache.resolve()
        if self.cache.is_relative_to(SOURCE):
            raise RuntimeError('input cache must be outside the source tree')
        self.cache.mkdir(parents=True, exist_ok=True)
        if subprocess.check_output(['dpkg', '--print-architecture'], text=True).strip() != 'amd64':
            raise RuntimeError('this build recipe requires an amd64 host')
        self.jobs = args.jobs
        self.lock = json.loads((HERE / 'inputs.lock.json').read_text())
        self.inputs = {e['id']: e for e in self.lock['inputs']}
        self.logs = self.work / 'logs'
        self.logs.mkdir(exist_ok=True)
        self.env = {**os.environ, 'LC_ALL': 'C.UTF-8', 'TZ': 'UTC', 'PYTHONDONTWRITEBYTECODE': '1',
                    'SOURCE_DATE_EPOCH': '0', 'KBUILD_BUILD_USER': 'builder', 'KBUILD_BUILD_HOST': 'lhm'}
        self.version = re.search(r'set\(lhm_release_version "([^"]+)"\)', (SOURCE / 'CMakeLists.txt').read_text())[1]
        self.app = self.work / 'release'
        self.inputs_root = self.work / 'external'
        self.inputs_root.mkdir(exist_ok=True)
        self.kernel_source = self.work / 'kernel-source/linux-source-7.0.0'

    def close(self):
        self.lock_file.close()

    def run(self, args, label, env=None, cwd=None):
        with (self.logs / (label + '.log')).open('a') as log:
            log.write('\n$ ' + ' '.join(map(str, args)) + '\n'); log.flush()
            result = subprocess.run(list(map(str, args)), cwd=cwd, env=env or self.env,
                                    stdout=log, stderr=subprocess.STDOUT)
        if result.returncode:
            raise RuntimeError(f'{label}: command exit {result.returncode}; see {self.logs / (label + ".log")}')

    def input(self, key):
        return checked_input(self.cache, self.inputs[key])

    def extract_deb(self, key):
        archive = self.input(key)
        target = self.inputs_root / key
        if target.exists():
            shutil.rmtree(target)
        self.run(['dpkg-deb', '-x', archive, target], 'extract-' + key)
        return target

    def headers(self, kernel):
        number = kernel.split('-')[1]
        archives = [self.input('headers-' + number + '-' + kind) for kind in ('common', 'generic')]
        root = self.inputs_root / ('headers-' + number)
        # Always extract verified bytes afresh, rather than trusting mutable markers.
        if root.exists():
            shutil.rmtree(root)
        for kind, archive in zip(('common', 'generic'), archives):
            self.run(['dpkg-deb', '-x', archive, root], 'extract-headers-' + number + '-' + kind)
        return root / 'usr/src' / ('linux-headers-' + kernel)

    def prepare_source(self):
        if self.kernel_source.exists():
            shutil.rmtree(self.kernel_source)
        root = self.extract_deb('linux-source')
        archive = next((root / 'usr/src').glob('linux-source-*.tar.bz2'))
        if sha256(archive) != self.lock['kernel_source_tar_sha256']:
            raise RuntimeError('kernel source tar SHA-256 mismatch')
        parent = self.kernel_source.parent
        parent.mkdir(exist_ok=True)
        with tarfile.open(archive, 'r:bz2') as source:
            selected = [m for m in source.getmembers() if m.name.startswith('linux-source-7.0.0/drivers/gpu/drm/amd/')
                        or m.name in ('linux-source-7.0.0/scripts/sign-file.c', 'linux-source-7.0.0/scripts/ssl-common.h',
                                      'linux-source-7.0.0/COPYING') or m.name.startswith('linux-source-7.0.0/LICENSES/')]
            # Official, hash-checked archive; still enforce safe paths and link targets.
            source.extractall(parent, members=selected, filter='data')
        for name in ('ubuntu-7.0.0-43.43-renoir-amdgpu-stock.patch', 'ubuntu-7.0.0-43.43-renoir-stapm.patch'):
            self.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', SOURCE / 'docs/diagnostics/renoir-q0' / name],
                     'patch-' + name, cwd=self.kernel_source)
        (self.kernel_source / 'include/trace').mkdir(parents=True, exist_ok=True)
        return self.kernel_source

    def record_tools(self):
        for tool in ('python3', 'cmake', 'ninja', 'gcc-15', 'g++-15', 'make', 'ld', 'strip', 'dpkg-deb', 'zstd'):
            self.run([tool, '--version'], 'host-tools')

    def app_build(self):
        self.run(["python3", "-B", HERE / "verify_source.py", "--source", SOURCE,
                  "--report", self.work / "public-source-check.json"], "verify-public-source")
        if self.app.exists():
            shutil.rmtree(self.app)
        self.run(['cmake', '-S', SOURCE, '-B', self.app, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
                  '-DCMAKE_INSTALL_PREFIX=/usr', '-DBUILD_TESTING=OFF', '-DCMAKE_DISABLE_FIND_PACKAGE_Qt6Test=TRUE',
                  '-DLHM_REDACT_SOURCE_PATHS=ON', '-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG'], 'configure')
        self.run(['cmake', '--build', self.app, '-j' + str(self.jobs)], 'release-build')

    def small_modules(self):
        flags = f'-ffile-prefix-map={self.work}=. -fmacro-prefix-map={self.work}=.'
        for kernel in KERNELS:
            headers = self.headers(kernel)
            for component, (directory, files, name, options) in SMALL.items():
                print('Building ' + kernel + ' ' + name, flush=True)
                target = self.work / 'modules' / kernel / component
                if target.exists():
                    shutil.rmtree(target)
                target.mkdir(parents=True, exist_ok=True)
                for file in files:
                    shutil.copy2(SOURCE / directory / file, target / file)
                relative = os.path.relpath(headers, target)
                self.run(['make', '-f', relative + '/Makefile', 'M=' + str(target), 'srctree=' + relative,
                          'CC=gcc-15', 'KCFLAGS=' + flags, *options, '-j' + str(self.jobs), 'modules'],
                         'module-' + kernel + '-' + name, cwd=target)
                self.run(['strip', '--strip-debug', target / (name + '.ko')], 'strip-' + kernel + '-' + name)

    def amdgpu(self):
        source = self.prepare_source()
        headers = self.headers(KERNELS[0])
        target = source / 'drivers/gpu/drm/amd/amdgpu'
        relative = os.path.relpath(headers, target)
        trace = os.path.relpath(source / 'include/trace', target)
        flags = f'-I{trace} -ffile-prefix-map={self.work}=. -fmacro-prefix-map={self.work}=.'
        print('Building AMDGPU/STAPM for qualified kernel ' + KERNELS[0], flush=True)
        self.run(['make', '-f', relative + '/Makefile', 'M=' + str(target), 'srctree=' + relative,
                  'CC=gcc-15', 'KCFLAGS=' + flags, '-j' + str(self.jobs), 'modules'], 'amdgpu-stapm', cwd=target)
        output = self.work / 'overlay'
        output.mkdir(exist_ok=True)
        shutil.copy2(target / 'amdgpu.ko', output / 'amdgpu.ko')
        self.run(['strip', '--strip-debug', output / 'amdgpu.ko'], 'amdgpu-strip')
        self.run(['objcopy', '--dump-section', '.note.gnu.build-id=' + str(output / 'amdgpu.build-id.note'),
                  output / 'amdgpu.ko'], 'amdgpu-note')
        stock_root = self.extract_deb('stock-modules-43')
        stock_name = 'lib/modules/7.0.0-43-generic/kernel/drivers/gpu/drm/amd/amdgpu/amdgpu.ko.zst'
        stock = stock_root / 'usr' / stock_name
        if not stock.exists():
            stock = stock_root / stock_name
        if not stock.is_file():
            raise RuntimeError('pinned Ubuntu modules package has no stock ' + stock_name)
        (output / 'stock-amdgpu.sha256').write_text(sha256(stock) + '  /' + stock_name + '\n')
        with (output / 'stock-amdgpu.ko').open('wb') as target_file:
            subprocess.run(['zstd', '-d', '-c', str(stock)], stdout=target_file, check=True)
        self.run(['objcopy', '--dump-section', '.note.gnu.build-id=' + str(output / 'amdgpu-stock.build-id.note'),
                  output / 'stock-amdgpu.ko'], 'stock-amdgpu-note')
        (output / 'stock-amdgpu.ko').unlink()  # Vendor binary is an identity input, not payload.

    def sign_file(self):
        source = self.prepare_source()
        headers = self.extract_deb('openssl-dev')
        runtime = self.extract_deb('openssl-runtime')
        output = self.work / 'overlay'
        output.mkdir(exist_ok=True)
        # Link through the pinned runtime's SONAME; no unversioned host linker symlink needed.
        self.run(['gcc-15', '-O2', '-Wno-deprecated-declarations', '-ffile-prefix-map=' + str(self.work) + '=.',
                  '-I' + str(headers / 'usr/include'), '-I' + str(headers / 'usr/include/x86_64-linux-gnu'),
                  source / 'scripts/sign-file.c', '-o', output / 'sign-file',
                  '-L' + str(runtime / 'usr/lib/x86_64-linux-gnu'), '-Wl,-l:libcrypto.so.3'], 'sign-file')
        self.run(['strip', '--strip-debug', output / 'sign-file'], 'sign-file-strip')

    def install(self, source, stage, destination, executable=False):
        target = stage / destination
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        target.chmod(0o755 if executable else 0o644)

    def assemble(self):
        stage = self.work / 'package'
        if stage.exists():
            shutil.rmtree(stage)  # Only a dedicated output owned by this builder.
        stage.mkdir()
        for component in ('gui', 'rapl-helper', 'rapl-setup', 'ata-smart-helper'):
            self.run(['cmake', '--install', self.app, '--prefix', '/usr', '--config', 'Release', '--component', component],
                     'stage-app', env={**self.env, 'DESTDIR': str(stage)})
        for src, dest in EXTRAS.items():
            self.install(SOURCE / src, stage, dest, executable=not dest.endswith('.py'))
        overlay_script = stage / EXTRAS['packaging/renoir-amdgpu/lhm-renoir-amdgpu-overlay']
        overlay_script.write_text(re.sub(r'^build=.*$', 'build=' + IDENTITY, overlay_script.read_text(), flags=re.M))
        for unit in UNITS:
            self.install(SOURCE / 'packaging/systemd' / unit, stage, 'usr/lib/systemd/system/' + unit)
        for file in ('dkms.conf', 'Makefile', 'lhm_umc_word_probe.c', 'snapshot.h'):
            self.install(SOURCE / 'packaging/umc' / file, stage, 'usr/src/lhm-renoir-umc-1/' + file)
        for kernel in KERNELS:
            for component, (_, _, name, _) in SMALL.items():
                base = 'b350f-hwmon' if component == 'it8665' else 'pinnacle-diagnostics/modules'
                self.install(self.work / 'modules' / kernel / component / (name + '.ko'), stage,
                             f'usr/libexec/linux-hw-monitor/{base}/{kernel}/{name}.ko')
        for name in ('amdgpu.ko', 'amdgpu.build-id.note', 'amdgpu-stock.build-id.note', 'stock-amdgpu.sha256', 'sign-file'):
            self.install(self.work / 'overlay' / name, stage, 'usr/lib/lhm/amdgpu-renoir-stock/' + name, name == 'sign-file')
        self.install(self.app / 'lhm-fch-read', stage, 'usr/libexec/linux-hw-monitor/renoir/lhm-fch-read', True)
        doc = 'usr/share/doc/' + NAME
        for file in ('RUNTIME.md', 'HARDWARE-ACCEPTANCE.md', 'REPLAY.md', 'EXTERNAL-INPUTS.md'):
            self.install(HERE / file, stage, doc + '/' + file)
        self.install(HERE / 'inputs.lock.json', stage, doc + '/external-inputs.json')
        for source, destination in runtime_notices():
            self.install(SOURCE / source, stage, destination)
        for file in ('Makefile', 'lhm_it8665_wmi.c'):
            self.install(SOURCE / 'packaging/it8665' / file, stage, doc + '/it8665/' + file)
        sources = {str(SOURCE / 'third_party/ryzen_smu' / file): 'ryzen_smu/' + file for file in SMALL['ryzen_smu'][1]}
        sources.update({str(self.kernel_source / 'scripts' / file): 'sign-file/' + file for file in ('sign-file.c', 'ssl-common.h')})
        with tarfile.open(stage / doc / 'module-sources.tar.gz', 'w:gz') as archive:
            for src, dst in sources.items():
                info = archive.gettarinfo(src, dst); info.uid = info.gid = 0; info.uname = info.gname = ''; info.mtime = 0
                with open(src, 'rb') as file:
                    archive.addfile(info, file)
        for source, name in [('preferred/GPL-2.0', 'COPYING.GPL-2.0'), ('preferred/LGPL-2.1', 'COPYING.LGPL-2.1')]:
            self.install(self.kernel_source / 'LICENSES' / source, stage, doc + '/' + name)
        self.control(stage)
        self.run(['python3', '-B', HERE / 'verify_package.py', '--root', stage, '--report', self.work / 'payload-check.json'], 'verify-payload')
        out = self.work / 'output'
        out.mkdir(exist_ok=True)
        package = out / f'{NAME}-universal_{self.version}_amd64.deb'
        self.run(['dpkg-deb', '--root-owner-group', '--build', stage, package], 'deb-build')
        self.run(['python3', '-B', HERE / 'verify_package.py', '--deb', package, '--report', out / 'payload-check.json'], 'verify-deb')
        (out / (package.name + '.sha256')).write_text(sha256(package) + '  ' + package.name + '\n')
        source_files = {str(p.relative_to(SOURCE)): sha256(p) for p in sorted(SOURCE.rglob('*'))
                        if p.is_file() and not any(part in {'.git', '.publication', '__pycache__'}
                                                  for part in p.relative_to(SOURCE).parts)}
        provenance = {'version': self.version, 'package_sha256': sha256(package),
                      'elf_sha256': sha256(stage / 'usr/bin/linux-hw-monitor'),
                      'source_files': source_files, 'external_inputs': self.lock['inputs'],
                      'kernel_policy': self.lock['kernel_policy'], 'runtime_path_redaction': True}
        (out / 'build-provenance.json').write_text(json.dumps(provenance, indent=2) + '\n')
        print('Candidate: ' + str(package) + '\nSHA-256: ' + sha256(package), flush=True)

    def control(self, stage):
        debian = stage / 'DEBIAN'
        debian.mkdir()
        # shlibdeps requires a source control stanza and inspects every shipped userspace ELF.
        src_control = self.work / 'debian/control'
        src_control.parent.mkdir(exist_ok=True)
        src_control.write_text('Source: ' + NAME + '\nSection: utils\nPriority: optional\nMaintainer: Garant DevLab\n\nPackage: ' + NAME + '\nArchitecture: any\nDescription: Linux Hardware Monitor\n')
        elf = [p for p in stage.rglob('*') if p.is_file() and p.suffix != '.ko' and p.read_bytes()[:4] == b'\x7fELF']
        deps = subprocess.check_output(['dpkg-shlibdeps', '-O', *sum((['-e', str(p)] for p in elf), [])],
                                       cwd=self.work, env=self.env, text=True).strip().removeprefix('shlibs:Depends=')
        extras = ['libqt6waylandclient6', 'pkexec', 'polkitd', 'systemd', 'init-system-helpers', 'python3']
        (debian / 'control').write_text(f'Package: {NAME}\nVersion: {self.version}\nArchitecture: amd64\nSection: utils\nPriority: optional\nMaintainer: Garant DevLab\nDepends: {deps}, ' + ', '.join(extras) + '\nRecommends: libgles2, dkms, linux-headers-generic\nSuggests: stress-ng, shim-signed, kmod, initramfs-tools-core, mokutil, openssl\nConflicts: lhm-renoir-amdgpu-stock\nDescription: Garant DevLab Linux Hardware Monitor\n Hardware monitor with optional board-specific telemetry components.\n The Renoir AMDGPU overlay requires the exact qualified Ubuntu kernel 7.0.0-43.43.\n')
        sums = '\n'.join(sha256(p) + '  ' + str(p.relative_to(stage)) for p in sorted((stage / 'usr/lib/lhm/amdgpu-renoir-stock').iterdir()))
        for phase in ('postinst', 'prerm', 'postrm'):
            text = (SOURCE / 'packaging/renoir-amdgpu' / phase).read_text().replace('@MODULE_CHECKSUMS@', sums)
            hooks = (SOURCE / 'packaging/debian/ata-socket-hooks.sh').read_text() + '\n' + (SOURCE / 'packaging/debian/pinnacle-service-hooks.sh').read_text()
            text = text.replace('set -eu\n', 'set -eu\n' + hooks + '\n', 1)
            p = debian / phase; p.write_text(text); p.chmod(0o755)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--cache', type=Path, required=True)
    parser.add_argument('--jobs', type=int, default=8)
    parser.add_argument('--phase', choices=('fetch', 'app', 'modules', 'small-modules', 'amdgpu', 'sign-file', 'all'), default='all')
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    with closing(Builder(args)) as builder:
        if args.phase != 'fetch':
            builder.record_tools()
        if args.phase == 'fetch':
            with ThreadPoolExecutor(max_workers=3) as pool:
                list(pool.map(lambda entry: checked_input(builder.cache, entry, fetch=True), builder.inputs.values()))
            return
        if args.phase in ('all', 'app'):
            builder.app_build()
        failures = []
        if args.phase in ('all', 'modules', 'small-modules', 'amdgpu', 'sign-file'):
            for name, operation in [('small-modules', builder.small_modules), ('amdgpu', builder.amdgpu), ('sign-file', builder.sign_file)]:
                if args.phase not in ('all', 'modules', name):
                    continue
                try:
                    operation()
                except (RuntimeError, subprocess.SubprocessError, OSError) as error:
                    failures.append({'component': name, 'error': str(error)})
                    print(name + ': ' + str(error), flush=True)
            (builder.work / 'component-results.json').write_text(json.dumps({'phase': args.phase, 'failures': failures}, indent=2) + '\n')
        if failures:
            raise SystemExit('Independent build failures recorded; no package assembled.')
        if args.phase == 'all':
            builder.assemble()



if __name__ == '__main__':
    main()
