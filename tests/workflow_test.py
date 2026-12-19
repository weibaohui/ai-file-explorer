#!/usr/bin/env python3
"""Check tag-release packaging and the workflow's exact release inputs."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
WORKFLOW = (ROOT / ".github/workflows/build.yml").read_text()

release_jobs = re.findall(r"(?m)^  (\w[\w-]*):\n    name: release\n    needs: build\n    if: startsWith\(github\.ref, 'refs/tags/'\)\n", WORKFLOW)
if release_jobs != ["release"]:
    sys.exit(f"expected exactly one gated final release job, found {release_jobs}")

expected = [
    "dist/FileExplorer-macos-arm64/FileExplorer-${{ github.ref_name }}-arm64.zip",
    "dist/FileExplorer-macos-x64/FileExplorer-${{ github.ref_name }}-x64.zip",
    "dist/FileExplorer-macos-universal/FileExplorer-${{ github.ref_name }}-universal.zip",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-theme-${{ needs.build.outputs.extension_ref }}.zip",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-skills-${{ needs.build.outputs.extension_ref }}.zip",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-theme-${{ needs.build.outputs.extension_ref }}.zip.sha256",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-skills-${{ needs.build.outputs.extension_ref }}.zip.sha256",
]
for path in expected:
    if WORKFLOW.count(f"file: {path}\n") != 1:
        sys.exit(f"expected exactly one explicit release upload for {path}")
if not re.search(r"(?m)^            dist/FileExplorer-\$\{\{ env\.PKG_REF \}\}-\$\{\{ matrix\.suffix \}\}\.zip$", WORKFLOW):
    sys.exit("workflow artifact upload must use the sanitized package ref")
if not re.search(r"(?m)^            \$\{\{ matrix\.name == 'macos-universal' && format\('dist/extensions/FileExplorer-theme-\{0\}\.zip', env\.EXT_REF\) \|\| '' \}\}$", WORKFLOW):
    sys.exit("theme artifact path must use the unified extension ref")
if not re.search(r"(?m)^            \$\{\{ matrix\.name == 'macos-universal' && format\('dist/extensions/FileExplorer-skills-\{0\}\.zip', env\.EXT_REF\) \|\| '' \}\}$", WORKFLOW):
    sys.exit("skills artifact path must use the unified extension ref")
if not re.search(r"(?m)^            \$\{\{ matrix\.name == 'macos-universal' && format\('dist/extensions/FileExplorer-theme-\{0\}\.zip\.sha256', env\.EXT_REF\) \|\| '' \}\}$", WORKFLOW):
    sys.exit("theme checksum artifact path must use the unified extension ref")
if not re.search(r"(?m)^            \$\{\{ matrix\.name == 'macos-universal' && format\('dist/extensions/FileExplorer-skills-\{0\}\.zip\.sha256', env\.EXT_REF\) \|\| '' \}\}$", WORKFLOW):
    sys.exit("skills checksum artifact path must use the unified extension ref")
if "extension_ref: ${{ steps.refs.outputs.extension_ref }}" not in WORKFLOW:
    sys.exit("build job must expose the unified extension ref")
if "EXT_REF: ${{ steps.refs.outputs.extension_ref }}" not in WORKFLOW:
    sys.exit("packaging must receive the unified extension ref")
if "EXT_REF: ${{ needs.build.outputs.extension_ref }}" not in WORKFLOW:
    sys.exit("release checks must consume the build job output")
if "EXT_REF=" not in WORKFLOW:
    sys.exit("workflow must compute the unified extension ref")

release_job = re.search(r"(?ms)^  release:\n(?:^    .*\n|^\n)+", WORKFLOW)
if release_job is None:
    sys.exit("expected one release job")
if "file_glob: true" in release_job.group(0):
    sys.exit("release upload must not use a cross-job glob")
if WORKFLOW.count("${{ needs.build.outputs.extension_ref }}") != 5:
    sys.exit("release must consume the propagated extension ref exactly five times")

downloaded_files = [
    "dist/FileExplorer-macos-arm64/FileExplorer-$REF-arm64.zip",
    "dist/FileExplorer-macos-x64/FileExplorer-$REF-x64.zip",
    "dist/FileExplorer-macos-universal/FileExplorer-$REF-universal.zip",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-theme-$EXT_REF.zip",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-skills-$EXT_REF.zip",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-theme-$EXT_REF.zip.sha256",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-skills-$EXT_REF.zip.sha256",
]
for path in downloaded_files:
    if f'"{path}"' not in WORKFLOW:
        sys.exit(f"release must explicitly validate downloaded path {path}")
if 'test "${#files[@]}" -eq 5' not in WORKFLOW:
    sys.exit("release must require exactly five explicit files")
if "for file in dist/FileExplorer-*/FileExplorer-*.zip" in WORKFLOW:
    sys.exit("release must not count a flattened glob that cannot see extension files")

pack_test = (ROOT / "tests/pack_test.sh").read_text()
for pattern in ("dist/extensions/FileExplorer-theme-v0.9.0-old.zip", "dist/extensions/FileExplorer-skills-v0.9.0-old.zip",
                "dist/extensions/FileExplorer-theme-v0.9.0-old.zip.sha256",
                "dist/extensions/FileExplorer-skills-v0.9.0-old.zip.sha256"):
    if pattern not in pack_test:
        sys.exit(f"packaging test does not seed stale {pattern}")
pack_script = (ROOT / "pack-extensions.sh").read_text()
if "EXTENSIONS_DIR=dist/extensions" not in pack_script:
    sys.exit("extension archives must live in a separate output directory")
if '$EXTENSIONS_DIR"/FileExplorer-theme-*.zip' not in pack_script:
    sys.exit("pack-extensions.sh does not clean stale theme archives")
if '$EXTENSIONS_DIR"/FileExplorer-skills-*.zip' not in pack_script:
    sys.exit("pack-extensions.sh does not clean stale skills archives")
if 'case "${EXT_REF:-}" in' not in pack_script or "VERSION=v${VERSION}" not in pack_script:
    sys.exit("packaging must use EXT_REF and always emit a v-prefixed fallback")
if 'case "${PKG_REF:-}" in' in pack_script:
    sys.exit("packaging must not derive its version from PKG_REF")
if 'test ! -e "dist/extensions/FileExplorer-theme-v0.9.0-old.zip"' not in pack_test or 'test ! -e "dist/extensions/FileExplorer-skills-v0.9.0-old.zip"' not in pack_test:
    sys.exit("packaging test does not assert stale archives were deleted")
if 'test ! -e "dist/extensions/FileExplorer-theme-v0.9.0-old.zip.sha256"' not in pack_test or 'test ! -e "dist/extensions/FileExplorer-skills-v0.9.0-old.zip.sha256"' not in pack_test:
    sys.exit("packaging test does not assert stale checksums were deleted")

print("workflow release: OK")
