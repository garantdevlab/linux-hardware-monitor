#!/usr/bin/env python3
"""Validate the explicit public LHM source set; vendor source archives stay intact."""
import argparse
import json
from pathlib import Path,PurePosixPath
import re


def forbidden_lhm_path(name):
    p=PurePosixPath(name)
    if name=="packaging/universal/HARDWARE-ACCEPTANCE.md":
        return False
    if p.is_absolute() or '..' in p.parts:
        return True
    if any(x in {'.publication','.internal','tests','fixtures','__pycache__','.pytest_cache','build','Testing'} for x in p.parts):
        return True
    if name in {'src/app/UiTestData.cpp','src/app/UiTestData.h','src/tools/HeatMapPreview.cpp'}:
        return True
    base=p.name.lower()
    return bool(re.search(r'(^test[-_]|_tests?\.|[-_]run\.|generate_.*(?:fixture|synthetic)|(?:^|-)acceptance\.md$)',base)
                or base.endswith(('.pyc','.ko','.o','.so','.a','.deb','.8f0')))


def audit_tree(root,policy):
    root=Path(root)
    errors=[]; actual=set()
    for path in sorted(root.rglob('*')):
        name=str(path.relative_to(root))
        if '.git' in path.relative_to(root).parts:
            continue
        if path.is_symlink():
            errors.append('symlink: '+name);continue
        if forbidden_lhm_path(name):
            # The reusable hardware guide is a runtime document, not a run log.
            if name!='packaging/universal/HARDWARE-ACCEPTANCE.md':
                errors.append('internal/artifact path: '+name)
        if not path.is_file():continue
        actual.add(name)
        data=path.read_bytes()
        if data.startswith((b'\x7fELF',b'MZ')):
            errors.append('binary program in LHM source: '+name)
        if name.startswith('src/') and path.suffix in {'.cpp','.h'} and re.search(rb'\b(?:populateUiTestData|uiTestLoadSizes|setProfileCatalogFixture|certifiedProviderFixtures)\b|CatalogTrust::TestFixture|#include\s*[<"]QTest',data):
            errors.append('internal implementation in production source: '+name)
    expected=set(policy['files'])
    errors.extend('unlisted source file: '+n for n in sorted(actual-expected))
    errors.extend('missing source file: '+n for n in sorted(expected-actual))
    return errors


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--source',type=Path,required=True)
    ap.add_argument('--policy',type=Path)
    ap.add_argument('--report',type=Path)
    args=ap.parse_args()
    policy=args.policy or args.source/'packaging/universal/source-policy.json'
    errors=audit_tree(args.source,json.loads(policy.read_text()))
    if args.report:args.report.write_text(json.dumps({'source_file_count':len(json.loads(policy.read_text())['files']),'errors':errors},indent=2)+'\n')
    for error in errors:print(error)
    if errors:raise SystemExit(1)
    print('Public source verified: '+str(len(json.loads(policy.read_text())['files']))+' files')

if __name__=='__main__':main()
