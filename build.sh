#!/bin/sh
# build.sh —— 一键构建：准备中文字体 + 编译
#
# 用法:
#   ./build.sh                 # 配置并编译到 build/ai-file-explorer
#   CUI_DIR=/path/to/CUI ./build.sh
#   ./build.sh --shot out.png  # 编译后离屏截一张图（不显示窗口）
#   AFE_ENABLE_AI=OFF ./build.sh   # 不带 AI 功能的版本，编到 build-noai/ 里（好和带 AI 的那个并存）
set -e
cd "$(dirname "$0")"

CUI_DIR=${CUI_DIR:-../CUI}
# 带不带 AI 功能（右键菜单里的「AI 智能操作」、设置里的「AI」那一栏）。
# 自测里同时编的假模型服务只有带 AI 的构建里才有
AFE_ENABLE_AI=${AFE_ENABLE_AI:-ON}
BUILD_DIR=build
if [ "$AFE_ENABLE_AI" = "OFF" ]; then BUILD_DIR=build-noai; fi
if [ ! -f "$CUI_DIR/CMakeLists.txt" ]; then
  echo "找不到 CUI 源码：$CUI_DIR（用 CUI_DIR=... 指定）" >&2
  exit 1
fi

# 中文字体：优先用仓库里的 fonts/，没有就下载 Noto Sans SC（约 16 MB）
mkdir -p fonts
if [ ! -s fonts/NotoSansSC-Regular.otf ] && [ ! -s "/System/Library/Fonts/Supplemental/Arial Unicode.ttf" ]; then
  echo "下载中文字体到 fonts/NotoSansSC-Regular.otf ..."
  curl -sL --max-time 300 -o fonts/NotoSansSC-Regular.otf \
    "https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf" || true
fi

cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DCUI_DIR="$CUI_DIR" -DAFE_ENABLE_AI="$AFE_ENABLE_AI" >/dev/null
cmake --build "$BUILD_DIR" -j 8

echo "可执行文件: $(pwd)/$BUILD_DIR/ai-file-explorer"

if [ "$1" = "--shot" ] && [ -n "$2" ]; then
  shift 2
  AFE_HIDDEN=1 "./$BUILD_DIR/ai-file-explorer" --hidden --shot "$1" "$@"
  echo "截图: $1"
fi
