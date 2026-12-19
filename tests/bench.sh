#!/bin/sh
# bench.sh —— 100k/200k 目录基准（不加入 CI；按需手动跑）
#
# 用法:
#   ./tests/bench.sh                 # 依次跑 100000 和 200000 两项
#   ./tests/bench.sh 100000          # 只跑指定规模
#   AFE_BENCH_FIXTURE_DIR=/tmp/afe-bench-fixtures AFE_BENCH_REUSE=1 ./tests/bench.sh
#
# 每项生成一份确定性的夹具（tests/bench_fixture.py），用 AFE_SELFTEST=bench
# 驱动程序走读目录、排序、筛选、搜索、框选、缩略图、多栏后台重排和空间分析
# 局部刷新，再解析退出时的 AFE_DIAG_JSON 行。JSON 存到 build/bench/bench-<规模>.json。
set -u
cd "$(dirname "$0")/.."

APP=${APP:-build/FileExplorer}
[ -x "$APP" ] || { echo "找不到 ${APP}，先运行 ./build.sh" >&2; exit 1; }
OUT_DIR=${AFE_BENCH_OUT:-build/bench}
mkdir -p "$OUT_DIR"

SANDBOX=$(mktemp -d /tmp/afe-bench.XXXXXX)
cleanup() { rm -rf "$SANDBOX"; }
trap cleanup EXIT

if [ "$#" -gt 0 ]; then
    SIZES="$*"
else
    SIZES=${AFE_BENCH_SIZES:-"100000 200000"}
fi

TOTAL_TIMEOUT=${AFE_BENCH_TIMEOUT:-1200}
PHASE_TIMEOUT=${AFE_BENCH_PHASE_TIMEOUT_MS:-300000}
FAILED=0

for size in $SIZES; do
    case "$size" in
        ''|*[!0-9]*) echo "规模不是数字: $size" >&2; exit 2 ;;
    esac
    if [ "$size" -lt 4096 ]; then
        echo "规模至少 4096 项（后台重排阈值）: $size" >&2
        exit 2
    fi

    if [ -n "${AFE_BENCH_FIXTURE_DIR:-}" ]; then
        mkdir -p "$AFE_BENCH_FIXTURE_DIR"
        FIXTURE_BASE=$(cd "$AFE_BENCH_FIXTURE_DIR" && pwd -P)
        ROOT="$FIXTURE_BASE/$size"
    else
        ROOT="$SANDBOX/fixture-$size"
    fi
    if [ "${AFE_BENCH_REUSE:-0}" = 1 ]; then
        python3 tests/bench_fixture.py "$ROOT" "$size" --reuse || { FAILED=1; continue; }
    else
        python3 tests/bench_fixture.py "$ROOT" "$size" || { FAILED=1; continue; }
    fi

    RUNDIR="$SANDBOX/run-$size"
    rm -rf "$RUNDIR"
    mkdir -p "$RUNDIR"
    printf 'statusbar=0\n' > "$RUNDIR/settings.conf"

    OUT="$RUNDIR/stdout.txt"
    ERR="$RUNDIR/stderr.txt"
    echo "[bench] size=$size running..."
    env \
        AFE_SELFTEST=bench \
        AFE_SELFTEST_IN="$ROOT/big" \
        AFE_SELFTEST_ARG="$ROOT/b_media" \
        AFE_BENCH_USAGE_ROOT="$ROOT" \
        AFE_BENCH_SIZE="$size" \
        AFE_BENCH_PHASE_TIMEOUT_MS="$PHASE_TIMEOUT" \
        AFE_HIDDEN=1 \
        AFE_DIAGNOSTICS=json \
        AFE_WATCH=0 \
        AFE_BOOKMARKS_FILE="$RUNDIR/bookmarks.txt" \
        AFE_SETTINGS_FILE="$RUNDIR/settings.conf" \
        AFE_SESSION_FILE="$RUNDIR/session.txt" \
        AFE_PALETTE_FILE="$RUNDIR/theme-colors.conf" \
        AFE_USAGE_DIR="$RUNDIR/usage" \
        AFE_USAGE_LIST="$RUNDIR/usage.txt" \
        AFE_USAGE_ROOT="$ROOT" \
        AFE_USAGE_POWER=1 \
        AFE_USAGE_IDLE_SEC=0 \
        AFE_AI_TASKS_DIR="$RUNDIR/ai-tasks" \
        AFE_EXTENSIONS_DIR="$RUNDIR/extensions" \
        AFE_SKILLS_DIR="$RUNDIR/skills" \
        AFE_ICONS_DIR="$RUNDIR/icons" \
        "$APP" --hidden "$ROOT/big" >"$OUT" 2>"$ERR" &
    pid=$!
    ( sleep "$TOTAL_TIMEOUT"; kill -TERM "$pid" 2>/dev/null ) &
    watchdog=$!
    wait "$pid"
    status=$?
    kill "$watchdog" 2>/dev/null
    wait "$watchdog" 2>/dev/null

    if [ "$status" -ne 0 ]; then
        echo "[bench] size=$size 程序退出码 $status" >&2
        FAILED=1
    fi
    if grep -q '^BENCH error=' "$OUT"; then
        echo "[bench] size=$size 场景失败: $(grep '^BENCH error=' "$OUT" | tail -n 1)" >&2
        tail -n 40 "$OUT" >&2
        FAILED=1
    fi
    if ! grep -q '^BENCH phase=done' "$OUT"; then
        echo "[bench] size=$size 场景没有走到结束" >&2
        tail -n 40 "$OUT" >&2
        tail -n 40 "$ERR" >&2
        FAILED=1
    fi

    cp "$ERR" "$OUT_DIR/bench-$size.log" 2>/dev/null || true
    if ! python3 - "$ERR" "$size" "$OUT_DIR/bench-$size.json" <<'PY'
import json
import sys

err_path, size, out_path = sys.argv[1], int(sys.argv[2]), sys.argv[3]
doc = None
with open(err_path, "r", encoding="utf-8", errors="replace") as fp:
    for line in fp:
        if line.startswith("AFE_DIAG_JSON "):
            doc = json.loads(line[len("AFE_DIAG_JSON "):])
if doc is None:
    sys.exit("stderr 里没有 AFE_DIAG_JSON 行（程序可能提前结束）")

with open(out_path, "w", encoding="utf-8") as fp:
    json.dump(doc, fp, ensure_ascii=False, indent=2)
    fp.write("\n")

frames = doc["frames"]
jobs = doc["jobs"]
io = doc["io"]
usage = doc["usage"]
thumbs = doc["thumbs"]

partials = [e for e in usage.get("partial", []) if e.get("updated")]
if not partials:
    sys.exit("没有更新成功的 usage.partial 事件")
partial = partials[-1]

errors = []
if frames["count"] <= 0:
    errors.append("frames.count 为 0")
if jobs["count"] <= 0:
    errors.append("jobs.count 为 0")
if io["dir_loads"] <= 0 or io["dir_entries"] < size:
    errors.append(f"目录读取摘要不完整（dir_entries={io['dir_entries']} < {size}）")
if partial["records"] < size:
    errors.append(f"局部刷新重载记录数不足（{partial['records']} < {size}）")
if partial["scanned"] < 2:
    errors.append(f"局部刷新没有扫到 a_small 子树（scanned={partial['scanned']}）")
if partial["write_bytes"] <= 0 or partial["read_bytes"] <= 0:
    errors.append("局部刷新没有记录 compact/reload 的字节数")
if thumbs["hits"] + thumbs["misses"] < 8:
    errors.append("缩略图没有走完 8 张图")
if errors:
    sys.exit("; ".join(errors))

print(f"[bench] size={size}")
print(
    f"  frames: count={frames['count']} p50={frames['p50_ms']:.3f}ms "
    f"p95={frames['p95_ms']:.3f}ms p99={frames['p99_ms']:.3f}ms "
    f"avg={frames['avg_ms']:.3f}ms max={frames['max_ms']:.3f}ms slow={frames['slow']}"
)
print(
    f"  jobs:   count={jobs['count']} queue_p50={jobs['queue_p50_ms']:.3f}ms "
    f"queue_p95={jobs['queue_p95_ms']:.3f}ms work_p50={jobs['work_p50_ms']:.3f}ms "
    f"work_p95={jobs['work_p95_ms']:.3f}ms slow={jobs['slow']}"
)
for kind in jobs.get("by_kind", []):
    print(
        f"  job {kind['name']}: n={kind['count']} queue_p50={kind['queue_p50_ms']:.3f}ms "
        f"queue_p95={kind['queue_p95_ms']:.3f}ms work_p50={kind['work_p50_ms']:.3f}ms "
        f"work_p95={kind['work_p95_ms']:.3f}ms"
    )
print(
    f"  io:     reads={io['reads']} read_bytes={io['read_bytes']} read_ms={io['read_ms']:.1f} "
    f"writes={io['writes']} write_bytes={io['write_bytes']} write_ms={io['write_ms']:.1f} "
    f"dir_loads={io['dir_loads']} dir_entries={io['dir_entries']} dir_ms={io['dir_ms']:.1f}"
)
print(
    f"  partial: count={usage['partial_count']} records={partial['records']} "
    f"scanned={partial['scanned']} scan_ms={partial['scan_ms']:.1f} "
    f"compact_ms={partial['compact_ms']:.1f} load_ms={partial['load_ms']:.1f} "
    f"total_ms={partial['total_ms']:.1f} write_bytes={partial['write_bytes']} "
    f"read_bytes={partial['read_bytes']}"
)
print(
    f"  thumbs: hits={thumbs['hits']} misses={thumbs['misses']} "
    f"bytes={thumbs['bytes']} evictions={thumbs['evictions']} "
    f"decode_reads={thumbs.get('decode_reads', 0)} "
    f"decode_bytes={thumbs.get('decode_bytes', 0)} "
    f"decode_ms={thumbs.get('decode_ms', 0.0):.1f}"
)
print(f"  json:   {out_path}")
PY
    then
        echo "[bench] size=$size 结果校验失败" >&2
        tail -n 40 "$OUT" >&2
        tail -n 40 "$ERR" >&2
        FAILED=1
        continue
    fi
    sed -n 's/^BENCH /  /p' "$OUT"
done

exit "$FAILED"
