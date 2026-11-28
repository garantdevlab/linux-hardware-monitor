#!/usr/bin/env python3
"""Audit an extracted candidate against the explicit runtime payload policy."""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import subprocess
import tarfile
import tempfile


def forbidden_path(name):
    path = PurePosixPath(name)
    if path.is_absolute() or '..' in path.parts:
        return True
    if any(p.lower() in {'tests', 'fixtures', '__pycache__', '.publication', '.git', 'build'} for p in path.parts):
        return True
    base = path.name.lower()
    return bool(re.search(r'(^test[-_]|_tests?(\.|$)|[-_]run\.|expected.*\.json$|generate_.*(?:fixture|synthetic))', base)
                or base.endswith(('.pyc', '.8f0', '.bin')))


def sensitive_bytes(data):
    return bool(re.search(rb'/(?:home|root)/[^\s\x00"\']+', data)
                or re.search(rb'/tmp/[^\s\x00"\']*(?:CMakeFiles|private-build|lhm-pm-packaging)', data)
                or re.search(rb'-----BEGIN (?:[A-Z]+ )?PRIVATE KEY-----', data))


def audit_tree(root, policy):
    root = Path(root)
    errors = []
    files = {str(p.relative_to(root)) for p in root.rglob('*') if (p.is_file() or p.is_symlink()) and p.relative_to(root).parts[0] != 'DEBIAN'}
    expected = set(policy['files'])
    for name in sorted(files - expected):
        errors.append('unlisted file: ' + name)
    for name in sorted(expected - files):
        errors.append('missing file: ' + name)
    for name in sorted(files):
        path = root / name
        if path.is_symlink() or forbidden_path(name):
            errors.append('forbidden path/type: ' + name)
            continue
        data = path.read_bytes()
        if sensitive_bytes(data):
            errors.append('local path or private key: ' + name)
        if name.endswith('.tar.gz'):
            try:
                with tarfile.open(path, 'r:gz') as archive:
                    for member in archive:
                        if member.isdir():
                            continue
                        if not member.isfile() or forbidden_path(member.name):
                            errors.append('forbidden archive member: ' + name + ':' + member.name)
                        elif sensitive_bytes(archive.extractfile(member).read()):
                            errors.append('local path/private key in archive: ' + name + ':' + member.name)
            except (tarfile.TarError, OSError) as error:
                errors.append('unreadable archive: ' + name + ': ' + str(error))
    control = root / 'DEBIAN'
    expected_control = set(policy.get('control_files', []))
    actual_control = {str(p.relative_to(control)) for p in control.rglob('*') if p.is_file() or p.is_symlink()}
    for name in sorted(expected_control - actual_control):
        errors.append('missing control file: ' + name)
    for name in sorted(actual_control - expected_control):
        errors.append('unlisted control file: ' + name)
    for name in sorted(actual_control):
        path = control / name
        if path.is_symlink() or forbidden_path(name) or sensitive_bytes(path.read_bytes()):
            errors.append('forbidden control content/type: ' + name)
        elif name in {'postinst', 'prerm', 'postrm'}:
            result = subprocess.run(['sh', '-n', str(path)], capture_output=True, text=True)
            if result.returncode:
                errors.append('invalid control script: ' + name)
    return errors


def check_modules(root, policy):
    errors = []
    inventory = []
    for record in policy.get('modules', []):
        path = root / record['path']
        if not path.is_file():
            continue  # Missing paths are already reported by audit_tree.
        fields = {}
        for field in ('name', 'vermagic', 'srcversion', 'license', 'lhm_renoir_build'):
            fields[field] = subprocess.check_output(['modinfo', '-F', field, str(path)], text=True).strip()
        if fields['name'] != record['name'] or fields['vermagic'].split()[0] != record['kernel']:
            errors.append('wrong module identity: ' + record['path'])
        if 'build_identity' in record and fields['lhm_renoir_build'] != record['build_identity']:
            errors.append('wrong overlay build identity: ' + record['path'])
        inventory.append({**record, **fields, 'sha256': hashlib.sha256(path.read_bytes()).hexdigest()})
    return errors, inventory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--root', type=Path)
    source.add_argument('--deb', type=Path)
    parser.add_argument('--policy', type=Path, default=Path(__file__).with_name('payload-policy.json'))
    parser.add_argument('--report', type=Path, required=True)
    args = parser.parse_args()
    policy = json.loads(args.policy.read_text())
    with tempfile.TemporaryDirectory(prefix='lhm-payload-check.') as temporary:
        root = args.root
        if args.deb:
            root = Path(temporary)
            subprocess.run(['dpkg-deb', '-x', str(args.deb), str(root)], check=True)
            subprocess.run(['dpkg-deb', '-e', str(args.deb), str(root / 'DEBIAN')], check=True)
        errors = audit_tree(root, policy)
        module_errors, modules = check_modules(root, policy)
        errors += module_errors
        inventory = [{'path': str(p.relative_to(root)), 'bytes': p.stat().st_size,
                      'sha256': hashlib.sha256(p.read_bytes()).hexdigest()}
                     for p in sorted(root.rglob('*')) if p.is_file() and not p.is_symlink() and p.relative_to(root).parts[0] != 'DEBIAN']
        args.report.write_text(json.dumps({'errors': errors, 'files': inventory, 'modules': modules,
                                             'control_files': sorted(policy.get('control_files', []))}, indent=2) + '\n')
        if errors:
            raise SystemExit('\n'.join(errors))
        print(f'Payload verified: {len(inventory)} files, {len(modules)} modules')


if __name__ == '__main__':
    main()
