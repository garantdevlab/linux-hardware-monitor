#!/usr/bin/env python3
"""Prepare a local accompanying-source artifact; does not install or publish.

Call with the *final* source snapshot, matching binary/provenance, and verified
input cache. --check-only validates inputs without creating a source bundle.
"""
import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

QT_SHA = 'b3b3813bc9d76b545716dc8b6e659fa71b6e2bc14569e9fab6dab8b30650a644'
EXCLUDED = {'.git', '.publication', '__pycache__', '.pytest_cache', 'build'}

def sha(p):
    h = hashlib.sha256()
    with p.open('rb') as f:
        for block in iter(lambda: f.read(1024 * 1024), b''):
            h.update(block)
    return h.hexdigest()

def checked(p, expected):
    if not p.is_file() or sha(p) != expected:
        raise SystemExit('Missing or changed input: ' + str(p))

def copy(src, dst):
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst)
    dst.chmod(0o755 if src.stat().st_mode & 0o111 else 0o644)

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for arg in ('source', 'cache', 'qt-translations-source', 'provenance', 'binary', 'output'):
        ap.add_argument('--' + arg, type=Path, required=True)
    ap.add_argument('--check-only', action='store_true')
    ap.add_argument('--omit-duplicate-kernel-tar', action='store_true',
                    help='Keep full kernel tar inside the source .deb only, avoiding a duplicate copy')
    a = ap.parse_args()
    source, out = a.source.resolve(), a.output.resolve()
    subprocess.run(["python3", "-B", str(source / "packaging/universal/verify_source.py"), "--source", str(source)], check=True)
    if out.is_relative_to(source):
        raise SystemExit('Output must be outside source tree')
    lock = json.loads((source / 'packaging/universal/inputs.lock.json').read_text())
    provenance = json.loads(a.provenance.read_text())
    checked(a.binary, provenance['package_sha256'])
    for rel, expected in provenance['source_files'].items():
        p = Path(rel)
        if p.is_absolute() or '..' in p.parts:
            raise SystemExit('Unsafe provenance path')
        checked(source / p, expected)
    for entry in lock['inputs']:
        checked(a.cache / entry['file'], entry['sha256'])
    checked(a.qt_translations_source, QT_SHA)
    if out.exists():
        raise SystemExit('Refusing existing output: ' + str(out))
    print('Checked final source hashes, binary SHA, all 8 locked inputs and Qt translation source')
    if a.check_only:
        return
    out.mkdir(parents=True)
    # This staging directory is newly created and is deliberately retained for review.
    stage = out / 'accompanying-source'
    stage.mkdir()
    for src in sorted(source.rglob('*')):
        rel = src.relative_to(source)
        if any(part in EXCLUDED for part in rel.parts):
            continue
        if src.is_symlink():
            raise SystemExit('Source snapshot contains a symlink: ' + str(rel))
        if src.is_file():
            copy(src, stage / 'lhm' / rel)
    for entry in lock['inputs']:
        copy(a.cache / entry['file'], stage / 'inputs' / entry['file'])
    copy(a.qt_translations_source, stage / 'upstream' / 'qttranslations-everywhere-src-6.10.2.tar.xz')
    copy(a.provenance, stage / 'evidence' / 'build-provenance.json')
    (stage / 'evidence' / 'binary.json').write_text(json.dumps({
        'file': a.binary.name, 'sha256': sha(a.binary), 'version': provenance['version'],
        'notice': 'Binary is delivered separately; this source archive does not assert legal clearance.'
    }, indent=2) + '\n')
    by_id = {x['id']: x for x in lock['inputs']}
    # Extract only from hash-verified .debs into fresh temporary directories.
    with tempfile.TemporaryDirectory(prefix='lhm-source-release-') as temp:
        temp = Path(temp)
        subprocess.run(['dpkg-deb', '-x', str(a.cache / by_id['linux-source']['file']), str(temp / 'linux')], check=True)
        ktar = next((temp / 'linux/usr/src').glob('linux-source-*/linux-source-*.tar.bz2'))
        checked(ktar, lock['kernel_source_tar_sha256'])
        if not a.omit_duplicate_kernel_tar:
            copy(ktar, stage / 'upstream' / ktar.name)
        for number in ('43', '44'):
            dest = temp / ('headers-' + number)
            for kind in ('common', 'generic'):
                subprocess.run(['dpkg-deb', '-x', str(a.cache / by_id['headers-' + number + '-' + kind]['file']), str(dest)], check=True)
            base = dest / 'usr/src' / ('linux-headers-7.0.0-' + number + '-generic')
            for name in ('.config', 'Module.symvers', 'include/generated/utsrelease.h', 'include/generated/autoconf.h'):
                copy(base / name, stage / 'kernel-build-config' / ('7.0.0-' + number + '-generic') / name)
    instructions = '''This is a local accompanying-source preparation, not a published release.

Contents: final LHM preferred-form source and compilation/install scripts;
already-patched ryzen_smu sources and explanatory patch; both ordered AMDGPU
patches; complete pinned kernel source in inputs/linux-source*.deb (and an
explicit upstream/linux-source*.tar.bz2 unless duplicate omission was requested);
all four complete header packages with Kbuild/generated interfaces, exact
.config and Module.symvers copies; OpenSSL build inputs; stock Ubuntu modules
used only for identity metadata; exact Qt translation source; build provenance.
The full kernel tar preserves all per-file licenses/copyrights, not just an
AMDGPU file subset. Do not apply the ryzen_smu patch a second time.

To rebuild offline, provide the documented host build prerequisites and matching
Qt 6.10.2 host tools/libraries/translations and libsensors development files.
From this directory, use an empty work directory outside lhm/:
  python3 -B lhm/packaging/universal/build.py --work /tmp/lhm-rebuild --cache "$PWD/inputs" --jobs 8
No fetch phase is needed for the eight external inputs in this archive.
Qt and the ordinary compiler/OS runtime are host prerequisites, not all pinned
by this recipe. Qt translation original .ts files and exact license evidence
are retained under lhm/docs/legal/components/qttranslations/; recreate their
.qm files with the corresponding lrelease and compare recorded SHA-256.

Publish the final source archive with equivalent access alongside the exact
binary, retain its SHA-256 and per-file inventory, and resolve the legal review
items and retain the translation BSD3 attribution before claiming compliance.
This README is not a substitute for GPL/LGPL notices or a written source offer.
'''
    (stage / 'SOURCE-RELEASE-README.txt').write_text(instructions)
    files = [{'path': str(p.relative_to(stage)), 'bytes': p.stat().st_size, 'sha256': sha(p)}
             for p in sorted(stage.rglob('*')) if p.is_file()]
    (stage / 'SOURCE-MANIFEST.json').write_text(json.dumps({'schema_version': 1, 'files': files}, indent=2) + '\n')
    archive = out / ('garantdevlab-linux-hw-monitor-' + provenance['version'] + '-accompanying-source.tar.gz')
    # Stable member order, paths, uid/gid, mode, and gzip/tar timestamps.
    with archive.open('wb') as raw, gzip.GzipFile(fileobj=raw, mode='wb', filename='', mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode='w', format=tarfile.PAX_FORMAT) as tar:
            for p in sorted(stage.rglob('*')):
                if not p.is_file():
                    continue
                info = tar.gettarinfo(str(p), 'accompanying-source/' + str(p.relative_to(stage)))
                info.uid = info.gid = 0
                info.uname = info.gname = ''
                info.mtime = 0
                info.mode = 0o755 if p.stat().st_mode & 0o111 else 0o644
                info.pax_headers = {}
                with p.open('rb') as f:
                    tar.addfile(info, f)
    (out / (archive.name + '.sha256')).write_text(sha(archive) + '  ' + archive.name + '\n')
    print(str(archive))
    print('SHA-256: ' + sha(archive))

if __name__ == '__main__':
    main()
