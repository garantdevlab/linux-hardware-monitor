#!/usr/bin/python3
"""Collect one DDR4 UMC snapshot from the selected hardware profile."""

import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import stat
import subprocess
import tempfile
import time
import uuid
import importlib.util

def installed_availability():
    # run-verified.sh authenticates this standalone collector only. Never import
    # an adjacent file from its caller-controlled directory. The installed DKMS
    # route alone uses a fixed, root-owned, non-writable dependency.
    path = Path("/usr/libexec/linux-hw-monitor/umc/availability.py")
    for entry in (path, *path.parents):
        info = entry.lstat()
        if entry.is_symlink() or info.st_uid != 0 or info.st_mode & 0o022:
            raise ValueError("untrusted installed UMC availability helper")
    spec = importlib.util.spec_from_file_location("lhm_umc_availability", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


PROFILE = "vermeer-5950x-f19m21s0-b550-aorus-pro-v2-f18-ddr4-3600-ubuntu-7.0.0-43.43"
MODULE = "lhm_umc_word_probe"
MODULE_PATH = Path("/sys/module") / MODULE
RENOIR_MODULE = "lhm_umc_renoir_probe"
RENOIR_DKMS_VERSION = "1"
RENOIR_DKMS_PROFILE = "renoir-4800h-g713ic-329-ddr4-3200"
RENOIR_PROFILE = "renoir-4800h-g713ic-329-ddr4-3200-ubuntu-7.0.0-43.43"
RENOIR_KERNELS = {
    "7.0.0-43-generic": ("Ubuntu 7.0.0-43.43-generic 7.0.14", RENOIR_PROFILE),
    "7.0.0-44-generic": ("Ubuntu 7.0.0-44.44-generic 7.0.14", "renoir-4800h-g713ic-329-ddr4-3200-ubuntu-7.0.0-44.44"),
}
RUN = Path("/run")
DIRECTORY = RUN / "lhm-umc"
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
TAINT = Path("/proc/sys/kernel/tainted")


def command(*args, timeout=5):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True, timeout=timeout).stdout


def preflight(renoir=False, dkms=False):
    kernel = os.uname()
    supported = RENOIR_KERNELS if renoir else {"7.0.0-43-generic": RENOIR_KERNELS["7.0.0-43-generic"]}
    if kernel.machine != "x86_64" or (not dkms and kernel.release not in supported):
        raise ValueError(f"unsupported kernel or architecture: {kernel.release} {kernel.machine}")
    expected = {
        "/sys/class/dmi/id/board_vendor": "Gigabyte Technology Co., Ltd.",
        "/sys/class/dmi/id/board_name": "B550 AORUS PRO V2",
        "/sys/class/dmi/id/bios_version": "F18",
        "/proc/sys/kernel/modules_disabled": "0",
        "/sys/module/module/parameters/sig_enforce": "N",
        "/sys/kernel/security/lockdown": "[none] integrity confidentiality",
    }
    if not dkms:
        expected["/proc/version_signature"] = supported[kernel.release][0]
    if renoir:
        expected.update({
            "/sys/class/dmi/id/board_vendor": "ASUSTeK COMPUTER INC.",
            "/sys/class/dmi/id/board_name": "G713IC",
            "/sys/class/dmi/id/bios_version": "G713IC.329",
        })
    for path, value in expected.items():
        observed = Path(path).read_text().strip()
        if observed != value:
            raise ValueError(f"{path}: expected {value!r}, read {observed!r}")
    first = Path("/proc/cpuinfo").read_text().split("\n\n", 1)[0]
    cpu = dict(tuple(part.strip() for part in line.split(":", 1)) for line in first.splitlines())
    expected_cpu = ("AuthenticAMD", "23", "96", "AMD Ryzen 7 4800H with Radeon Graphics") if renoir else (
        "AuthenticAMD", "25", "33", "AMD Ryzen 9 5950X 16-Core Processor")
    if (tuple(cpu.get(key) for key in ("vendor_id", "cpu family", "model", "model name")) != expected_cpu
            or (not renoir and cpu.get("stepping") != "0")):
        raise ValueError("unexpected CPU")
    if "flags" not in cpu or "hypervisor" in cpu["flags"].split():
        raise ValueError("bare-metal CPU required")
    memory = set(command("/usr/bin/udevadm", "info", "--query=property",
                         "--path=/sys/devices/virtual/dmi/id").splitlines())
    required = {"MEMORY_DEVICE_0_PRESENT=0", "MEMORY_DEVICE_2_PRESENT=0"}
    for slot, channel in ((1, "A"), (3, "B")):
        required.update(f"MEMORY_DEVICE_{slot}_{entry}" for entry in (
            f"BANK_LOCATOR=P0 CHANNEL {channel}", "TYPE=DDR4",
            "SIZE=34359738368", "CONFIGURED_SPEED_MTS=3600"))
    if renoir:
        # udev sets PRESENT=0 for empty slots. A populated slot can have only SIZE.
        slots = {match[1] for item in memory
                 if (match := re.fullmatch(r"MEMORY_DEVICE_(\d+)_(?:SIZE=[1-9][0-9]*|PRESENT=1)", item))}
        required = {f"MEMORY_DEVICE_{slot}_{field}" for slot in slots
                    for field in ("TYPE=DDR4", "SIZE=8589934592", "CONFIGURED_SPEED_MTS=3200")}
        if len(slots) != 2 or any(f"MEMORY_DEVICE_{slot}_PRESENT=0" in memory for slot in slots):
            raise ValueError("expected two configured DDR4 DIMMs in SMBIOS")
    module_path = MODULE_PATH.with_name(RENOIR_MODULE) if renoir else MODULE_PATH
    if not required <= memory or module_path.exists():
        raise ValueError("unexpected DIMM profile or probe already loaded")
    boot_id = BOOT_ID.read_text().strip()
    if str(uuid.UUID(boot_id)) != boot_id or not uuid.UUID(boot_id).int:
        raise ValueError("invalid boot ID")
    return boot_id


def read_words(messages, renoir=False):
    if (len(messages) != 5 or messages[0] != "begin node=0 profile_match=1"
        or messages[3:] != ["end rc=0 failure_address=0x000000", "unloaded"]):
        raise ValueError("expected exactly one completed snapshot and unload in the kernel journal")
    words = []
    for index in range(2):
        result = re.fullmatch(rf"umc={index} words=(0x[0-9a-f]{{8}}(?: 0x[0-9a-f]{{8}}){{9}})",
                              messages[index + 1])
        if result is None:
            raise ValueError(f"invalid UMC{index} journal record")
        registers = [int(value, 16) for value in result[1].split()]
        word = registers[0]
        fields = (word & 63, (word >> 8) & 127, (word >> 16) & 63, (word >> 24) & 63)
        if 0xffffffff in registers or (not renoir and (word & ~0x3f3f7f3f or not all(fields))):
            raise ValueError(f"invalid UMC{index} timing word")
        words.append(result[1])
    return tuple(words)


def journal(*args):
    output = command("/usr/bin/journalctl", "-k", "-b", "--no-pager", "-o", "json", *args)
    return [json.loads(line) for line in output.splitlines()]


def dkms_probe(release, modules=Path("/lib/modules")):
    if not re.fullmatch(r"[0-9][a-zA-Z0-9.+_-]*", release):
        raise ValueError("invalid running kernel release")
    try:
        selected = Path(command("/usr/sbin/modinfo", "-k", release, "-n", RENOIR_MODULE).strip())
    except subprocess.CalledProcessError as error:
        raise ValueError(f"no DKMS Renoir UMC module for {release}; check dkms status and the matching kernel headers") from error
    base = modules.resolve(strict=True)
    path = selected.resolve(strict=True)
    if (path.parent != base / release / "updates/dkms" or selected.is_symlink()
            or not re.fullmatch(RENOIR_MODULE + r"\.ko(?:\.(?:xz|zst|gz))?", path.name)):
        raise ValueError("selected Renoir UMC module is outside its DKMS installation directory")
    for parent in (base, base / release, path.parent.parent, path.parent):
        info = parent.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != 0 or info.st_mode & 0o022:
            raise ValueError(f"untrusted DKMS directory {parent}")
    return path


def capture(directory, boot_id, module, expected_sha, module_name=MODULE):
    module_path = MODULE_PATH if module_name == MODULE else MODULE_PATH.with_name(module_name)
    entries = journal("-n", "1")
    kernel_boot = boot_id.replace("-", "")
    if len(entries) != 1 or entries[0].get("_BOOT_ID") != kernel_boot:
        raise RuntimeError("kernel journal unavailable for this boot")
    cursor = entries[0]["__CURSOR"]
    prefix = module_name + ": "

    def records():
        return [item["MESSAGE"][len(prefix):] for item in journal("--after-cursor", cursor)
                if item.get("_BOOT_ID") == kernel_boot and isinstance(item.get("MESSAGE"), str)
                and item["MESSAGE"].startswith(prefix)
                and item["MESSAGE"][len(prefix):].startswith(("begin ", "umc=", "end ", "unloaded"))]

    with tempfile.TemporaryDirectory(prefix=".probe-", dir=directory) as temp:
        dkms = expected_sha is None
        staged = Path(temp) / (module.name if dkms else module_name + ".ko")
        with os.fdopen(os.open(module, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), "rb") as source:
            info = os.fstat(source.fileno())
            if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= 4 * 1024 * 1024:
                raise ValueError("expected a regular probe file up to 4 MiB")
            if dkms and (info.st_uid != 0 or info.st_mode & 0o022 or info.st_nlink != 1):
                raise ValueError("untrusted DKMS module file")
            image = source.read(info.st_size + 1)
            if len(image) != info.st_size:
                raise ValueError("probe file size changed during staging")
            with staged.open("xb") as dest:
                dest.write(image)
        if not dkms:
            if hashlib.sha256(image).hexdigest() != expected_sha:
                raise ValueError("staged module SHA-256 mismatch")
        if command("/usr/sbin/modinfo", "-F", "name", staged).strip() != module_name or module_path.exists():
            raise ValueError("unexpected or already loaded module")
        if module_name == RENOIR_MODULE:
            vermagic = command("/usr/sbin/modinfo", "-F", "vermagic", staged).split()
            if not vermagic or vermagic[0] != os.uname().release:
                raise ValueError("Renoir UMC module vermagic does not match the running kernel")
            if dkms and command("/usr/sbin/modinfo", "-F", "version", staged).strip() != RENOIR_DKMS_VERSION:
                raise ValueError("incompatible Renoir UMC DKMS probe version")

        # Defer terminal signals until the loader has returned and rollback has run.
        previous = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM})
        try:
            try:
                print(f"taint.before={TAINT.read_text().strip()}", flush=True)
                command("/usr/sbin/insmod", staged, timeout=None)
                if not module_path.is_dir():
                    raise RuntimeError("module absent after successful insmod")
            finally:
                if module_path.exists():
                    command("/usr/sbin/rmmod", module_name, timeout=None)
        except (OSError, RuntimeError, subprocess.SubprocessError):
            if module_name == RENOIR_MODULE:
                time.sleep(1)
                print("\n".join(records()), flush=True)
            raise
        finally:
            signal.pthread_sigmask(signal.SIG_SETMASK, previous)
            print(f"taint.after={TAINT.read_text().strip()}", flush=True)
        if module_path.exists():
            raise RuntimeError("temporary module still present")

    time.sleep(1)  # Allow the journal to receive the unload record.
    return records()


def publish_snapshot(directory, boot_id, words, profile=PROFILE):
    first, second = words
    path = directory / ("timings-v3" if profile == PROFILE else "renoir-timings-v3")
    data = (f"LHM-UMC-SNAPSHOT 3\nboot-id {boot_id}\nprofile {profile}\n"
            f"umc0 {first}\numc1 {second}\n")
    with tempfile.NamedTemporaryFile(mode="w", encoding="ascii", dir=directory, delete=False) as tmp:
        staged = Path(tmp.name)
        try:
            tmp.write(data)
            tmp.flush()
            os.fchmod(tmp.fileno(), 0o644)
            os.replace(staged, path)
        finally:
            staged.unlink(missing_ok=True)
    return data


def collect(directory, boot_id, module, expected_sha):
    print(publish_snapshot(directory, boot_id, read_words(capture(directory, boot_id, module, expected_sha))), end="")


def decode_renoir(raw):
    primary, second, config, refresh, rfc0, rfc1, timing2, timing3, timing4, refi = (
        int(word, 16) for word in raw.split())
    banks = [word & 0x7ff for word in (rfc0, rfc1)]
    fgr = (refresh >> 16) & 7
    cmd2t = (config >> 9) & 3
    timings = {
        "tCAS": primary & 63, "tRCDRD": (primary >> 16) & 63, "tRCDWR": (primary >> 24) & 63,
        "tRP": (second >> 16) & 63, "tRAS": (primary >> 8) & 127, "tRC": second & 255,
        "tRFC": banks[0] if refresh and fgr == 0 and banks[0] == banks[1] else None,
        "Command Rate": {0: 1, 2: 2}.get(cmd2t) if config & 127 else None,
        "tRRDS": timing2 & 31, "tRRDL": (timing2 >> 8) & 31, "tFAW": timing3 & 127,
        "tWTRS": (timing4 >> 8) & 31, "tWTRL": (timing4 >> 16) & 127,
        "tCWL": timing4 & 63, "tREFI": refi & 0xffff,
    }
    return {
        "raw_words": raw.split(),
        "primary_unknown_bits": f"0x{primary & ~0x3f3f7f3f:08x}",
        "refresh_mode_raw": fgr,
        "tRFC1_bank_candidates": banks,
        "cmd2t_raw": cmd2t,
        "gear_down": bool(config & (1 << 11)),
        "timings_t": {field: value or None for field, value in timings.items()},
    }


def report_renoir(messages, boot_id, checksum, profile=RENOIR_PROFILE):
    first, second = (decode_renoir(raw) for raw in read_words(messages, renoir=True))
    reference = {"tCAS": 22, "tRP": 22, "tRAS": 52, "tRC": 74, "tRFC": 880, "Command Rate": 1}
    comparison = {}
    for name, first_value in first["timings_t"].items():
        second_value = second["timings_t"][name]
        expected = reference.get(name)
        comparison[name] = {
            "umc0": first_value, "umc1": second_value,
            "channels_agree": None if None in (first_value, second_value) else first_value == second_value,
            "hwinfo_archive": expected,
            "matches_archive": [None if None in (value, expected) else value == expected
                                for value in (first_value, second_value)],
        }
    return {
        "profile": profile, "boot_id": boot_id, "module_sha256": checksum,
        "status": "diagnostic_candidates", "units": "memory_clock_cycles",
        "channels": {"umc0": first, "umc1": second}, "comparison": comparison,
        "archive_tRCD_unsplit": 22, "kernel_records": messages,
    }


def collect_renoir(directory, boot_id, module, expected_sha, profile=RENOIR_PROFILE):
    messages = capture(directory, boot_id, module, expected_sha, RENOIR_MODULE)
    try:
        report = report_renoir(messages, boot_id, expected_sha, profile)
    except ValueError:
        print("\n".join(messages), flush=True)
        raise
    words = [" ".join(channel["raw_words"]) for channel in report["channels"].values()]
    publish_snapshot(directory, boot_id, words, profile)
    print(json.dumps(report, indent=2))


def check_directory(path):
    info = path.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != 0 or info.st_mode & 0o022:
        raise ValueError(f"untrusted directory {path}")
    if path == DIRECTORY and stat.S_IMODE(info.st_mode) != 0o755:
        raise ValueError(f"expected mode 0755 for {path}")


def collect_installed_renoir(boot_id):
    availability = installed_availability()
    release = os.uname().release
    recorded = availability.read_record(DIRECTORY, boot_id, release)
    try:
        module = dkms_probe(release)
        collect_renoir(DIRECTORY, boot_id, module, None, RENOIR_DKMS_PROFILE)
    except (ValueError, RuntimeError, OSError, subprocess.SubprocessError):
        diagnosis = availability.classify(release, recorded=recorded)
        reason = diagnosis["reason"]
        if reason == "module_ready":
            reason = "collector_failed"
        availability.publish(DIRECTORY, boot_id, release, reason)
        raise
    availability.publish(DIRECTORY, boot_id, release, "ready")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--preflight", action="store_true")
    parser.add_argument("--renoir", action="store_true", help="capture an ASUS G713IC snapshot for the current boot")
    parser.add_argument("--renoir-dkms", action="store_true", help="use the packaged Renoir probe built by DKMS")
    parser.add_argument("module", type=Path, nargs="?")
    parser.add_argument("sha256", nargs="?")
    args = parser.parse_args()
    if args.renoir_dkms and (args.renoir or args.module is not None or args.sha256 is not None):
        parser.error("the DKMS path selects its own module")
    renoir = args.renoir or args.renoir_dkms
    if args.preflight:
        boot_id = preflight(renoir, args.renoir_dkms)
        profile = PROFILE
        if args.renoir_dkms:
            profile = RENOIR_DKMS_PROFILE
        elif renoir:
            profile = RENOIR_KERNELS[os.uname().release][1]
        print(f"profile={profile}\nboot-id={boot_id}")
        return
    if os.geteuid() != 0 or (not args.renoir_dkms and (args.module is None or not re.fullmatch(r"[0-9a-f]{64}", args.sha256 or ""))):
        parser.error("administrator privileges, a module path and the approved SHA-256 are required")
    boot_id = preflight(renoir, args.renoir_dkms)
    os.umask(0o022)
    check_directory(RUN)
    DIRECTORY.mkdir(mode=0o755, exist_ok=True)
    check_directory(DIRECTORY)
    fd = os.open(DIRECTORY / "collect.lock", os.O_CREAT | os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
    with os.fdopen(fd, "rb"):
        lock = os.fstat(fd)
        if not stat.S_ISREG(lock.st_mode) or lock.st_uid != 0 or lock.st_nlink != 1 or stat.S_IMODE(lock.st_mode) != 0o600:
            raise ValueError("untrusted collector lock")
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if args.renoir_dkms:
            collect_installed_renoir(boot_id)
        elif renoir:
            collect_renoir(DIRECTORY, boot_id, args.module, args.sha256, RENOIR_KERNELS[os.uname().release][1])
        else:
            collect(DIRECTORY, boot_id, args.module, args.sha256)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, RuntimeError, OSError, subprocess.SubprocessError) as error:
        raise SystemExit(f"UMC snapshot failed: {error}") from error
