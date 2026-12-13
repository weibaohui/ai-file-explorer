"""Check direct C/Objective-C dependencies without needing the macOS SDK."""
import re
import sys
from pathlib import Path

SRC = Path(__file__).resolve().parents[1] / "src"
INCLUDE = re.compile(r'^\s*#\s*(?:include|import)\s*[<"]([^>"]+)[>"]')
CORE = {"base.h", "fs.h", "fs.c", "nav.h", "nav.c", "monotonic.h"}


def violation(owner, target):
    if owner in CORE and target not in CORE:
        return "基础层只能依赖基础层"
    if owner.startswith("ai/client/") and not (
        target.startswith("ai/client/") or target in CORE | {"ai/core/text.h", "ai/core/config.h"}
    ):
        return "模型客户端不能依赖应用状态、技能或界面"
    if not owner.startswith("ai/") and target.startswith("ai/") and target != "ai/ai.h":
        return "AI 模块仅通过 ai/ai.h 对外提供能力"
    if owner.startswith("browser/") and (target.startswith(("views/", "ai/")) or target == "afe.h"):
        return "浏览器不能直接依赖视图、AI 或聚合头文件"
    if target.endswith("/internal.h") and not owner.startswith(target.rsplit("/", 1)[0] + "/"):
        return "内部头文件仅限模块内部使用"


def check(path):
    owner = path.relative_to(SRC).as_posix()
    for line_no, line in enumerate(path.read_text().splitlines(), 1):
        match = INCLUDE.match(line)
        if match:
            name = match.group(1)
            target = (path.parent / name).resolve()
            if not target.is_file():
                target = (SRC / name).resolve()
            if target.is_file() and SRC in target.parents:
                error = violation(owner, target.relative_to(SRC).as_posix())
                if error:
                    yield f"src/{owner}:{line_no}: {error} ({name})"
        if owner != "jobs.c" and re.search(r"\bpthread_create\s*\(", line.split("//")[0]):
            yield f"src/{owner}:{line_no}: 后台任务统一由 jobs.c 调度"


if __name__ == "__main__":
    errors = [error for path in sorted(SRC.rglob("*")) if path.suffix in {".c", ".h", ".m"}
              for error in check(path)]
    if errors:
        sys.exit("\n".join(errors))
    print("architecture: OK")
