#!/usr/bin/env python3
"""Capture and publish experimental Pinnacle Ridge telemetry on qualified hardware."""

import argparse
from contextlib import ExitStack
from datetime import datetime, timezone
import errno
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import re
import runpy
import stat
import struct
import sys
import tempfile
import time

SYS = Path("/sys")
CPUINFO = Path("/proc/cpuinfo")
MSR_ROOT = Path("/dev/cpu")
BOOT = Path("/proc/sys/kernel/random/boot_id")
SUSPENDS = SYS / "power/suspend_stats/success"
SVI2 = SYS / "module/lhm_pinnacle_svi2_probe/parameters/raw"
PM_DIRECTORY = SYS / "kernel/ryzen_smu_drv"
LIVE_PM_ENDPOINT = PM_DIRECTORY / "lhm_pm_live_frame"
PUBLICATION = Path("/run/lhm-pinnacle-power")
VID_MSR = 0xC0010293
HWCR_MSR = 0xC0010015
P0_MSR = 0xC0010064
DF_PMU = SYS / "bus/event_source/devices/amd_df"
CLOCKSOURCE = SYS / "devices/system/clocksource/clocksource0/current_clocksource"
DRAM_EVENTS = {"channel_0": 0x3807, "channel_1": 0x3847}
KERNELS = {"Ubuntu 7.0.0-43.43-generic 7.0.14", "Ubuntu 7.0.0-44.44-generic 7.0.14"}
PROFILE = "pinnacle-ridge-b350f-6203"

# Experimental layout from ryzen_monitor's pm_tables_zenp.c, using word indices.
PM_FIELDS = {"ppt-limit": 0, "ppt": 1, "tdc-limit": 2, "tdc": 3, "edc-limit": 4, "edc": 6,
             "thermal-limit": 7, "thermal-reading": 8, "vddp": 15, "cpu-power": 16, "soc-power": 17,
             "socket-power": 20, "cpu-voltage": 21, "cpu-current": 22, "cpu-telemetry-power": 23,
             "soc-voltage": 24, "soc-current": 25, "soc-telemetry-power": 26, "memory-fabric-clock": 33}
PM_LAYOUT = "zenplus_0x100100_experimental"
PM_SIZE = 0x28c

# Candidate field assignments from ryzen_monitor's Zen+ layout, compared
# against a nonzero Pinnacle Ridge frame with the exact desktop PM ID.
LIVE_PM_CLOCKS = {
    "memory-fabric-clock": (33, 1, 1, 4000),
    **{f"core-temperature/{i}": (64 + i, 1, 1, 125) for i in range(8)},
    **{f"core-effective/{i}": (96 + i, 1000, 0, 6000) for i in range(8)},
    **{f"l3-temperature/{i}": (140 + i, 1, 1, 125) for i in range(2)},
    **{f"l3-clock/{i}": (146 + i, 1000, 1, 6000) for i in range(2)},
}


def counter_probe():
    path = Path(__file__).resolve().with_name("lhm-pinnacle-aperfmperf")
    if not path.is_file():
        path = path.with_name("aperfmperf-probe.py")
    return runpy.run_path(str(path))


def text(path):
    return path.read_text(encoding="ascii").strip()


def parse_cpu_list(value):
    cpus = set()
    for token in value.split(","):
        bounds = [int(n) for n in token.split("-")]
        if len(bounds) == 1:
            cpus.add(bounds[0])
        elif len(bounds) == 2 and 0 <= bounds[0] <= bounds[1] <= 4095:
            cpus.update(range(bounds[0], bounds[1] + 1))
        else:
            raise ValueError("invalid CPU range")
    return sorted(cpus)


def topology(cpuinfo, cpu_root):
    by_cpu = {}
    by_core = {}
    apics = set()
    for block in re.split(r"\n\s*\n", cpuinfo.strip()):
        fields = dict(tuple(part.strip() for part in line.split(":", 1))
                      for line in block.splitlines() if ":" in line)
        cpu = int(fields["processor"])
        apic = int(fields["initial apicid"])
        identity = tuple(fields[key] for key in ("vendor_id", "cpu family", "model", "stepping", "model name"))
        flags = fields["flags"].split()
        if identity != ("AuthenticAMD", "23", "8", "2", "AMD Ryzen 7 2700X Eight-Core Processor"):
            raise ValueError("CPU identity does not match Pinnacle Ridge 17h/08h/2")
        if "msr" not in flags or "hw_pstate" not in flags or "hypervisor" in flags:
            raise ValueError("MSR or hardware P-state capability unavailable on the native CPU")
        if cpu in by_cpu or apic in apics or not 0 <= cpu <= 4095 or apic < 0:
            raise ValueError("invalid or duplicate CPU/APIC identity")
        apics.add(apic)
        path = cpu_root / f"cpu{cpu}" / "topology"
        package, die, core = (int(text(path / key)) for key in ("physical_package_id", "die_id", "core_id"))
        if package != 0 or min(die, core) < 0:
            raise ValueError("invalid package, die or core topology")
        siblings = parse_cpu_list(text(path / "thread_siblings_list"))
        by_cpu[cpu] = {"logical_cpu": cpu, "initial_apic_id": apic, "package": package,
                       "die": die, "core": core, "thread_siblings": siblings,
                       "aperfmperf_supported": "aperfmperf" in flags and "constant_tsc" in flags}
        by_core.setdefault((package, die, core), []).append(cpu)
    if len(by_cpu) != 16 or len(by_core) != 8:
        raise ValueError("expected 8 physical cores and 16 online threads")
    for pair in by_core.values():
        if len(pair) != 2 or any(by_cpu[cpu]["thread_siblings"] != sorted(pair) for cpu in pair):
            raise ValueError("sysfs sibling map is inconsistent")
        pair.sort(key=lambda cpu: by_cpu[cpu]["initial_apic_id"])
        low, high = [by_cpu[cpu]["initial_apic_id"] for cpu in pair]
        if low % 2 or high != low + 1:
            raise ValueError("APIC IDs do not identify the two SMT threads of the same core")
        for index, cpu in enumerate(pair):
            by_cpu[cpu]["smt_index"] = index
    return by_cpu


def read_msr(cpu, register):
    stage = "open"
    try:
        device = os.open(MSR_ROOT / str(cpu) / "msr", os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
        try:
            if not stat.S_ISCHR(os.fstat(device).st_mode):
                return {"stage": "device_type", "status": "not_msr_character_device", "request_attempted": False}
            stage = "msr_read"
            raw = os.pread(device, 8, register)
        finally:
            os.close(device)
    except OSError as error:
        status = "access_denied" if error.errno in (errno.EACCES, errno.EPERM) else (
            "endpoint_missing" if stage == "open" and error.errno in (errno.ENOENT, errno.ENODEV) else "read_error")
        return {"stage": stage, "status": status, "errno": error.errno, "error": error.strerror,
                "request_attempted": stage == "msr_read"}
    if len(raw) != 8:
        return {"stage": stage, "status": "short_read", "returned_bytes": len(raw), "request_attempted": True}
    return {"stage": stage, "status": "read", "request_attempted": True,
            "raw_word": f"{int.from_bytes(raw, 'little'):016x}"}


def read_word(cpu):
    point = read_msr(cpu, VID_MSR)
    if point["status"] != "read":
        return point
    word = int(point["raw_word"], 16)
    code = (word >> 14) & 0xff
    volts = (248 - code) / 160 if code < 248 and word != 0 else None
    status = "read" if volts is not None else "invalid_vid_code" if word else "zero_word_unqualified"
    return dict(point, status=status, vid_code=code, vid_candidate_v=volts, qualification="requires_live_reference")


def p0_reference(cpu):
    hwcr = read_msr(cpu, HWCR_MSR)
    if hwcr["status"] != "read":
        return dict(hwcr, register=f"{HWCR_MSR:#x}")
    p0 = read_msr(cpu, P0_MSR)
    if p0["status"] != "read":
        return dict(p0, register=f"{P0_MSR:#x}", hwcr=hwcr["raw_word"])
    return {"status": "read", "request_attempted": True, "logical_cpu": cpu,
            "hwcr": hwcr["raw_word"], "p0": p0["raw_word"]}


def bus_clock(interval, previous, current):
    row = dict(current, measurement_kind="bclk_tsc_p0_estimate", tsc_hz=interval.get("tsc_hz"),
               window_ns=interval.get("window_ns"), transport=interval.get("transport"),
               tsc_status=interval["status"])
    if current["status"] != "read":
        return row
    hwcr, p0 = (int(current[key], 16) for key in ("hwcr", "p0"))
    fid, dfs_id = p0 & 0xff, (p0 >> 8) & 0x3f
    row.update(fid=fid, dfs_id=dfs_id)
    if not hwcr & (1 << 24):
        return dict(row, status="tsc_not_from_p0")
    if hwcr & (1 << 21):
        return dict(row, status="tsc_locked_to_prior_p0")
    if not p0 & (1 << 63) or fid < 0x10 or not (0x08 <= dfs_id <= 0x1a or dfs_id in range(0x1c, 0x31, 2)):
        return dict(row, status="invalid_p0_definition")
    if previous is None:
        return dict(row, status="waiting_for_pair")
    if previous["status"] != "read" or previous["p0"] != current["p0"] or previous["hwcr"] != current["hwcr"]:
        return dict(row, status="p0_changed_in_window")
    if interval["status"] != "read":
        return dict(row, status=interval["status"])
    ratio = 2 * fid / dfs_id
    mhz = interval["tsc_hz"] / (1_000_000 * ratio)
    valid = 80 <= mhz <= 125
    return dict(row, p0_ratio=ratio, status="read" if valid else "bclk_out_of_range", value=mhz if valid else None)


def core_ratio(point):
    result = {key: value for key, value in point.items() if key not in ("vid_code", "vid_candidate_v")}
    if "raw_word" not in point:
        return result
    word = int(point["raw_word"], 16)
    fid, dfs_id = word & 0xff, (word >> 8) & 0x3f
    valid = fid != 0 and dfs_id != 0 and word != 0xffffffffffffffff
    return dict(result, status="read" if valid else "invalid_fid_or_dfs_id",
                value=2 * fid / dfs_id if valid else None, fid=fid, dfs_id=dfs_id,
                measurement_kind="hardware_pstate_ratio")


def thread_clocks(info, transport, before, after, suspended, measure):
    window = measure(before, after, suspended)
    status = window["pair_status"]
    next_baseline = after if status in ("waiting_for_pair", "valid", "suspend_boundary") else None
    pair = (after,) if before is None or suspended else (before, after)
    common = dict(info, transport=transport, request_attempted=True, status=status,
                  pair=[{key: str(value) for key, value in point.items()} for point in pair])
    if "window_ns" in window:
        common["window_ns"] = str(window["window_ns"])
    effective = dict(common, status="read" if status == "valid" else status, value=window.get("effective_mhz"),
                     measurement_kind="interval_effective_frequency")
    # For this Zen+ profile compare the window's TSC rate to the archived
    # 3.7 GHz reference. Reject windows whose MPERF disagrees with that timebase.
    busy = dict(common, measurement_kind="active_frequency")
    if status == "valid":
        reference = window["tsc_reference_hz"]
        effective["tsc_hz"] = reference
        candidate = window["busy_candidate_mhz"]
        busy.update(reference_hz=reference, reference_origin="invariant_tsc_delta_over_monotonic_raw",
                    qualification_reference_hz=3700000000)
        if not 3.7e9 * 0.98 <= reference <= 3.7e9 * 1.02:
            busy["status"] = "reference_not_qualified"
        elif window["mperf_over_tsc"] > 1.01:
            busy["status"] = "mperf_exceeds_reference"
        elif candidate is None:
            busy["status"] = "zero_mperf_delta"
        elif candidate <= 0 or candidate > 6000:
            busy["status"] = "busy_frequency_out_of_range"
        else:
            busy.update(status="read", value=candidate)
        if wrapped := window.get("wrapped_counters"):
            if busy["status"] == "read":
                effective["wrapped_counters"] = wrapped
                busy["wrapped_counters"] = wrapped
            else:
                effective.update(status=busy["status"], value=None)
                next_baseline = None
    cpu = info["logical_cpu"]
    return next_baseline, {f"thread-effective/{cpu}": effective, f"thread-busy/{cpu}": busy}


class ThreadClockSampler:
    def __init__(self, cpus, stack):
        self.probe = counter_probe()
        self.cpus = cpus
        self.readers = {}
        self.reader_generations = {}
        self.errors = {}
        self.before = {}
        self.generation = None
        self.reference_cpu = min(cpus)
        self.previous_p0 = None
        try:
            self.perf = self.probe["perf_configuration"]()
            perf_error = None
        except (ValueError, OSError) as error:
            self.perf = None
            perf_error = (self.probe["error_record"](error) if isinstance(error, OSError)
                          else {"status": "unsupported_event_format", "error": str(error)})
        for cpu, info in cpus.items():
            if not info["aperfmperf_supported"]:
                self.errors[cpu] = {"status": "cpu_capability_absent", "request_attempted": False}
                continue
            errors = {}
            for transport in ("perf", "msr"):
                if transport == "perf" and self.perf is None:
                    errors["perf"] = perf_error
                    continue
                with ExitStack() as opened:
                    try:
                        reader = self.open_reader(cpu, transport, opened)
                    except OSError as error:
                        errors[transport] = self.probe["error_record"](error)
                        continue
                    resources = stack.enter_context(opened.pop_all())
                self.readers[cpu] = (transport, reader, errors, resources)
                self.reader_generations[cpu] = 1
                break
            else:
                self.errors[cpu] = dict(errors["msr"], transport_errors=errors, request_attempted=True)

    def open_reader(self, cpu, transport, resources):
        if transport == "perf":
            return self.probe["perf_reader"](*self.perf, cpu, resources)
        return self.probe["msr_reader"](cpu, resources)

    def recover_perf_reader(self, cpu, resources, errors):
        # CPU offlining can detach perf group members while the leader FD
        # remains open. Validate the replacement with an actual read.
        for transport, key in (("perf", "perf_reopen"), ("msr", "msr")):
            with ExitStack() as opened:
                stage = "open"
                try:
                    reader = self.open_reader(cpu, transport, opened)
                    stage = "counter_read"
                    after = self.probe["snapshot"](reader)
                except OSError as error:
                    errors[key] = dict(self.probe["error_record"](error), stage=stage)
                    continue
                resources.close()
                resources.enter_context(opened.pop_all())
                self.readers[cpu] = (transport, reader, errors, resources)
                self.reader_generations[cpu] += 1
                return transport, after
        return "perf", None

    def sample(self, generation):
        crossed = self.generation is not None and generation != self.generation
        self.generation = generation
        baseline, values = {}, {}
        p0 = p0_reference(self.reference_cpu)
        for cpu, info in self.cpus.items():
            epoch = {"suspend_generation": generation}
            if cpu in self.readers:
                transport, reader, errors, resources = self.readers[cpu]
                before = self.before.get(cpu)
                try:
                    after = self.probe["snapshot"](reader)
                except OSError as error:
                    after = None
                    status = dict(self.probe["error_record"](error), transport=transport,
                                  stage="counter_read", request_attempted=True)
                    if transport == "perf":
                        errors = {"perf": self.probe["error_record"](error) | {"stage": "counter_read"}}
                        transport, after = self.recover_perf_reader(cpu, resources, errors)
                        before = None
                    status["transport_errors"] = errors
                epoch["counter_reader_generation"] = self.reader_generations[cpu]
                if after is not None:
                    next_baseline, rows = thread_clocks(info, transport, before, after, crossed,
                                                         self.probe["measure"])
                    if next_baseline is not None:
                        baseline[cpu] = next_baseline
                    values.update({key: dict(row, **epoch, transport_errors=errors) for key, row in rows.items()})
                    continue
            else:
                status = self.errors[cpu]
            for channel in ("thread-effective", "thread-busy"):
                values[f"{channel}/{cpu}"] = dict(info, **epoch, **status)
        self.before = baseline
        bclk = bus_clock(values[f"thread-effective/{self.reference_cpu}"], None if crossed else self.previous_p0, p0)
        try:
            bclk["clocksource"] = text(CLOCKSOURCE)
        except OSError:
            bclk["clocksource"] = None
        self.previous_p0 = p0
        values["clock/bclk"] = bclk
        return values

    def reset(self):
        self.before.clear()
        self.previous_p0 = None


def dram_transfers(before, after, suspended=False, window_status=None):
    window_status = window_status or counter_probe()["window_status"]
    window = window_status(before, after, suspended)
    row = {"status": window["pair_status"], "request_attempted": True, "event_configs": DRAM_EVENTS,
           "bytes_per_request": 64, "measurement_kind": "df_requests_with_data_bandwidth"}
    row["pair"] = [{key: str(value) for key, value in sample.items()}
                   for sample in ((after,) if before is None or suspended else (before, after))]
    if "window_ns" in window:
        row["window_ns"] = str(window["window_ns"])
    if window["pair_status"] == "valid":
        counts = {key: after[key] - before[key] for key in DRAM_EVENTS}
        if min(counts.values()) < 0:
            row["status"] = "counter_decreased"
        else:
            bandwidth = 64 * sum(counts.values()) / window["window_ns"]  # decimal GB/s
            row.update(delta_counts={k: str(v) for k, v in counts.items()})
            if bandwidth <= 100:
                row.update(status="read", value=bandwidth)
            else:
                row["status"] = "bandwidth_out_of_range"
    direction = {"status": "directional_event_unqualified", "request_attempted": False, "event_configs": DRAM_EVENTS}
    return {"dram/total": row, "dram/read": direction, "dram/write": direction}


class DramTransferSampler:
    def __init__(self, cpus, stack, probe):
        self.probe = probe
        self.reader = None
        self.before = None
        self.generation = None
        self.cpu = None
        self.error = {"status": "endpoint_missing", "request_attempted": False}
        try:
            event_type = int(text(DF_PMU / "type"))
            cpumask = parse_cpu_list(text(DF_PMU / "cpumask"))
            if len(cpumask) != 1 or cpumask[0] not in cpus:
                self.error["status"] = "unexpected_df_pmu_topology"
                return
            self.cpu = cpumask[0]
            if (text(DF_PMU / "format/event") != "config:0-7,32-35,59-60"
                    or text(DF_PMU / "format/umask") != "config:8-15"):
                self.error["status"] = "unexpected_df_pmu_format"
                return
            with ExitStack() as opened:
                self.error["request_attempted"] = True
                self.reader = probe["perf_reader"](event_type, tuple(DRAM_EVENTS.values()), self.cpu, opened,
                                                   tuple(DRAM_EVENTS))
                stack.enter_context(opened.pop_all())
        except (OSError, ValueError) as error:
            self.error.update(probe["error_record"](error) if isinstance(error, OSError)
                              else {"status": "invalid_df_pmu_inventory"})

    def sample(self, generation):
        crossed = self.generation is not None and self.generation != generation
        self.generation = generation
        if self.reader is not None:
            try:
                after = self.probe["snapshot"](self.reader)
            except OSError as error:
                self.before = None
                self.error.update(self.probe["error_record"](error))
            else:
                values = dram_transfers(self.before, after, crossed, self.probe["window_status"])
                row = values["dram/total"]
                row["logical_cpu"] = self.cpu
                self.before = after if row["status"] in ("read", "waiting_for_pair", "suspend_boundary") else None
                return values
        direction = {"status": "directional_event_unqualified", "request_attempted": False, "event_configs": DRAM_EVENTS}
        return {"dram/total": dict(self.error, event_configs=DRAM_EVENTS),
                "dram/read": direction, "dram/write": direction}

    def reset(self):
        self.before = None


def emit(record):
    print(json.dumps(record, separators=(",", ":")), flush=True)


def read_svi2():
    record = {"stage": "svi2", "source": "amd_smn_read", "node": 0}
    try:
        fields = text(SVI2).split()
    except OSError as error:
        status = {errno.ENOENT: "endpoint_missing", errno.EACCES: "access_denied",
                  errno.EPERM: "access_denied"}.get(error.errno, "read_error")
        return {**record, "status": status, "errno": error.errno, "error": error.strerror}
    if len(fields) != 9 or fields[0] != "LHM-SVI2-RAW-1" or not all(
        re.fullmatch(r"[0-9a-f]{8}", fields[i]) for i in (4, 6, 8)
    ):
        return {**record, "status": "invalid_frame"}
    try:
        start, end, flags_rc, cpu_rc, soc_rc = [int(fields[i]) for i in (1, 2, 3, 5, 7)]
    except ValueError:
        return {**record, "status": "invalid_frame"}
    if not 0 < start <= end:
        return {**record, "status": "invalid_frame"}
    flags = int(fields[4], 16)
    result = {**record, "status": "captured", "start_monotonic_raw_ns": fields[1],
              "end_monotonic_raw_ns": fields[2], "flags": {"register": "0x5a008", "transport_rc": flags_rc,
              "raw_word": fields[4]}, "rails": []}
    for index, (rail, address, rc, raw) in enumerate((
        ("cpu", "0x5a00c", cpu_rc, fields[6]), ("soc", "0x5a010", soc_rc, fields[8])
    )):
        word = int(raw, 16)
        vid = (word >> 16) & 0xff
        if rc:
            status = "transport_read_error"
        elif flags_rc or flags == 0xffffffff:
            status = "plane_flags_unavailable"
        elif flags & (1 << index):
            status = "plane_disabled_by_candidate_flags"
        elif word in (0, 0xffffffff) or vid >= 248:
            status = "invalid_or_unqualified_word"
        else:
            status = "requires_live_reference"
        result["rails"].append({"rail": rail, "register": address, "raw_word": raw, "transport_rc": rc,
                                "voltage_status": status, "voltage_code": vid,
                                "voltage_candidate_v": (248 - vid) / 160 if status == "requires_live_reference" else None,
                                "current_code": word & 0xff if rc == 0 else None,
                                "current_status": "board_scale_unverified" if status == "requires_live_reference" else status,
                                "power_status": "no_confirmed_voltage_and_current_pair"})
    return result


def open_status(error):
    return {errno.ENOENT: "endpoint_missing", errno.EACCES: "access_denied",
            errno.EPERM: "access_denied"}.get(error.errno, "read_error")


def decode_desktop_pm_table(payload, pm_id, pm_id_reply, transfer_status):
    if transfer_status != "desktop_transfer_populated_buffer":
        return {"status": transfer_status}
    if pm_id_reply != 1:
        return {"status": "pm_id_read_failed"}
    if pm_id != 0x002B0000:
        return {"status": "unsupported_pm_id" if pm_id else "pm_id_zero"}

    values = {}
    # HWiNFO 8.30.5800, exact PM ID branch, RVAs 0x53e54–0x544e6.
    for name, unit, limit_index, value_index in (("ppt", "W", 0, 1), ("tdc", "A", 2, 3), ("edc", "A", 4, 6)):
        raw_limit = payload[4 * limit_index:4 * (limit_index + 1)]
        raw_value = payload[4 * value_index:4 * (value_index + 1)]
        limit, = struct.unpack("<f", raw_limit)
        value, = struct.unpack("<f", raw_value)
        limit = limit if math.isfinite(limit) and limit > 0 else None
        value = value if math.isfinite(value) and value >= 0 else None
        reading = {"value": value, "raw_value": value, "limit": limit, "unit": unit,
                   "word_index": value_index, "limit_word_index": limit_index,
                   "raw_le": raw_value.hex(), "limit_raw_le": raw_limit.hex(), "percent": None}
        if value is not None and limit is not None:
            if name == "edc":
                reading["value"] = min(value, limit)
            reading["percent"] = 100.0 * reading["value"] / limit
        values[name] = reading
    status = "decoded" if all(reading["percent"] is not None for reading in values.values()) else "invalid_pm_fields"
    return {"status": status, "layout": "hwinfo_8.30.5800_0x002b0000", "values": values}


def live_pm_measurements(evidence):
    detail = {"transport_stage": "desktop_pm_live", "request_attempted": False}
    status = "invalid_live_frame"
    decoded = {}
    try:
        response = LIVE_PM_ENDPOINT.read_text(encoding="ascii").strip()
        detail["request_attempted"] = True
    except OSError as error:
        status = open_status(error)
        detail["errno"] = error.errno
    except UnicodeError:
        detail["request_attempted"] = True
    else:
        frame = re.fullmatch(r"status=read pm_id=(0x[0-9a-f]{8}) reply=0x1 base=(0x[0-9a-f]+)"
                             r" payload_hex=([0-9a-f]{1304})", response)
        error = re.fullmatch(r"status=([a-z_]+)(.*)", response)
        if frame:
            payload = bytes.fromhex(frame[3])
            pm_id = int(frame[1], 16)
            detail.update(pm_id=frame[1], reply="0x1", base=frame[2], payload_bytes=len(payload),
                          payload_sha256=hashlib.sha256(payload).hexdigest())
            evidence.update(payload_hex=frame[3], payload_nonzero_bytes=len(payload) - payload.count(0))
            if any(payload):
                decoded = decode_desktop_pm_table(payload, pm_id, 1, "desktop_transfer_populated_buffer")
                status = "read" if "values" in decoded else decoded["status"]
            else:
                status = "zero_filled_payload"
        elif error and error[1] != "read":
            status = error[1]
            detail.update(re.findall(r"\b(pm_id|reply|base|firmware)=(0x[0-9a-f]+)\b", error[2]))

    evidence.update(status=status, **detail)
    if decoded:
        evidence["decode"] = decoded
    rows = {}
    for name in ("ppt", "tdc", "edc"):
        reading = decoded.get("values", {}).get(name)
        if reading is None:
            for suffix in ("", "-limit", "-percent"):
                rows[f"pm/{name}{suffix}"] = dict(detail, status=status)
            continue
        fields = dict(detail, layout=decoded["layout"])
        value, limit, ratio = (reading[field] for field in ("value", "limit", "percent"))
        rows[f"pm/{name}"] = dict(fields, status="read" if value is not None else "invalid_field", value=value,
                                  raw_value=reading["raw_value"], raw_le=reading["raw_le"],
                                  word_index=reading["word_index"], measurement_kind="firmware_telemetry")
        rows[f"pm/{name}-limit"] = dict(fields, status="read" if limit is not None else "invalid_field", value=limit,
                                        raw_le=reading["limit_raw_le"], word_index=reading["limit_word_index"],
                                        measurement_kind="firmware_limit")
        rows[f"pm/{name}-percent"] = dict(fields, status="read" if ratio is not None else "invalid_value_or_active_limit",
                                          value=ratio, value_word_index=reading["word_index"],
                                          limit_word_index=reading["limit_word_index"], value_raw_le=reading["raw_le"],
                                          limit_raw_le=reading["limit_raw_le"], measurement_kind="derived_limit_percentage")
    for field, (index, scale, minimum, maximum) in LIVE_PM_CLOCKS.items():
        row = dict(detail, status=status, word_index=index, scale=scale, encoding="float32_le",
                   layout="pinnacle_0x002b0000_experimental")
        if status == "read":
            raw = payload[4 * index:4 * (index + 1)]
            value = struct.unpack("<f", raw)[0] * scale
            valid = math.isfinite(value) and minimum <= value <= maximum
            row.update(raw_le=raw.hex(), status="read" if valid else "invalid_field",
                       value=value if valid else None)
        if field.startswith("l3-clock/"):
            row.update(measurement_kind="l3_cclk_proxy", hwinfo_rva="0x2af2fb",
                       effective_window="not_established")
        rows[f"pm/{field}"] = row
    indices = list(range(104, 112))
    active = dict(detail, status=status, layout="pinnacle_0x002b0000_experimental",
                  measurement_kind="average_active_physical_cores", encoding="float32_le",
                  word_indices=indices, input_unit="percent_c0")
    if status == "read":
        raw = payload[4 * indices[0]:4 * (indices[-1] + 1)]
        active["raw_le"] = raw.hex()
        residency = struct.unpack("<8f", raw)
        if all(math.isfinite(percent) and 0 <= percent <= 100 for percent in residency):
            active.update(value=sum(residency) / 100, c0_percent_by_slot=residency)
        else:
            active["status"] = "invalid_c0_residency"
    rows["pm/active-cores"] = active
    return rows


def pm_measurements(enabled, evidence=None):
    keys = [*PM_FIELDS, "ppt-percent", "tdc-percent", "edc-percent"]
    status = "transport_not_enabled"
    detail = {}
    attempted = False
    if enabled:
        if evidence is not None:
            evidence["provider_attributes"] = {}
        stage = "provider_codename"
        try:
            # The optional provider may send SMU commands when its binary attribute is read.
            detail["provider_codename"] = text(PM_DIRECTORY / "codename")
            if detail["provider_codename"] != "10":
                status = "provider_cpu_mismatch"
            else:
                for field, attribute, length in (("provider_table_version", "pm_table_version", 4),
                                                   ("provider_table_size", "pm_table_size", 8)):
                    try:
                        raw = (PM_DIRECTORY / attribute).read_bytes()
                        detail[field] = int.from_bytes(raw, "little") if len(raw) == length else None
                        attribute_result = {"status": "read" if len(raw) == length else "unexpected_length",
                                            "bytes": len(raw), "raw_le": raw[:length].hex()}
                    except OSError as error:
                        detail[field] = None
                        attribute_result = {"status": open_status(error), "errno": error.errno}
                    if evidence is not None:
                        evidence["provider_attributes"][attribute] = attribute_result
                stage = "pm_table_open"
                fd = os.open(PM_DIRECTORY / "pm_table", os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
                try:
                    stage = "pm_table_read"
                    attempted = True
                    started = time.monotonic_ns()
                    payload = os.pread(fd, PM_SIZE + 1, 0)
                    if evidence is not None:
                        evidence["read_elapsed_ns"] = str(time.monotonic_ns() - started)
                finally:
                    os.close(fd)
                stage = "pm_table_payload"
                detail.update(payload_bytes=len(payload), expected_payload_bytes=PM_SIZE)
                if evidence is not None:
                    evidence["payload_hex"] = payload.hex()
                    evidence["payload_nonzero_bytes"] = len(payload) - payload.count(0)
                if not payload:
                    status = "empty_provider_response"
                elif len(payload) != PM_SIZE:
                    status = "payload_size_mismatch"
                else:
                    detail["payload_sha256"] = hashlib.sha256(payload).hexdigest()
                    status = "read" if any(payload) else "zero_filled_payload"
        except OSError as error:
            status = open_status(error)
            detail.update(errno=error.errno, error=error.strerror)
        detail["transport_stage"] = stage
    if evidence is not None:
        evidence.update(status=status, request_attempted=attempted, **detail)
    if status != "read":
        return {f"pm/{key}": {"status": status, "request_attempted": attempted, **detail} for key in keys}

    detail.update(layout=PM_LAYOUT, request_attempted=True)
    result = {}
    for key, index in PM_FIELDS.items():
        offset = 4 * index
        value = struct.unpack_from("<f", payload, offset)[0]
        limit = key.endswith("-limit")
        valid = math.isfinite(value) and value >= 0 and (value > 0 or not (limit or key == "memory-fabric-clock"))
        kind = "firmware_limit" if limit else "firmware_telemetry"
        if key == "edc":
            kind = "raw_edc_candidate"
        result[f"pm/{key}"] = {"status": "read" if valid else "invalid_field",
                                "value": value if valid else None, "raw_le": payload[offset:offset + 4].hex(),
                                "measurement_kind": kind, "word_index": index, **detail}
    result["pm/edc"]["unresolved_word5_raw_le"] = payload[20:24].hex()
    for key in ("ppt", "tdc", "edc"):
        numerator_entry, limit_entry = result[f"pm/{key}"], result[f"pm/{key}-limit"]
        numerator, limit = numerator_entry["value"], limit_entry["value"]
        valid = numerator is not None and limit is not None
        result[f"pm/{key}-percent"] = {"status": "read" if valid else "invalid_value_or_active_limit",
            "value": 100.0 * numerator / limit if valid else None, "value_field": numerator, "limit_field": limit,
            "measurement_kind": "raw_edc_limit_ratio" if key == "edc" else "derived_limit_percentage",
            "value_word_index": numerator_entry["word_index"], "limit_word_index": limit_entry["word_index"],
            "value_raw_le": numerator_entry["raw_le"], "limit_raw_le": limit_entry["raw_le"], **detail}
    return result


def svi_measurements(enabled, evidence=None):
    snapshot = read_svi2() if enabled else {"status": "transport_not_enabled"}
    if evidence is not None:
        evidence.update(snapshot)
    if snapshot["status"] != "captured":
        return {f"svi2/{rail}-{metric}": snapshot for rail in ("cpu", "soc")
                for metric in ("voltage", "current", "power")}
    result = {}
    for rail in snapshot["rails"]:
        scope = rail["rail"]
        voltage = rail["voltage_candidate_v"]
        # Historic k10temp normalizations, retained here as explicit estimates.
        scale = 1.0 if scope == "cpu" else 0.25
        current = rail["current_code"] * scale if voltage is not None else None
        fields = (("voltage", voltage, "supply_voltage_telemetry"), ("current", current, "estimated_supply_current"),
                  ("power", voltage * current if current is not None else None, "calculated_supply_power"))
        evidence = {"register": rail["register"], "raw_word": rail["raw_word"], "current_code": rail["current_code"],
                    "voltage_code": rail["voltage_code"], "transport_rc": rail["transport_rc"], "flags": snapshot["flags"],
                    "current_scale_a_per_lsb": scale, "current_scale_origin": "historical_k10temp_uncalibrated"}
        for name, value, kind in fields:
            result[f"svi2/{scope}-{name}"] = {**evidence, "status": "read" if value is not None else rail["voltage_status"],
                                              "value": value, "measurement_kind": kind,
                                              "voltage_input_v": voltage, "current_input_a": current}
    return result


def publish_frames(cpus, boot, args):
    if os.geteuid() != 0:
        raise PermissionError(errno.EACCES, "live publication requires administrative access to the read-only endpoints")
    primaries = [info for info in cpus.values() if info["smt_index"] == 0]
    if {info["core"] for info in primaries} != set(range(8)):
        raise ValueError("expected eight unique physical core indices for publication")
    PUBLICATION.mkdir(mode=0o755, exist_ok=True)
    directory = PUBLICATION.lstat()
    if not stat.S_ISDIR(directory.st_mode) or directory.st_uid != 0 or directory.st_mode & 0o022:
        raise PermissionError(errno.EACCES, "live publication directory must be owned and writable only by root")
    with (PUBLICATION / "publisher.lock").open("a", encoding="ascii") as lock, ExitStack() as counters:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        clocks = ThreadClockSampler(cpus, counters) if args.live_pm_table else None
        dram = DramTransferSampler(cpus, counters, clocks.probe) if clocks is not None else None
        sequence = 0
        while True:
            started = time.monotonic_ns()
            generation = int(text(SUSPENDS))
            values = {}
            for info in primaries:
                point = read_word(info["logical_cpu"])
                values[f"core/{info['core']}"] = {**info, **point, "value": point.get("vid_candidate_v"),
                                                  "measurement_kind": "voltage_request"}
                values[f"ratio/{info['core']}"] = dict(info, **core_ratio(point))
            if clocks is not None:
                values.update(clocks.sample(generation))
                values.update(dram.sample(generation))
            keep_evidence = args.publish_evidence or args.live_pm_table
            svi_evidence = {} if keep_evidence else None
            pm_evidence = {} if keep_evidence else None
            values.update(svi_measurements(args.svi2, svi_evidence))
            values.update(live_pm_measurements(pm_evidence) if args.live_pm_table
                          else pm_measurements(args.pm_table, pm_evidence))
            crossed_suspend = generation != int(text(SUSPENDS))
            if not crossed_suspend:
                frame = {"version": 1, "profile": PROFILE, "bootId": boot, "monotonicNs": str(started),
                         "suspendCount": generation, "values": values}
                if args.live_pm_table:
                    frame.update(publisher="pinnacle-power-service", pm=pm_evidence, svi2=svi_evidence)
                pending = None
                try:
                    with tempfile.NamedTemporaryFile(mode="w", encoding="ascii", prefix=".frame.",
                                                     dir=PUBLICATION, delete=False) as output:
                        pending = Path(output.name)
                        json.dump(frame, output, separators=(",", ":"), allow_nan=False)
                        os.fchmod(output.fileno(), 0o644)
                    pending.replace(PUBLICATION / "frame.json")
                finally:
                    if pending is not None:
                        pending.unlink(missing_ok=True)
                if args.publish_evidence:
                    emit({"stage": "publication", "status": "published", "sequence": sequence,
                          "sampled_at": datetime.now(timezone.utc).isoformat(),
                          "frame": frame, "svi2": svi_evidence, "pm": pm_evidence})
            elif args.publish_evidence:
                emit({"stage": "publication", "status": "suspend_boundary", "sequence": sequence})
            if clocks is not None and crossed_suspend:
                clocks.reset()
                dram.reset()
            sequence += 1
            if args.publish_evidence and sequence >= args.samples:
                break
            time.sleep(max(0, args.interval - (time.monotonic_ns() - started) / 1_000_000_000))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--samples", type=int, default=85)
    parser.add_argument("--interval", type=float, default=1.0)
    parser.add_argument("--svi2", action="store_true", help="also read the qualified Pinnacle Ridge SVI2 research module")
    parser.add_argument("--publish", action="store_true", help="publish live experimental data for LHM until interrupted")
    parser.add_argument("--publish-evidence", action="store_true",
                        help="emit raw publication evidence as JSONL and stop after --samples sweeps")
    table = parser.add_mutually_exclusive_group()
    table.add_argument("--pm-table", action="store_true", help="opt in to the external ryzen_smu PM Table provider")
    table.add_argument("--live-pm-table", action="store_true", help="use the qualified desktop SMU endpoint")
    parser.add_argument("--check-profile", action="store_true", help="check hardware and kernel without opening reading interfaces")
    args = parser.parse_args()
    if not 1 <= args.samples <= 180 or not 0.5 <= args.interval <= 5:
        parser.error("use 1–180 sweeps and a 0.5–5 s interval")
    if (args.pm_table or args.live_pm_table) and not args.publish:
        parser.error("the optional PM Table provider is used only in publication mode")
    if args.publish_evidence and not args.publish:
        parser.error("--publish-evidence requires --publish")
    if args.check_profile and (args.publish or args.svi2):
        parser.error("--check-profile cannot be combined with live reading")
    if args.publish and args.interval > 1:
        parser.error("publication requires a polling interval at most one second")
    dmi = SYS / "class/dmi/id"
    identity = None
    signature = None
    try:
        identity = tuple(text(dmi / key) for key in ("board_vendor", "board_name", "bios_version"))
        signature = text(Path("/proc/version_signature"))
        if identity != ("ASUSTeK COMPUTER INC.", "ROG STRIX B350-F GAMING", "6203"):
            emit({"stage": "cpu_profile", "status": "profile_not_matched", "request_attempted": False,
                  "dmi": identity, "kernel_signature": signature})
            return 2
        if signature not in KERNELS:
            emit({"stage": "kernel_profile", "status": "kernel_signature_not_qualified", "request_attempted": False,
                  "dmi": identity, "kernel_signature": signature})
            return 2
        cpus = topology(text(CPUINFO), SYS / "devices/system/cpu")
        boot = text(BOOT)
    except (OSError, ValueError, KeyError) as error:
        emit({"stage": "inventory", "status": "platform_or_topology_rejected", "request_attempted": False,
              "dmi": identity, "kernel_signature": signature,
              "errno": getattr(error, "errno", None), "error": str(error)})
        return 2
    emit({"stage": "inventory", "status": "matched_for_research", "dmi": identity,
          "kernel_signature": signature, "boot_id": boot, "cpus": list(cpus.values()),
          "format_revision": 1, "measurement_kind": "voltage_request", "source": "linux_msr",
          "register": f"{VID_MSR:#x}", "bits": "21:14", "unit": "V",
          "svi2_rails": "research_probe_requested" if args.svi2 else "research_probe_not_requested",
          "ppt_tdc_edc": "smu_profile_and_payload_not_qualified"})
    if args.check_profile:
        return 0
    if args.publish:
        try:
            publish_frames(cpus, boot, args)
        except KeyboardInterrupt:
            return 0
        except (OSError, ValueError) as error:
            emit({"stage": "publication", "status": open_status(error) if isinstance(error, OSError) else "invalid_topology",
                  "errno": getattr(error, "errno", None), "error": str(error)})
            return 3
        return 0
    valid_total = 0
    for sequence in range(args.samples):
        started = time.monotonic()
        records = []
        rails = None
        try:
            before = int(text(SUSPENDS))
            for cpu, info in cpus.items():
                point = read_word(cpu)
                records.append({**info, **point, "sequence": sequence,
                                "monotonic_raw_ns": str(time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)),
                                "sampled_at": datetime.now(timezone.utc).isoformat()})
            if args.svi2:
                rails = {**read_svi2(), "sequence": sequence, "sampled_at": datetime.now(timezone.utc).isoformat()}
            after = int(text(SUSPENDS))
        except (OSError, ValueError) as error:
            emit({"stage": "sweep", "status": "suspend_generation_unavailable", "sequence": sequence,
                  "errno": getattr(error, "errno", None), "error": str(error), "samples": records})
            return 3
        if before != after:
            emit({"stage": "sweep", "status": "suspend_boundary", "sequence": sequence,
                  "suspend_before": before, "suspend_after": after, "samples": records, "svi2": rails})
        else:
            for record in records:
                emit(record)
            if rails is not None:
                emit(rails)
            valid = sum(record["status"] == "read" for record in records)
            valid_total += valid
            emit({"stage": "sweep", "status": "captured", "sequence": sequence, "suspend_count": after,
                  "candidate_reads": valid, "valid_primary_cores": sum(
                      record["status"] == "read" and record["smt_index"] == 0 for record in records)})
        if sequence + 1 < args.samples:
            time.sleep(max(0, args.interval - (time.monotonic() - started)))
    return 0 if valid_total else 3


if __name__ == "__main__":
    sys.exit(main())
