#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

ver=$(sed -n 's/^project(FileExplorer VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
mkdir -p dist/extensions
printf stale > "dist/extensions/FileExplorer-theme-v0.9.0-old.zip"
printf stale > "dist/extensions/FileExplorer-skills-v0.9.0-old.zip"
EXT_REF="v$ver" ./pack-extensions.sh >/dev/null
theme_zip=dist/extensions/FileExplorer-theme-v$ver.zip
skills_zip=dist/extensions/FileExplorer-skills-v$ver.zip
test -s "$theme_zip"
test -s "$skills_zip"
test ! -e "dist/extensions/FileExplorer-theme-v0.9.0-old.zip"
test ! -e "dist/extensions/FileExplorer-skills-v0.9.0-old.zip"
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
EXT_REF=0.4.0 ./pack-extensions.sh >/dev/null
test -s "dist/extensions/FileExplorer-theme-$ver.zip"
test -s "dist/extensions/FileExplorer-skills-$ver.zip"
versioned_ref=v0.9.0-test
ln -s /tmp/pack-extensions-should-not-exist "dist/extensions/FileExplorer-theme-$versioned_ref.zip"
EXT_REF=$versioned_ref ./pack-extensions.sh >/dev/null
if [ -L "dist/extensions/FileExplorer-theme-$versioned_ref.zip" ]; then
  echo "theme zip destination was followed" >&2
  exit 1
fi
test -s "dist/extensions/FileExplorer-theme-$versioned_ref.zip"
find dist/extensions -maxdepth 1 \( -name 'FileExplorer-theme-*.zip' -o -name 'FileExplorer-skills-*.zip' \) -delete
echo "pack tests: OK"
