#!/usr/bin/env python3
"""为 100k/200k 目录基准造一份可复现的夹具。

ROOT 是空间分析的索引根，只有三项，保证 a_small/big 都出现在使用面板的树里：
  a_small/          局部刷新用的小子树（一个文件 + nested/leaf.txt）
  b_media/          8 张 64x48 的合法 BMP，缩略图场景用
  big/              浏览器打开的目录，里正好有 SIZE 项（不放隐藏的标记文件）：
    a_target/       多栏场景打开的小目录（一个文件）
    c_alpha.txt     小文件（筛选、排序、树的非零项）
    c_beta.log
    c_gamma.jpg     .jpg 扩展名，文件内容不管
    d000000/ ...    空的子目录，补足到 SIZE 项

ROOT.ready 记下已经造好的规模；--reuse 时规模对得上就直接复用。
"""
import os
import shutil
import struct
import sys

BMP_W, BMP_H = 64, 48
MEDIA_COUNT = 8
BIG_SPECIAL = 4  # a_target/ + c_alpha.txt, c_beta.log, c_gamma.jpg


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


def fixture_ok(root, size):
    if not os.path.isdir(root):
        return False
    if size == 0:
        return os.path.isdir(os.path.join(root, "a_small", "nested"))
    try:
        batch_n = int(os.environ.get("AFE_BENCH_BATCH_FILES", "2"))
    except ValueError:
        return False
    if batch_n <= 0:
        return False
    marker = ready_path(root)
    try:
        with open(marker, "r", encoding="utf-8") as fp:
            if fp.read().strip() != str(size):
                return False
        with os.scandir(root) as it:
            entries = sum(1 for _ in it)
        big = os.path.join(root, "big")
        with os.scandir(big) as it:
            big_entries = sum(1 for _ in it)
        media = os.path.join(root, "b_media")
        with os.scandir(media) as it:
            media_entries = sum(1 for _ in it)
        batch = os.path.join(root, "a_batch")
        with open(os.path.join(batch, ".fixture"), "r", encoding="utf-8") as fp:
            batch_marker = fp.read().strip()
        if not os.path.isdir(os.path.join(root, "a_watch")):
            return False
    except OSError:
        return False
    expected_entries = 5
    expected_big = size
    if size < BIG_SPECIAL:
        expected_big = BIG_SPECIAL
    return (
        entries == expected_entries
        and big_entries == expected_big
        and media_entries == MEDIA_COUNT
        and os.path.isdir(os.path.join(root, "a_small", "nested"))
        and os.path.isdir(os.path.join(root, "a_watch"))
        and os.path.isdir(os.path.join(big, "a_target"))
        and os.path.isfile(os.path.join(big, "a_target", "inside.txt"))
        and os.path.isfile(os.path.join(big, "c_alpha.txt"))
        and batch_marker == str(batch_n)
    )


def build(root, size):
    if size < 0:
        raise ValueError("基准规模不能是负数")
    shutil.rmtree(root, ignore_errors=True)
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
    target = os.path.join(big, "a_target")
    os.mkdir(target)
    write_text(os.path.join(target, "inside.txt"), b"target\n")
    write_text(os.path.join(big, "c_alpha.txt"), b"alpha\n" * 8)
    write_text(os.path.join(big, "c_beta.log"), b"log line\n" * 16)
    write_text(os.path.join(big, "c_gamma.jpg"), b"\xff\xd8\xff\xe0" + b"\x00" * 32)

    make_empty_dirs(big, size - BIG_SPECIAL if size >= BIG_SPECIAL else 0)
    batch = os.path.join(root, "a_batch")
    os.mkdir(batch)
    payload = b"x" * 1024
    batch_n = int(os.environ.get("AFE_BENCH_BATCH_FILES", "2"))
    for i in range(batch_n):
        write_text(os.path.join(batch, f"f{i:04d}.bin"), payload)
    write_text(os.path.join(batch, ".fixture"), f"{batch_n}\n".encode())
    dupe = os.path.join(batch, "dupe")
    os.mkdir(dupe)
    write_text(os.path.join(dupe, "a.bin"), b"a.bin test payload\n")
    write_text(os.path.join(dupe, "b.bin"), b"different b.bin payload\n")
    os.mkdir(os.path.join(root, "a_watch"))
    with open(ready_path(root), "w", encoding="utf-8") as fp:
        fp.write(f"{size}\n")


def main(argv):
    reuse = "--reuse" in argv[1:]
    args = [a for a in argv[1:] if a != "--reuse"]
    if len(args) != 2:
        print(f"用法: {argv[0]} <目录> <规模> [--reuse]", file=sys.stderr)
        return 2
    root, size_text = args
    try:
        size = int(size_text)
    except ValueError:
        print(f"规模不是数字: {size_text}", file=sys.stderr)
        return 2
    if reuse and fixture_ok(root, size):
        print(f"fixture: reused {root} entries={size}")
        return 0
    build(root, size)
    print(f"fixture: created {root} entries={size}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
