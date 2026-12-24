#!/bin/sh
# subset-jetbrainsmono-nerd.sh —— 生成随 app 分发的 JetBrainsMono Nerd Font 子集
#
# 需要 fonttools（pyftsubset）和本机的 Nerd Fonts 补丁版源字体：
#   python3 -m pip install "fonttools==4.69.1"
#   ls ~/Library/Fonts/JetBrainsMonoNerdFont-{Regular,Medium,Bold}.ttf
#
# 用法：
#   ./tools/fonts/subset-jetbrainsmono-nerd.sh
#   PYFTSUBSET=/path/to/venv/bin/pyftsubset ./tools/fonts/subset-jetbrainsmono-nerd.sh
#   AFE_JETBRAINS_SRC_DIR=/path/to/fonts ./tools/fonts/subset-jetbrainsmono-nerd.sh
#
# 只生成 Regular / Medium / Bold 三个字重，产物是 TrueType（glyf）轮廓，
# 保留完整 name 表（版权和 OFL 声明的字段不能丢）。字体选集和取舍见同目录 README.md。
set -eu
cd "$(dirname "$0")/../.."

SRC_DIR=${AFE_JETBRAINS_SRC_DIR:-"$HOME/Library/Fonts"}
OUT_DIR=${AFE_FONT_OUT_DIR:-assets/fonts}
PYFTSUBSET=${PYFTSUBSET:-pyftsubset}
TARGET_BYTES=${AFE_FONT_TARGET_BYTES:-1572864}
GLYPHS_FILE=tools/fonts/fa-glyphs.txt

if ! command -v "$PYFTSUBSET" >/dev/null 2>&1; then
  echo "找不到 pyftsubset：$PYFTSUBSET" >&2
  echo "先安装 fonttools（python3 -m pip install fonttools），或用 PYFTSUBSET= 指定路径。" >&2
  exit 1
fi
[ -s "$GLYPHS_FILE" ] || { echo "缺少图标名单：$GLYPHS_FILE" >&2; exit 1; }

# 常用字符：ASCII、Latin-1、Latin Extended-A/B、组合变音符、常用标点/货币/数学、
# 箭头、技术符号、制表符、方块、几何图形、常用符号/装饰符号、变体选择符。
# 等宽所需的基本字符和制表符都在里面。
BASE='U+0020-024F,U+0300-036F,U+2000-206F,U+2070-209F,U+20A0-20BF,U+2100-218F,U+2190-22FF,U+2302-232B,U+2500-257F,U+2580-259F,U+25A0-25FF,U+2600-26FF,U+2700-27BF,U+27C0-27FF,U+2900-2BFF,U+FE00-FE0F,U+FEFF,U+FFFD'

# Nerd Fonts 私用区里保留的完整区段：
#   Pomicons、Powerline（含 extra）、Seti/custom、Devicons、Codicons、Octicons。
# Font Awesome 只保留 fa-glyphs.txt 里的常用图标（完整 U+F000-F2FF 和
# Material Design 的 U+F0001-F1AF0 太大，取舍写进 PR 和 README）。
PUA='U+E000-E00A,U+E0A0-E0D7,U+E5FA-E6B8,U+E700-E8EF,U+EA60-EC1E,U+F400-F533'

mkdir -p "$OUT_DIR"
total=0
for weight in Regular Medium Bold; do
  src="$SRC_DIR/JetBrainsMonoNerdFont-$weight.ttf"
  [ -s "$src" ] || { echo "找不到源字体：$src" >&2; exit 1; }
  out="$OUT_DIR/JetBrainsMonoNerdFont-$weight.ttf"
  "$PYFTSUBSET" "$src" \
    --unicodes="$BASE,$PUA" \
    --glyphs-file="$GLYPHS_FILE" \
    --output-file="$out" \
    --no-hinting \
    --layout-features='' \
    --drop-tables+=GSUB,GPOS,GDEF,kern,PfEd \
    --name-IDs='*' \
    --name-languages='*' \
    --no-glyph-names \
    --ignore-missing-unicodes \
    --ignore-missing-glyphs
  size=$(wc -c < "$out" | tr -d ' ')
  echo "$weight: $size bytes"
  total=$((total + size))
done
echo "total: $total bytes (target <= $TARGET_BYTES)"
[ "$total" -le "$TARGET_BYTES" ] || {
  echo "子集合计超过目标：$total > $TARGET_BYTES" >&2
  exit 1
}

# 核对产物仍是 TrueType（glyf），name 表里的版权和 OFL 声明还在。
PYTHON=${PYTHON:-}
if [ -z "$PYTHON" ] && [ -x "$(dirname "$PYFTSUBSET")/python" ]; then
  PYTHON="$(dirname "$PYFTSUBSET")/python"
fi
[ -n "$PYTHON" ] || PYTHON=python3
"$PYTHON" - "$OUT_DIR" <<'PY'
import os
import sys
from fontTools.ttLib import TTFont

root = sys.argv[1]
for weight in ("Regular", "Medium", "Bold"):
    path = os.path.join(root, f"JetBrainsMonoNerdFont-{weight}.ttf")
    font = TTFont(path)
    assert "glyf" in font and "CFF " not in font and "CFF2" not in font, path
    name = font["name"]
    copyright_text = name.getDebugName(0) or ""
    license_text = name.getDebugName(13) or ""
    assert "JetBrains Mono Project Authors" in copyright_text, (path, copyright_text)
    assert "SIL Open Font License" in license_text, (path, license_text)
    assert os.path.getsize(path) > 0
print("verified: glyf outlines and name-table copyright/OFL strings")
PY
