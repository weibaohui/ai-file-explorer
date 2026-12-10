#!/bin/sh
# pack.sh —— 把编译好的可执行文件组装成可以直接双击运行的 .app，打成 zip
#
# 本地和 GitHub Actions 都用它打包。产物在 dist/ 里：
#   dist/ai-file-explorer.app                          双击就能跑
#   dist/ai-file-explorer-<ref>-<架构>.zip             发出去的包
#
# 用法:
#   ./pack.sh                       # 打包 build/ai-file-explorer
#   ./pack.sh build/其他产物        # 打包指定的可执行文件
#   PKG_REF=v0.2.0 ./pack.sh        # 指定版本号（tag 构建时 CI 会设）
set -e
cd "$(dirname "$0")"

BIN=${1:-build/ai-file-explorer}
if [ ! -x "$BIN" ]; then
  echo "找不到可执行文件：$BIN（先 ./build.sh 编译一个）" >&2
  exit 1
fi

# 中文字体：app 里要带一份（双击启动时工作目录不是仓库根，得从
# Contents/Resources/fonts 里找）。没有就下载，跟 build.sh 一个来源；
# 下载失败直接退出——没有字体的包打出来中文是方块
mkdir -p fonts
if [ ! -s fonts/NotoSansSC-Regular.otf ]; then
  echo "下载中文字体到 fonts/NotoSansSC-Regular.otf ..."
  curl -sfL --retry 3 --retry-delay 2 --max-time 600 -o fonts/NotoSansSC-Regular.otf \
    "https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/SimplifiedChinese/NotoSansCJKsc-Regular.otf" \
    || { rm -f fonts/NotoSansSC-Regular.otf; echo "字体下载失败" >&2; exit 1; }
fi

# 版本号：tag 构建用 tag（去掉开头的 v），其余用 CMakeLists 里的
VER=$(sed -n 's/^project(ai_file_explorer VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
case "${PKG_REF:-}" in
  v[0-9]*) VER=${PKG_REF#v} ;;
esac
REF=${PKG_REF:-$VER}
REF=${REF//\//-}    # PR 的 ref 长得像 "17/merge"，不能进文件名

# 架构名：arm64 / x64 / universal
case "$(lipo -archs "$BIN")" in
  *arm64*x86_64*|*x86_64*arm64*) ARCH=universal ;;
  arm64)   ARCH=arm64 ;;
  x86_64)  ARCH=x64 ;;
  *)       ARCH=unknown ;;
esac

APP=dist/ai-file-explorer.app
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/fonts"
cp "$BIN" "$APP/Contents/MacOS/ai-file-explorer"
strip "$APP/Contents/MacOS/ai-file-explorer" 2>/dev/null || true
cp fonts/NotoSansSC-Regular.otf "$APP/Contents/Resources/fonts/"
cp assets/icon.icns "$APP/Contents/Resources/AppIcon.icns"
sed "s/__VERSION__/$VER/" assets/Info.plist > "$APP/Contents/Info.plist"

# ad-hoc 签名：不是公证过的正式签名，本地双击能跑；发给别人时第一次打开
# 要右键「打开」，或者 xattr -cr 掉 quarantine
codesign --force --sign - "$APP"

ZIP=dist/ai-file-explorer-$REF-$ARCH.zip
# --keepParent：zip 里带着 ai-file-explorer.app/ 这层文件夹，解压出来直接拖「应用程序」
ditto -c -k --keepParent --sequesterRsrc "$APP" "$ZIP"

echo "app: $APP"
echo "zip: $ZIP（版本 $VER，$ARCH）"
