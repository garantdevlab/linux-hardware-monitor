#!/usr/bin/python3
"""Publish current core VID samples from the qualified CPU profiles."""

import argparse
import json
import os
from pathlib import Path
import tempfile
import time

RUNTIME = Path("/run/lhm-cpu-vid")
CPUINFO = Path("/proc/cpuinfo")
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
SUSPENDS = Path("/sys/power/suspend_stats/success")
EFFECTIVE = Path("/sys/module/lhm_cpu_vid/parameters/effective_vid")
CORE_COUNT = 16
RENOIR_CORE_COUNT = 8
RENOIR_PROFILE = "asus-g713ic-329-renoir"
VID_MSR = 0xC0010293


def read_value(path):
    return path.read_text(encoding="ascii").strip()


def primary_cpus(cpuinfo, renoir=False):
    count = RENOIR_CORE_COUNT if renoir else CORE_COUNT
    expected = ("AuthenticAMD", "23", "96", "1", "0") if renoir else ("AuthenticAMD", "25", "33", "0", "0")
    primary = [None] * count
    processors = set()
    apics = set()
    for block in cpuinfo.strip().split("\n\n"):
        fields = dict(tuple(part.strip() for part in line.split(":", 1))
                      for line in block.splitlines() if ":" in line)
        profile = tuple(fields[key] for key in ("vendor_id", "cpu family", "model", "stepping", "physical id"))
        cpu, core, apic = (int(fields[key]) for key in ("processor", "core id", "initial apicid"))
        if (profile != expected or "hypervisor" in fields["flags"].split()
                or cpu < 0 or not 0 <= core < count or apic not in (2 * core, 2 * core + 1)
                or cpu in processors or apic in apics):
            raise ValueError("Unsupported CPU VID topology")
        if renoir and (fields.get("model name") != "AMD Ryzen 7 4800H with Radeon Graphics"
                       or "msr" not in fields["flags"].split()):
            raise ValueError("Unsupported Renoir CPU VID profile")
        processors.add(cpu)
        apics.add(apic)
        if apic == 2 * core:
            primary[core] = cpu
    return primary


def read_core(cpu):
    if cpu is None:
        return None
    try:
        with open(f"/dev/cpu/{cpu}/msr", "rb", buffering=0) as device:
            data = os.pread(device.fileno(), 8, VID_MSR)
    except OSError:
        return None
    return f"{int.from_bytes(data, 'little'):016x}" if len(data) == 8 else None


def read_effective():
    try:
        return read_value(EFFECTIVE)
    except OSError:
        return None


def publish(frame):
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="ascii", prefix=".frame.", dir=RUNTIME,
                                         delete=False) as output:
            temporary = Path(output.name)
            json.dump(frame, output, separators=(",", ":"))
            output.write("\n")
            os.fchmod(output.fileno(), 0o644)
        os.replace(temporary, RUNTIME / "frame.json")
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renoir", action="store_true")
    renoir = parser.parse_args().renoir
    dmi = Path("/sys/class/dmi/id")
    expected = ("ASUSTeK COMPUTER INC.", "G713IC", "G713IC.329") if renoir else (
        "Gigabyte Technology Co., Ltd.", "B550 AORUS PRO V2", "F18")
    if (os.uname().release != "7.0.0-43-generic"
            or tuple(read_value(dmi / key) for key in ("board_vendor", "board_name", "bios_version")) != expected
            or (renoir and read_value(Path("/proc/version_signature")) != "Ubuntu 7.0.0-43.43-generic 7.0.14")):
        raise SystemExit("Unsupported CPU VID platform")
    boot = read_value(BOOT_ID)
    last_ready = None
    while True:
        suspend_count = int(read_value(SUSPENDS))
        timestamp = time.monotonic_ns()
        cpus = primary_cpus(read_value(CPUINFO), renoir)
        cores = [read_core(cpu) for cpu in cpus]
        frame = {"version": 2 if renoir else 1, "bootId": boot, "monotonicNs": str(timestamp),
                 "suspendCount": suspend_count, "cores": cores}
        if renoir:
            frame["profile"] = RENOIR_PROFILE
            ready = sum(word is not None for word in cores)
            if ready != last_ready:
                print(f"Renoir Core VID: {ready}/{RENOIR_CORE_COUNT} MSR reads succeeded", flush=True)
                last_ready = ready
        else:
            frame["effective"] = read_effective()
        if suspend_count == int(read_value(SUSPENDS)):
            publish(frame)
        time.sleep(max(0, 1 - (time.monotonic_ns() - timestamp) / 1_000_000_000))


if __name__ == "__main__":
    main()
