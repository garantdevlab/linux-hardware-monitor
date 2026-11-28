#!/usr/bin/env python3
"""Collect read-only APERF/MPERF evidence through available kernel interfaces."""

import argparse
from contextlib import ExitStack
import ctypes
import errno
import fcntl
import json
import os
from pathlib import Path
import platform
import re
import stat
import struct
import sys
import time

CPU = Path("/sys/devices/system/cpu")
PMU = Path("/sys/bus/event_source/devices/msr")
SUSPEND_COUNT = Path("/sys/power/suspend_stats/success")
PERF_EVENT_OPEN_X86_64 = 298
PERF_TOTAL_TIME_AND_GROUP = 1 | 2 | 8
PERF_FLAG_FD_CLOEXEC = 8
PERF_EVENT_IOC_ENABLE = 0x2400
PERF_IOC_FLAG_GROUP = 1
MSR_COUNTERS = {"aperf": 0xE8, "mperf": 0xE7, "tsc": 0x10}
PERF_COUNTER_MODULUS = 1 << 64


def topology(generic=False, native_msr=False):
    dmi = Path("/sys/class/dmi/id")
    if platform.machine() != "x86_64":
        raise ValueError("x86_64 is required for the Linux MSR counters")
    if not generic and [
        (dmi / name).read_text().strip() for name in ("board_vendor", "board_name", "bios_version")
    ] != ["ASUSTeK COMPUTER INC.", "ROG STRIX B350-F GAMING", "6203"]:
        raise ValueError("board, BIOS or architecture did not match the qualification stand")
    if not generic and Path("/proc/version_signature").read_text().strip() not in {
        "Ubuntu 7.0.0-43.43-generic 7.0.14", "Ubuntu 7.0.0-44.44-generic 7.0.14"
    }:
        raise ValueError("kernel signature did not match the qualification stand")
    result = {}
    allowed = os.sched_getaffinity(0) if generic else None
    for block in Path("/proc/cpuinfo").read_text().strip().split("\n\n"):
        fields = dict(tuple(part.strip() for part in line.split(":", 1))
                      for line in block.splitlines() if ":" in line)
        flags = fields["flags"].split()
        cpu = int(fields["processor"])
        if generic and cpu not in allowed:
            continue
        if not generic and ([fields[name] for name in ("vendor_id", "cpu family", "model", "stepping")] != [
            "AuthenticAMD", "23", "8", "2"
        ] or "hypervisor" in flags):
            raise ValueError("CPUID or APERF/MPERF feature did not match")
        if "aperfmperf" not in flags:
            raise ValueError("the CPU did not advertise APERF/MPERF")
        if native_msr and ("msr" not in flags or "hypervisor" in flags):
            raise ValueError("direct MSR reads require a native CPU with MSR support")
        path = CPU / f"cpu{cpu}" / "topology"
        identity = {}
        for label, name in (("package", "physical_package_id"), ("core", "core_id"),
                            ("die", "die_id"), ("thread_siblings_list", "thread_siblings_list")):
            try:
                value = (path / name).read_text().strip()
                identity[label] = value if label == "thread_siblings_list" else int(value)
            except (OSError, ValueError):
                if not generic:
                    raise
                identity[label] = None
        result[cpu] = {**identity, "rdpru_flag": "rdpru" in flags}
    if not result:
        raise ValueError("no eligible logical CPUs")
    return result


def perf_reader(event_type, configs, cpu, stack, names=tuple(MSR_COUNTERS), trace=None):
    if not configs or len(names) != len(configs):
        raise ValueError("perf group needs one name for each event")
    libc = ctypes.CDLL(None, use_errno=True)
    libc.syscall.restype = ctypes.c_long
    leader = -1
    for name, config in zip(names, configs):
        disabled = int(leader == -1)
        attr = struct.pack("=IIQQQQQIIQ", event_type, 64, config, 0, 0, PERF_TOTAL_TIME_AND_GROUP,
                           disabled, 0, 0, 0)
        fd = libc.syscall(ctypes.c_long(PERF_EVENT_OPEN_X86_64), ctypes.c_char_p(attr), -1, cpu,
                          leader, PERF_FLAG_FD_CLOEXEC)
        error = ctypes.get_errno() if fd < 0 else None
        if trace:
            trace({"stage": "perf_event_open", "logical_cpu": cpu, "event": name,
                   "type": event_type, "attr_size": len(attr), "config": config, "pid": -1,
                   "group_fd": leader, "flags": PERF_FLAG_FD_CLOEXEC, "disabled": disabled,
                   "read_format": PERF_TOTAL_TIME_AND_GROUP, "fd": fd, "syscall_errno": error})
        if fd < 0:
            raise OSError(error, os.strerror(error))
        stack.callback(os.close, fd)
        if leader == -1:
            leader = fd
    try:
        result = fcntl.ioctl(leader, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP)
    except OSError as error:
        if trace:
            trace({"stage": "perf_group_enable", "logical_cpu": cpu, "fd": leader,
                   "result": -1, "syscall_errno": error.errno})
        raise
    if trace:
        trace({"stage": "perf_group_enable", "logical_cpu": cpu, "fd": leader,
               "result": result, "syscall_errno": None})
    layout = struct.Struct(f"={3 + len(names)}Q")

    def read_evidence(result, count, syscall_errno=None):
        evidence = {"read_result": result, "expected_bytes": layout.size, "events": count,
                    "expected_events": len(names), "syscall_errno": syscall_errno}
        if trace:
            trace({"stage": "perf_group_read", "logical_cpu": cpu, "fd": leader,
                   "unix_ns": time.time_ns(), "monotonic_ns": time.monotonic_ns(), **evidence})
        return evidence

    def read():
        try:
            raw = os.read(leader, layout.size)
        except OSError as error:
            error.perf_group_read = read_evidence(-1, None, error.errno)
            raise
        if len(raw) != layout.size:
            error = OSError(errno.EIO, "short perf group read")
            count = struct.unpack_from("=Q", raw)[0] if len(raw) >= 8 else None
            error.perf_group_read = read_evidence(len(raw), count)
            raise error
        count, enabled, running, *values = layout.unpack(raw)
        if count != len(names):
            error = OSError(errno.EIO, "wrong perf group size")
            error.perf_group_read = read_evidence(len(raw), count)
            raise error
        if trace:
            read_evidence(len(raw), count)
        return {**dict(zip(names, values)),
                "time_enabled_ns": enabled, "time_running_ns": running}

    return read


def msr_reader(cpu, stack):
    fd = os.open(f"/dev/cpu/{cpu}/msr", os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    stack.callback(os.close, fd)
    if not stat.S_ISCHR(os.fstat(fd).st_mode):
        raise OSError(errno.ENODEV, "not an MSR character device")

    def read():
        counters = {}
        for key, register in MSR_COUNTERS.items():
            raw = os.pread(fd, 8, register)
            if len(raw) != 8:
                raise OSError(errno.EIO, f"short MSR read at {register:#x}")
            counters[key] = int.from_bytes(raw, "little")
        return counters

    return read


def perf_configuration():
    event_type = int((PMU / "type").read_text())
    aliases = [(PMU / "events" / name).read_text().strip() for name in MSR_COUNTERS]
    if not all(re.fullmatch(r"event=0x[0-9a-fA-F]+", alias) for alias in aliases):
        raise ValueError("unsupported MSR PMU alias format")
    return event_type, [int(alias.split("=")[1], 16) for alias in aliases]


def stamp():
    try:
        count = int(SUSPEND_COUNT.read_text())
    except (OSError, ValueError):
        count = None
    start = time.monotonic_ns()
    boot = time.clock_gettime_ns(time.CLOCK_BOOTTIME)
    end = time.monotonic_ns()
    offset = boot - (start + end) // 2 if end - start < 100_000 else None
    return offset, count


def resumed(before, after):
    if before[0] is not None and after[0] is not None:
        return abs(after[0] - before[0]) >= 1_000_000
    return before[1] is not None and after[1] is not None and before[1] != after[1]


def snapshot(reader):
    start = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
    counters = reader()
    when = time.time_ns()
    end = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
    return {**counters, "monotonic_raw_ns": (start + end) // 2, "unix_ns": when, "read_span_ns": end - start}


def window_status(before, after, suspended):
    if suspended:
        return {"pair_status": "suspend_boundary"}
    if before is None:
        return {"pair_status": "waiting_for_pair"}
    window = after["monotonic_raw_ns"] - before["monotonic_raw_ns"]
    result = {"window_ns": window}
    if not 10_000_000 <= window <= 20_000_000_000:
        return {**result, "pair_status": "window_out_of_range"}
    if max(before["read_span_ns"], after["read_span_ns"]) > 1_000_000:
        return {**result, "pair_status": "sample_bracket_too_wide"}
    if "time_enabled_ns" in before:
        enabled = after["time_enabled_ns"] - before["time_enabled_ns"]
        running = after["time_running_ns"] - before["time_running_ns"]
        if enabled != running or not 0.98 * window <= enabled <= 1.02 * window:
            return {**result, "pair_status": "perf_group_not_continuous"}
    return {**result, "pair_status": "valid"}


def measure(before, after, suspended):
    result = window_status(before, after, suspended)
    if result["pair_status"] != "valid":
        return result
    window = result["window_ns"]
    aperf, mperf, tsc = [after[k] - before[k] for k in MSR_COUNTERS]
    wrapped = [name for name, delta in (("aperf", aperf), ("mperf", mperf)) if delta < 0]
    if tsc < 0:
        return {**result, "pair_status": "counter_decreased"}
    if wrapped:
        # perf exports cumulative counts as u64. Only the perf group's
        # continuous enabled/running time qualifies a modular subtraction.
        if "time_enabled_ns" not in before:
            return {**result, "pair_status": "counter_decreased"}
        aperf %= PERF_COUNTER_MODULUS
        mperf %= PERF_COUNTER_MODULUS
        if not 0 < min(aperf, mperf) or max(aperf, mperf) > 10 * window:
            return {**result, "pair_status": "counter_decreased"}
    if tsc == 0 or max(aperf, mperf, tsc) > 10 * window:
        return {**result, "pair_status": "counter_delta_out_of_range"}
    if mperf == 0 and aperf != 0:
        return {**result, "pair_status": "zero_mperf_with_aperf_activity"}
    if wrapped:
        result["wrapped_counters"] = wrapped
    return {**result, "pair_status": "valid", "effective_mhz": 1000 * aperf / window,
            "tsc_reference_hz": tsc * 1_000_000_000 / window,
            "mperf_over_tsc": mperf / tsc,
            "busy_candidate_mhz": 1000 * aperf * tsc / (window * mperf) if mperf else None,
            "busy_status": "requires_reference_comparison" if mperf else "zero_mperf_delta"}


def emit(record):
    print(json.dumps(record, separators=(",", ":")), flush=True)


def error_record(error):
    record = {"status": "access_denied" if error.errno in (errno.EACCES, errno.EPERM)
              else "endpoint_missing" if error.errno in (errno.ENOENT, errno.ENODEV)
              else "read_or_open_failed", "errno": error.errno, "error": str(error)}
    if hasattr(error, "perf_group_read"):
        record["perf_group_read"] = error.perf_group_read
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--transport", choices=("perf", "msr"), default="perf")
    parser.add_argument("--samples", type=int, default=10)
    parser.add_argument("--interval", type=float, default=1.0)
    parser.add_argument("--generic", action="store_true", help="discover the advertised x86_64 counters")
    parser.add_argument("--trace-perf", action="store_true", help="record perf opens and raw group read results")
    args = parser.parse_args()
    if not 2 <= args.samples <= 600 or not 0.1 <= args.interval <= 10:
        parser.error("use 2 to 600 snapshots and an interval between 0.1 and 10 seconds")
    try:
        cpus = topology(args.generic, args.transport == "msr")
    except (OSError, KeyError, ValueError) as error:
        emit({"stage": "profile", "status": "profile_not_matched", "error": str(error)})
        return 2
    expected = len(cpus) if args.generic else 16
    emit({"stage": "inventory", "transport": args.transport, "expected_logical_cpus": expected,
          "kernel": platform.release(), "bios": None if args.generic else "6203", "decoder_revision": 1,
          "boot_id": Path("/proc/sys/kernel/random/boot_id").read_text().strip(), "cpus": cpus})
    if args.transport == "perf":
        try:
            event_type, configs = perf_configuration()
        except OSError as error:
            emit({"stage": "event_alias", **error_record(error)})
            return 3
        except ValueError as error:
            emit({"stage": "event_alias", "status": "unsupported_event_format", "error": str(error)})
            return 3
    with ExitStack() as stack:
        readers = {}
        for cpu in cpus:
            with ExitStack() as opened:
                try:
                    readers[cpu] = (perf_reader(event_type, configs, cpu, opened, trace=emit if args.trace_perf else None)
                                    if args.transport == "perf"
                                    else msr_reader(cpu, opened))
                except OSError as error:
                    emit({"stage": "open", "logical_cpu": cpu, **error_record(error)})
                    continue
                stack.enter_context(opened.pop_all())
        if not readers:
            return 3

        previous = {}
        prior_epoch = stamp()
        for sequence in range(args.samples):
            start = time.monotonic()
            before_epoch = stamp()
            current = {}
            for cpu, reader in readers.items():
                try:
                    current[cpu] = snapshot(reader)
                except OSError as error:
                    emit({"stage": "read", "logical_cpu": cpu, "sequence": sequence, **error_record(error)})
            epoch = stamp()
            crossed_during_sweep = resumed(before_epoch, epoch)
            crossed = resumed(prior_epoch, before_epoch) or crossed_during_sweep
            valid_count = 0
            next_baselines = {}
            for cpu, after in current.items():
                before = previous.get(cpu)
                window = measure(before, after, crossed)
                status = window["pair_status"]
                valid_count += status == "valid"
                if not crossed_during_sweep and (status in ("valid", "waiting_for_pair") or crossed):
                    next_baselines[cpu] = after
                emit({"stage": "pair", "sequence": sequence, "logical_cpu": cpu, **cpus[cpu], **window,
                      "transport": args.transport, "suspend_count": epoch[1],
                      "pair": [{k: str(v) for k, v in sample.items()}
                               for sample in ((after,) if before is None or crossed else (before, after))]})
            emit({"stage": "sweep", "sequence": sequence, "valid_pairs": valid_count,
                  "expected_logical_cpus": expected, "suspend_boundary": crossed,
                  "sweep_crossed_suspend": crossed_during_sweep})
            previous, prior_epoch = next_baselines, epoch
            if sequence + 1 < args.samples:
                time.sleep(max(0, args.interval - (time.monotonic() - start)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
