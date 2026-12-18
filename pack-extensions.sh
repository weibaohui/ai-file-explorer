#!/bin/sh
# pack-extensions.sh —— 用仓库里的 extensions/ 生成主题和技能两个独立发布包

set -eu
cd "$(dirname "$0")"

THEME_SRC=extensions/theme
SKILLS_SRC=extensions/skills
VERSION=$(sed -n 's/^project(FileExplorer VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
case "${PKG_REF:-}" in
  v[0-9]*) VERSION=${PKG_REF} ;;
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
rm -f "dist/FileExplorer-theme-${VERSION}.zip"
ditto -c -k --keepParent --norsrc dist/theme "dist/FileExplorer-theme-${VERSION}.zip"
echo "theme zip: dist/FileExplorer-theme-${VERSION}.zip"

rm -rf dist/skills
mkdir -p dist/skills
cp -R "$SKILLS_SRC/" dist/skills/
rm -f "dist/FileExplorer-skills-${VERSION}.zip"
ditto -c -k --keepParent --norsrc dist/skills "dist/FileExplorer-skills-${VERSION}.zip"
echo "skills zip: dist/FileExplorer-skills-${VERSION}.zip"

rm -rf dist/theme dist/skills
