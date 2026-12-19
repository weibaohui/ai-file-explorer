#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

ver=$(sed -n 's/^project(FileExplorer VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
test_dir=$(mktemp -d "${TMPDIR:-/tmp}/afe-pack-test.XXXXXX")
cleanup() {
  rm -rf "$test_dir"
}
trap cleanup EXIT HUP INT TERM
log=$test_dir/pack-test.log
fail() {
  echo "--- pack test failure ---" >&2
  cat "$log" >&2 || true
  echo "--- dist/extensions ---" >&2
  find dist/extensions -maxdepth 1 -ls >&2 2>/dev/null || true
  exit 1
}
run_sh() {
  printf '$ %s\n' "$*" >>"$log"
  "$@" >>"$log" 2>&1
}
run_pack() {
  printf '$ EXT_REF=%s ./pack-extensions.sh\n' "$1" >>"$log"
  EXT_REF=$1 ./pack-extensions.sh >>"$log" 2>&1
}
require() {
  if ! "$@"; then
    printf '$ %s\n' "$*" >>"$log"
    fail
  fi
}
mkdir -p dist/extensions
printf stale > "dist/extensions/FileExplorer-theme-v0.9.0-old.zip"
printf stale > "dist/extensions/FileExplorer-skills-v0.9.0-old.zip"
printf stale > "dist/extensions/FileExplorer-theme-v0.9.0-old.zip.sha256"
printf stale > "dist/extensions/FileExplorer-skills-v0.9.0-old.zip.sha256"
run_pack "v$ver"
theme_zip=dist/extensions/FileExplorer-theme-v$ver.zip
skills_zip=dist/extensions/FileExplorer-skills-v$ver.zip
require test -s "$theme_zip"
require test -s "$skills_zip"
require test ! -e "dist/extensions/FileExplorer-theme-v0.9.0-old.zip"
require test ! -e "dist/extensions/FileExplorer-skills-v0.9.0-old.zip"
require test ! -e "dist/extensions/FileExplorer-theme-v0.9.0-old.zip.sha256"
require test ! -e "dist/extensions/FileExplorer-skills-v0.9.0-old.zip.sha256"
require test -s "$theme_zip.sha256"
require test -s "$skills_zip.sha256"
require test "$(cat "$theme_zip.sha256")" = "$(shasum -a 256 "$theme_zip" | awk '{print $1}')"
require test "$(cat "$skills_zip.sha256")" = "$(shasum -a 256 "$skills_zip" | awk '{print $1}')"
rm -rf dist/pack-test
mkdir -p dist/pack-test/theme dist/pack-test/skills
run_sh unzip -q "$theme_zip" -d dist/pack-test/theme
run_sh unzip -q "$skills_zip" -d dist/pack-test/skills
require test "$(ls -A dist/pack-test/theme)" = "theme"
require test "$(ls -A dist/pack-test/skills)" = "skills"
require test ! -e dist/theme
require test ! -e dist/skills
run_sh diff -rq extensions/theme dist/pack-test/theme/theme
run_sh diff -rq extensions/skills dist/pack-test/skills/skills
rm -rf dist/pack-test "$theme_zip" "$skills_zip"
run_pack "vtest"
require test -s "dist/extensions/FileExplorer-theme-vtest.zip"
require test -s "dist/extensions/FileExplorer-skills-vtest.zip"
require test -s "dist/extensions/FileExplorer-theme-vtest.zip.sha256"
require test -s "dist/extensions/FileExplorer-skills-vtest.zip.sha256"
versioned_ref=v0.9.0-test
ln -s /tmp/pack-extensions-should-not-exist "dist/extensions/FileExplorer-theme-$versioned_ref.zip"
run_pack "$versioned_ref"
require test ! -L "dist/extensions/FileExplorer-theme-$versioned_ref.zip"
require test -s "dist/extensions/FileExplorer-theme-$versioned_ref.zip"
find dist/extensions -maxdepth 1 \( -name 'FileExplorer-theme-*.zip' -o -name 'FileExplorer-skills-*.zip' \
  -o -name 'FileExplorer-theme-*.zip.sha256' -o -name 'FileExplorer-skills-*.zip.sha256' \) -delete
echo "pack tests: OK"
