#!/usr/bin/env python3
"""为启动/浏览/批量/监听基准造一份可复现的夹具。

ROOT 是空间分析的索引根：
  a_small/          局部刷新用的小子树（一个文件 + nested/leaf.txt）
  b_media/          8 张 64x48 的合法 BMP，缩略图场景用
  big/              浏览器打开的目录：
    a_target/       多栏场景打开的小目录（一个文件）
    c_alpha.txt     小文件（筛选、排序、树的非零项）
    c_beta.log
    c_gamma.jpg     .jpg 扩展名，文件内容不管
    d000000/ ...    空的子目录，补足到 max(SIZE, 4) 项
  a_batch/          batch/watch 模式才有：
    f0000.bin ...   默认 10000 个 1 KiB 小文件（AFE_BENCH_BATCH_FILES/KB 可调）
    dupe/a.bin      与 b.bin 内容、大小完全相同的重复文件
    dupe/b.bin
    dupe/u*.bin     其余同体积但内容唯一的文件，保证扫描会做哈希但不成组

SIZE=0 时 big 是真正的空目录；SIZE=1..3 时 big 至少有 4 个固定条目。
ROOT.ready 记下规模与批量夹具规格；--reuse 时只有规格完全一致才复用。
"""
import os
import shutil
import struct
import sys

BMP_W, BMP_H = 64, 48
MEDIA_COUNT = 8
BIG_SPECIAL = 4  # a_target/ + c_alpha.txt, c_beta.log, c_gamma.jpg
DEFAULT_BATCH_FILES = 10000
DEFAULT_BATCH_KB = 1


def write_text(path, data):
    with open(path, "wb") as fp:
        fp.write(data)


def write_bmp(path, seed):
    stride = (BMP_W * 3 + 3) // 4 * 4
    total = 54 + stride * BMP_H
    bmp = bytearray(total)
    bmp[0] = ord("B")
    bmp[1] = ord("M")
    struct.pack_into("<I", bmp, 2, total)
    struct.pack_into("<I", bmp, 10, 54)
    struct.pack_into("<I", bmp, 14, 40)
    struct.pack_into("<i", bmp, 18, BMP_W)
    struct.pack_into("<i", bmp, 22, BMP_H)
    struct.pack_into("<H", bmp, 26, 1)
    struct.pack_into("<H", bmp, 28, 24)
    struct.pack_into("<I", bmp, 34, stride * BMP_H)
    for row in range(BMP_H):
        y = BMP_H - 1 - row
        base = 54 + row * stride
        for x in range(BMP_W):
            px = base + x * 3
            bmp[px] = (255 - x * 4 - seed * 7) & 0xFF
            bmp[px + 1] = 255 if y < BMP_H // 2 else 0
            bmp[px + 2] = (x * 4 + seed * 11) & 0xFF
    with open(path, "wb") as fp:
        fp.write(bmp)


def make_empty_dirs(root, count):
    flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
    root_fd = None
    if count <= 0:
        return
    try:
        if os.mkdir in os.supports_dir_fd:
            root_fd = os.open(root, flags)
    except OSError:
        root_fd = None
    try:
        for i in range(count):
            name = f"d{i:06d}"
            if root_fd is not None:
                os.mkdir(name, dir_fd=root_fd)
            else:
                os.mkdir(os.path.join(root, name))
    finally:
        if root_fd is not None:
            os.close(root_fd)


def ready_path(root):
    return root.rstrip("/") + ".ready"


def fixture_spec(size):
    if size < 0:
        raise ValueError("基准规模不能是负数")
    mode = os.environ.get("AFE_BENCH_MODE", "")
    want_batch = mode in ("", "batch", "watch")
    try:
        batch_n = int(os.environ.get("AFE_BENCH_BATCH_FILES", str(DEFAULT_BATCH_FILES)))
        batch_kb = int(os.environ.get("AFE_BENCH_BATCH_KB", str(DEFAULT_BATCH_KB)))
    except ValueError as exc:
        raise ValueError("AFE_BENCH_BATCH_FILES/AFE_BENCH_BATCH_KB 不是数字") from exc
    if batch_n < 2 or batch_kb <= 0:
        raise ValueError("AFE_BENCH_BATCH_FILES 至少为 2，AFE_BENCH_BATCH_KB 必须为正")
    batch_text = f"{batch_n} {batch_kb}" if want_batch else "off"
    marker = f"v2 entries={size} batch={batch_text}\n"
    return want_batch, batch_n, batch_kb, marker


def count_entries(path):
    with os.scandir(path) as it:
        return sum(1 for _ in it)


def fixture_ok(root, size):
    if not os.path.isdir(root) or os.path.islink(root):
        return False
    try:
        want_batch, batch_n, batch_kb, marker = fixture_spec(size)
    except ValueError:
        return False
    try:
        with open(ready_path(root), "r", encoding="utf-8") as fp:
            if fp.read() != marker:
                return False
        expected_root = (["a_small", "b_media", "big"] +
                         (["a_batch"] if want_batch else []))
        if sorted(os.listdir(root)) != sorted(expected_root):
            return False
        big = os.path.join(root, "big")
        expected_big = 0 if size == 0 else max(size, BIG_SPECIAL)
        if count_entries(big) != expected_big:
            return False
        if count_entries(os.path.join(root, "b_media")) != MEDIA_COUNT:
            return False
        if not os.path.isdir(os.path.join(root, "a_small", "nested")):
            return False
        if size > 0:
            if not os.path.isdir(os.path.join(big, "a_target")):
                return False
            if not os.path.isfile(os.path.join(big, "a_target", "inside.txt")):
                return False
            if not os.path.isfile(os.path.join(big, "c_alpha.txt")):
                return False
        if want_batch:
            batch = os.path.join(root, "a_batch")
            if count_entries(batch) != batch_n + 2:
                return False
            with open(os.path.join(batch, ".fixture"), "r", encoding="utf-8") as fp:
                if fp.read() != f"{batch_n} {batch_kb}\n":
                    return False
            dupe = os.path.join(batch, "dupe")
            if count_entries(dupe) != batch_n:
                return False
            payload_bytes = batch_kb * 1024
            for name in ("a.bin", "b.bin"):
                path = os.path.join(dupe, name)
                if not os.path.isfile(path) or os.path.getsize(path) != payload_bytes:
                    return False
            if not os.path.isfile(os.path.join(batch, f"f{batch_n - 1:04d}.bin")):
                return False
            if batch_n > 2 and not os.path.isfile(
                os.path.join(dupe, f"u{batch_n - 1:05d}.bin")
            ):
                return False
    except OSError:
        return False
    return True


def build(root, size):
    want_batch, batch_n, batch_kb, marker = fixture_spec(size)
    if os.path.islink(root) or os.path.isfile(root):
        os.unlink(root)
    elif os.path.isdir(root):
        shutil.rmtree(root)
    try:
        os.unlink(ready_path(root))
    except OSError:
        pass
    os.makedirs(root, exist_ok=True)

    small = os.path.join(root, "a_small")
    os.mkdir(small)
    os.mkdir(os.path.join(small, "nested"))
    write_text(os.path.join(small, "notes.txt"), b"small target\n")
    write_text(os.path.join(small, "nested", "leaf.txt"), b"leaf\n")

    media = os.path.join(root, "b_media")
    os.mkdir(media)
    for i in range(MEDIA_COUNT):
        write_bmp(os.path.join(media, f"img{i:02d}.bmp"), i)

    big = os.path.join(root, "big")
    os.mkdir(big)
    if size > 0:
        target = os.path.join(big, "a_target")
        os.mkdir(target)
        write_text(os.path.join(target, "inside.txt"), b"target\n")
        write_text(os.path.join(big, "c_alpha.txt"), b"alpha\n" * 8)
        write_text(os.path.join(big, "c_beta.log"), b"log line\n" * 16)
        write_text(os.path.join(big, "c_gamma.jpg"), b"\xff\xd8\xff\xe0" + b"\x00" * 32)
        make_empty_dirs(big, size - BIG_SPECIAL if size > BIG_SPECIAL else 0)

    if want_batch:
        batch = os.path.join(root, "a_batch")
        os.mkdir(batch)
        payload_size = batch_kb * 1024
        payload = b"x" * payload_size
        for i in range(batch_n):
            write_text(os.path.join(batch, f"f{i:04d}.bin"), payload)
        write_text(os.path.join(batch, ".fixture"), f"{batch_n} {batch_kb}\n".encode())
        dupe = os.path.join(batch, "dupe")
        os.mkdir(dupe)
        shared = b"same duplicate payload\n".ljust(payload_size, b"d")[:payload_size]
        write_text(os.path.join(dupe, "a.bin"), shared)
        write_text(os.path.join(dupe, "b.bin"), shared)
        for i in range(2, batch_n):
            unique = struct.pack("<Q", i + 1).ljust(payload_size, bytes([65 + i % 26]))[:payload_size]
            write_text(os.path.join(dupe, f"u{i:05d}.bin"), unique)

    with open(ready_path(root), "w", encoding="utf-8") as fp:
        fp.write(marker)


def main(argv):
    reuse = "--reuse" in argv[1:]
    args = [a for a in argv[1:] if a != "--reuse"]
    if len(args) != 2:
        print(f"用法: {argv[0]} <目录> <规模> [--reuse]", file=sys.stderr)
        return 2
    root, size_text = args
    try:
        size = int(size_text)
        fixture_spec(size)
    except ValueError as exc:
        print(f"参数不对: {size_text}: {exc}", file=sys.stderr)
        return 2
    if reuse and fixture_ok(root, size):
        print(f"fixture: reused {root} entries={size}")
        return 0
    build(root, size)
    print(f"fixture: created {root} entries={size}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
