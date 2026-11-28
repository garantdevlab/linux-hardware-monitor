#!/usr/bin/python3
"""Own the Vermeer PM Table session and publish complete frames for the monitor."""

import argparse
import base64
import json
import math
import os
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import tempfile
import time
import uuid

from gi.repository import Gio, GLib, GLibUnix

RELEASE = "7.0.0-43-generic"
MODULE = "ryzen_smu_rsmu_continuous"
PCI = Path("/sys/bus/pci/devices/0000:00:00.0")
RUNTIME = Path("/run/lhm-rsmu-diagnostic")
FCH_READER = "/usr/local/libexec/linux-hw-monitor/rsmu/lhm-fch-read"
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
SUSPENDS = Path("/sys/power/suspend_stats/success")
EXPECTED_TABLE_ID = 0x00380805
PM_BASE = 0xBC68A000
FRAME_BYTES = 0x8F0
DMA_BYTES = 0x1BB0
CORE_LABELS = [None, *range(1, 16)]
INTERVALS = {str(ms).encode(): ms for ms in (500, 1000, 2000, 5000)}
MS = 1_000_000
LOGIN = "org.freedesktop.login1"
LOGIN_PATH = "/org/freedesktop/login1"
MANAGER = "org.freedesktop.login1.Manager"


def log(event, **fields):
    print(json.dumps({"event": event, "monotonicNs": str(time.monotonic_ns()), **fields},
                     separators=(",", ":")), flush=True)


def read_value(path):
    return path.read_text(encoding="ascii").strip()


def read_fields(path):
    fields = {}
    for line in read_value(path).splitlines():
        key, separator, value = line.partition("=")
        if not key or not separator or key in fields:
            raise ValueError(f"invalid sysfs result field: {line!r}")
        fields[key] = value
    return fields


def require(fields, **expected):
    for key, value in expected.items():
        actual = fields.get(key)
        if actual != value:
            raise ValueError(f"{key}: expected {value}, got {actual}")


def request(name):
    with (PCI / name).open("wb", buffering=0) as stream:
        if stream.write(b"1\n") != 2:
            raise OSError(f"short RSMU request: {name}")


def next_deadline(scheduled, now, period):
    return scheduled + max(1, (now - scheduled) // period + 1) * period


def read_fch_clock_registers():
    output = subprocess.check_output([FCH_READER], timeout=1).split()
    if len(output) != 4 or any(len(word) != 8 for word in output):
        raise ValueError("invalid FCH register output")
    return [int(word, 16) for word in output]


def publish(path, boot, session, sequence, requested, copied, suspends, interval, frame, status,
            fch_clock_registers=None, *, pm_identity):
    if pm_identity is not None and (pm_identity["sessionId"] != session or
                                    (status != "error" and pm_identity["id"] != EXPECTED_TABLE_ID)):
        raise ValueError("PM identity does not match the frame session or status")
    if status == "ok":
        if pm_identity is None or frame is None or len(frame) != FRAME_BYTES:
            raise ValueError("PM frame requires a supported payload and observed identity")
    elif frame is not None:
        raise ValueError("terminal PM envelope cannot contain a frame")
    envelope = {
        "abiVersion": 2,
        "bootId": boot, "sessionId": session, "sequence": str(sequence),
        "requestNs": str(requested), "monotonicNs": str(copied), "suspendCount": suspends,
        "intervalMs": interval, "status": status, "cores": CORE_LABELS,
        "pmIdentity": pm_identity, "payloadBytes": len(frame) if frame is not None else None,
    }
    if frame is not None:
        envelope["frame"] = base64.b64encode(frame).decode("ascii")
        if fch_clock_registers is not None:
            envelope["fchClockRegisters"] = fch_clock_registers
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="ascii", prefix=".frame.", dir=path.parent,
                                         delete=False) as output:
            temporary = Path(output.name)
            json.dump(envelope, output, separators=(",", ":"), allow_nan=False)
            output.write("\n")
            os.fchmod(output.fileno(), 0o644)
        os.replace(temporary, path)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def receive_interval(control, allowed_uid):
    message, ancillary, flags, _ = control.recvmsg(16, socket.CMSG_SPACE(struct.calcsize("3i")))
    if flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC):
        return None
    for level, kind, credentials in ancillary:
        if level == socket.SOL_SOCKET and kind == socket.SCM_CREDENTIALS and len(credentials) == 12:
            _, uid, _ = struct.unpack("3i", credentials)
            if uid == allowed_uid:
                return INTERVALS.get(message)
    return None


class Driver:
    def __init__(self):
        self.loaded = False
        self.pm_identity = None

    def start(self, session, suspends):
        if (PCI / "driver").is_symlink():
            raise RuntimeError("RSMU PCI root already has a driver")
        subprocess.run(["/usr/sbin/modprobe", "--first-time", MODULE], check=True, timeout=2)
        self.loaded = True
        if (PCI / "driver").resolve(strict=True).name != MODULE:
            raise RuntimeError("RSMU driver did not bind to the PCI root")
        require(read_fields(PCI / "result"), status="idle", id_cmd_attempts="0",
                addr_cmd_attempts="0", transfer_cmd_attempts="0", series_attempts="0",
                series_max_frames="0")
        request("run")
        identity = read_fields(PCI / "result")
        require(identity, id_stage="complete", id_cmd_attempts="1", id_cmd_writes="1",
                id_post_rsp="0x00000001", addr_cmd_attempts="0", transfer_cmd_attempts="0")
        arg0 = identity.get("id_post_arg0", "")
        if re.fullmatch(r"0x[0-9a-f]{8}", arg0) is None:
            raise ValueError(f"id_post_arg0: expected a 32-bit firmware argument, got {arg0!r}")
        observed_id = int(arg0, 16)
        require(identity, id_status="ok" if observed_id == EXPECTED_TABLE_ID else "id_mismatch")
        self.pm_identity = {
            "sessionId": session, "id": observed_id, "origin": "firmware_rsmu_0x08_arg0",
        }
        require(identity, id_status="ok")
        log("id", sessionId=session, suspendCount=suspends, opcode="0x08",
            rsp=identity["id_post_rsp"], arg0=identity["id_post_arg0"])
        request("prepare")
        address = read_fields(PCI / "result")
        require(address, status="prepared", addr_status="ok", addr_cmd_writes="1",
                addr_post_rsp="0x00000001", address=f"0x{PM_BASE:016x}",
                frame_prepare_status="uc", frame_prepare_errno="0", transfer_cmd_attempts="0")
        low, high = (int(address[key], 16) for key in ("addr_post_arg0", "addr_post_arg1"))
        start, end = (int(address[key], 16) for key in ("reserved_start", "reserved_end"))
        if (high << 32 | low) != PM_BASE or not start <= PM_BASE < PM_BASE + DMA_BYTES <= end:
            raise ValueError("address or reserved DMA interval does not match")
        log("prepared", sessionId=session, suspendCount=suspends, opcode="0x06",
            rsp=address["addr_post_rsp"], arg0=address["addr_post_arg0"], arg1=address["addr_post_arg1"],
            base=address["address"], reservedStart=address["reserved_start"],
            reservedEnd=address["reserved_end"], cache="uc")

    def sample(self, ordinal, requested):
        request("sample")
        returned = time.monotonic_ns()
        result_path = PCI / "result"
        retry_path = PCI / "retry_result"
        result = read_fields(result_path)
        retry = read_fields(retry_path)
        require(result, status="ok", series_attempts=str(ordinal), series_max_frames="0",
                id_post_arg0=f"0x{EXPECTED_TABLE_ID:08x}", address=f"0x{PM_BASE:016x}",
                frame_prepare_status="uc", frame_prepare_errno="0", frame_bytes=str(FRAME_BYTES),
                transfer_cmd_attempts="1", transfer_cmd_writes="1", transfer_pci_pair_rc="0")
        primary = int(result["transfer_post_rsp"], 16)
        if primary not in (1, 0xFD):
            raise ValueError(f"unexpected transfer response {primary:#x}")
        if primary == 0xFD:
            require(retry, retry_cmd_attempts="1", retry_cmd_writes="1", retry_pci_pair_rc="0",
                    retry_post_rsp="0x00000001")
        else:
            require(retry, retry_cmd_attempts="0", retry_cmd_writes="0")
        copied = int(result["copy_end_ns"])
        if not requested <= int(result["copy_start_ns"]) <= copied <= returned:
            raise ValueError("RSMU copy timestamp falls outside the request")
        frame = (PCI / "pm_frame").read_bytes()
        if len(frame) != FRAME_BYTES or not all(map(math.isfinite, struct.unpack_from("<16f", frame, 204 * 4))):
            raise ValueError("PM frame does not contain 16 finite temperatures")
        if read_fields(result_path) != result or read_fields(retry_path) != retry:
            raise ValueError("RSMU result changed during frame read")
        return frame, copied, primary, retry

    def stop(self):
        if self.loaded:
            subprocess.run(["/usr/sbin/modprobe", "--remove", "--first-time", MODULE], check=True, timeout=2)
            self.loaded = False


class Collector:
    def __init__(self, allowed_uid):
        self.allowed_uid = allowed_uid
        self.driver = Driver()
        self.loop = GLib.MainLoop()
        self.bus = Gio.bus_get_sync(Gio.BusType.SYSTEM)
        self.bus.set_exit_on_close(False)
        self.inhibitor = None
        self.timer = 0
        self.interval = 1000
        self.boot = str(uuid.UUID(read_value(BOOT_ID)))
        self.suspends = int(read_value(SUSPENDS))
        self.session = None
        self.ordinal = 0
        self.requested = 0
        self.copied = 0
        self.fch_clock_registers = None
        self.sleeping = False
        self.failed = False
        self.control_path = RUNTIME / "control.sock"
        self.frame_path = RUNTIME / "frame.json"

    def arm_inhibitor(self):
        reply, fds = self.bus.call_with_unix_fd_list_sync(
            LOGIN, LOGIN_PATH, MANAGER, "Inhibit",
            GLib.Variant("(ssss)", ("sleep", "Linux Hardware Monitor RSMU",
                                   "Finish RSMU transfer and invalidate the frame", "delay")),
            GLib.VariantType.new("(h)"), Gio.DBusCallFlags.NONE, 2000, None, None)
        self.inhibitor = fds.get(reply.unpack()[0])
        log("delay_inhibitor_acquired")

    def release_inhibitor(self):
        if self.inhibitor is not None:
            os.close(self.inhibitor)
            self.inhibitor = None
            log("delay_inhibitor_released")

    def cancel_timer(self):
        if self.timer:
            GLib.source_remove(self.timer)
            self.timer = 0

    def schedule(self, due):
        self.cancel_timer()
        delay = max(0, (due - time.monotonic_ns() + MS - 1) // MS)
        self.timer = GLib.timeout_add(delay, self.tick, due, priority=GLib.PRIORITY_DEFAULT_IDLE)

    def start_session(self):
        self.driver.pm_identity = None
        self.session = str(uuid.uuid4())
        self.ordinal = self.requested = self.copied = 0
        self.suspends = int(read_value(SUSPENDS))
        self.driver.start(self.session, self.suspends)
        self.fch_clock_registers = None
        try:
            self.fch_clock_registers = read_fch_clock_registers()
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            log("fch_unavailable", detail=str(error), sessionId=self.session)
        self.schedule(time.monotonic_ns())

    def terminal(self, status):
        if self.session is not None:
            publish(self.frame_path, self.boot, self.session, max(1, self.ordinal),
                    self.requested, self.copied, self.suspends, self.interval, None, status,
                    pm_identity=self.driver.pm_identity)
            log("frame_unavailable", sessionId=self.session, sequence=str(self.ordinal), status=status)

    def check_suspends(self):
        if int(read_value(SUSPENDS)) != self.suspends:
            raise RuntimeError("suspend count changed outside the active RSMU session")

    def tick(self, due):
        self.timer = 0
        try:
            self.check_suspends()
            requested = time.monotonic_ns()
            ordinal = self.ordinal + 1
            frame, copied, primary, retry = self.driver.sample(ordinal, requested)
            self.check_suspends()
            publish(self.frame_path, self.boot, self.session, ordinal, requested, copied,
                    self.suspends, self.interval, frame, "ok", self.fch_clock_registers,
                    pm_identity=self.driver.pm_identity)
            self.ordinal, self.requested, self.copied = ordinal, requested, copied
            if ordinal in (1, 91) or primary == 0xFD:
                log("frame", sessionId=self.session, sequence=str(ordinal), intervalMs=self.interval,
                    opcode="0x05", rsp=f"0x{primary:02x}", retryRsp=retry["retry_post_rsp"],
                    retryWaitNs=str(int(retry["retry_wait_end_ns"]) - int(retry["retry_wait_start_ns"])),
                    requestNs=str(requested), copyNs=str(copied), suspendCount=self.suspends)
            # A late callback must not compress the next hardware period.
            self.schedule(next_deadline(requested, time.monotonic_ns(), self.interval * MS))
        except Exception as error:
            self.fail(error)
        return GLib.SOURCE_REMOVE

    def control_ready(self, _fd, condition, _data):
        try:
            if condition & (GLib.IOCondition.HUP | GLib.IOCondition.ERR):
                raise RuntimeError("interval socket failed")
            value = receive_interval(self.control, self.allowed_uid)
            if value is not None and self.interval != value:
                previous, self.interval = self.interval, value
                log("interval", oldMs=previous, intervalMs=value, sessionId=self.session)
                if not self.sleeping:
                    # Keep the first pending acquisition on the earlier cadence.
                    # Its new measurement publishes the new interval; postponing
                    # it would leave the old envelope past its freshness limit.
                    period = min(previous, self.interval)
                    self.schedule(max(time.monotonic_ns(), self.requested + period * MS))
        except Exception as error:
            self.fail(error)
            return GLib.SOURCE_REMOVE
        return GLib.SOURCE_CONTINUE

    def prepare_for_sleep(self, _connection, _sender, _path, _interface, _signal, parameters, _data):
        entering, = parameters.unpack()
        try:
            if entering == self.sleeping:
                return
            self.sleeping = entering
            log("prepare_for_sleep", entering=entering, sessionId=self.session,
                suspendCount=int(read_value(SUSPENDS)))
            if entering:
                self.cancel_timer()
                self.terminal("unavailable")
                self.driver.stop()
                self.release_inhibitor()
            else:
                self.arm_inhibitor()
                self.start_session()
        except Exception as error:
            self.fail(error)

    def fail(self, error):
        if self.failed:
            return
        self.failed = True
        self.cancel_timer()
        log("error", detail=str(error), sessionId=self.session, sequence=str(self.ordinal))
        if self.driver.loaded:
            for path in (PCI / "result", PCI / "retry_result"):
                try:
                    log("driver_result", file=path.name, fields=read_fields(path))
                except (OSError, ValueError):
                    pass
        self.loop.quit()

    def stop(self, _data=None):
        self.cancel_timer()
        self.loop.quit()
        return GLib.SOURCE_REMOVE

    def run(self):
        try:
            self.bus.signal_subscribe(LOGIN, MANAGER, "PrepareForSleep", LOGIN_PATH, None,
                                      Gio.DBusSignalFlags.NONE, self.prepare_for_sleep, None)
            self.bus.connect("closed", lambda *_: self.fail(RuntimeError("system bus disconnected")))
            with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM | socket.SOCK_NONBLOCK) as self.control:
                self.control.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
                self.control.bind(str(self.control_path))
                os.chmod(self.control_path, 0o666)
                GLibUnix.fd_add_full(GLib.PRIORITY_DEFAULT, self.control.fileno(),
                                     GLib.IOCondition.IN | GLib.IOCondition.HUP | GLib.IOCondition.ERR,
                                     self.control_ready, None)
                for signum in (signal.SIGTERM, signal.SIGINT):
                    GLibUnix.signal_add(GLib.PRIORITY_HIGH, signum, self.stop, None)
                self.arm_inhibitor()
                preparing, = self.bus.call_sync(
                    LOGIN, LOGIN_PATH, "org.freedesktop.DBus.Properties", "Get",
                    GLib.Variant("(ss)", (MANAGER, "PreparingForSleep")), GLib.VariantType.new("(v)"),
                    Gio.DBusCallFlags.NONE, 2000, None).unpack()
                if preparing:
                    self.sleeping = True
                    self.release_inhibitor()
                else:
                    self.start_session()
                self.loop.run()
        except Exception as error:
            self.fail(error)
        finally:
            self.cancel_timer()
            try:
                self.terminal("error" if self.failed else "unavailable")
            except OSError as error:
                self.fail(error)
            try:
                self.driver.stop()
            except (OSError, subprocess.SubprocessError) as error:
                self.fail(error)
            finally:
                self.release_inhibitor()
        return int(self.failed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--allow-uid", required=True, type=int)
    args = parser.parse_args()
    if args.allow_uid <= 0 or os.geteuid() != 0 or os.uname().release != RELEASE:
        parser.error("expected a non-root desktop UID and the supported stock kernel, running as root")
    if read_value(Path("/sys/class/dmi/id/board_name")) != "B550 AORUS PRO V2" or \
            read_value(Path("/sys/class/dmi/id/bios_version")) != "F18":
        parser.error("board or BIOS does not match the qualified platform")
    if read_value(PCI / "vendor") != "0x1022" or read_value(PCI / "device") != "0x1480":
        parser.error("AMD root does not match PCI 1022:1480")
    os.umask(0o022)
    return Collector(args.allow_uid).run()


if __name__ == "__main__":
    raise SystemExit(main())
