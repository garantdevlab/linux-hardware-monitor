#!/usr/bin/env python3
"""Collect an ASUS G713IC owner preflight from passive metadata."""

import argparse
from collections import Counter
from datetime import datetime, timezone
import errno
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys


REVIEWED_RELEASE = "7.0.0-43-generic"
REVIEWED_SIGNATURE = "Ubuntu 7.0.0-43.43-generic 7.0.14"
REVIEWED_SOURCE_VERSION = "7.0.0-43.43"
REVIEWED_BUILD_ID = "828e8e473de7120d80cd12392bb0f7039b3b906d"
REVIEWED_MODULE_SHA256 = "0810a8dd0f33107e4d22ee898025ec6aac2f11092b66899c2ad03210576403ea"
REVIEWED_TDC_BUILD_ID = "2828312ff939e70b6570359ad84b5a19ad69ff36"
TARGET_CPU = ("AuthenticAMD", 0x17, 0x60, 1)
TARGET_PCI = {"vendor": "0x1002", "device": "0x1636", "subsystem_vendor": "0x1043",
              "subsystem_device": "0x112c"}
DRIVER_MODULES = ("amdgpu", "amd_pmc", "amd_pmf", "amd_hsmp", "amd64_edac", "k10temp",
                  "ryzen_smu", "ryzen_smu_rsmu_continuous")
STATUS = {"read", "missing", "denied", "not_probed"}
JOURNAL_LIMIT = 2 * 1024 * 1024
RESOURCE_LIMIT = 512 * 1024
ARCHIVE_PM_START = 0xec000000
ARCHIVE_PM_END = ARCHIVE_PM_START + 0x4000 - 1
ARCHIVE_PM_WINDOW = {"source": "hwinfo_windows_copy", "start": hex(ARCHIVE_PM_START),
                     "end_inclusive": hex(ARCHIVE_PM_END), "bytes": ARCHIVE_PM_END - ARCHIVE_PM_START + 1}
JOURNAL_ARGS = ("journalctl", "--system", "-k", "-b", "--no-pager", "-o", "json",
                "--output-fields=MESSAGE,_TRANSPORT,PRIORITY", "--grep=(?i)amdgpu|amd[_-]pmc", "-n", "512")
HEX_WORD = r"0x[0-9a-fA-F]{8}"
BDF = r"[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]"
TOOLS = {"journalctl": ("/usr/bin/journalctl",), "dpkg-query": ("/usr/bin/dpkg-query",),
         "modinfo": ("/usr/sbin/modinfo", "/usr/bin/modinfo")}


def entry(status, value=None, reason=None):
    return {"status": status, "value": value if status == "read" else None, "reason": reason}


def value(item):
    return item.get("value") if item.get("status") == "read" else None


def io_status(error):
    if error.errno in (errno.EACCES, errno.EPERM):
        return "denied"
    if error.errno in (errno.ENOENT, errno.ENOTDIR):
        return "missing"
    return "not_probed"


def read_file(path, limit):
    try:
        fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as stream:
            if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
                return "not_probed", b""
            data = stream.read(limit + 1)
    except OSError as error:
        return io_status(error), b""
    return ("read", data) if len(data) <= limit else ("not_probed", b"")


def text_field(read, path, pattern, limit=128):
    status, data = read(path, limit)
    if status != "read":
        return entry(status, reason="metadata_unavailable")
    try:
        text = data.decode("ascii").strip()
    except UnicodeDecodeError:
        text = ""
    return entry("read", text) if re.fullmatch(pattern, text) else entry("not_probed", reason="unexpected_format")


def presence(path, kind, label):
    try:
        mode = path.stat().st_mode
    except OSError as error:
        return entry(io_status(error), reason="metadata_unavailable")
    return entry("read", label) if kind(mode) else entry("not_probed", reason="unexpected_type")


def map_result(rows, unread=0):
    if not rows:
        return entry("not_probed", reason="unreadable_resource_ranges")
    overlaps = []
    for start, end, label, depth in rows:
        low = max(start, ARCHIVE_PM_START)
        high = min(end, ARCHIVE_PM_END)
        if low <= high:
            overlaps.append({"start": hex(start), "end_inclusive": hex(end), "label": label, "depth": depth,
                             "overlap_bytes": high - low + 1,
                             "covers_archive_window": low == ARCHIVE_PM_START and high == ARCHIVE_PM_END})
    return entry("read", {"entries_read": len(rows), "entries_unread": unread, "overlaps": overlaps},
                 "partial_resource_map" if unread else None)


def iomem_ranges(status, data):
    if status != "read":
        return entry(status, reason="iomem_unavailable")
    if len(data) > RESOURCE_LIMIT:
        return entry("not_probed", reason="resource_map_size_limit")
    rows = []
    unread = 0
    for line in data.splitlines():
        match = re.fullmatch(rb"( *)([0-9a-fA-F]{1,16})-([0-9a-fA-F]{1,16}) : ([ -~]{1,192})", line)
        if not match or int(match[2], 16) > int(match[3], 16):
            unread += 1
            continue
        rows.append((int(match[2], 16), int(match[3], 16), match[4].decode("ascii"), len(match[1]) // 2))
    if rows and not any(start or end for start, end, _, _ in rows):
        return entry("denied", reason="iomem_addresses_hidden")
    return map_result(rows, unread)


def firmware_ranges(root, read):
    try:
        paths = []
        for path in root.iterdir():
            if re.fullmatch(r"[0-9]{1,5}", path.name) and not path.is_symlink():
                paths.append(path)
                if len(paths) > 1024:
                    return entry("not_probed", reason="resource_map_entry_limit")
    except OSError as error:
        return entry(io_status(error), reason="firmware_memmap_unavailable")
    if not paths:
        return entry("missing", reason="firmware_memmap_empty")
    rows = []
    for path in sorted(paths, key=lambda p: int(p.name)):
        start, end = (value(text_field(read, path / name, r"0x[0-9a-fA-F]{1,16}")) for name in ("start", "end"))
        label = value(text_field(read, path / "type", r"[ -~]{1,96}"))
        if start is not None and end is not None and label is not None and int(start, 16) <= int(end, 16):
            rows.append((int(start, 16), int(end, 16), label, None))
    return map_result(rows, len(paths) - len(rows))


def pm_resource_map(sys_root, iomem, read=read_file):
    return {"archive_window": dict(ARCHIVE_PM_WINDOW), "linux_iomem": iomem_ranges(*iomem),
            "firmware_memmap": firmware_ranges(sys_root / "firmware/memmap", read),
            "queue_ownership": "unverified", "pm_buffer_attribution": "unverified"}


def execute(program, args):
    try:
        result = subprocess.run([str(program), *args], stdin=subprocess.DEVNULL, capture_output=True, timeout=12,
                                env={"PATH": "/usr/sbin:/usr/bin", "LC_ALL": "C", "SYSTEMD_COLORS": "0"})
    except OSError as error:
        return io_status(error), b""
    except subprocess.TimeoutExpired:
        return "not_probed", b""
    if re.search(rb"(permission denied|insufficient permissions|access denied|operation not permitted)", result.stderr,
                 re.IGNORECASE):
        return "denied", b""
    if result.returncode:
        return ("missing" if result.returncode == 1 else "not_probed"), b""
    return "read", result.stdout


def run(argv):
    for program in TOOLS.get(argv[0], ()):
        if Path(program).is_file():
            return execute(program, argv[1:])
    return "missing", b""


def cpu_identity(proc, native, read):
    status, raw = native
    match = re.fullmatch(rb"([A-Za-z0-9]{12}) ([0-9a-f]{8})\n?", raw) if status == "read" else None
    signature = entry(status if status != "read" else "not_probed", reason="native_cpuid_unavailable")
    decoded = None
    if match:
        eax = int(match[2], 16)
        family = eax >> 8 & 0xf
        model = eax >> 4 & 0xf
        if family in (6, 15):
            model |= eax >> 12 & 0xf0
        if family == 15:
            family += eax >> 20 & 0xff
        decoded = (match[1].decode("ascii"), family, model, eax & 0xf)
        signature = entry("read", f"0x{eax:08x}")

    status, data = read(proc / "cpuinfo", 128 * 1024)
    identities = set()
    if status == "read":
        for block in data.decode("ascii", errors="replace").split("\n\n"):
            fields = {k.strip(): v.strip() for k, _, v in (line.partition(":") for line in block.splitlines())}
            if "processor" not in fields:
                continue
            vendor = fields.get("vendor_id", "")
            numbers = [fields.get(key, "") for key in ("cpu family", "model", "stepping")]
            if not re.fullmatch(r"[A-Za-z0-9]{12}", vendor) or any(not re.fullmatch(r"[0-9]{1,3}", n) for n in numbers):
                identities.clear()
                break
            if "hypervisor" in fields.get("flags", "").split():
                identities.clear()
                break
            identities.add((vendor, *map(int, numbers)))
    observed = next(iter(identities)) if len(identities) == 1 else None
    proc_identity = (entry("read", dict(zip(("vendor", "family", "model", "stepping"), observed))) if observed
                     else entry(status if status != "read" else "not_probed", reason="uniform_proc_identity_unavailable"))
    return {"signature": signature, "signature_source": "cpuid_leaf_1_eax", "proc_identity": proc_identity,
            "cross_check": entry("read", "match" if observed == decoded else "mismatch") if observed and decoded
            else entry("not_probed", reason="missing_cpu_evidence")}, observed == decoded == TARGET_CPU and value(signature) == "0x00860f01"


def pci_fields(path, read, fields):
    result = {}
    for name, digits in fields.items():
        observed = text_field(read, path / name, rf"0x[0-9a-fA-F]{{{digits}}}")
        if value(observed):
            observed["value"] = observed["value"].lower()
        result[name] = observed
    return result


def radeon_identity(pci, read):
    try:
        candidates = sorted(p for p in pci.iterdir() if re.fullmatch(BDF, p.name))
    except OSError as error:
        return entry(io_status(error), reason="pci_scan_unavailable"), None
    matched = []
    incomplete = False
    for path in candidates:
        ids = pci_fields(path, read, dict.fromkeys(TARGET_PCI, 4))
        if value(ids["vendor"]) and value(ids["vendor"]) != TARGET_PCI["vendor"]:
            continue
        if value(ids["device"]) and value(ids["device"]) != TARGET_PCI["device"]:
            continue
        if any(value(ids[key]) is None for key in TARGET_PCI):
            incomplete |= any(ids[key]["status"] == "denied" for key in TARGET_PCI)
            continue
        if all(value(ids[key]) == expected for key, expected in TARGET_PCI.items()):
            matched.append((path, ids))
    if len(matched) != 1 or incomplete:
        status = "denied" if incomplete else "missing" if not matched else "not_probed"
        reason = "incomplete_pci_scan" if incomplete else "radeon_not_found" if not matched else "radeon_ambiguous"
        return entry(status, reason=reason), None
    path, ids = matched[0]
    try:
        binding = (path / "driver").readlink().name
        driver = (entry("read", binding) if binding in {"amdgpu", "radeon", "vfio-pci", "pci-stub"}
                  else entry("not_probed", reason="unrecognized_driver"))
    except OSError as error:
        driver = entry(io_status(error), reason="binding_unavailable")
    gpu = dict(bdf=path.name, **ids, **pci_fields(path, read, {"revision": 2, "class": 6}), driver=driver,
               runtime_status=text_field(read, path / "power/runtime_status",
                                         r"active|suspended|suspending|resuming|unsupported|error"),
               runtime_control=text_field(read, path / "power/control", r"auto|on"),
               gpu_metrics=presence(path / "gpu_metrics", stat.S_ISREG, "present_unread"))
    return entry("read", gpu), path


def owner_inventory(root):
    drivers = {}
    for name in ("amd_pmc", "amd-pmf", "amd_hsmp"):
        try:
            links = (root / "bus/platform/drivers" / name).iterdir()
            count = sum(re.fullmatch(r"[A-Z][A-Z0-9_]{3,12}:[0-9a-fA-F]{2}", p.name) is not None
                        and p.is_symlink() for p in links)
            drivers[name] = entry("read", {"bound_devices": count})
        except OSError as error:
            drivers[name] = entry(io_status(error), reason="driver_directory_unavailable")
    return {"modules": {name: presence(root / "module" / name, stat.S_ISDIR, "present") for name in DRIVER_MODULES},
            "platform_drivers": drivers,
            "legacy_pm_version_endpoint": presence(root / "kernel/ryzen_smu_drv/pm_table_version",
                                                   stat.S_ISREG, "present_unread"),
            "client_rsmu_owner": entry("not_probed", reason="no_qualified_owner")}


def kernel_provenance(release, signature, identity):
    if release != REVIEWED_RELEASE:
        return "different_release"
    if signature != REVIEWED_SIGNATURE:
        return "version_signature_unverified"
    amdgpu = identity["amdgpu"]
    loaded = value(amdgpu["loaded"]) or {}
    if value(loaded.get("build_id", {})) == REVIEWED_TDC_BUILD_ID:
        return "matches_reviewed_tdc_build_id"
    if value(amdgpu["build_id_comparison"]) != "match":
        return "module_not_matched"
    installed = amdgpu["installed"]
    package = value(installed["package"]) or {}
    if (package.get("source"), package.get("source_version"), package.get("version")) != (
            "linux", REVIEWED_SOURCE_VERSION, REVIEWED_SOURCE_VERSION):
        return "module_package_unverified"
    if (value(loaded.get("build_id", {})), value(installed.get("artifact_sha256", {}))) != (
            REVIEWED_BUILD_ID, REVIEWED_MODULE_SHA256):
        return "module_reference_mismatch"
    return "matches_reviewed_source_metadata"


def firmware_records(data, bdf):
    counts = {name: Counter() for name in ("amdgpu", "amd_pmc")}
    firmware, pmc_firmware = set(), set()
    if len(data) > JOURNAL_LIMIT:
        return counts, firmware, pmc_firmware
    smc_line = re.compile(
        rf"amdgpu {re.escape(bdf)}: smu driver if version = ({HEX_WORD}), smu fw if version = ({HEX_WORD}), "
        rf"smu fw program = ([0-9]{{1,3}}), smu fw version = ({HEX_WORD}) "
        r"\(([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\)")
    pmc_line = re.compile(r"amd[_-]pmc (?:AMDI000[5-9AB]|AMD000[45]):[0-9a-fA-F]{2}: "
                          r"SMU program ([0-9]{1,3}) version is ([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})")
    for line in data.splitlines()[-512:]:
        try:
            row = json.loads(line)
        except (ValueError, UnicodeError):
            continue
        if not isinstance(row, dict) or row.get("_TRANSPORT") != "kernel":
            continue
        message = row.get("MESSAGE")
        if not isinstance(message, str) or len(message) > 64000:
            continue
        if bdf and (match := smc_line.fullmatch(message)):
            driver_if, firmware_if, program, raw, major, minor, debug = match.groups()
            if (int(driver_if, 16) != int(firmware_if, 16) and valid_smc_version(raw)
                    and tuple(map(int, (program, major, minor, debug))) == firmware_bytes(raw)):
                firmware.add(raw.lower())
        if bdf and (match := pmc_line.fullmatch(message)):
            parts = tuple(map(int, match.groups()))
            if max(parts) <= 255:
                raw = "0x" + bytes(parts).hex()
                if valid_smc_version(raw):
                    pmc_firmware.add(raw)
        prefix = re.match(r"^(amdgpu\b|amd[_-]pmc\b|\[drm[^\n]{0,192}\[amdgpu\])", message, re.IGNORECASE)
        if not prefix:
            continue
        lowered = message.lower()
        timeout = re.search(r"\b(timeout|timed out|time out)\b", lowered)
        if str(row.get("PRIORITY")) not in {"0", "1", "2", "3", "4"} and not (
                timeout or re.search(r"\b(error|failed|failure|hang)\b", lowered)):
            continue
        name = "amd_pmc" if prefix[1].lower() in {"amd_pmc", "amd-pmc"} else "amdgpu"
        category = "timeout" if timeout else "reset" if "reset" in lowered else (
            "suspend_resume" if re.search(r"\bsuspend|\bresume|\bs2idle", lowered) else
            "firmware" if re.search(r"\b(firmware|smu|smc)\b", lowered) else "other")
        counts[name][category] += 1
    return counts, firmware, pmc_firmware


def valid_smc_version(raw):
    return isinstance(raw, str) and re.fullmatch(HEX_WORD, raw) is not None and int(raw, 16) not in (0, 0xffffffff)


def firmware_bytes(raw):
    return tuple(bytes.fromhex(raw[2:]))


def smc_value(raw, source):
    program, major, minor, debug = firmware_bytes(raw)
    return {"raw": raw, "program": program, "major": major, "minor": minor, "debug": debug, "source": source}


def journal_versions(versions, bdf, status):
    if not bdf:
        return entry("not_probed", reason="target_or_source_unverified")
    if versions:
        return entry("read", sorted(versions))
    return entry("missing" if status == "read" else status, reason="target_firmware_line_unavailable")


def resolve_smc(cache, journal, versions):
    raw = value(cache)
    if len(versions | ({raw} if raw else set())) > 1:
        return entry("not_probed", reason="conflicting_versions")
    if raw:
        source = "amdgpu_cache_and_journal" if versions else "amdgpu_sysfs_cached"
        return entry("read", smc_value(raw, source))
    if versions:
        return entry("read", smc_value(next(iter(versions)), "amdgpu_kernel_journal"))
    if cache["status"] == "denied" or journal["status"] == "denied":
        return entry("denied", reason="firmware_evidence_unavailable")
    return entry(cache["status"], reason="firmware_evidence_unavailable")


def collect(sys_root, proc_root, release, native_cpuid, identity, journal, journal_source, *, read=read_file):
    cpu, cpu_matches = cpu_identity(proc_root, native_cpuid, read)
    dmi_root = sys_root / "class/dmi/id"
    dmi = {key: text_field(read, dmi_root / key, r"[A-Za-z0-9][A-Za-z0-9 ._()+,-]{0,71}")
           for key in ("board_vendor", "board_name", "bios_version")}
    pci = sys_root / "bus/pci/devices"
    bridge = pci_fields(pci / "0000:00:00.0", read, {"vendor": 4, "device": 4, "class": 6})
    radeon, gpu_path = radeon_identity(pci, read)
    gpu = value(radeon) or {}
    target = (cpu_matches and tuple(map(value, dmi.values())) == ("ASUSTeK COMPUTER INC.", "G713IC", "G713IC.329")
              and tuple(map(value, bridge.values())) == ("0x1022", "0x1630", "0x060000")
              and value(gpu.get("revision", {})) == "0xc6" and value(gpu.get("class", {})) in {"0x030000", "0x038000"}
              and value(gpu.get("driver", {})) == "amdgpu")
    kernel_signature = text_field(read, proc_root / "version_signature", r"[A-Za-z0-9 ._+~-]{1,100}")
    provenance = kernel_provenance(release, value(kernel_signature), identity)
    cache = entry("not_probed", reason="reviewed_platform_and_module_required")
    if target and provenance in {"matches_reviewed_source_metadata", "matches_reviewed_tdc_build_id"}:
        cache = text_field(read, gpu_path / "fw_version/smc_fw_version", HEX_WORD)
        if value(cache) and not valid_smc_version(value(cache)):
            cache = entry("not_probed", reason="invalid_firmware_marker")
        elif value(cache):
            cache["value"] = value(cache).lower()
    journal_status, journal_bytes = journal
    if len(journal_bytes) > JOURNAL_LIMIT:
        journal_status, journal_bytes = "not_probed", b""
    bdf = gpu.get("bdf") if target and release == REVIEWED_RELEASE and value(kernel_signature) == REVIEWED_SIGNATURE else ""
    counts, versions, pmc_versions = firmware_records(journal_bytes if journal_status == "read" else b"", bdf)
    journal_result = entry(journal_status, {"source": journal_source, "window": "up_to_512_matching_records",
                                           "events": counts}, None if journal_status == "read" else "journal_unavailable")
    journal_smc = journal_versions(versions, bdf, journal_status)
    return {"schema_version": 1, "collector": "lhm_renoir_owner_preflight",
            "captured_at_utc": datetime.now(timezone.utc).isoformat(timespec="seconds"),
            "platform": {"target_match": target, "cpu": cpu, "dmi": dmi, "root_pci": bridge, "radeon": radeon},
            "kernel": {"release": release, "version_signature": kernel_signature, "provenance": entry("read", provenance),
                       "boot_build_id": identity["kernel_build_id"], "installed_image_package": identity["kernel_package"]},
            "amdgpu": identity["amdgpu"], "smu_clients": owner_inventory(sys_root), "journal": journal_result,
            "firmware": {"amdgpu_smc_cache": cache, "kernel_journal_smc": journal_smc,
                         "kernel_journal_pmc": journal_versions(pmc_versions, bdf, journal_status),
                         "resolved_amdgpu_smc": resolve_smc(cache, journal_smc, versions)},
            "pm_id": None, "decision": "NO_SAFE_ROUTE"}


def verify_fields(item):
    if isinstance(item, list):
        for child in item:
            verify_fields(child)
    elif isinstance(item, dict):
        if "status" in item and (item["status"] not in STATUS or "value" not in item
                                 or (item["value"] is None) == (item["status"] == "read")):
            raise ValueError
        for child in item.values():
            verify_fields(child)


def verify_report(report):
    try:
        if (not isinstance(report, dict) or type(report["schema_version"]) is not int or report["schema_version"] != 1 or
                report["collector"] != "lhm_renoir_owner_preflight" or report["pm_id"] is not None or
                report["decision"] != "NO_SAFE_ROUTE" or type(report["platform"]["target_match"]) is not bool):
            raise ValueError
        verify_fields(report)
        result = report["firmware"]["resolved_amdgpu_smc"]
        if result["status"] not in STATUS:
            raise ValueError
        firmware = value(result)
        if result["status"] == "read" and not valid_smc_version(firmware["raw"]):
            raise ValueError
        if any(not isinstance(report[field], dict) for field in ("kernel", "amdgpu", "smu_clients", "journal")):
            raise ValueError
        resources = report.get("pm_resource_map")
        if resources is not None and report["platform"]["target_match"]:
            if (resources["archive_window"] != ARCHIVE_PM_WINDOW or resources["queue_ownership"] != "unverified"
                    or resources["pm_buffer_attribution"] != "unverified"
                    or any(resources[key]["status"] not in STATUS for key in ("linux_iomem", "firmware_memmap"))):
                raise ValueError
    except (KeyError, IndexError, TypeError, ValueError, AttributeError, RecursionError):
        raise ValueError("Invalid Renoir preflight JSON") from None
    return {"valid": True, "target_match": report["platform"]["target_match"], "smc_status": result["status"],
            "smc": firmware["raw"] if firmware else None, "pm_id": None, "decision": report["decision"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    options = parser.add_mutually_exclusive_group()
    options.add_argument("--verify", type=Path, metavar="JSON", help="validate a saved report")
    options.add_argument("--journal-stdin", action="store_true", help="accept a bounded journalctl JSON stream")
    options.add_argument("--pm-resource-map", action="store_true", help="compare the archived PM window with boot memory metadata")
    options.add_argument("--iomem-stdin", action="store_true", help="compare the archived PM window using a supplied /proc/iomem stream")
    args = parser.parse_args()
    if args.verify:
        try:
            path = args.verify.resolve(strict=True)
            if any(path.is_relative_to(root) for root in ("/sys", "/proc", "/dev")):
                raise ValueError
            status, data = read_file(path, JOURNAL_LIMIT)
            if status != "read":
                raise ValueError
            print(json.dumps(verify_report(json.loads(data)), sort_keys=True))
        except (OSError, ValueError, RecursionError):
            print("Invalid or unavailable Renoir preflight JSON", file=sys.stderr)
            return 1
        return 0

    sys.dont_write_bytecode = True
    from renoir_module_identity import collect_identity

    system = os.uname()
    cpuid = (execute(Path(__file__).resolve().with_name("renoir_cpuid"), ()) if system.machine == "x86_64"
             else ("not_probed", b""))
    sys_root, proc_root = Path("/sys"), Path("/proc")
    release = system.release if re.fullmatch(r"[0-9][A-Za-z0-9.+~_-]{1,95}", system.release) else "unrecognized"
    if args.journal_stdin:
        data = sys.stdin.buffer.read(JOURNAL_LIMIT + 1)
        journal = ("read", data) if data else ("missing", b"")
        source = "provided_journal_stdin"
    else:
        journal = run(JOURNAL_ARGS)
        source = "current_boot_journalctl"
    identity = collect_identity(sys_root, proc_root, release, run, read_file)
    report = collect(sys_root, proc_root, release, cpuid, identity, journal, source)
    if args.pm_resource_map or args.iomem_stdin:
        if report["platform"]["target_match"]:
            iomem = (("read", sys.stdin.buffer.read(RESOURCE_LIMIT + 1)) if args.iomem_stdin
                     else read_file(proc_root / "iomem", RESOURCE_LIMIT))
            report["pm_resource_map"] = pm_resource_map(sys_root, iomem)
        else:
            report["pm_resource_map"] = entry("not_probed", reason="target_platform_not_confirmed")
    print(json.dumps(report, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
