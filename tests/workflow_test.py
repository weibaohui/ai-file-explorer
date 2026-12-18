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
    "dist/FileExplorer-macos-universal/FileExplorer-theme-${{ github.ref_name }}.zip",
    "dist/FileExplorer-macos-universal/FileExplorer-skills-${{ github.ref_name }}.zip",
]
for path in expected:
    if WORKFLOW.count(f"file: {path}\n") != 1:
        sys.exit(f"expected exactly one explicit release upload for {path}")
if not re.search(r"(?m)^            dist/FileExplorer-\$\{\{ env\.PKG_REF \}\}-\$\{\{ matrix\.suffix \}\}\.zip$", WORKFLOW):
    sys.exit("workflow artifact upload must use the sanitized package ref")

release_job = re.search(r"(?ms)^  release:\n(?:^    .*\n|^\n)+", WORKFLOW)
if release_job is None:
    sys.exit("expected one release job")
if "file_glob: true" in release_job.group(0):
    sys.exit("release upload must not use a cross-job glob")

pack_test = (ROOT / "tests/pack_test.sh").read_text()
for pattern in ("FileExplorer-theme-v0.9.0-old.zip", "FileExplorer-skills-v0.9.0-old.zip"):
    if pattern not in pack_test:
        sys.exit(f"packaging test does not seed stale {pattern}")
if "dist/FileExplorer-theme-*.zip" not in (ROOT / "pack-extensions.sh").read_text():
    sys.exit("pack-extensions.sh does not clean stale theme archives")
if "dist/FileExplorer-skills-*.zip" not in (ROOT / "pack-extensions.sh").read_text():
    sys.exit("pack-extensions.sh does not clean stale skills archives")

print("workflow release: OK")
