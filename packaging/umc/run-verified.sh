#!/bin/bash
set -euo pipefail

if [[ $# != 4 && ( $# != 5 || ${5:-} != --renoir ) ]]; then
    printf 'Usage: %s MODULE MODULE_SHA256 COLLECTOR COLLECTOR_SHA256 [--renoir]\n' "$0" >&2
    exit 2
fi

# The privileged interpreter verifies and executes the same in-memory bytes.
exec /usr/bin/pkexec /usr/bin/python3 -IB -c '
import hashlib
import os
import stat
import sys

module, module_sha, collector, collector_sha, *options = sys.argv[1:]
limit = 65536
flags = os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK
with os.fdopen(os.open(collector, flags), "rb") as source:
    info = os.fstat(source.fileno())
    if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= limit:
        raise SystemExit("expected a regular collector file up to 64 KiB")
    payload = source.read(limit + 1)
if not 0 < len(payload) <= limit or hashlib.sha256(payload).hexdigest() != collector_sha:
    raise SystemExit("collector SHA-256 mismatch")
print("verified collector sha256=" + collector_sha, flush=True)
sys.argv = [collector, module, module_sha, *options]
exec(compile(payload, collector, "exec"), {"__name__": "__main__", "__file__": collector})
' "$@"
