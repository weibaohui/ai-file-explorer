#!/bin/sh
# pack.sh —— 把编译好的可执行文件组装成可以直接双击运行的 .app，打成 zip
#
# 本地和 GitHub Actions 都用它打包。产物在 dist/ 里：
#   dist/FileExplorer.app                          双击就能跑
#   dist/FileExplorer-<ref>-<架构>.zip             发出去的包
#
# 用法:
#   ./pack.sh                       # 打包 build/FileExplorer
#   ./pack.sh build/其他产物        # 打包指定的可执行文件
#   PKG_REF=v0.2.0 ./pack.sh        # 指定版本号（tag 构建时 CI 会设）
set -e
cd "$(dirname "$0")"

BIN=${1:-build/FileExplorer}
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

# 内嵌等宽字体：JetBrainsMono Nerd Font 的三个子集字重（tools/fonts/ 生成）。
# 合计必须控制在 1.5 MiB 内；少一个或超了都不打包
FONT_BYTES=0
for weight in Regular Medium Bold; do
  font="assets/fonts/JetBrainsMonoNerdFont-$weight.ttf"
  test -s "$font" || { echo "缺少内嵌字体：$font" >&2; exit 1; }
  size=$(wc -c < "$font" | tr -d ' ')
  FONT_BYTES=$((FONT_BYTES + size))
done
[ "$FONT_BYTES" -le 1572864 ] || { echo "内嵌字体合计 ${FONT_BYTES} 字节，超过 1.5 MiB" >&2; exit 1; }

# 版本号：tag 构建用 tag（去掉开头的 v），其余用 CMakeLists 里的
VER=$(sed -n 's/^project(FileExplorer VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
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

APP=dist/FileExplorer.app
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/fonts"
cp "$BIN" "$APP/Contents/MacOS/FileExplorer"
strip "$APP/Contents/MacOS/FileExplorer" 2>/dev/null || true
cp fonts/NotoSansSC-Regular.otf "$APP/Contents/Resources/fonts/"
cp assets/fonts/JetBrainsMonoNerdFont-Regular.ttf \
   assets/fonts/JetBrainsMonoNerdFont-Medium.ttf \
   assets/fonts/JetBrainsMonoNerdFont-Bold.ttf \
   "$APP/Contents/Resources/fonts/"
cp assets/icon.icns "$APP/Contents/Resources/AppIcon.icns"

# 随包分发第三方许可证和声明：CUI 的 MIT 许可证与内嵌字体/图标/Unicode/stb 清单、
# 中文字体和 JetBrainsMono Nerd Font 的 OFL、yyjson 的 MIT。源文件在 assets/licenses/ 和 third_party/yyjson/
mkdir -p "$APP/Contents/Resources/licenses"
cp assets/licenses/* "$APP/Contents/Resources/licenses/"
cp third_party/yyjson/LICENSE "$APP/Contents/Resources/licenses/LICENSE-yyjson.txt"
for f in THIRD_PARTY.md CUI-LICENSE.txt CUI-THIRD_PARTY.md LICENSE-Inter.txt LICENSE-Geist.txt \
         LICENSE-Lucide.txt LICENSE-Unicode.txt LICENSE-NotoSansCJK.txt LICENSE-yyjson.txt \
         LICENSE-JetBrainsMonoNerdFont.txt; do
  test -s "$APP/Contents/Resources/licenses/$f" || { echo "缺少许可证文件：$f" >&2; exit 1; }
done

sed "s/__VERSION__/$VER/" assets/Info.plist > "$APP/Contents/Info.plist"

# ad-hoc 签名：不是公证过的正式签名，本地双击能跑；发给别人时第一次打开
# 要右键「打开」，或者 xattr -cr 掉 quarantine
codesign --force --sign - "$APP"

ZIP=dist/FileExplorer-$REF-$ARCH.zip
# --keepParent：zip 里带着 FileExplorer.app/ 这层文件夹，解压出来直接拖「应用程序」
ditto -c -k --keepParent --sequesterRsrc "$APP" "$ZIP"

if [ "${AFE_PACK_EXTENSIONS:-1}" = 1 ]; then
  ./pack-extensions.sh
fi

echo "app: $APP"
echo "zip: $ZIP（版本 $VER，$ARCH）"
