#!/usr/bin/env python3
# make_icon.py —— 生成 assets/icon.icns（占位图标：蓝底白文件夹）
#
# 只用标准库画 1024×1024 的 PNG（圆角方块 + 文件夹，边缘按距离场做抗锯齿），
# 再交给系统自带的 sips 缩出各尺寸、iconutil 合成 .icns。macOS 自带这两个工具。
# 想换图标：改这里的形状/配色重跑一遍就行（./assets/make_icon.py）。
import math
import os
import struct
import subprocess
import sys
import tempfile
import zlib

SIZE = 1024
# 背景：从上到下的蓝渐变；前景：白色文件夹
BG_TOP = (86, 168, 255)
BG_BOTTOM = (21, 101, 232)
FG = (255, 255, 255)

# 圆角矩形的有符号距离：负在里面，正在外面；coverage 用 1px 羽化做抗锯齿
def sd_round_rect(px, py, cx, cy, hx, hy, r):
    qx = abs(px - cx) - (hx - r)
    qy = abs(py - cy) - (hy - r)
    ox, oy = max(qx, 0.0), max(qy, 0.0)
    return math.hypot(ox, oy) + min(max(qx, qy), 0.0) - r

def coverage(*dists):
    # 并集取最小距离；0.5px 羽化
    d = min(dists)
    return max(0.0, min(1.0, 0.5 - d))

def make_master(path):
    # 圆角背景：留出边距，圆角半径约 22%（接近 macOS 图标的方圆角）
    m, r = 64.0, 208.0
    cx = cy = SIZE / 2.0
    hx = hy = SIZE / 2.0 - m
    # 文件夹轮廓：一块背板 + 左上角一个标签舌，两个圆角矩形取并集
    tab = (390, 377, 140, 45, 28)     # cx, cy, 半宽, 半高, 圆角
    body = (512, 537, 270, 155, 40)

    rows = []
    for y in range(SIZE):
        t = y / (SIZE - 1)
        br, bg, bb = (round(a + (b - a) * t) for a, b in zip(BG_TOP, BG_BOTTOM))
        row = bytearray()
        for x in range(SIZE):
            cov_bg = coverage(sd_round_rect(x, y, cx, cy, hx, hy, r))
            cov_fg = coverage(
                sd_round_rect(x, y, *tab),
                sd_round_rect(x, y, *body))
            a = cov_bg
            k = cov_fg
            px = (round(br + (FG[0] - br) * k),
                  round(bg + (FG[1] - bg) * k),
                  round(bb + (FG[2] - bb) * k))
            row += bytes((px[0], px[1], px[2], round(a * 255)))
        rows.append(bytes(row))

    raw = b"".join(b"\x00" + row for row in rows)  # 每行前加 filter 0

    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", SIZE, SIZE, 8, 6, 0, 0, 0)
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", ihdr)
           + chunk(b"IDAT", zlib.compress(raw, 9))
           + chunk(b"IEND", b""))
    with open(path, "wb") as f:
        f.write(png)

def main():
    out_dir = os.path.dirname(os.path.abspath(__file__))
    icns = os.path.join(out_dir, "icon.icns")
    with tempfile.TemporaryDirectory() as tmp:
        master = os.path.join(tmp, "icon_512x512@2x.png")
        make_master(master)
        iconset = os.path.join(tmp, "AppIcon.iconset")
        os.mkdir(iconset)
        for name, size in (("icon_16x16.png", 16), ("icon_16x16@2x.png", 32),
                           ("icon_32x32.png", 32), ("icon_32x32@2x.png", 64),
                           ("icon_128x128.png", 128), ("icon_128x128@2x.png", 256),
                           ("icon_256x256.png", 256), ("icon_256x256@2x.png", 512),
                           ("icon_512x512.png", 512), ("icon_512x512@2x.png", 1024)):
            subprocess.run(["sips", "-z", str(size), str(size), master,
                            "--out", os.path.join(iconset, name)],
                           check=True, capture_output=True)
        subprocess.run(["iconutil", "-c", "icns", iconset, "-o", icns],
                       check=True)
    print("生成 %s" % icns)

if __name__ == "__main__":
    sys.exit(main())
