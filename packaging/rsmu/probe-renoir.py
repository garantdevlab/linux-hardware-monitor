#!/usr/bin/env python3
"""Inventory PM-table interfaces on an ASUS G713IC without sending SMU commands."""

import errno
import json
import os
from pathlib import Path
import re
import time


def failure(error):
    return {"status": {
        errno.ENOENT: "missing",
        errno.ENOTDIR: "missing",
        errno.EACCES: "access_denied",
        errno.EPERM: "access_denied",
    }.get(error.errno, "read_error")}


def text(path, limit):
    try:
        with path.open("rb") as stream:
            data = stream.read(limit + 1)
    except OSError as error:
        return failure(error), ""
    if len(data) <= limit:
        try:
            return {"status": "read"}, data.decode("ascii").strip()
        except UnicodeDecodeError:
            pass
    return {"status": "unrecognized_format"}, ""


def metadata(path, pattern):
    result, value = text(path, 128)
    if result["status"] == "read":
        return {"status": "read", "value": value} if re.fullmatch(pattern, value) else {
            "status": "unrecognized_format"}
    return result


def presence(path):
    try:
        path.stat()
        return "present"
    except OSError as error:
        return failure(error)["status"]


def driver(path):
    try:
        name = path.readlink().name
    except OSError as error:
        return failure(error)
    return {"status": "read", "value": name} if re.fullmatch(r"[a-zA-Z0-9_-]+", name) else {
        "status": "unrecognized_format"}


def processor(proc):
    # The first logical CPU is enough for the platform gate.
    try:
        with (proc / "cpuinfo").open(encoding="ascii", errors="replace") as stream:
            lines = stream.read(4096).split("\n\n", 1)[0]
    except OSError as error:
        return failure(error)
    fields = dict(tuple(part.strip() for part in line.split(":", 1))
                  for line in lines.splitlines() if ":" in line)
    try:
        vendor = fields["vendor_id"]
        if vendor not in ("AuthenticAMD", "GenuineIntel"):
            return {"status": "unrecognized_format"}
        return {"status": "read", "vendor": vendor, "family": int(fields["cpu family"]),
                "model": int(fields["model"]), "stepping": int(fields["stepping"])}
    except (KeyError, ValueError):
        return {"status": "unrecognized_format"}


def firmware(sys, gpu):
    for entry in sorted((gpu / "drm").glob("card*")):
        card = re.fullmatch(r"card(\d+)", entry.name)
        if not card:
            continue
        result, data = text(sys / "kernel/debug/dri" / card[1] / "amdgpu_firmware_info", 16 * 1024)
        if result["status"] != "read":
            return result
        match = re.search(r"^SMC feature version: \d+, (?:program: \d+, )?firmware version: "
                          r"(0x[0-9a-fA-F]{8})(?:\s|$)", data, re.MULTILINE)
        return {"status": "read", "value": match[1].lower()} if match else {
            "status": "unrecognized_format"}
    return {"status": "missing", "reason": "no_drm_card"}


def collect(sys, proc):
    dmi = sys / "class/dmi/id"
    board = metadata(dmi / "board_name", r"[a-zA-Z0-9 ._-]+")
    bios = metadata(dmi / "bios_version", r"[a-zA-Z0-9 ._-]+")
    cpu = processor(proc)
    result = {
        "probe": "g713ic_renoir_pm_transport_inventory",
        "schema_version": 1,
        "kernel": os.uname().release,
        "kernel_build": metadata(proc / "version_signature", r"[a-zA-Z0-9 .+~_-]+"),
        "board": board,
        "bios": bios,
        "cpuid": cpu,
    }
    if (board.get("value"), bios.get("value"), cpu.get("vendor"), cpu.get("family"),
            cpu.get("model"), cpu.get("stepping")) != ("G713IC", "G713IC.329", "AuthenticAMD", 23, 96, 1):
        return {**result, "status": "unverified_platform"}

    pci = sys / "bus/pci/devices"
    for gpu in sorted(pci.glob("*")):
        ids = {key: metadata(gpu / key, r"0x[0-9a-fA-F]{4}").get("value")
               for key in ("vendor", "device", "subsystem_vendor", "subsystem_device")}
        if ids == {"vendor": "0x1002", "device": "0x1636",
                   "subsystem_vendor": "0x1043", "subsystem_device": "0x112c"}:
            break
    else:
        return {**result, "status": "renoir_gpu_unverified"}

    runtime = metadata(gpu / "power/runtime_status", r"active|suspended|suspending|resuming|unsupported|error")
    binding = driver(gpu / "driver")
    smc = firmware(sys, gpu) if binding.get("value") == "amdgpu" else {"status": "not_probed"}
    rsmu = sys / "kernel/ryzen_smu_drv"
    endpoints = {name: presence(rsmu / name) for name in ("pm_table_version", "pm_table_size", "pm_table")}
    return {
        **result,
        "status": "transport_unavailable",
        "monotonic_ns": time.monotonic_ns(),
        "radeon": {**ids, "pci": gpu.name, "driver": binding, "runtime_pm": runtime,
                   "smc_firmware": smc, "firmware_source": "amdgpu_firmware_info",
                   "sysfs": {name: presence(gpu / name) for name in ("gpu_metrics", "pp_table")}},
        "root_bridge": {
            "pci": "0000:00:00.0",
            "vendor": metadata(pci / "0000:00:00.0/vendor", r"0x[0-9a-fA-F]{4}"),
            "device": metadata(pci / "0000:00:00.0/device", r"0x[0-9a-fA-F]{4}"),
            "driver": driver(pci / "0000:00:00.0/driver"),
        },
        "kernel_interfaces": {
            "amd_pmc_module": presence(sys / "module/amd_pmc"),
            "amd_hsmp_module": presence(sys / "module/amd_hsmp"),
            "ryzen_smu_module": presence(sys / "module/ryzen_smu"),
            "project_rsmu_module": presence(sys / "module/ryzen_smu_rsmu_continuous"),
            "ryzen_smu_sysfs": endpoints,
        },
        "pm_id": None,
        "pm_id_check": {"status": "not_probed",
                        "reason": "no_pm_id_endpoint" if endpoints["pm_table_version"] == "missing"
                        else "version_endpoint_provenance_and_mailbox_ownership_unverified"},
        "buffer_bounds": {"status": "not_probed"},
        "fresh_frame": {"status": "not_probed"},
        "ppt_fast": {"status": "candidate_only"},
    }


if __name__ == "__main__":
    print(json.dumps(collect(Path("/sys"), Path("/proc")), indent=2))
