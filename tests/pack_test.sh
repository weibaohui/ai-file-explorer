#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

ver=$(sed -n 's/^project(FileExplorer VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
PKG_REF="v$ver" ./pack-extensions.sh >/dev/null
theme_zip=dist/FileExplorer-theme-v$ver.zip
skills_zip=dist/FileExplorer-skills-v$ver.zip
test -s "$theme_zip"
test -s "$skills_zip"
rm -rf dist/pack-test
mkdir -p dist/pack-test/theme dist/pack-test/skills
unzip -q "$theme_zip" -d dist/pack-test/theme
unzip -q "$skills_zip" -d dist/pack-test/skills
test "$(ls -A dist/pack-test/theme)" = "theme"
test "$(ls -A dist/pack-test/skills)" = "skills"
test ! -e dist/theme
test ! -e dist/skills
diff -rq extensions/theme dist/pack-test/theme/theme
diff -rq extensions/skills dist/pack-test/skills/skills
rm -rf dist/pack-test "$theme_zip" "$skills_zip"
PKG_REF=vtest ./pack-extensions.sh >/dev/null
test -s "dist/FileExplorer-theme-$ver.zip"
test -s "dist/FileExplorer-skills-$ver.zip"
rm -f "dist/FileExplorer-theme-$ver.zip" "dist/FileExplorer-skills-$ver.zip"
echo "pack tests: OK"
