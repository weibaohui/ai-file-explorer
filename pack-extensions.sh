#!/bin/sh
# pack-extensions.sh —— 用仓库里的 extensions/ 生成主题和技能两个独立发布包

set -eu
cd "$(dirname "$0")"

THEME_SRC=extensions/theme
SKILLS_SRC=extensions/skills
EXTENSIONS_DIR=dist/extensions

VERSION=$(sed -n 's/^project(FileExplorer VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
case "${EXT_REF:-}" in
  v[0-9]*|vtest) VERSION=${EXT_REF} ;;
  *) VERSION=v${VERSION} ;;
esac
if [ ! -d "$THEME_SRC" ]; then
  echo "缺少 ${THEME_SRC}" >&2
  exit 1
fi
if [ ! -d "$SKILLS_SRC" ]; then
  echo "缺少 ${SKILLS_SRC}" >&2
  exit 1
fi

rm -rf dist/theme
mkdir -p dist/theme
cp -R "$THEME_SRC/" dist/theme/
mkdir -p "$EXTENSIONS_DIR"
rm -f "$EXTENSIONS_DIR"/FileExplorer-theme-*.zip "$EXTENSIONS_DIR"/FileExplorer-theme-*.zip.sha256
THEME_ZIP="$EXTENSIONS_DIR/FileExplorer-theme-${VERSION}.zip"
ditto -c -k --keepParent --norsrc dist/theme "$THEME_ZIP"
THEME_SUM=$(shasum -a 256 "$THEME_ZIP")
[ -n "$THEME_SUM" ] || { echo "无法计算 $THEME_ZIP 的 SHA-256" >&2; exit 1; }
printf '%s\n' "${THEME_SUM%% *}" > "$THEME_ZIP.sha256"
echo "theme zip: $THEME_ZIP"
echo "theme sha256: $THEME_ZIP.sha256"

rm -rf dist/skills
mkdir -p dist/skills
cp -R "$SKILLS_SRC/" dist/skills/
mkdir -p "$EXTENSIONS_DIR"
rm -f "$EXTENSIONS_DIR"/FileExplorer-skills-*.zip "$EXTENSIONS_DIR"/FileExplorer-skills-*.zip.sha256
SKILLS_ZIP="$EXTENSIONS_DIR/FileExplorer-skills-${VERSION}.zip"
ditto -c -k --keepParent --norsrc dist/skills "$SKILLS_ZIP"
SKILLS_SUM=$(shasum -a 256 "$SKILLS_ZIP")
[ -n "$SKILLS_SUM" ] || { echo "无法计算 $SKILLS_ZIP 的 SHA-256" >&2; exit 1; }
printf '%s\n' "${SKILLS_SUM%% *}" > "$SKILLS_ZIP.sha256"
echo "skills zip: $SKILLS_ZIP"
echo "skills sha256: $SKILLS_ZIP.sha256"

rm -rf dist/theme dist/skills
