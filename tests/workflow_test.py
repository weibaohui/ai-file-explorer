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
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-theme-${{ env.EXT_REF }}.zip",
    "dist/FileExplorer-macos-universal/extensions/FileExplorer-skills-${{ env.EXT_REF }}.zip",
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
if "EXT_REF=" not in WORKFLOW:
    sys.exit("workflow must compute the unified extension ref")

release_job = re.search(r"(?ms)^  release:\n(?:^    .*\n|^\n)+", WORKFLOW)
if release_job is None:
    sys.exit("expected one release job")
if "file_glob: true" in release_job.group(0):
    sys.exit("release upload must not use a cross-job glob")

pack_test = (ROOT / "tests/pack_test.sh").read_text()
for pattern in ("dist/extensions/FileExplorer-theme-v0.9.0-old.zip", "dist/extensions/FileExplorer-skills-v0.9.0-old.zip"):
    if pattern not in pack_test:
        sys.exit(f"packaging test does not seed stale {pattern}")
pack_script = (ROOT / "pack-extensions.sh").read_text()
if "EXTENSIONS_DIR=dist/extensions" not in pack_script:
    sys.exit("extension archives must live in a separate output directory")
if '$EXTENSIONS_DIR"/FileExplorer-theme-*.zip' not in pack_script:
    sys.exit("pack-extensions.sh does not clean stale theme archives")
if '$EXTENSIONS_DIR"/FileExplorer-skills-*.zip' not in pack_script:
    sys.exit("pack-extensions.sh does not clean stale skills archives")
if 'test ! -e "dist/extensions/FileExplorer-theme-v0.9.0-old.zip"' not in pack_test or 'test ! -e "dist/extensions/FileExplorer-skills-v0.9.0-old.zip"' not in pack_test:
    sys.exit("packaging test does not assert stale archives were deleted")

print("workflow release: OK")
