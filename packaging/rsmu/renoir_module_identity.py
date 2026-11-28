"""Passive provenance for the running kernel and the AMDGPU module."""

import gzip
import hashlib
import io
import lzma
from pathlib import Path
import re
import struct
import sys
import zlib


MODULE_ROOTS = (Path("/lib/modules"), Path("/usr/lib/modules"))
MODULE_NAMES = {"amdgpu.ko", "amdgpu.ko.gz", "amdgpu.ko.xz", "amdgpu.ko.zst"}
ARTIFACT_LIMIT = 128 * 1024 * 1024
NOTE_LIMIT = 64 * 1024
PATH_PART = re.compile(r"[A-Za-z0-9_+.-]+")
RELEASE_PATTERN = re.compile(r"[A-Za-z0-9][A-Za-z0-9_+.-]{0,127}")
PACKAGE_NAME = re.compile(r"[a-z0-9][a-z0-9+.-]+(?::[a-z0-9-]+)?")
PACKAGE_VERSION = re.compile(r"[0-9][A-Za-z0-9.+:~\-]{0,159}")
PACKAGE_FORMAT = (
    "-f=${binary:Package}\t${Version}\t${source:Package}\t${source:Version}"
    "\t${db:Status-Status}\n"
)


def _field(status, reason, value=None):
    return {"status": status, "value": value, "reason": reason}


def _gnu_build_id(data, byte_order):
    header = struct.Struct(byte_order + "III")
    offset = 0
    while offset + header.size <= len(data):
        name_size, desc_size, kind = header.unpack_from(data, offset)
        name_start = offset + header.size
        desc_start = name_start + ((name_size + 3) & ~3)
        desc_end = desc_start + desc_size
        if desc_end > len(data):
            break
        if kind == 3 and name_size == 4 and data[name_start:desc_start] == b"GNU\0" and 0 < desc_size <= 64:
            return data[desc_start:desc_end].hex()
        offset = desc_start + ((desc_size + 3) & ~3)
    return None


def _note_field(read, path, source):
    status, data = read(path, NOTE_LIMIT)
    if status != "read":
        return _field(status, source + "_unavailable")
    build_id = _gnu_build_id(data, "<" if sys.byteorder == "little" else ">")
    if build_id is None:
        return _field("missing", "no_gnu_build_id_in_" + source)
    return _field("read", source, build_id)


def _elf_build_id(data):
    if len(data) < 16 or data[:4] != b"\x7fELF" or data[6] != 1:
        return None
    byte_order = {1: "<", 2: ">"}.get(data[5])
    formats = {1: ("HHIIIIIHHHHHH", "IIIIIIIIII"), 2: ("HHIQQQIHHHHHH", "IIQQQQIIQQ")}.get(data[4])
    if byte_order is None or formats is None:
        return None
    header, section = (struct.Struct(byte_order + fmt) for fmt in formats)
    if len(data) < 16 + header.size:
        return None
    kind, _, _, _, _, table, _, _, _, _, stride, count, _ = header.unpack_from(data, 16)
    if kind != 1 or stride != section.size or not (16 + header.size <= table <= len(data) - stride):
        return None
    if count == 0:
        # Large ELF files store the true section count in section zero's sh_size.
        count = section.unpack_from(data, table)[5]
    if count > (len(data) - table) // stride:
        return None
    for index in range(1, count):
        _, kind, _, _, offset, size, *_ = section.unpack_from(data, table + index * stride)
        if kind != 7 or size > NOTE_LIMIT or offset + size > len(data):
            continue
        build_id = _gnu_build_id(data[offset:offset + size], byte_order)
        if build_id is not None:
            return build_id
    return None


def _installed_build_id(path, data):
    try:
        if path.suffix == ".zst":
            try:
                from compression import zstd
            except ImportError:
                return _field("not_probed", "stdlib_zstd_unavailable")
            options = {zstd.DecompressionParameter.window_log_max: 27}
            try:
                with zstd.ZstdFile(io.BytesIO(data), options=options) as stream:
                    data = stream.read(ARTIFACT_LIMIT + 1)
            except zstd.ZstdError:
                return _field("not_probed", "invalid_module_compression")
        elif path.suffix == ".gz":
            with gzip.GzipFile(fileobj=io.BytesIO(data)) as stream:
                data = stream.read(ARTIFACT_LIMIT + 1)
        elif path.suffix == ".xz":
            decoder = lzma.LZMADecompressor(lzma.FORMAT_XZ, memlimit=ARTIFACT_LIMIT)
            data = decoder.decompress(data, max_length=ARTIFACT_LIMIT + 1)
            if len(data) <= ARTIFACT_LIMIT and not decoder.eof:
                return _field("not_probed", "incomplete_module_compression")
    except (OSError, EOFError, lzma.LZMAError, zlib.error):
        return _field("not_probed", "invalid_module_compression")
    if len(data) > ARTIFACT_LIMIT:
        return _field("not_probed", "decompressed_module_too_large")
    build_id = _elf_build_id(data)
    if build_id is None:
        return _field("missing", "no_gnu_build_id_in_installed_module_elf")
    return _field("read", "installed_module_elf_note", build_id)


def _package(run, package_name, source):
    status, data = run(["dpkg-query", "-W", PACKAGE_FORMAT, "--", package_name])
    if status != "read":
        return _field(status, source + "_unavailable")
    parts = data.decode("ascii", errors="replace").removesuffix("\n").split("\t")
    if len(parts) != 5:
        return _field("not_probed", "malformed_package_metadata")
    name, version, source_name, source_version, install_state = parts
    if install_state != "installed":
        return _field("missing", "package_not_installed")
    if not (
        PACKAGE_NAME.fullmatch(name) and name.split(":")[0] == package_name.split(":")[0]
        and (":" not in package_name or name == package_name)
        and PACKAGE_NAME.fullmatch(source_name) and ":" not in source_name
        and PACKAGE_VERSION.fullmatch(version) and PACKAGE_VERSION.fullmatch(source_version)
    ):
        return _field("not_probed", "invalid_package_metadata")
    return _field("read", source, {
        "name": name, "version": version, "source": source_name, "source_version": source_version,
    })


def _kernel_package(run, release):
    source = "installed_kernel_package_for_uname_release"
    result = _package(run, "linux-image-" + release, source)
    if result["status"] == "missing":
        result = _package(run, "linux-image-unsigned-" + release, source)
    return result


def _module_package(run, paths):
    for path in paths:
        status, data = run(["dpkg-query", "-S", "--", str(path)])
        if status == "missing":
            continue
        if status != "read":
            return _field(status, "module_package_owner_lookup_unavailable")
        owner, sep, member = data.decode("ascii", errors="replace").strip().partition(": ")
        if not sep or member != str(path) or not PACKAGE_NAME.fullmatch(owner):
            return _field("not_probed", "invalid_or_ambiguous_module_package_owner")
        return _package(run, owner, "installed_package_owner_of_module_path")
    return _field("missing", "no_installed_package_owner_of_module_path")


def _module_path(reported, release, module_root):
    path = Path(reported)
    roots = [root for root in MODULE_ROOTS if path.is_relative_to(root / release)]
    if str(path) != reported or not roots or path.name not in MODULE_NAMES:
        return None, []
    root = roots[0]
    relative = path.relative_to(root)
    if any(part in (".", "..") or not PATH_PART.fullmatch(part) for part in relative.parts):
        return None, []
    base = (module_root or root).resolve()
    if module_root is None and base not in MODULE_ROOTS:
        return None, []
    resolved = (base / relative).resolve()
    if not resolved.is_relative_to(base / release) or resolved.name != path.name:
        return None, []
    ownership_paths = [path]
    for other in MODULE_ROOTS:
        if other != root and (module_root is not None or (other / relative).resolve() == resolved):
            ownership_paths.append(other / relative)
    return resolved, ownership_paths


def _installed_module(run, read, release, module_root):
    def unavailable(status, reason):
        return {key: _field(status, reason) for key in ("build_id", "artifact_sha256", "package")}

    if not RELEASE_PATTERN.fullmatch(release):
        return unavailable("not_probed", "invalid_uname_release")
    status, output = run(["modinfo", "-k", release, "-n", "amdgpu"])
    if status != "read":
        return unavailable(status, "installed_module_location_unavailable")
    reported = output.decode("ascii", errors="replace").removesuffix("\n")
    if reported == "(builtin)":
        return unavailable("missing", "amdgpu_built_into_installed_kernel")
    try:
        path, ownership_paths = _module_path(reported, release, module_root)
    except PermissionError:
        return unavailable("denied", "installed_module_path_unreadable")
    except (OSError, RuntimeError, ValueError):
        return unavailable("not_probed", "invalid_installed_module_path")
    if path is None:
        return unavailable("not_probed", "invalid_installed_module_path")

    package = _module_package(run, ownership_paths)
    status, data = read(path, ARTIFACT_LIMIT + 1)
    if status != "read" or len(data) > ARTIFACT_LIMIT:
        result = unavailable(status if status != "read" else "not_probed", "installed_module_bytes_unavailable")
        result["package"] = package
        return result
    return {
        "artifact_sha256": _field("read", "installed_module_artifact_bytes", hashlib.sha256(data).hexdigest()),
        "build_id": _installed_build_id(path, data),
        "package": package,
    }


def _loaded_module(sys_root, proc_root, read):
    module = sys_root / "module" / "amdgpu"
    known_attributes = {
        "srcversion": r"[0-9A-Fa-f]{8,64}",
        "version": r"[0-9][A-Za-z0-9.+_~:\-]{0,95}",
        "taint": r"[A-Z]{0,32}",
    }
    data = {"build_id": _note_field(read, module / "notes" / ".note.gnu.build-id", "loaded_module_sysfs_note")}
    state_status, _ = read(module / "initstate", 128)
    statuses = [state_status, data["build_id"]["status"]]
    for attr, pattern in known_attributes.items():
        status, raw = read(module / attr, 128)
        statuses.append(status)
        if status != "read":
            data[attr] = _field(status, "loaded_module_attribute_unavailable")
            continue
        value = raw.decode("ascii", errors="replace").removesuffix("\n")
        if re.fullmatch(pattern, value):
            data[attr] = _field("read", "loaded_module_sysfs_attribute", value)
        else:
            data[attr] = _field("not_probed", "invalid_loaded_module_attribute")

    status, listing = read(proc_root / "modules", 1024 * 1024)
    if status == "read" and any(line.startswith(b"amdgpu ") for line in listing.splitlines()):
        return _field("read", "proc_modules_entry", data)
    if "read" in statuses:
        return _field("read", "loaded_module_sysfs_metadata", data)
    if "denied" in statuses or status == "denied":
        status = "denied"
    elif "not_probed" in statuses or status == "not_probed":
        status = "not_probed"
    else:
        status = "missing"
    return _field(status, "no_loaded_amdgpu_module_evidence")


def collect_identity(sys_root, proc_root, release, run, read, *, module_root=None):
    """Collect scoped evidence from the loaded module and installed package data."""
    loaded = _loaded_module(sys_root, proc_root, read)
    installed = _installed_module(run, read, release, module_root)
    loaded_id = loaded["value"]["build_id"]["value"] if loaded["value"] is not None else None
    installed_id = installed["build_id"]["value"]
    comparison = _field("not_probed", "requires_loaded_and_installed_build_ids")
    if loaded_id is not None and installed_id is not None:
        comparison = _field("read", "gnu_build_id_comparison", "match" if loaded_id == installed_id else "mismatch")
    kernel_package = (
        _kernel_package(run, release) if RELEASE_PATTERN.fullmatch(release)
        else _field("not_probed", "invalid_uname_release")
    )
    return {
        "kernel_build_id": _note_field(read, sys_root / "kernel" / "notes", "running_kernel_sysfs_note"),
        "kernel_package": kernel_package,
        "amdgpu": {"loaded": loaded, "installed": installed, "build_id_comparison": comparison},
    }
