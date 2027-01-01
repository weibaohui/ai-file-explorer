#!/usr/bin/env python3
"""检查基准 churn 脚本和 tests/bench.sh 不受 PATH 上 rm/mv 替身的影响。

issue #191：tests/scenarios/bench.c 的 bench_spawn_churn 用 /bin/sh -c 起外部脚本，
mv/rm 不带路径时会走 PATH 最前面的替身（例如 Claude Code 的 rm-guard，每次约 10 ms），
strict watch 基准因此在 phase 25 超时。这里验证两件事：

1. 从 tests/scenarios/bench.c 取出 churn 脚本，在 PATH 最前面放会记账的慢 rm/mv 替身，
   跑完 create/rename/delete/cleanup，替身一次都没被调用，且文件操作结果正确；
2. tests/bench.sh 在同样环境下对非系统路径的 rm/mv 给出警告，系统 PATH 下不警告。
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BENCH_C = ROOT / "tests/scenarios/bench.c"
BENCH_SH = ROOT / "tests/bench.sh"
C_ESCAPES = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"', "'": "'"}
SYSTEM_PATH = "/usr/bin:/bin:/usr/sbin:/sbin"


def fail(message):
    sys.exit(message)


def decode_c_literal(text):
    out = []
    i = 0
    while i < len(text):
        ch = text[i]
        if ch != "\\":
            out.append(ch)
            i += 1
            continue
        if i + 1 >= len(text) or text[i + 1] not in C_ESCAPES:
            fail(f"bench.c 的 churn 脚本里有不认识的转义: {text[i:i + 2]!r}")
        out.append(C_ESCAPES[text[i + 1]])
        i += 2
    return "".join(out)


def churn_script():
    source = BENCH_C.read_text(encoding="utf-8")
    anchor = source.find("static void bench_spawn_churn")
    if anchor < 0:
        fail("tests/scenarios/bench.c 里找不到 bench_spawn_churn")
    marker = source.find("char script[] =", anchor)
    if marker < 0:
        fail("bench_spawn_churn 里找不到 churn 脚本")
    pos = marker + len("char script[] =")
    literal = re.compile(r'\s*"((?:[^"\\]|\\.)*)"')
    parts = []
    while True:
        match = literal.match(source, pos)
        if not match:
            break
        parts.append(decode_c_literal(match.group(1)))
        pos = match.end()
    if not parts or not source.startswith(";", pos):
        fail("churn 脚本不是连续的 C 字符串字面量")
    return "".join(parts)


def names(path):
    return sorted(entry.name for entry in path.iterdir())


def main():
    script = churn_script()
    with tempfile.TemporaryDirectory(prefix="afe-bench-path-test.") as tmp_text:
        tmp = Path(tmp_text)
        shim = tmp / "shim"
        shim.mkdir()
        called = tmp / "shim-called"
        for tool in ("rm", "mv"):
            wrapper = shim / tool
            wrapper.write_text(
                "#!/bin/sh\n"
                f'printf "%s\\n" "{tool}" >> "{called}"\n'
                "sleep 0.05\n"
                f'exec /bin/{tool} "$@"\n',
                encoding="utf-8",
            )
            wrapper.chmod(0o755)
        work = tmp / "work"
        work.mkdir()
        env = os.environ.copy()
        env["PATH"] = f"{shim}:{env.get('PATH', '')}"

        def run_churn(stage, limit):
            result = subprocess.run(
                ["/bin/sh", "-c", script, "afe-bench-churn", str(work), stage, str(limit)],
                env=env,
                capture_output=True,
                text=True,
            )
            if result.returncode != 0:
                fail(f"churn 阶段 {stage} 退出码 {result.returncode}: {result.stderr.strip()}")
            # 脚本循环最后一步是 i=$((i+1))，单个命令失败不会让退出码非零；
            # 断言没有错误输出才能兜住 rm 丢了 -f（删不存在文件会报错）这类回归
            if result.stderr:
                fail(f"churn 阶段 {stage} 有错误输出: {result.stderr.strip()}")

        run_churn("c", 5)
        if names(work) != [f"w{i}" for i in range(5)]:
            fail(f"create 阶段结果不对: {names(work)}")
        run_churn("r", 3)
        if names(work) != ["r0", "r1", "r2", "w3", "w4"]:
            fail(f"rename 阶段结果不对: {names(work)}")
        run_churn("d", 2)
        if names(work) != ["r2", "w3", "w4"]:
            fail(f"delete 阶段结果不对: {names(work)}")
        run_churn("d", 5)  # 多删不存在的文件：rm -f 语义必须保持
        if names(work) != ["w3", "w4"]:
            fail(f"delete 超量时结果不对: {names(work)}")
        run_churn("x", 5)
        if names(work) != []:
            fail(f"cleanup 阶段结果不对: {names(work)}")
        if called.exists():
            fail(f"churn 脚本调用了 PATH 上的替身: {called.read_text(encoding='utf-8').strip()}")
        print("bench churn: 使用系统 /bin/rm、/bin/mv，未触发 PATH 替身")

        fake_app = str(tmp / "no-such-app")

        def run_bench(path_value):
            return subprocess.run(
                ["/bin/sh", str(BENCH_SH)],
                env={**os.environ, "PATH": path_value, "APP": fake_app},
                capture_output=True,
                text=True,
            )

        warned = run_bench(f"{shim}:{os.environ.get('PATH', '')}")
        if warned.returncode == 0:
            fail("APP 不存在时 bench.sh 应该非零退出")
        # 警告之后要真的继续走到 APP 检查：只有「找不到 APP」这一句才算证明没被警告打断
        if f"找不到 {fake_app}" not in warned.stderr:
            fail(f"bench.sh 警告后没有继续执行: {warned.stderr.strip()!r}")
        for tool in ("rm", "mv"):
            needle = f"警告：{tool} 解析到 {shim / tool}"
            if needle not in warned.stderr:
                fail(f"bench.sh 没有对 PATH 替身 {tool} 给出警告: {warned.stderr.strip()!r}")
        clean = run_bench(SYSTEM_PATH)
        if "警告：" in clean.stderr:
            fail(f"系统 PATH 下 bench.sh 不应警告: {clean.stderr.strip()!r}")
        if f"找不到 {fake_app}" not in clean.stderr:
            fail(f"系统 PATH 下 bench.sh 没有走到 APP 检查: {clean.stderr.strip()!r}")
        print("bench.sh: PATH 替身警告正常，系统 PATH 不警告")
    print("bench path tests: OK")


if __name__ == "__main__":
    main()
