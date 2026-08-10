#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Create and compare rootless EROFS/PAX semantic test archives.

The fixture is written directly as a PAX archive.  In particular, this test
never asks the host filesystem to create hard links, special files, sockets,
or extended attributes.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import io
import json
import os
import re
import sys
import tarfile
from dataclasses import dataclass
from decimal import Decimal, InvalidOperation
from pathlib import PurePosixPath
from typing import BinaryIO, Iterable
from urllib.parse import quote_from_bytes, unquote_to_bytes


UUID = "12345678-9abc-4def-8123-456789abcdef"
VOLUME_LABEL = "portable-erofs"
XATTR_PREFIX = "LIBARCHIVE.xattr."
SOCKET_KEY = "LIBEROFS.filetype"
UUID_KEY = "LIBEROFS.uuid"
ARCHIVE_VERSION_KEY = "LIBEROFS.archive-version"


def _pax_time(seconds: int, nanoseconds: int) -> str:
    if not 0 <= nanoseconds < 1_000_000_000:
        raise ValueError("nanoseconds out of range")
    if seconds < 0 and nanoseconds:
        # A normalized timespec (-2, 750000000) is the decimal time -1.25.
        magnitude = -seconds * 1_000_000_000 - nanoseconds
        return f"-{magnitude // 1_000_000_000}.{magnitude % 1_000_000_000:09d}"
    return f"{seconds}.{nanoseconds:09d}"


def _encode_xattrs(xattrs: dict[bytes, bytes]) -> dict[str, str]:
    return {
        XATTR_PREFIX + quote_from_bytes(name, safe=""): base64.b64encode(value).decode("ascii")
        for name, value in xattrs.items()
    }


def _info(
    path: str,
    typeflag: bytes,
    *,
    mode: int,
    uid: int,
    gid: int,
    seconds: int,
    nanoseconds: int,
    size: int = 0,
    linkname: str = "",
    xattrs: dict[bytes, bytes] | None = None,
    devmajor: int = 0,
    devminor: int = 0,
) -> tarfile.TarInfo:
    info = tarfile.TarInfo(path)
    info.type = typeflag
    info.mode = mode
    info.uid = uid
    info.gid = gid
    info.uname = ""
    info.gname = ""
    info.mtime = seconds
    info.size = size
    info.linkname = linkname
    info.devmajor = devmajor
    info.devminor = devminor
    info.pax_headers = {
        "path": path,
        "uid": str(uid),
        "gid": str(gid),
        "size": str(size),
        "mtime": _pax_time(seconds, nanoseconds),
    }
    if linkname:
        info.pax_headers["linkpath"] = linkname
    if xattrs:
        info.pax_headers.update(_encode_xattrs(xattrs))
    return info


def _add(
    archive: tarfile.TarFile,
    path: str,
    typeflag: bytes,
    *,
    index: int,
    mode: int,
    uid: int = 4_000_001,
    gid: int = 4_000_002,
    data: bytes | None = None,
    linkname: str = "",
    xattrs: dict[bytes, bytes] | None = None,
    devmajor: int = 0,
    devminor: int = 0,
    nanoseconds: int | None = None,
    seconds: int | None = None,
) -> None:
    if data is None:
        data_file = None
        size = 0
    else:
        data_file = io.BytesIO(data)
        size = len(data)
    if nanoseconds is None:
        nanoseconds = 111_222_333 + index
    if seconds is None:
        seconds = 1_700_000_000 + index
    info = _info(
        path,
        typeflag,
        mode=mode,
        uid=uid,
        gid=gid,
        seconds=seconds,
        nanoseconds=nanoseconds,
        size=size,
        linkname=linkname,
        xattrs=xattrs,
        devmajor=devmajor,
        devminor=devminor,
    )
    archive.addfile(info, data_file)


def create_fixture(
    path: os.PathLike[str] | str, volume_label: str = VOLUME_LABEL
) -> None:
    long_component = "directory-" + "d" * 180
    long_filename = "payload-" + "f" * 130 + ".bin"
    long_path = f"deep/{long_component}/{long_filename}"
    long_link = "../target/" + "/".join(f"segment-{i:02d}-" + "x" * 18 for i in range(12))
    large = bytes((i * 131 + i // 251) & 0xFF for i in range(256 * 1024 + 123))

    with tarfile.open(
        path,
        "w",
        format=tarfile.PAX_FORMAT,
        pax_headers={UUID_KEY: UUID, ARCHIVE_VERSION_KEY: "1"},
    ) as archive:
        volume = tarfile.TarInfo(volume_label)
        volume.type = b"V"
        volume.mode = 0o644
        volume.size = 0
        archive.addfile(volume)

        _add(
            archive,
            ".",
            tarfile.DIRTYPE,
            index=0,
            mode=0o2751,
            nanoseconds=987_654_321,
            xattrs={b"user.root": b"root\x00metadata"},
        )
        _add(archive, "data", tarfile.DIRTYPE, index=1, mode=0o1750)
        _add(
            archive,
            "data/text.txt",
            tarfile.REGTYPE,
            index=2,
            mode=0o4750,
            data=b"portable erofs export\nwith exact metadata\n",
            xattrs={
                b"user.binary": b"\x00\xff\x10binary\x00value",
                b"user.empty": b"",
                b"user.percent%name": b"percent-encoded-name",
                b"security.selinux": b"u:object_r:system_file:s0\x00",
                # Linux VFS_CAP_REVISION_2 with two 64-bit capability sets.
                b"security.capability": bytes.fromhex(
                    "0100000200040000000000000000000000000000"
                ),
            },
        )
        _add(
            archive,
            "data/pre-epoch.txt",
            tarfile.REGTYPE,
            index=18,
            mode=0o444,
            data=b"timestamp before the Unix epoch\n",
            seconds=-2,
            nanoseconds=750_000_000,
        )
        _add(archive, "data/empty.bin", tarfile.REGTYPE, index=3, mode=0o640, data=b"")
        _add(archive, "data/large.bin", tarfile.REGTYPE, index=4, mode=0o600, data=large)

        _add(archive, "links", tarfile.DIRTYPE, index=5, mode=0o755)
        # The aliases sort before their targets.  Exporters are therefore free
        # to choose a different first pathname without changing inode identity.
        _add(
            archive,
            "links/z-regular-primary",
            tarfile.REGTYPE,
            index=6,
            mode=0o644,
            data=b"one inode, two regular-file names\n",
            xattrs={b"user.hardlink": b"regular"},
        )
        _add(
            archive,
            "links/a-regular-alias",
            tarfile.LNKTYPE,
            index=7,
            mode=0,
            uid=0,
            gid=0,
            linkname="links/z-regular-primary",
        )
        _add(
            archive,
            "links/z-symlink-primary",
            tarfile.SYMTYPE,
            index=8,
            mode=0o777,
            linkname=long_link,
            xattrs={b"user.hardlink": b"symlink"},
        )
        _add(
            archive,
            "links/a-symlink-alias",
            tarfile.LNKTYPE,
            index=9,
            mode=0,
            uid=0,
            gid=0,
            linkname="links/z-symlink-primary",
        )

        _add(archive, "deep", tarfile.DIRTYPE, index=10, mode=0o711)
        _add(archive, f"deep/{long_component}", tarfile.DIRTYPE, index=11, mode=0o750)
        _add(
            archive,
            long_path,
            tarfile.REGTYPE,
            index=12,
            mode=0o640,
            data=b"PAX path beyond the ustar name and prefix fields\n",
        )

        _add(archive, "special", tarfile.DIRTYPE, index=13, mode=0o755)
        _add(
            archive,
            "special/char",
            tarfile.CHRTYPE,
            index=14,
            mode=0o620,
            devmajor=10,
            devminor=200,
        )
        _add(
            archive,
            "special/block",
            tarfile.BLKTYPE,
            index=15,
            mode=0o660,
            devmajor=259,
            devminor=3,
        )
        _add(archive, "special/fifo", tarfile.FIFOTYPE, index=16, mode=0o640)
        socket_info = _info(
            "special/socket",
            b"s",
            mode=0o660,
            uid=4_000_001,
            gid=4_000_002,
            seconds=1_700_000_017,
            nanoseconds=111_222_350,
        )
        socket_info.pax_headers[SOCKET_KEY] = "socket"
        archive.addfile(socket_info)


def _safe_path(value: str, *, what: str) -> str:
    if value == ".":
        return value
    path = PurePosixPath(value)
    if path.is_absolute() or not value or any(part in ("", ".", "..") for part in path.parts):
        raise ValueError(f"unsafe {what}: {value!r}")
    return value.rstrip("/")


def _mtime_ns(member: tarfile.TarInfo) -> int:
    raw = member.pax_headers.get("mtime")
    if raw is None:
        return int(member.mtime) * 1_000_000_000
    try:
        scaled = Decimal(raw) * 1_000_000_000
    except InvalidOperation as exc:
        raise ValueError(f"invalid PAX mtime for {member.name!r}: {raw!r}") from exc
    integral = scaled.to_integral_value()
    if integral != scaled:
        raise ValueError(f"sub-nanosecond PAX mtime for {member.name!r}: {raw!r}")
    return int(integral)


def _xattrs(member: tarfile.TarInfo) -> dict[str, str]:
    result: dict[str, str] = {}
    for key, value in member.pax_headers.items():
        if not key.startswith(XATTR_PREFIX):
            continue
        name = unquote_to_bytes(key[len(XATTR_PREFIX) :])
        try:
            decoded = base64.b64decode(value, validate=True)
        except (ValueError, base64.binascii.Error) as exc:
            raise ValueError(f"invalid base64 xattr on {member.name!r}: {key}") from exc
        encoded_name = name.hex()
        if encoded_name in result:
            raise ValueError(f"duplicate xattr on {member.name!r}: {name!r}")
        result[encoded_name] = decoded.hex()
    return dict(sorted(result.items()))


def _kind(member: tarfile.TarInfo) -> str:
    if member.isreg():
        return "regular"
    if member.isdir():
        return "directory"
    if member.issym():
        return "symlink"
    if member.ischr():
        return "char"
    if member.isblk():
        return "block"
    if member.isfifo():
        return "fifo"
    if member.type == b"s" and member.pax_headers.get(SOCKET_KEY) == "socket":
        return "socket"
    raise ValueError(f"unsupported typeflag {member.type!r} for {member.name!r}")


@dataclass
class _Entry:
    member: tarfile.TarInfo
    path: str
    hardlink: str | None


class _DisjointSet:
    def __init__(self, values: Iterable[str]):
        self.parent = {value: value for value in values}

    def find(self, value: str) -> str:
        parent = self.parent[value]
        if parent != value:
            self.parent[value] = self.find(parent)
        return self.parent[value]

    def union(self, left: str, right: str) -> None:
        left_root = self.find(left)
        right_root = self.find(right)
        if left_root != right_root:
            self.parent[max(left_root, right_root)] = min(left_root, right_root)


def archive_manifest(path: os.PathLike[str] | str) -> dict[str, object]:
    with tarfile.open(path, "r:") as archive:
        uuid = archive.pax_headers.get(UUID_KEY)
        if not isinstance(uuid, str) or not re.fullmatch(
            r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}", uuid
        ):
            raise ValueError(f"missing or non-canonical global {UUID_KEY}: {uuid!r}")
        archive_version = archive.pax_headers.get(ARCHIVE_VERSION_KEY)
        if archive_version != "1":
            raise ValueError(
                f"missing or unsupported global {ARCHIVE_VERSION_KEY}: "
                f"{archive_version!r}"
            )

        volume_label = ""
        entries: list[_Entry] = []
        by_path: dict[str, _Entry] = {}
        for member in archive:
            if member.type == b"V":
                if volume_label:
                    raise ValueError("archive contains multiple volume headers")
                if member.size:
                    raise ValueError("volume header has non-zero size")
                volume_label = member.name
                continue
            member_path = _safe_path(member.name, what="archive path")
            if member_path in by_path:
                raise ValueError(f"duplicate archive path: {member_path!r}")
            hardlink = None
            if member.islnk():
                hardlink = _safe_path(member.linkname, what="hardlink target")
            entry = _Entry(member, member_path, hardlink)
            entries.append(entry)
            by_path[member_path] = entry

        if "." not in by_path or not by_path["."].member.isdir():
            raise ValueError("archive does not contain an explicit '.' root directory")

        groups = _DisjointSet(by_path)
        for entry in entries:
            if entry.hardlink is None:
                continue
            if entry.hardlink not in by_path:
                raise ValueError(
                    f"hardlink {entry.path!r} references missing target {entry.hardlink!r}"
                )
            groups.union(entry.path, entry.hardlink)

        grouped: dict[str, list[_Entry]] = {}
        for entry in entries:
            grouped.setdefault(groups.find(entry.path), []).append(entry)

        inodes: list[dict[str, object]] = []
        for group_entries in grouped.values():
            primaries = [entry for entry in group_entries if entry.hardlink is None]
            if len(primaries) != 1:
                paths = sorted(entry.path for entry in group_entries)
                raise ValueError(f"inode group {paths!r} has {len(primaries)} primary entries")
            primary = primaries[0]
            member = primary.member
            kind = _kind(member)
            paths = sorted(entry.path for entry in group_entries)
            if kind == "directory" and len(paths) != 1:
                raise ValueError(f"directory hardlink group is not portable: {paths!r}")

            inode: dict[str, object] = {
                "paths": paths,
                "kind": kind,
                "mode": member.mode & 0o7777,
                "uid": member.uid,
                "gid": member.gid,
                "mtime_ns": _mtime_ns(member),
                "xattrs": _xattrs(member),
            }
            if kind == "regular":
                data_file: BinaryIO | None = archive.extractfile(member)
                if data_file is None:
                    raise ValueError(f"cannot read regular file data for {primary.path!r}")
                data = data_file.read()
                if len(data) != member.size:
                    raise ValueError(f"short regular file data for {primary.path!r}")
                inode["size"] = member.size
                inode["sha256"] = hashlib.sha256(data).hexdigest()
            elif kind == "symlink":
                inode["target"] = member.linkname
            elif kind in ("char", "block"):
                inode["devmajor"] = member.devmajor
                inode["devminor"] = member.devminor
            inodes.append(inode)

    inodes.sort(key=lambda inode: tuple(inode["paths"]))
    return {
        "archive_version": archive_version,
        "uuid": uuid,
        "volume_label": volume_label,
        "inodes": inodes,
    }


def compare_archives(expected: str, actual: str) -> None:
    expected_manifest = archive_manifest(expected)
    actual_manifest = archive_manifest(actual)
    if expected_manifest == actual_manifest:
        return
    expected_json = json.dumps(expected_manifest, indent=2, sort_keys=True)
    actual_json = json.dumps(actual_manifest, indent=2, sort_keys=True)
    print("semantic archive mismatch", file=sys.stderr)
    print("--- expected", file=sys.stderr)
    print(expected_json, file=sys.stderr)
    print("--- actual", file=sys.stderr)
    print(actual_json, file=sys.stderr)
    raise SystemExit(1)


def strip_eot(source: str, destination: str, zero_blocks: int) -> None:
    if zero_blocks not in (0, 1):
        raise ValueError("zero_blocks must be 0 or 1")
    with tarfile.open(source, "r:") as archive:
        members = archive.getmembers()
    if not members:
        raise ValueError("fixture has no archive members")
    logical_end = max(
        ((member.offset_data + member.size + 511) // 512) * 512
        for member in members
    )
    with open(source, "rb") as source_file:
        data = source_file.read(logical_end)
    if len(data) != logical_end:
        raise ValueError("fixture is shorter than its final member")
    with open(destination, "wb") as destination_file:
        destination_file.write(data)
        destination_file.write(b"\0" * (zero_blocks * 512))


def truncate_prefix(source: str, destination: str, length: int) -> None:
    if length < 0:
        raise ValueError("length must not be negative")
    with open(source, "rb") as source_file:
        data = source_file.read(length)
    if len(data) != length:
        raise ValueError("source is shorter than the requested prefix")
    with open(destination, "wb") as destination_file:
        destination_file.write(data)


def main() -> None:
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="command", required=True)
    create = subparsers.add_parser("create", help="write the synthetic PAX fixture")
    create.add_argument("archive")
    create.add_argument("--volume-label", default=VOLUME_LABEL)
    compare = subparsers.add_parser("compare", help="compare two archives semantically")
    compare.add_argument("expected")
    compare.add_argument("actual")
    manifest = subparsers.add_parser("manifest", help="print a normalized archive manifest")
    manifest.add_argument("archive")
    strip = subparsers.add_parser("strip-eot", help="remove successful end markers")
    strip.add_argument("source")
    strip.add_argument("destination")
    strip.add_argument("--zero-blocks", type=int, choices=(0, 1), default=0)
    truncate = subparsers.add_parser("truncate-prefix", help="write a byte prefix")
    truncate.add_argument("source")
    truncate.add_argument("destination")
    truncate.add_argument("length", type=int)
    args = parser.parse_args()

    if args.command == "create":
        create_fixture(args.archive, args.volume_label)
    elif args.command == "compare":
        compare_archives(args.expected, args.actual)
    elif args.command == "manifest":
        json.dump(archive_manifest(args.archive), sys.stdout, indent=2, sort_keys=True)
        sys.stdout.write("\n")
    elif args.command == "strip-eot":
        strip_eot(args.source, args.destination, args.zero_blocks)
    else:
        truncate_prefix(args.source, args.destination, args.length)


if __name__ == "__main__":
    main()
