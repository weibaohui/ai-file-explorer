#!/bin/sh
# bench.sh —— 手动性能基准（不加入 CI；按需单独跑）
#
# 用法:
#   AFE_BENCH_MODE=startup|browse|batch|watch ./tests/bench.sh
#   AFE_BENCH_MODE=startup AFE_BENCH_SIZES="0 10000 100000 200000" ./tests/bench.sh
#   AFE_BENCH_MODE=batch AFE_BENCH_REPEATS=3 ./tests/bench.sh
#   AFE_BENCH_MODE=watch AFE_BENCH_TIMEOUT=120 AFE_BENCH_PHASE_TIMEOUT_MS=12000 ./tests/bench.sh
#   AFE_BENCH_MODE=batch AFE_BENCH_CROSS_DIR=/Volumes/Other/afe-bench-cross ./tests/bench.sh
#
# 结果写 AFE_BENCH_OUT 下的 <模式>-bench-<规模>.r<次数>.json 和 repeats>1 时的
# <模式>-median.json。同一台机器一次只跑一份基准或 selftest，避免 CPU、夹具和
# FSEvents 互相干扰。夹具在 AFE_BENCH_FIXTURE_DIR 下按规模复用；batch/watch 总是重建。
set -u
cd "$(dirname "$0")/.."

APP=${APP:-build/FileExplorer}
[ -x "$APP" ] || { echo "找不到 ${APP}，先运行 ./build.sh" >&2; exit 1; }
OUT_DIR=${AFE_BENCH_OUT:-build/bench}
mkdir -p "$OUT_DIR"

SANDBOX=$(mktemp -d /tmp/afe-bench.XXXXXX)
# Keep the run directory until the caller asks for it; normal manual runs clean it up.
if [ "${AFE_BENCH_KEEP:-0}" != 1 ]; then
    cleanup() { rm -rf "$SANDBOX"; }
else
    cleanup() { :; }
fi
trap cleanup EXIT

if [ -z "${AFE_BENCH_MODE:-}" ]; then
    echo "必须指定 AFE_BENCH_MODE=startup|browse|batch|watch" >&2
    exit 2
fi
MODE=${AFE_BENCH_MODE}
case "$MODE" in
    startup|browse|batch|watch) ;;
    *) echo "AFE_BENCH_MODE 只支持 startup|browse|batch|watch: $MODE" >&2; exit 2 ;;
esac
case "$MODE" in
    startup) DEFAULT_SIZES="0 10000 100000 200000" ;;
    browse) DEFAULT_SIZES="100000 200000" ;;
    batch|watch) DEFAULT_SIZES="10000" ;;
esac
if [ -z "${AFE_BENCH_SIZES:-}" ]; then
    SIZES=$DEFAULT_SIZES
else
    SIZES=$AFE_BENCH_SIZES
fi
REPEATS=${AFE_BENCH_REPEATS:-1}
case "$REPEATS" in
    ''|*[!0-9]*) echo "AFE_BENCH_REPEATS 不是数字: $REPEATS" >&2; exit 2 ;;
esac
if [ "$REPEATS" -lt 1 ] || [ "$REPEATS" -gt 9 ]; then echo "AFE_BENCH_REPEATS 需要 1-9" >&2; exit 2; fi

TOTAL_TIMEOUT=${AFE_BENCH_TIMEOUT:-1200}
PHASE_TIMEOUT=${AFE_BENCH_PHASE_TIMEOUT_MS:-300000}
FAILED=0
SUMMARY="$OUT_DIR/$MODE-median.json"
rm -f "$SUMMARY"

for size in $SIZES; do
    case "$size" in
        ''|*[!0-9]*) echo "规模不是数字: $size" >&2; exit 2 ;;
    esac
    case "$MODE" in
        browse) MIN_SIZE=4096 ;;
        startup) MIN_SIZE=0 ;;
        *) MIN_SIZE=1 ;;
    esac
    if [ "$size" -lt "$MIN_SIZE" ]; then
        echo "$MODE 模式规模至少 $MIN_SIZE 项: $size" >&2
        exit 2
    fi

    repeat=${AFE_BENCH_REPEAT_START:-1}
    repeat_end=$((repeat + REPEATS - 1))
    while [ "$repeat" -le "$repeat_end" ]; do
        if [ -n "${AFE_BENCH_FIXTURE_DIR:-}" ]; then
            mkdir -p "$AFE_BENCH_FIXTURE_DIR"
            FIXTURE_BASE=$(cd "$AFE_BENCH_FIXTURE_DIR" && pwd -P)
            ROOT="$FIXTURE_BASE/$size"
        else
            ROOT="$SANDBOX/fixture-$size"
        fi
        SCENARIO="$MODE.directory@$size"
        FIXTURE_PATH=$ROOT
        if [ "${AFE_BENCH_REUSE:-0}" = 1 ] && [ "$MODE" != batch ] && [ "$MODE" != watch ]; then
            python3 tests/bench_fixture.py "$ROOT" "$size" --reuse || { FAILED=1; continue; }
        else
            python3 tests/bench_fixture.py "$ROOT" "$size" || { FAILED=1; continue; }
        fi

        RUNDIR="$SANDBOX/run-$size"
        rm -rf "$RUNDIR"
        mkdir -p "$RUNDIR"
        printf 'statusbar=0\n' > "$RUNDIR/settings.conf"
        if [ "$MODE" != browse ]; then
            printf 'usage.enabled=0\n' >> "$RUNDIR/settings.conf"
        fi

        OUT="$RUNDIR/stdout.txt"
        ERR="$RUNDIR/stderr.txt"
        echo "[bench] mode=$MODE size=$size repeat=$repeat running..."
        env \
            AFE_SELFTEST=bench \
            AFE_SELFTEST_IN="$ROOT/big" \
            AFE_SELFTEST_ARG="$ROOT/b_media" \
            AFE_BENCH_USAGE_ROOT="$ROOT" \
            AFE_BENCH_FIXTURE="$FIXTURE_PATH" \
            AFE_BENCH_SCENARIO="$SCENARIO" \
            AFE_BENCH_SIZE="$size" \
            AFE_BENCH_MODE="$MODE" \
            AFE_BENCH_PHASE_TIMEOUT_MS="$PHASE_TIMEOUT" \
            AFE_HIDDEN=1 \
            AFE_DIAGNOSTICS=json \
            AFE_WATCH=$([ "$MODE" = watch ] && printf 1 || printf "${AFE_BENCH_WATCH:-0}") \
            AFE_BOOKMARKS_FILE="$RUNDIR/bookmarks.txt" \
            AFE_SETTINGS_FILE="$RUNDIR/settings.conf" \
            AFE_SESSION_FILE="$RUNDIR/session.txt" \
            AFE_PALETTE_FILE="$RUNDIR/theme-colors.conf" \
            AFE_USAGE_DIR="$RUNDIR/usage" \
            AFE_USAGE_LIST="$RUNDIR/usage.txt" \
            AFE_USAGE_ROOT="$ROOT" \
            AFE_USAGE_POWER=$([ "$MODE" = browse ] && printf 1 || printf 0) \
            AFE_USAGE_IDLE_SEC=$([ "$MODE" = browse ] && printf 0 || printf 999999) \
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
        if [ "$MODE" = browse ] && ! grep -q '^BENCH phase=usage_refresh' "$OUT"; then
            echo "[bench] size=$size browse 场景没有完成空间分析局部刷新" >&2
            tail -n 40 "$OUT" >&2
            FAILED=1
        fi
        if [ "$MODE" = batch ] && ! grep -q '^BENCH phase=batch_delete' "$OUT"; then
            echo "[bench] size=$size batch 场景没有完成批量删除" >&2
            tail -n 40 "$OUT" >&2
            FAILED=1
        fi
        if [ "$MODE" = watch ] && ! grep -q '^BENCH phase=batch_copy' "$OUT"; then
            echo "[bench] size=$size watch 场景没有完成批量阶段" >&2
            tail -n 40 "$OUT" >&2
            FAILED=1
        fi
        if [ "$MODE" = watch ] && ! grep -q '^BENCH phase=watch_churn' "$OUT"; then
            echo "[bench] size=$size watch 场景没有完成高频变更" >&2
            tail -n 40 "$OUT" >&2
            FAILED=1
        fi
        if ! grep -q '^BENCH phase=done' "$OUT"; then
            echo "[bench] size=$size 场景没有走到结束" >&2
            tail -n 40 "$OUT" >&2
            tail -n 40 "$ERR" >&2
            FAILED=1
        fi

        cp "$ERR" "$OUT_DIR/$MODE-bench-$size.r$repeat.log" 2>/dev/null || true
    if ! python3 - "$ERR" "$size" "$OUT_DIR/$MODE-bench-$size.r$repeat.json" "$FIXTURE_PATH" "$SCENARIO" <<'PY'
import json
import sys

err_path, size, out_path, fixture_path, scenario = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5]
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
batches = doc.get("batches")

partials = [e for e in usage.get("partial", []) if e.get("updated")]
partial = partials[-1] if partials else None
mode = scenario.split("@", 1)[0] if scenario else "browse"

errors = []
if frames["count"] <= 0:
    errors.append("frames.count 为 0")
if jobs["count"] <= 0:
    errors.append("jobs.count 为 0")
if io["dir_loads"] <= 0 or io["dir_entries"] < size:
    errors.append(f"目录读取摘要不完整（dir_entries={io['dir_entries']} < {size}）")
if mode == "browse":
    if partial is None:
        errors.append("没有更新成功的 usage.partial 事件")
    else:
        if partial["records"] < size:
            errors.append(f"局部刷新重载记录数不足（{partial['records']} < {size}）")
        if partial["scanned"] < 2:
            errors.append(f"局部刷新没有扫到 a_small 子树（scanned={partial['scanned']}）")
        if partial["write_bytes"] <= 0 or partial["read_bytes"] <= 0:
            errors.append("局部刷新没有记录 compact/reload 的字节数")
else:
    if batches is None:
        errors.append("batches 缺失")
    else:
        names = {batch["name"] for batch in batches}
        if mode == "batch" and not {"copy", "delete", "dupe"} <= names:
            errors.append(f"batch 场景缺少 copy/delete/dupe（{sorted(names)}）")
        if mode == "watch" and not {"copy", "delete", "dupe"} <= names:
            errors.append(f"watch 场景缺少批量阶段（{sorted(names)}）")
environment = doc.get("environment")
resources = doc.get("resources")
startup = doc.get("startup")
memory = doc.get("memory")
watch = doc.get("watch")
if not environment or environment.get("os") in ("", None) or environment.get("arch") in ("", None):
    errors.append("缺少 environment.os/arch")
if not environment or environment.get("fixture") != fixture_path:
    errors.append("environment.fixture 不匹配")
if not environment or environment.get("scenario") != scenario:
    errors.append("environment.scenario 不匹配")
if not resources or resources.get("footprint_bytes", 0) <= 0:
    errors.append("resources.footprint_bytes 缺失")
if not memory or memory.get("rss_or_footprint_bytes", -1) <= 0:
    errors.append("memory.rss_or_footprint_bytes 缺失")
if not startup or startup.get("first_frame_ms", -1) < 0:
    errors.append("startup.first_frame_ms 缺失")
if doc.get("errors"):
    errors.append(str(doc.get("errors")))
if not watch:
    errors.append("watch 缺失")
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
    f"dir_loads={io['dir_loads']} dir_entries={io['dir_entries']} dir_stat_calls={io['dir_stat_calls']} dir_ms={io['dir_ms']:.1f}"
)
if mode == "browse":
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
print(
    f"  env:    os={environment['os']} arch={environment['arch']} fixture={environment['fixture']} scenario={environment['scenario']}"
)
print(
    f"  resources: footprint_bytes={resources['footprint_bytes']} user_cpu_ms={resources['user_cpu_ms']:.1f} system_cpu_ms={resources['system_cpu_ms']:.1f}"
)
print(
    f"  startup: first_frame_ms={startup['first_frame_ms']:.1f} loaded_ms={startup['loaded_ms']:.1f} footprint={memory['rss_or_footprint_bytes']}"
)
print(
  f"  watch:  events={watch['events']} reloads={watch['reloads']} debounce_ms={watch['debounce_ms']:.1f}"
)
for batch in batches if batches else []:
    phases = " ".join(f"{p['name']}={p['work_ms']:.1f}ms" for p in batch.get("phases", []))
    phase_text = f" phases={phases}" if phases else ""
    print(
        f"  batch {batch['name']}: n={batch['count']} items={batch['items']} bytes={batch['bytes']} "
        f"queue_p50={batch['queue_p50_ms']:.1f}ms work_p50={batch['work_p50_ms']:.1f}ms "
        f"work_p95={batch['work_p95_ms']:.1f}ms cancelled={batch['cancelled']}{phase_text}"
    )
PY
        then
            echo "[bench] size=$size repeat=$repeat 结果校验失败" >&2
            tail -n 40 "$OUT" >&2
            tail -n 40 "$ERR" >&2
            FAILED=1
            repeat=$((repeat + 1))
            continue
        fi
        if [ "${AFE_BENCH_DEBUG:-0}" = 1 ]; then
            sed -n 's/^BENCH /  /p' "$OUT"
        else
            sed -n 's/^BENCH phase=\(load\|sort\|subdir_sort\|filter\|filter_off\|query\|query2\|marquee\|query_off\|media_load\|thumbs\|root_return\|columns_open\|columns_sort\|columns_filter\|columns_filter_off\|root_clean\|usage_scan\|usage_panel\|usage_refresh\|batch_prepare\|batch_copy\|batch_delete\|dupe_scan\|watch_churn\|done\)/  /p' "$OUT"
        fi
        repeat=$((repeat + 1))
    done
done

if [ "$REPEATS" -gt 1 ]; then
    python3 - "$SUMMARY" "$MODE" "$REPEATS" "$OUT_DIR" "${SIZES}" <<'PY'
import json
import statistics
import sys

summary_path, mode, repeats, out_dir, sizes_text = sys.argv[1:]
repeats = int(repeats)
sizes = [int(value) for value in sizes_text.replace(",", " ").split()]
keys = {
    "startup.first_frame_ms", "startup.loaded_ms",
    "memory.rss_or_footprint_bytes",
    "resources.user_cpu_ms", "resources.system_cpu_ms",
    "io.dir_ms", "io.dir_entries", "io.dir_stat_calls",
    "io.read_bytes", "io.write_bytes",
}
summary = {"version": 1, "mode": mode, "repeats": repeats, "statistics": "median", "sizes": {}}
for size in sizes:
    docs = []
    for repeat in range(repeats):
        path = f"{out_dir}/{mode}-bench-{size}.r{repeat + 1}.json"
        try:
            with open(path, encoding="utf-8") as fp:
                docs.append(json.load(fp))
        except FileNotFoundError:
            continue
    if not docs:
        continue
    result = {"repeats": len(docs), "metrics": {}, "phases": {}}
    for key in keys:
        section, field = key.split(".", 1)
        values = [doc.get(section, {}).get(field) for doc in docs]
        values = [value for value in values if isinstance(value, (int, float))]
        if values:
            result["metrics"][key] = statistics.median(values)
    for batch in (item for doc in docs for item in doc.get("batches", [])):
        result["phases"].setdefault(batch["name"], {
            "work_p50_ms": [], "work_p95_ms": [], "items": [], "bytes": [],
        })
        result["phases"][batch["name"]]["work_p50_ms"].append(batch.get("work_p50_ms"))
        result["phases"][batch["name"]]["work_p95_ms"].append(batch.get("work_p95_ms"))
        result["phases"][batch["name"]]["items"].append(batch.get("items"))
        result["phases"][batch["name"]]["bytes"].append(batch.get("bytes"))
    for phase in list(result["phases"]):
        result["phases"][phase] = {
            "work_p50_ms": statistics.median([v for v in result["phases"][phase]["work_p50_ms"]
                                              if isinstance(v, (int, float))]),
            "work_p95_ms": statistics.median([v for v in result["phases"][phase]["work_p95_ms"]
                                              if isinstance(v, (int, float))]),
            "items": statistics.median([v for v in result["phases"][phase]["items"]
                                        if isinstance(v, (int, float))]),
            "bytes": statistics.median([v for v in result["phases"][phase]["bytes"]
                                        if isinstance(v, (int, float))]),
        }
    watch = {}
    for field in ("events", "reloads", "debounce_ms"):
        values = [doc.get("watch", {}).get(field) for doc in docs]
        values = [value for value in values if isinstance(value, (int, float))]
        if values:
            watch[field] = statistics.median(values)
    if watch:
        result["watch"] = watch
    summary["sizes"][str(size)] = result
with open(summary_path, "w", encoding="utf-8") as fp:
    json.dump(summary, fp, ensure_ascii=False, indent=2)
    fp.write("\n")
print(f"[bench] median json: {summary_path}")
PY
fi

exit "$FAILED"
