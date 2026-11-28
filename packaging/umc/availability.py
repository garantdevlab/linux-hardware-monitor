"""Root-owned Renoir UMC availability, separate from the timing snapshot."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import tempfile

REASONS = {"kernel_headers_missing", "dkms_build_failed", "dkms_build_skipped",
           "dkms_unavailable", "dkms_autoinstall_disabled", "dkms_module_missing",
           "hardware_not_applicable", "collector_failed", "module_ready", "ready"}
HEADERS = {"7.0.0-43-generic": "linux-headers-7.0.0-43-generic=7.0.0-43.43",
           "7.0.0-44-generic": "linux-headers-7.0.0-44-generic=7.0.0-44.44"}


def module_installed(release):
    try:
        return subprocess.run(["/usr/sbin/modinfo", "-k", release, "-n", "lhm_umc_renoir_probe"],
                              capture_output=True, check=False, timeout=5).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        return False


def classify(release, modules=Path("/lib/modules"), recorded=None, *, applicable=True):
    if not applicable:
        reason = "hardware_not_applicable"
    elif module_installed(release):
        reason = "module_ready"
    elif not (modules / release / "build/Makefile").is_file():
        reason = "kernel_headers_missing"
    elif recorded and recorded.get("reason") in {
            "dkms_build_failed", "dkms_build_skipped", "dkms_autoinstall_disabled"}:
        reason = recorded["reason"]
    elif not shutil.which("dkms"):
        reason = "dkms_unavailable"
    else:
        reason = "dkms_module_missing"
    return {"reason": reason, "headers_package": HEADERS.get(release, "")}


def read_record(directory, boot_id, release):
    try:
        fd = os.open(directory / "renoir-status-v1.json", os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as source:
            info = os.fstat(source.fileno())
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid()
                    or info.st_nlink != 1 or stat.S_IMODE(info.st_mode) != 0o644 or info.st_size > 512):
                return {}
            value = json.loads(source.read(513))
        if (isinstance(value, dict) and value.get("schema_version") == 1 and value.get("boot_id") == boot_id
                and value.get("kernel_release") == release and value.get("reason") in REASONS):
            return value
    except (OSError, ValueError, TypeError):
        pass
    return {}


def publish(directory, boot_id, release, reason):
    if reason not in REASONS or not re.fullmatch(r"[0-9][a-zA-Z0-9.+_-]*", release):
        raise ValueError("invalid UMC availability")
    value = {"schema_version": 1, "boot_id": boot_id, "kernel_release": release,
             "reason": reason, "headers_package": HEADERS.get(release, "")}
    with tempfile.NamedTemporaryFile(mode="w", encoding="ascii", dir=directory, delete=False) as target:
        temporary = Path(target.name)
        try:
            json.dump(value, target, separators=(",", ":"))
            target.flush()
            os.fchmod(target.fileno(), 0o644)
            os.replace(temporary, directory / "renoir-status-v1.json")
        finally:
            temporary.unlink(missing_ok=True)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--record", choices=sorted(REASONS), required=True)
    parser.add_argument("--kernel", required=True)
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("administrator privileges are required")
    if args.kernel != os.uname().release:
        return  # A different installed kernel must not overwrite this boot's status.
    os.umask(0o022)
    directory = Path("/run/lhm-umc")
    for path in (Path("/run"), directory):
        if path == directory:
            path.mkdir(mode=0o755, exist_ok=True)
        info = path.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != 0 or info.st_mode & 0o022:
            raise SystemExit("untrusted UMC status directory")
    print(json.dumps(publish(directory, Path("/proc/sys/kernel/random/boot_id").read_text().strip(),
                             args.kernel, args.record)))


if __name__ == "__main__":
    main()
