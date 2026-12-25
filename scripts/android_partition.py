#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Back up and write the macOS partitions of an OPD2515 from its stock Android (root ADB).

Run it on the computer; the tablet runs Android, so macOS cannot change the partitions meanwhile. On the tablet only
the shell and toybox (dd, sha256sum, blockdev, wc, cat, sync) are used. Partitions: `unixnu` (system disk and Data
window) and `unixnu_esp` (boot menu and kernels). No other partition can be named.

  data-inspect                    show what the Data window holds
  data-backup --out DIR           copy the header, the bitmap and the pages in use; run it again to continue.
                                  A finished backup is only compared with the tablet, never changed
  data-verify DIR [--device]      check a backup's files; --device also compares the tablet with it
  data-restore DIR                compare only; writes with --write --confirm-partition unixnu --confirm-bytes N.
                                  --replace-other-data also accepts a damaged header or another seed on the tablet
  image-read --partition P --out FILE    copy a whole partition (unixnu_esp)
  image-write FILE --partition P  compare only; writes with --write --confirm-partition P --confirm-bytes N.
                                  A system disk image is checked against its own hashes and the known macOS builds first

The Data window (work/UniXNU/drivers/RamBlock/PersistOverlay.h) starts 20 GiB into `unixnu` and ends at least 1 GiB
before its end, in blocks of 4096 bytes: block 0 is the header, then one bit per page, then the pages. A page whose bit
is clear is never read by macOS and holds whatever was on the flash before, so it is not copied. A gap of up to
--merge-gap clear pages between two used ones is copied and restored with them: one read instead of two.

Every step compares SHA-256 values computed on the tablet and on the computer. Before the tablet reads back what it
wrote, its block cache is dropped, so the values come from the flash. A restore clears the header first and writes it
last: after an interruption macOS finds no Data of its own and leaves the window alone until the restore is run again.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path
from typing import Callable, Iterator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_shngroot

BLOCK = 4096
WINDOW_FIRST = (20 << 30) // BLOCK      # Opd2515RootWindows.cpp kRootGuardBlocks
TAIL_BLOCKS = (1 << 30) // BLOCK        # Opd2515RootWindows.cpp kTailGuardBlocks
ROOT_MARGIN = 1024                      # blocks the kernel wants free between the system disk and the window
PARTITIONS = ("unixnu", "unixnu_esp")
SEGMENT_PAGES = 65536                   # 256 MiB: the unit of copying, checking and continuing
MERGE_GAP = 32
FORMAT = "opd2515-data-window-1"
SEED_NOTE = "启动分区里的 scratch-data.img 也必须是备份时的那一份，否则数据卷不能挂载"

# Places on the tablet.
BY_NAME = "/dev/block/by-name"
SYS_BLOCK = "/sys/class/block"
DROP_CACHES = "/proc/sys/vm/drop_caches"
STAGE = "/data/local/tmp/opd-partition"
IS_DEVICE = "-b"

Extent = tuple[int, int]                # first block, count


class Stop(Exception):
    """The operation cannot go on; the message says why and what to do."""


def say(text: str) -> None:
    print(text, flush=True)


# --- The window's format -------------------------------------------------------------------------------------------

def bitmap_blocks(pages: int) -> int:
    return (pages + 8 * BLOCK - 1) // (8 * BLOCK)


def parse_header(block: bytes) -> dict | None:
    """The fields of a window header, None for a block of zeros; Stop for anything else."""
    if len(block) != BLOCK:
        raise Stop(f"数据区头只有 {len(block)} 字节，应为 {BLOCK}")
    if not any(block):
        return None
    if block[:8] != b"SHNGDATA":
        raise Stop("20 GiB 处不是 SHNGDATA 数据区头，也不是全零；分区布局不符或内容已被改写")
    version, size, pages = struct.unpack_from("<IIQ", block, 8)
    generation, crc = struct.unpack_from("<II", block, 56)
    if version != 1 or size != 64 or crc != zlib.crc32(block[:60]):
        raise Stop("数据区头已损坏（版本、长度或 CRC 不符）")
    if not pages:
        raise Stop("数据区头的页数为 0")
    return {"pages": pages, "seed": block[24:56].hex(), "generation": generation}


def check_window(pages: int, partition_bytes: int) -> None:
    room = partition_bytes // BLOCK - TAIL_BLOCKS - WINDOW_FIRST
    if 1 + bitmap_blocks(pages) + pages > room:
        raise Stop(f"数据区有 {pages} 页，超出分区可用的 {max(room, 0)} 块；头与分区大小不符")


def check_bitmap(bitmap: bytes, pages: int) -> None:
    if len(bitmap) != bitmap_blocks(pages) * BLOCK:
        raise Stop(f"位图有 {len(bitmap)} 字节，应为 {bitmap_blocks(pages) * BLOCK}")
    if int.from_bytes(bitmap[pages // 8:], "little") >> (pages % 8):
        raise Stop("位图已损坏：最后一页之后还有置位的位")


def _byte_runs(value: int) -> list[Extent]:
    out: list[Extent] = []
    for bit in range(8):
        if value >> bit & 1:
            if out and sum(out[-1]) == bit:
                out[-1] = (out[-1][0], out[-1][1] + 1)
            else:
                out.append((bit, 1))
    return out


_RUNS = [_byte_runs(value) for value in range(256)]


def used_runs(bitmap: bytes, gap: int = 0) -> Iterator[Extent]:
    """Runs of pages whose bit is set, in order; runs at most `gap` clear pages apart are joined."""
    start = end = -1
    for match in re.finditer(rb"\xff+|\x00+|[\x01-\xfe]", bitmap):
        first = match.start() * 8
        value = bitmap[match.start()]
        if value == 0:
            continue
        runs = [(0, (match.end() - match.start()) * 8)] if value == 255 else _RUNS[value]
        for offset, count in runs:
            at = first + offset
            if end >= 0 and at - end <= gap:
                end = at + count
            else:
                if end >= 0:
                    yield start, end - start
                start, end = at, at + count
    if end >= 0:
        yield start, end - start


def segments(runs: Iterator[Extent], limit: int) -> list[list[Extent]]:
    """The runs in groups of exactly `limit` pages (the last one may be smaller)."""
    out: list[list[Extent]] = []
    room = 0
    for start, count in runs:
        while count:
            if not room:
                out.append([])
                room = limit
            n = min(count, room)
            out[-1].append((start, n))
            start, count, room = start + n, count - n, room - n
    return out


def blocks_of(extents: list[Extent]) -> int:
    return sum(count for _, count in extents)


# --- The tablet ----------------------------------------------------------------------------------------------------

class Device:
    """Runs shell scripts as root on the tablet: stdin, stdout, stderr and the exit status come through separately."""

    def __init__(self, serial: str | None = None):
        self.serial = serial

    def argv(self, script: str) -> list[str]:
        adb = ["adb", *(["-s", self.serial] if self.serial else [])]
        return [*adb, "shell", "-T", "su -c " + shlex.quote(script)]

    def run(self, script: str, source: bytes | Path = b"", sink: Callable[[bytes], object] | None = None,
            what: str = "平板命令") -> bytes:
        """The script's output, or b"" when it went to `sink`. Stop when the exit status is not 0."""
        out = bytearray()
        take = sink or out.extend
        with tempfile.TemporaryFile() as err, tempfile.TemporaryFile() as given:
            if isinstance(source, Path):
                stdin = source.open("rb")
            else:
                given.write(source)
                given.seek(0)
                stdin = given
            with stdin:
                try:
                    proc = subprocess.Popen(self.argv(script), stdin=stdin, stdout=subprocess.PIPE, stderr=err)
                except FileNotFoundError as exc:
                    raise Stop(f"找不到命令 {exc.filename}") from exc
                try:
                    assert proc.stdout is not None
                    while chunk := proc.stdout.read(1 << 20):
                        take(chunk)
                    status = proc.wait()
                except BaseException:
                    proc.kill()
                    proc.wait()
                    raise
                finally:
                    proc.stdout.close()
            if status:
                err.seek(0)
                detail = err.read().decode("utf-8", "replace").strip()[-600:]
                raise Stop(f"{what}失败，退出状态 {status}" + (f"：{detail}" if detail else ""))
        return bytes(out)


class Partition:
    """One partition of the tablet, addressed in blocks of 4096 bytes."""

    def __init__(self, device: Device, name: str):
        if name not in PARTITIONS:
            raise Stop(f"只能操作 {'、'.join(PARTITIONS)}，不能操作 {name}")
        self.device, self.name = device, name
        self._check_channel()
        model = device.run("getprop ro.product.model; getprop ro.product.device").decode("utf-8", "replace")
        if "OPD2515" not in model and "OP6548L1" not in model:
            raise Stop(f"机型不是 OPD2515：{' '.join(model.split()) or '未知'}")
        self.path = device.run(f"readlink -f {BY_NAME}/{name}", what=f"查找分区 {name}").decode().strip()
        node = self.path.rsplit("/", 1)[-1]
        if not re.fullmatch(r"/[\w./-]+", self.path) or not node:
            raise Stop(f"分区 {name} 的设备路径不对：{self.path!r}")
        info = device.run(f"[ {IS_DEVICE} {self.path} ] && cat {SYS_BLOCK}/{node}/uevent && blockdev --getsize64 {self.path}",
                          what=f"读取分区 {name} 的信息").decode()
        if f"PARTNAME={name}" not in info.split():
            raise Stop(f"{self.path} 的分区名不是 {name}")
        self.bytes = int(info.split()[-1])
        if self.bytes <= 0 or self.bytes % BLOCK:
            raise Stop(f"分区 {name} 的容量 {self.bytes} 不是 {BLOCK} 的整数倍")

    def _check_channel(self) -> None:
        """Binary data must arrive unchanged both ways and a failure must be reported: adb and su differ in this."""
        if self.device.run("id -u", what="取得 root 权限").strip() != b"0":
            raise Stop("没有 root 权限：在 Android 里允许 shell 使用 su")
        sample = bytes(range(256)) * 32 + b"\r\n\n\x04\x1a"
        if self.device.run("cat", sample, what="检查 adb 通道") != sample:
            raise Stop("adb 通道改动了二进制数据，不能用来传输分区；更新电脑上的 platform-tools")
        try:
            self.device.run("exit 7")
        except Stop as stop:
            if "退出状态 7" in str(stop):
                return
            raise
        raise Stop("adb 没有传回退出状态，无法发现平板上的错误；更新电脑上的 platform-tools")

    def _listed(self, extents: list[Extent]) -> bytes:
        for first, count in extents:
            if first < 0 or count <= 0 or (first + count) * BLOCK > self.bytes:
                raise Stop(f"{self.name}：块 {first}+{count} 超出分区")
        return "".join(f"{first} {count}\n" for first, count in extents).encode()

    @property
    def _reader(self) -> str:
        return (f"while read -r s n; do dd if={self.path} bs={BLOCK} skip=$s count=$n status=none </dev/null"
                " || exit 21; done")

    def drop_cache(self) -> None:
        self.device.run(f"sync && blockdev --flushbufs {self.path} && echo 3 > {DROP_CACHES}", what="清除块设备缓存")

    def read(self, extents: list[Extent], sink: Callable[[bytes], object]) -> str:
        """Sends the blocks to `sink` and returns their SHA-256 as they arrived."""
        digest, got = hashlib.sha256(), 0

        def take(chunk: bytes) -> None:
            nonlocal got
            got += len(chunk)
            digest.update(chunk)
            sink(chunk)

        self.device.run(self._reader, self._listed(extents), take, what=f"读取 {self.name}")
        if got != blocks_of(extents) * BLOCK:
            raise Stop(f"读取 {self.name}：收到 {got} 字节，应为 {blocks_of(extents) * BLOCK}")
        return digest.hexdigest()

    def get(self, first: int, count: int) -> bytes:
        out = bytearray()
        self.read([(first, count)], out.extend)
        return bytes(out)

    def sha256(self, extents: list[Extent]) -> str:
        """SHA-256 of the blocks, computed on the tablet."""
        # The status of a pipe is that of sha256sum, so a failed read leaves a file that is tested afterwards.
        script = f"rm -f {STAGE}.bad; {{ ( {self._reader} ) || : > {STAGE}.bad; }} | sha256sum; [ ! -e {STAGE}.bad ]"
        out = self.device.run(script, self._listed(extents), what=f"计算 {self.name} 的 SHA-256").split()
        if not out or not re.fullmatch(rb"[0-9a-f]{64}", out[0]):
            raise Stop(f"计算 {self.name} 的 SHA-256：输出不对")
        return out[0].decode()

    def write(self, extents: list[Extent], data: Path, digest: str) -> None:
        """Copies the file to the tablet, checks it there, writes it, and reads it back from the flash."""
        table, want = self._listed(extents), blocks_of(extents) * BLOCK
        size = self.device.run(f"cat > {STAGE}.seg && wc -c < {STAGE}.seg", data, what="把数据传到平板")
        if int(size) != want:
            raise Stop(f"平板收到 {int(size)} 字节，应为 {want}")
        script = (
            f"h=$(sha256sum < {STAGE}.seg) || exit 22; [ \"${{h%% *}}\" = {digest} ] || exit 22; "
            f"[ {IS_DEVICE} {self.path} ] || exit 24; o=0; while read -r s n; do "
            f"dd if={STAGE}.seg of={self.path} bs={BLOCK} skip=$o seek=$s count=$n conv=notrunc status=none </dev/null"
            f" || exit 23; o=$((o + n)); done; rm -f {STAGE}.seg; sync; echo $((o * {BLOCK}))")
        done = int(self.device.run(script, table, what=f"写入 {self.name}"))
        if done != want:
            raise Stop(f"写入 {self.name}：写了 {done} 字节，应为 {want}")
        self.drop_cache()
        if self.sha256(extents) != digest:
            raise Stop(f"写入 {self.name} 后回读的 SHA-256 不符；重新运行同一条命令，不要启动 macOS")

    def clean(self) -> None:
        self.device.run(f"rm -f {STAGE}.seg {STAGE}.bad")

    def confirm(self, args: argparse.Namespace) -> None:
        if args.confirm_partition != self.name:
            raise Stop(f"写入需要 --confirm-partition {self.name}")
        if args.confirm_bytes != self.bytes:
            raise Stop(f"写入需要 --confirm-bytes 与平板上的容量一致：{self.name} 是 {self.bytes} 字节")


# --- Files of a backup ---------------------------------------------------------------------------------------------

class Packed:
    """Writes a file, through zstd when it is installed. The name exists only once everything is on the disk."""

    def __init__(self, path: Path):
        self.path, self.part = path, path.with_name(path.name + ".part")
        self.file = self.part.open("wb")
        self.zstd = None
        if path.suffix == ".zst":
            self.zstd = subprocess.Popen(["zstd", "-q", "-T0", "-3", "-c"], stdin=subprocess.PIPE, stdout=self.file)

    def write(self, chunk: bytes) -> None:
        try:
            (self.zstd.stdin if self.zstd else self.file).write(chunk)
        except BrokenPipeError as exc:
            raise Stop(f"zstd 写入 {self.path.name} 失败；检查磁盘空间") from exc

    def __enter__(self) -> "Packed":
        return self

    def __exit__(self, kind, value, trace) -> None:
        saved = False
        try:
            if self.zstd:
                try:
                    self.zstd.stdin.close()
                except BrokenPipeError:
                    pass                # its exit status tells
                if self.zstd.wait() and kind is None:
                    raise Stop(f"zstd 写入 {self.path.name} 失败；检查磁盘空间")
            if kind is None:
                self.file.flush()
                os.fsync(self.file.fileno())
                saved = True
        finally:
            self.file.close()
            if saved:
                self.part.replace(self.path)
            else:
                self.part.unlink(missing_ok=True)


def unpack(path: Path, sink: Callable[[bytes], object]) -> tuple[int, str]:
    """Size and SHA-256 of the unpacked file, whose content goes to `sink`."""
    digest, size = hashlib.sha256(), 0
    if path.suffix == ".zst":
        proc = subprocess.Popen(["zstd", "-q", "-dc", str(path)], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        source = proc.stdout
    else:
        proc, source = None, path.open("rb")
    with source:
        while chunk := source.read(1 << 20):
            digest.update(chunk)
            size += len(chunk)
            sink(chunk)
    if proc and proc.wait():
        return -1, ""
    return size, digest.hexdigest()


def write_file(path: Path, data: bytes) -> None:
    with Packed(path) as out:
        out.write(data)


class Backup:
    """header.bin, bitmap.bin, seg-NNNNN.raw[.zst] and manifest.json, which lists the SHA-256 of each."""

    def __init__(self, root: Path):
        self.root = root
        try:
            self.info = json.loads((root / "manifest.json").read_text())
            if self.info["format"] != FORMAT:
                raise Stop(f"{root}：不认识的备份格式 {self.info['format']}")
            self.header = (root / "header.bin").read_bytes()
            self.bitmap = (root / "bitmap.bin").read_bytes()
            for name, data in (("header", self.header), ("bitmap", self.bitmap)):
                if hashlib.sha256(data).hexdigest() != self.info[f"{name}_sha256"]:
                    raise Stop(f"{root}/{name}.bin 已损坏：SHA-256 与 manifest.json 不符")
            fields = parse_header(self.header)
            if not fields:
                raise Stop(f"{root}/header.bin 是空的")
            self.pages, self.seed = fields["pages"], fields["seed"]
            check_window(self.pages, self.info["partition_bytes"])
            check_bitmap(self.bitmap, self.pages)
            self.first_page = WINDOW_FIRST + 1 + bitmap_blocks(self.pages)
            plan = segments(used_runs(self.bitmap, self.info["merge_gap"]), self.info["segment_pages"])
            self.plan = [[(self.first_page + at, n) for at, n in part] for part in plan]
            self.done: dict[str, str] = self.info["segments"]
        except (OSError, KeyError, ValueError) as exc:
            raise Stop(f"{root} 不是可用的备份：{exc}") from exc

    @staticmethod
    def create(root: Path, partition_bytes: int, header: bytes, bitmap: bytes, gap: int, segment_pages: int) -> "Backup":
        root.mkdir(parents=True, exist_ok=True)
        if any(root.iterdir()) and (not (root / "header.bin").is_file() or any(root.glob("seg-*"))):
            raise Stop(f"{root} 不是空目录，也不能继续（没有 manifest.json）；换一个新目录")
        write_file(root / "header.bin", header)
        write_file(root / "bitmap.bin", bitmap)
        info = {"format": FORMAT, "partition": "unixnu", "partition_bytes": partition_bytes,
                "header_sha256": hashlib.sha256(header).hexdigest(), "bitmap_sha256": hashlib.sha256(bitmap).hexdigest(),
                "merge_gap": gap, "segment_pages": segment_pages, "complete": False,
                "packed": ".raw.zst" if shutil.which("zstd") else ".raw", "segments": {}}
        write_file(root / "manifest.json", json.dumps(info, indent=1).encode())
        return Backup(root)

    def save(self) -> None:
        write_file(self.root / "manifest.json", json.dumps(self.info, indent=1).encode())

    def file(self, index: int) -> Path:
        return self.root / f"seg-{index:05d}{self.info['packed']}"

    def good(self, index: int, sink: Callable[[bytes], object] = lambda chunk: None) -> bool:
        want = self.done.get(str(index))
        if not want or not self.file(index).is_file():
            return False
        return unpack(self.file(index), sink) == (blocks_of(self.plan[index]) * BLOCK, want)

    def check_files(self) -> None:
        if not self.info["complete"]:
            raise Stop(f"{self.root} 的备份没有完成；用同一条 data-backup 命令继续")
        self.check_segments()

    def check_segments(self) -> None:
        bad = [self.file(i).name for i in range(len(self.plan)) if not self.good(i)]
        if bad:
            raise Stop(f"{self.root} 有 {len(bad)} 个文件缺失或损坏：{'、'.join(bad[:5])}")

    @property
    def bitmap_extent(self) -> list[Extent]:
        return [(WINDOW_FIRST + 1, bitmap_blocks(self.pages))]


# --- Commands ------------------------------------------------------------------------------------------------------

def gib(blocks: int) -> str:
    return f"{blocks * BLOCK / (1 << 30):.2f} GiB"


def read_window(part: Partition) -> tuple[bytes, dict, bytes]:
    if part.bytes // BLOCK <= WINDOW_FIRST + TAIL_BLOCKS:
        raise Stop(f"{part.name} 只有 {part.bytes} 字节，放不下数据区")
    header = part.get(WINDOW_FIRST, 1)
    fields = parse_header(header)
    if fields is None:
        raise Stop("数据区头是空的：没有数据，或者有一次还原没有完成（重新运行 data-restore）")
    check_window(fields["pages"], part.bytes)
    bitmap = part.get(WINDOW_FIRST + 1, bitmap_blocks(fields["pages"]))
    check_bitmap(bitmap, fields["pages"])
    return header, fields, bitmap


def data_inspect(args: argparse.Namespace, device: Device) -> None:
    part = Partition(device, "unixnu")
    _, fields, bitmap = read_window(part)
    used = blocks_of(list(used_runs(bitmap)))
    runs = list(used_runs(bitmap, args.merge_gap))
    say(f"分区 unixnu：{part.path}，{part.bytes} 字节")
    say(f"数据区：{gib(fields['pages'])}，种子 {fields['seed'][:16]}，第 {fields['generation']} 代")
    say(f"已使用 {gib(used)}；备份要读 {gib(blocks_of(runs))}，分 {len(runs)} 段")


def compare_finished(part: Partition, backup: Backup) -> None:
    """A finished backup may be the only copy of older data, so nothing in its directory changes."""
    say(f"{backup.root} 的备份已经完成，只与平板比较，不改动它")
    try:
        backup.check_files()
    except Stop as stop:
        raise Stop(f"{stop}；没有改动这份备份，换一个新目录重新备份") from stop
    bad, _ = differing(part, backup)
    part.clean()
    if bad:
        raise Stop(f"{backup.root} 里已完成的备份有 {len(bad)} 份与平板现在的内容不同（期间启动过 macOS）；"
                   "原备份没有改动，仍可还原。要备份现在的内容，换一个新目录")
    say("备份完好，与平板一致")


def data_backup(args: argparse.Namespace, device: Device) -> None:
    part = Partition(device, "unixnu")
    part.drop_cache()
    header, _, bitmap = read_window(part)
    if (args.out / "manifest.json").is_file():
        backup = Backup(args.out)
        if (backup.header, backup.bitmap, backup.info["partition_bytes"]) != (header, bitmap, part.bytes):
            raise Stop(f"{args.out} 里的备份与平板现在的数据区不同（期间启动过 macOS）；换一个新目录重新备份")
        if backup.info["complete"]:
            compare_finished(part, backup)
            return
        say("继续已有的备份")
    else:
        backup = Backup.create(args.out, part.bytes, header, bitmap, args.merge_gap, args.segment_pages)
    total = sum(map(blocks_of, backup.plan))
    missing = [i for i in range(len(backup.plan)) if not backup.good(i)]
    need = sum(blocks_of(backup.plan[i]) for i in missing) * BLOCK
    free = shutil.disk_usage(args.out).free
    say(f"要备份 {gib(total)}，共 {len(backup.plan)} 份，还差 {len(missing)} 份")
    if need > free and not args.ignore_free_space:
        raise Stop(f"还差的部分压缩前有 {need / (1 << 30):.1f} GiB，磁盘只剩 {free / (1 << 30):.1f} GiB；"
                   "换到空间够的磁盘，或加 --ignore-free-space 按压缩后能放下来尝试")

    def fetch(index: int) -> None:
        with Packed(backup.file(index)) as out:
            backup.done[str(index)] = part.read(backup.plan[index], out.write)
        backup.save()

    for count, index in enumerate(missing, 1):
        fetch(index)
        say(f"  [{count}/{len(missing)}] {backup.file(index).name} {backup.done[str(index)][:16]}")
    say("平板重新计算 SHA-256，与收到的内容比较")
    part.drop_cache()
    for index in range(len(backup.plan)):
        if part.sha256(backup.plan[index]) != backup.done[str(index)]:
            if index not in missing:
                raise Stop(f"{backup.file(index).name} 是之前取的，与平板现在的内容不同（期间启动过 macOS）；"
                           f"没有改动它，换一个新目录重新备份")
            del backup.done[str(index)]
            backup.save()
            raise Stop(f"{backup.file(index).name} 与平板不一致，已作废；重新运行同一条命令")
    if part.sha256([(WINDOW_FIRST, 1), *backup.bitmap_extent]) != hashlib.sha256(header + bitmap).hexdigest():
        raise Stop("备份期间数据区头或位图有变化；换一个新目录重新备份")
    backup.check_segments()
    backup.info["complete"] = True
    backup.save()
    part.clean()
    say(f"备份完成：{args.out}。两端 SHA-256 一致，文件已从磁盘读回校验")


def differing(part: Partition, backup: Backup) -> tuple[list[int], bool]:
    """Segments of the tablet that differ from the backup, and whether its bitmap does."""
    part.drop_cache()
    bad = [i for i, extents in enumerate(backup.plan) if part.sha256(extents) != backup.done[str(i)]]
    return bad, part.sha256(backup.bitmap_extent) != backup.info["bitmap_sha256"]


def data_verify(args: argparse.Namespace, device: Device) -> None:
    backup = Backup(args.dir)
    backup.check_files()
    say(f"{args.dir}：{len(backup.plan)} 份文件全部完好")
    if args.device:
        part = Partition(device, "unixnu")
        current = part.get(WINDOW_FIRST, 1)
        bad, bitmap_differs = differing(part, backup)
        part.clean()
        if bad or bitmap_differs or current != backup.header:
            raise Stop(f"平板与备份不同：{len(bad)} 份数据，位图{'不同' if bitmap_differs else '相同'}，"
                       f"头{'相同' if current == backup.header else '不同'}")
        say("平板的数据区与备份一致")


def data_restore(args: argparse.Namespace, device: Device) -> None:
    backup = Backup(args.dir)
    backup.check_files()
    part = Partition(device, "unixnu")
    if part.bytes != backup.info["partition_bytes"]:
        raise Stop(f"平板的 unixnu 是 {part.bytes} 字节，备份来自 {backup.info['partition_bytes']} 字节的分区；不能还原")
    if args.write:
        part.confirm(args)
    part.drop_cache()
    current = part.get(WINDOW_FIRST, 1)
    other = ""
    try:
        fields = parse_header(current)
        if fields and (fields["pages"], fields["seed"]) != (backup.pages, backup.seed):
            other = "平板的数据区属于另一个种子或大小，与备份不是同一个数据卷"
    except Stop as stop:
        other = str(stop)
    if other and not args.replace_other_data:
        raise Stop(f"{other}。没有写入。确定要用备份覆盖它，就加 --replace-other-data；{SEED_NOTE}")
    if other:
        say(f"{other}；按 --replace-other-data 继续。{SEED_NOTE}")
    bad, bitmap_differs = differing(part, backup)
    if not bad and not bitmap_differs and current == backup.header:
        part.clean()
        say("平板的数据区与备份一致，不用还原")
        return
    say(f"与备份不同：{len(bad)}/{len(backup.plan)} 份数据，位图{'不同' if bitmap_differs else '相同'}，"
        f"头{'相同' if current == backup.header else '不同'}")
    if not args.write:
        part.clean()
        say(f"没有写入。还原会覆盖平板数据卷现在的内容，执行时加：\n"
            f"  --write --confirm-partition unixnu --confirm-bytes {part.bytes}"
            + (" --replace-other-data" if other else ""))
        return
    with tempfile.TemporaryDirectory(prefix="opd-restore-") as tmp:
        data = Path(tmp) / "data"

        def put(extents: list[Extent], content: bytes) -> None:
            data.write_bytes(content)
            part.write(extents, data, hashlib.sha256(content).hexdigest())

        put([(WINDOW_FIRST, 1)], bytes(BLOCK))
        for count, index in enumerate(bad, 1):
            with data.open("wb") as out:
                if not backup.good(index, out.write):
                    raise Stop(f"{backup.file(index).name} 已损坏")
            part.write(backup.plan[index], data, backup.done[str(index)])
            say(f"  [{count}/{len(bad)}] {backup.file(index).name} 已写入，回读一致")
        put(backup.bitmap_extent, backup.bitmap)
        say("从闪存重新读一遍全部数据")
        bad, bitmap_differs = differing(part, backup)
        if bad or bitmap_differs:
            raise Stop("最后一遍回读与备份不同；重新运行同一条命令，不要启动 macOS")
        put([(WINDOW_FIRST, 1)], backup.header)
    part.clean()
    say("还原完成：数据、位图和头都已回读校验")


def image_read(args: argparse.Namespace, device: Device) -> None:
    part = Partition(device, args.partition)
    if args.out.exists():
        raise Stop(f"{args.out} 已存在")
    if args.out.suffix == ".zst":
        raise Stop("分区映像不压缩，换一个文件名")
    if part.bytes > shutil.disk_usage(args.out.parent).free:
        raise Stop(f"磁盘空间不够：需要 {part.bytes} 字节")
    whole = [(0, part.bytes // BLOCK)]
    part.drop_cache()
    with Packed(args.out) as out:
        digest = part.read(whole, out.write)
        part.drop_cache()
        if part.sha256(whole) != digest:
            raise Stop(f"{part.name}：平板与收到的 SHA-256 不同，没有保存；重新运行同一条命令")
    if unpack(args.out, lambda chunk: None) != (part.bytes, digest):
        raise Stop(f"{args.out} 从磁盘读回的内容不对；删除后重新运行")
    part.clean()
    say(f"{digest}  {args.out}\n{part.bytes} 字节，两端 SHA-256 一致")


def check_image(path: Path, part: Partition) -> int:
    size = path.stat().st_size
    with path.open("rb") as f:
        head = f.read(BLOCK)
    if part.name == "unixnu":
        if head[:8] != b"SHNGROOT" or hashlib.sha256(head[:4064]).digest() != head[4064:]:
            raise Stop(f"{path} 不是系统盘映像（build_shngroot.py 的输出）")
        if size % BLOCK or size // BLOCK + ROOT_MARGIN > WINDOW_FIRST or size > part.bytes:
            raise Stop(f"{path} 有 {size} 字节，会碰到 20 GiB 处的数据区，或不是 {BLOCK} 的整数倍")
        say(f"校验 {path.name} 的全部内容")
        try:
            build = build_shngroot.build_of(build_shngroot.verify_shngroot(path, check_pins=False)["entries"])
        except build_shngroot.BuildError as exc:
            raise Stop(f"系统盘映像不完整或已损坏：{exc}") from exc
        manifest = hashlib.sha256(head).hexdigest()
        if not build:
            raise Stop(f"{path} 不是 {' 或 '.join(build_shngroot.WINDOWS)} 的系统盘，内核不会接受；manifest SHA-256 {manifest}")
        say(f"映像完好：macOS {build}，manifest SHA-256 {manifest}")
    elif head[510:512] != b"\x55\xaa" or head[82:87] != b"FAT32" or size != part.bytes:
        raise Stop(f"{path} 不是 {part.name} 的整分区备份（FAT32，{part.bytes} 字节）")
    return size


def image_write(args: argparse.Namespace, device: Device) -> None:
    part = Partition(device, args.partition)
    size = check_image(args.image, part)
    if args.write:
        part.confirm(args)
    count, whole, differs = size // BLOCK, hashlib.sha256(), 0
    parts = [(at, min(SEGMENT_PAGES, count - at)) for at in range(0, count, SEGMENT_PAGES)]
    part.drop_cache()
    with args.image.open("rb") as image, tempfile.TemporaryDirectory(prefix="opd-image-") as tmp:
        for number, (at, n) in enumerate(parts, 1):
            data = image.read(n * BLOCK)
            if len(data) != n * BLOCK:
                raise Stop(f"{args.image} 在读取时变短了")
            whole.update(data)
            digest = hashlib.sha256(data).hexdigest()
            if part.sha256([(at, n)]) == digest:
                continue
            differs += 1
            if args.write:
                piece = Path(tmp) / "data"
                piece.write_bytes(data)
                part.write([(at, n)], piece, digest)
                say(f"  [{number}/{len(parts)}] 已写入 {n * BLOCK} 字节，回读一致")
    if not args.write:
        part.clean()
        say(f"{part.name} 与 {args.image.name} 一致：{size} 字节，SHA-256 {whole.hexdigest()}" if not differs else
            f"{part.name} 与 {args.image.name} 不同：{differs}/{len(parts)} 份。没有写入，写入时加：\n"
            f"  --write --confirm-partition {part.name} --confirm-bytes {part.bytes}")
        if differs:
            raise Stop("内容不同")
        return
    part.drop_cache()
    if part.sha256([(0, count)]) != whole.hexdigest():
        raise Stop(f"{part.name} 整体回读的 SHA-256 不符；重新运行同一条命令，不要启动 macOS")
    part.clean()
    say(f"写入完成：{size} 字节，从闪存回读的 SHA-256 {whole.hexdigest()} 与文件一致")


def main(argv: list[str] | None = None, device: Device | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--serial", help="adb serial number, when several devices are connected")
    sub = ap.add_subparsers(dest="command", required=True)

    def writable(p: argparse.ArgumentParser) -> None:
        p.add_argument("--write", action="store_true", help="write to the tablet; without it the content is only compared")
        p.add_argument("--confirm-partition", metavar="NAME", help="name of the partition to overwrite")
        p.add_argument("--confirm-bytes", type=int, metavar="N", help="size of that partition in bytes")

    p = sub.add_parser("data-inspect")
    p.add_argument("--merge-gap", type=int, default=MERGE_GAP)
    p.set_defaults(run=data_inspect)
    p = sub.add_parser("data-backup")
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--merge-gap", type=int, default=MERGE_GAP)
    p.add_argument("--segment-pages", type=int, default=SEGMENT_PAGES)
    p.add_argument("--ignore-free-space", action="store_true")
    p.set_defaults(run=data_backup)
    p = sub.add_parser("data-verify")
    p.add_argument("dir", type=Path)
    p.add_argument("--device", action="store_true")
    p.set_defaults(run=data_verify)
    p = sub.add_parser("data-restore")
    p.add_argument("dir", type=Path)
    p.add_argument("--replace-other-data", action="store_true",
                   help="go on when the tablet's header is damaged or belongs to another Data seed")
    writable(p)
    p.set_defaults(run=data_restore)
    p = sub.add_parser("image-read")
    p.add_argument("--partition", choices=("unixnu_esp",), required=True)
    p.add_argument("--out", type=Path, required=True)
    p.set_defaults(run=image_read)
    p = sub.add_parser("image-write")
    p.add_argument("image", type=Path)
    p.add_argument("--partition", choices=PARTITIONS, required=True)
    writable(p)
    p.set_defaults(run=image_write)
    args = ap.parse_args(argv)
    if getattr(args, "merge_gap", 0) < 0 or getattr(args, "segment_pages", 1) < 1:
        ap.error("--merge-gap must be >= 0 and --segment-pages >= 1")
    try:
        args.run(args, device or Device(args.serial))
    except Stop as stop:
        print(f"停止：{stop}", file=sys.stderr)
        return 1
    except OSError as exc:
        print(f"停止：{exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("已中断；重新运行同一条命令会继续", file=sys.stderr)
        return 130
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
