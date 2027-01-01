#!/bin/sh
# bench.sh —— 手动性能基准（不加入 CI；按需单独跑）
#
# 用法:
#   AFE_BENCH_MODE=startup|browse|batch|watch|filter|thumb ./tests/bench.sh
#   cmake --build build --target afe-filter-bench && ./build/afe-filter-bench
#   AFE_BENCH_MODE=startup AFE_BENCH_SIZES="0 10000 100000 200000" ./tests/bench.sh
#   AFE_BENCH_MODE=startup AFE_BENCH_STARTUP_KINDS="cold hot" AFE_BENCH_REPEATS=3 ./tests/bench.sh
#   AFE_BENCH_MODE=batch AFE_BENCH_REPEATS=3 ./tests/bench.sh
#   AFE_BENCH_MODE=watch AFE_BENCH_TIMEOUT=120 AFE_BENCH_PHASE_TIMEOUT_MS=12000 ./tests/bench.sh
#   AFE_BENCH_MODE=batch AFE_BENCH_CROSS_DIR=/Volumes/Other/afe-bench-cross ./tests/bench.sh
#   AFE_BENCH_MODE=filter AFE_BENCH_REPEATS=3 ./tests/bench.sh
#
# 结果写 AFE_BENCH_OUT 下的 <前缀>-bench-<规模>.r<次数>.json 和 repeats>1 时的
# <前缀>-median.json；startup 模式按 cold/hot 分别使用 startup-cold/startup-hot 前缀。
# 同一台机器一次只跑一份基准或 selftest，避免 CPU、夹具和 FSEvents 互相干扰。
# 夹具在 AFE_BENCH_FIXTURE_DIR 下按规模复用；batch/watch 总是重建。
# 跨卷目录 AFE_BENCH_CROSS_DIR 必须已存在；脚本只在它下面创建本次运行专属子目录，
# 退出时也只清理这个子目录（AFE_BENCH_KEEP=1 可保留）。
set -u
cd "$(dirname "$0")/.."

# churn 脚本（bench.c）里的 mv/rm 已写死 /bin/mv、/bin/rm，不再受 PATH 替身影响；
# 但 PATH 上若有 rm/mv 替身脚本（例如 Claude Code 的 rm-guard，每次 exec 约 10 ms），
# 其它外部命令仍可能被拖慢，开跑前先提示（只警告，不中断）。
check_path_tool() {
    resolved=$(command -v "$1" 2>/dev/null) || resolved=""
    case "$resolved" in
        /bin/*|/usr/bin/*) ;;
        "") echo "[bench] 警告：PATH 上找不到 $1" >&2 ;;
        *) echo "[bench] 警告：$1 解析到 ${resolved}（不在 /bin 或 /usr/bin 下）；基准的 churn 脚本已写死 /bin/$1，不受影响，但 PATH 替身可能拖慢其它外部命令" >&2 ;;
    esac
}
check_path_tool rm
check_path_tool mv

APP=${APP:-build/FileExplorer}
[ -x "$APP" ] || { echo "找不到 ${APP}，先运行 ./build.sh" >&2; exit 1; }
OUT_DIR=${AFE_BENCH_OUT:-build/bench}
mkdir -p "$OUT_DIR"

is_uint() {
    case "${1:-}" in
        ''|*[!0-9]*) return 1 ;;
        *) return 0 ;;
    esac
}

die_usage() {
    echo "$1" >&2
    exit 2
}

if [ -z "${AFE_BENCH_MODE:-}" ]; then
    die_usage "必须指定 AFE_BENCH_MODE=startup|browse|batch|watch|filter|thumb"
fi
MODE=${AFE_BENCH_MODE}
case "$MODE" in
    startup|browse|batch|watch|filter|thumb) ;;
    *) die_usage "AFE_BENCH_MODE 只支持 startup|browse|batch|watch|filter|thumb: $MODE" ;;
esac
case "$MODE" in
    startup) DEFAULT_SIZES="0 10000 100000 200000"; MIN_SIZE=0 ;;
    thumb) DEFAULT_SIZES="0"; MIN_SIZE=0 ;;
    filter) DEFAULT_SIZES="1000 2000 4000 8000 16000"; MIN_SIZE=1000 ;;
    browse) DEFAULT_SIZES="100000 200000"; MIN_SIZE=4096 ;;
    batch|watch) DEFAULT_SIZES="10000"; MIN_SIZE=1 ;;
esac
if [ "$MODE" = filter ]; then
    for size in ${AFE_BENCH_SIZES:-$DEFAULT_SIZES}; do
        [ "$size" -ge "$MIN_SIZE" ] || die_usage "filter sizes must be >= $MIN_SIZE"
    done
fi
if [ -z "${AFE_BENCH_SIZES:-}" ]; then
    SIZES=$DEFAULT_SIZES
else
    SIZES=$AFE_BENCH_SIZES
fi
if [ -z "$SIZES" ]; then die_usage "AFE_BENCH_SIZES 不能为空"; fi
for size in $SIZES; do
    is_uint "$size" || die_usage "规模不是数字: $size"
    if [ "$size" -lt "$MIN_SIZE" ]; then
        die_usage "$MODE 模式规模至少 $MIN_SIZE 项: $size"
    fi
done

REPEATS=${AFE_BENCH_REPEATS:-1}
is_uint "$REPEATS" || die_usage "AFE_BENCH_REPEATS 不是数字: $REPEATS"
if [ "$REPEATS" -lt 1 ] || [ "$REPEATS" -gt 9 ]; then die_usage "AFE_BENCH_REPEATS 需要 1-9"; fi
REPEAT_START=${AFE_BENCH_REPEAT_START:-1}
is_uint "$REPEAT_START" || die_usage "AFE_BENCH_REPEAT_START 不是数字: $REPEAT_START"
if [ "$REPEAT_START" -lt 1 ] || [ "$REPEAT_START" -gt 99 ]; then die_usage "AFE_BENCH_REPEAT_START 需要 1-99"; fi
if [ "$MODE" = thumb ] && [ "$REPEAT_START" -ne 1 ]; then
    die_usage "thumb 模式从空缓存开始，AFE_BENCH_REPEAT_START 只能为 1"
fi

TOTAL_TIMEOUT=${AFE_BENCH_TIMEOUT:-1200}
is_uint "$TOTAL_TIMEOUT" || die_usage "AFE_BENCH_TIMEOUT 不是数字: $TOTAL_TIMEOUT"
if [ "$TOTAL_TIMEOUT" -lt 1 ]; then die_usage "AFE_BENCH_TIMEOUT 必须大于 0"; fi
PHASE_TIMEOUT=${AFE_BENCH_PHASE_TIMEOUT_MS:-300000}
is_uint "$PHASE_TIMEOUT" || die_usage "AFE_BENCH_PHASE_TIMEOUT_MS 不是数字: $PHASE_TIMEOUT"
if [ "$PHASE_TIMEOUT" -lt 1 ]; then die_usage "AFE_BENCH_PHASE_TIMEOUT_MS 必须大于 0"; fi

BATCH_FILES=${AFE_BENCH_BATCH_FILES:-10000}
is_uint "$BATCH_FILES" || die_usage "AFE_BENCH_BATCH_FILES 不是数字: $BATCH_FILES"
if [ "$BATCH_FILES" -lt 2 ]; then die_usage "AFE_BENCH_BATCH_FILES 至少为 2"; fi
BATCH_KB=${AFE_BENCH_BATCH_KB:-1}
is_uint "$BATCH_KB" || die_usage "AFE_BENCH_BATCH_KB 不是数字: $BATCH_KB"
if [ "$BATCH_KB" -lt 1 ]; then die_usage "AFE_BENCH_BATCH_KB 必须为正"; fi
WATCH_CREATE=${AFE_BENCH_WATCH_CREATE:-1000}
is_uint "$WATCH_CREATE" || die_usage "AFE_BENCH_WATCH_CREATE 不是数字: $WATCH_CREATE"
if [ "$WATCH_CREATE" -lt 1 ]; then die_usage "AFE_BENCH_WATCH_CREATE 至少为 1"; fi
WATCH_RENAME=${AFE_BENCH_WATCH_RENAME:-500}
is_uint "$WATCH_RENAME" || die_usage "AFE_BENCH_WATCH_RENAME 不是数字: $WATCH_RENAME"
if [ "$WATCH_RENAME" -lt 1 ]; then die_usage "AFE_BENCH_WATCH_RENAME 至少为 1"; fi
WATCH_DELETE=${AFE_BENCH_WATCH_DELETE:-1000}
is_uint "$WATCH_DELETE" || die_usage "AFE_BENCH_WATCH_DELETE 不是数字: $WATCH_DELETE"
if [ "$WATCH_DELETE" -lt 1 ]; then die_usage "AFE_BENCH_WATCH_DELETE 至少为 1"; fi

STARTUP_KINDS=""
if [ "$MODE" = startup ]; then
    STARTUP_KINDS=${AFE_BENCH_STARTUP_KINDS:-"cold hot"}
    if [ -z "$STARTUP_KINDS" ]; then die_usage "AFE_BENCH_STARTUP_KINDS 不能为空"; fi
    for kind in $STARTUP_KINDS; do
        case "$kind" in
            cold|hot) ;;
            *) die_usage "AFE_BENCH_STARTUP_KINDS 只支持 cold|hot: $kind" ;;
        esac
    done
fi

CROSS_BASE=""
CROSS_RUN=""
if [ -n "${AFE_BENCH_CROSS_DIR:-}" ]; then
    case "$MODE" in
        batch|watch) ;;
        *) die_usage "AFE_BENCH_CROSS_DIR 只用于 batch/watch 模式" ;;
    esac
    if [ ! -d "$AFE_BENCH_CROSS_DIR" ] || [ ! -w "$AFE_BENCH_CROSS_DIR" ]; then
        die_usage "AFE_BENCH_CROSS_DIR 必须是已存在且可写的目录: $AFE_BENCH_CROSS_DIR"
    fi
    CROSS_BASE=$(cd "$AFE_BENCH_CROSS_DIR" && pwd -P) || die_usage "无法解析 AFE_BENCH_CROSS_DIR"
fi

SANDBOX=$(mktemp -d /tmp/afe-bench.XXXXXX) || { echo "无法创建临时目录" >&2; exit 1; }
pid=""
watchdog=""

safe_rmtree() {
    [ -n "${1:-}" ] || return 0
    [ -d "$1" ] && [ ! -L "$1" ] || return 0
    rm -rf "$1"
}

cleanup_cross() {
    [ -n "${CROSS_RUN:-}" ] || return 0
    if [ "${AFE_BENCH_KEEP:-0}" = 1 ]; then
        echo "[bench] kept cross-volume run dir: $CROSS_RUN"
    else
        case "$CROSS_RUN" in
            "$CROSS_BASE"/afe-bench.*) safe_rmtree "$CROSS_RUN" ;;
        esac
    fi
    CROSS_RUN=""
}

cleanup() {
    if [ "${AFE_BENCH_KEEP:-0}" = 1 ]; then
        echo "[bench] kept sandbox: $SANDBOX"
        return
    fi
    cleanup_cross
    safe_rmtree "$SANDBOX"
}
trap cleanup EXIT
bench_on_signal() {
    code=${1:-143}
    trap - EXIT HUP INT TERM
    if [ -n "$watchdog" ]; then
        kill "$watchdog" 2>/dev/null
        wait "$watchdog" 2>/dev/null
    fi
    if [ -n "$pid" ]; then
        kill -TERM "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
    fi
    cleanup
    exit "$code"
}
trap 'bench_on_signal 129' HUP
trap 'bench_on_signal 130' INT
trap 'bench_on_signal 143' TERM

FAILED=0
VARIANTS=${STARTUP_KINDS:-"default"}

for variant in $VARIANTS; do
    if [ "$variant" = default ]; then
        KIND=""
        PREFIX="$MODE"
    else
        KIND="$variant"
        PREFIX="startup-$variant"
    fi
    SUMMARY="$OUT_DIR/$PREFIX-median.json"
    rm -f "$SUMMARY"

    for size in $SIZES; do
        if [ -n "${AFE_BENCH_FIXTURE_DIR:-}" ]; then
            mkdir -p "$AFE_BENCH_FIXTURE_DIR"
            FIXTURE_BASE=$(cd "$AFE_BENCH_FIXTURE_DIR" && pwd -P)
            ROOT="$FIXTURE_BASE/$size"
        else
            ROOT="$SANDBOX/fixture-$size"
        fi
        SCENARIO="$PREFIX.directory@$size"
        FIXTURE_PATH=$ROOT
        repeat=$REPEAT_START
        repeat_end=$((REPEAT_START + REPEATS - 1))
        THUMB_CACHE="$SANDBOX/thumb-cache-$PREFIX-$size"
        if [ "$MODE" = thumb ]; then rm -rf "$THUMB_CACHE"; fi
        while [ "$repeat" -le "$repeat_end" ]; do
            FIXTURE_OK=1
            if [ "$KIND" = cold ] || [ "$MODE" = batch ] || [ "$MODE" = watch ]; then
                AFE_BENCH_MODE="$MODE" AFE_BENCH_BATCH_FILES="$BATCH_FILES" \
                    AFE_BENCH_BATCH_KB="$BATCH_KB" \
                    python3 tests/bench_fixture.py "$ROOT" "$size" || FIXTURE_OK=0
            elif [ "$KIND" = hot ] || [ "$MODE" = thumb ] || [ "${AFE_BENCH_REUSE:-0}" = 1 ]; then
                AFE_BENCH_MODE="$MODE" AFE_BENCH_BATCH_FILES="$BATCH_FILES" \
                    AFE_BENCH_BATCH_KB="$BATCH_KB" \
                    python3 tests/bench_fixture.py "$ROOT" "$size" --reuse || FIXTURE_OK=0
            else
                AFE_BENCH_MODE="$MODE" AFE_BENCH_BATCH_FILES="$BATCH_FILES" \
                    AFE_BENCH_BATCH_KB="$BATCH_KB" \
                    python3 tests/bench_fixture.py "$ROOT" "$size" || FIXTURE_OK=0
            fi
            if [ "$FIXTURE_OK" -ne 1 ]; then
                echo "[bench] mode=$MODE${KIND:+ kind=$KIND} size=$size repeat=$repeat 夹具准备失败" >&2
                FAILED=1
                repeat=$((repeat + 1))
                continue
            fi

            RUNDIR="$SANDBOX/run-$PREFIX-$size.r$repeat"
            mkdir -p "$RUNDIR/work"
            printf 'statusbar=0\n' > "$RUNDIR/settings.conf"
            if [ "$MODE" != browse ]; then
                printf 'usage.enabled=0\n' >> "$RUNDIR/settings.conf"
            fi

            CROSS_RUN=""
            if [ -n "$CROSS_BASE" ]; then
                CROSS_RUN=$(mktemp -d "$CROSS_BASE/afe-bench.XXXXXX") || {
                    echo "[bench] 无法在 $CROSS_BASE 创建本次运行目录" >&2
                    FAILED=1
                    repeat=$((repeat + 1))
                    continue
                }
            fi

            OUT="$RUNDIR/stdout.txt"
            ERR="$RUNDIR/stderr.txt"
            JSON_OUT="$OUT_DIR/$PREFIX-bench-$size.r$repeat.json"
            LOG_OUT="$OUT_DIR/$PREFIX-bench-$size.r$repeat.log"
            echo "[bench] mode=$MODE${KIND:+ kind=$KIND} size=$size repeat=$repeat running..."
            env \
                AFE_SELFTEST=bench \
                AFE_SELFTEST_IN="$ROOT/big" \
                AFE_SELFTEST_ARG="$ROOT/b_media" \
                AFE_BENCH_USAGE_ROOT="$ROOT" \
                AFE_BENCH_FIXTURE="$FIXTURE_PATH" \
                AFE_BENCH_SCENARIO="$SCENARIO" \
                AFE_BENCH_STARTUP_KIND="$KIND" \
                AFE_BENCH_SIZE="$size" \
                AFE_BENCH_MODE="$MODE" \
                AFE_BENCH_RUN_DIR="$RUNDIR/work" \
                AFE_BENCH_CROSS_RUN="$CROSS_RUN" \
                AFE_BENCH_BATCH_FILES="$BATCH_FILES" \
                AFE_BENCH_BATCH_KB="$BATCH_KB" \
                AFE_BENCH_WATCH_CREATE="$WATCH_CREATE" \
                AFE_BENCH_WATCH_RENAME="$WATCH_RENAME" \
                AFE_BENCH_WATCH_DELETE="$WATCH_DELETE" \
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
                AFE_THUMB_CACHE_DIR="$([ "$MODE" = thumb ] && printf %s "$THUMB_CACHE")" \
                "$APP" --hidden "$ROOT/big" >"$OUT" 2>"$ERR" &
            pid=$!
            ( sleep "$TOTAL_TIMEOUT"; kill -TERM "$pid" 2>/dev/null ) &
            watchdog=$!
            wait "$pid"
            status=$?
            kill "$watchdog" 2>/dev/null
            wait "$watchdog" 2>/dev/null
            pid=""
            watchdog=""

            if [ "$status" -ne 0 ]; then
                echo "[bench] size=$size repeat=$repeat 程序退出码 $status" >&2
                FAILED=1
            fi
            if grep -q '^BENCH error=' "$OUT"; then
                echo "[bench] size=$size repeat=$repeat 场景失败: $(grep '^BENCH error=' "$OUT" | tail -n 1)" >&2
                tail -n 40 "$OUT" >&2
                FAILED=1
            fi
            if [ "$MODE" = startup ] && ! grep -q '^BENCH phase=startup' "$OUT"; then
                echo "[bench] size=$size startup 场景没有完成启动阶段" >&2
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
            if [ "$MODE" = batch ] && ! grep -q '^BENCH phase=dupe_scan' "$OUT"; then
                echo "[bench] size=$size batch 场景没有完成查重" >&2
                tail -n 40 "$OUT" >&2
                FAILED=1
            fi
            if [ "$MODE" = watch ] && ! grep -q '^BENCH phase=batch_copy' "$OUT"; then
                echo "[bench] size=$size watch 场景没有完成批量阶段" >&2
                tail -n 40 "$OUT" >&2
                FAILED=1
            fi
            if [ "$MODE" = watch ] && ! grep -q '^BENCH phase=dupe_scan' "$OUT"; then
                echo "[bench] size=$size watch 场景没有完成查重" >&2
                tail -n 40 "$OUT" >&2
                FAILED=1
            fi
            if [ "$MODE" = watch ] && ! grep -q '^BENCH phase=watch_churn' "$OUT"; then
                echo "[bench] size=$size watch 场景没有完成高频变更" >&2
                tail -n 40 "$OUT" >&2
                FAILED=1
            fi
            if ! grep -q '^BENCH phase=done' "$OUT"; then
                echo "[bench] size=$size repeat=$repeat 场景没有走到结束" >&2
                tail -n 40 "$OUT" >&2
                tail -n 40 "$ERR" >&2
                FAILED=1
            fi

            cp "$ERR" "$LOG_OUT" 2>/dev/null || true
            CACHE_KIND=$([ "$repeat" -eq "$REPEAT_START" ] && printf cold || printf warm)
            if ! python3 - "$ERR" "$size" "$JSON_OUT" "$FIXTURE_PATH" "$SCENARIO" \
                "$MODE" "$KIND" "$CACHE_KIND" \
                "$BATCH_FILES" "$BATCH_KB" <<'PY'
import json
import sys

(err_path, size_text, out_path, fixture_path, scenario, mode, kind, cache_kind,
 batch_files_text, batch_kb_text) = sys.argv[1:11]
size = int(size_text)
batch_n = int(batch_files_text)
batch_kb = int(batch_kb_text)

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
disk = thumbs.get("disk") or {}
batches = doc.get("batches") or []

partials = [e for e in usage.get("partial", []) if e.get("updated")]
partial = partials[-1] if partials else None
fulls = usage.get("full", [])
full_scans = [e for e in fulls if e.get("reason") == "full"]
full = (full_scans or fulls)[-1] if fulls else None

errors = []
if frames["count"] <= 0:
    errors.append("frames.count 为 0")
if jobs["count"] <= 0:
    errors.append("jobs.count 为 0")
if io["dir_loads"] <= 0:
    errors.append("io.dir_loads 为 0")
if io["dir_entries"] < size:
    errors.append(f"目录读取摘要不完整（dir_entries={io['dir_entries']} < {size}）")
if doc.get("errors"):
    errors.append(str(doc.get("errors")))

environment = doc.get("environment") or {}
resources = doc.get("resources") or {}
startup = doc.get("startup") or {}
memory = doc.get("memory") or {}
watch = doc.get("watch") or {}

if environment.get("os") in ("", None) or environment.get("arch") in ("", None):
    errors.append("缺少 environment.os/arch")
if environment.get("fixture") != fixture_path:
    errors.append("environment.fixture 不匹配")
if environment.get("scenario") != scenario:
    errors.append("environment.scenario 不匹配")
if mode == "startup" and environment.get("startup_kind") != kind:
    errors.append(
        f"environment.startup_kind 不匹配（{environment.get('startup_kind')!r} != {kind!r}）"
    )
if not resources or resources.get("footprint_bytes", 0) <= 0:
    errors.append("resources.footprint_bytes 缺失")
if not resources or resources.get("cpu_valid") is not True:
    errors.append("resources.cpu_valid 不为 true")
else:
    for part in ("user", "system"):
        base = resources.get(f"cpu_baseline_{part}_ms")
        total = resources.get(f"cpu_total_{part}_ms")
        delta = resources.get(f"{part}_cpu_ms")
        if not all(isinstance(v, (int, float)) for v in (base, total, delta)):
            errors.append(f"resources.{part} CPU 基线/差值缺失")
        elif total < base:
            errors.append(f"resources.{part} CPU 总量小于基线")
        elif abs((total - base) - delta) > 0.01:
            errors.append(f"resources.{part} CPU 差值不一致")
if not memory or memory.get("rss_or_footprint_bytes", -1) <= 0:
    errors.append("memory.rss_or_footprint_bytes 缺失")
if not startup or startup.get("first_frame_ms", -1) < 0:
    errors.append("startup.first_frame_ms 缺失")
if not startup or startup.get("loaded_ms", -1) <= 0:
    errors.append("startup.loaded_ms 缺失或不为正")

if mode == "thumb":
    if cache_kind == "cold":
        if (disk.get("lookups"), disk.get("hits"), disk.get("misses"),
                disk.get("writes")) != (8, 0, 8, 8):
            errors.append(f"cold thumb cache counts wrong: {disk}")
        if thumbs.get("decode_reads") != 8 or thumbs.get("decode_ms", 0) <= 0:
            errors.append("cold run did not decode 8 thumbnails")
    else:
        if (disk.get("lookups"), disk.get("hits"), disk.get("misses"),
                disk.get("writes")) != (8, 8, 0, 0):
            errors.append(f"warm thumb cache counts wrong: {disk}")
        if thumbs.get("decode_reads") != 0:
            errors.append("warm run decoded thumbnails")
    if disk.get("entries") != 8 or disk.get("bytes", 0) <= 0:
        errors.append(f"thumb cache fixture incomplete: {disk}")

if mode == "browse":
    if partial is None:
        errors.append("没有更新成功的 usage.partial 事件")
    else:
        if partial["records"] < size:
            errors.append(f"局部刷新重载记录数不足（{partial['records']} < {size}）")
        if partial["scanned"] < 2:
            errors.append(f"局部刷新没有扫到 a_small 子树（scanned={partial['scanned']}）")
        if partial["write_bytes"] <= 0:
            errors.append("局部刷新没有记录增量写盘的字节数")
        if partial["read_bytes"] != 0:
            errors.append("局部刷新还在整份重载索引")
        if not full_scans:
            errors.append("没有带 reason=full 的 usage.full 事件")
        if full:
            full_bytes = full.get("write_bytes", 0) + full.get("compact_bytes", 0)
            if full_bytes <= 0:
                errors.append("全量扫描没有记录写盘字节数")
            elif partial["write_bytes"] >= full_bytes:
                errors.append(
                    f"局部刷新写盘没有比全量小（{partial['write_bytes']} >= {full_bytes}）"
                )
elif mode in ("batch", "watch"):
    by_name = {batch["name"]: batch for batch in batches}
    missing = {"copy", "delete", "dupe"} - set(by_name)
    if missing:
        errors.append(f"{mode} 场景缺少批量阶段（{sorted(by_name)}）")
    copy = by_name.get("copy")
    if copy is not None:
        if copy["items"] != batch_n:
            errors.append(f"batch copy items 不足（{copy['items']} != {batch_n}）")
        if copy["bytes"] <= 0 or copy["cancelled"] != 0:
            errors.append("batch copy 字节数为 0 或发生了取消")
    delete = by_name.get("delete")
    if delete is not None:
        if delete["items"] != batch_n:
            errors.append(f"batch delete items 不足（{delete['items']} != {batch_n}）")
        if delete["cancelled"] != 0:
            errors.append("batch delete 发生了取消")
    dupe = by_name.get("dupe")
    if dupe is not None:
        phases = dupe.get("phases") or []
        if [p.get("name") for p in phases] != ["walk", "hash", "compare"]:
            errors.append(f"dupe 阶段标签不对：{[p.get('name') for p in phases]}")
        else:
            walk_ms = phases[0].get("work_ms", 0.0)
            hash_ms = phases[1].get("work_ms", 0.0)
            compare_ms = phases[2].get("work_ms", 0.0)
            if walk_ms <= 0:
                errors.append("dupe walk 阶段耗时为 0")
            if hash_ms <= 0:
                errors.append("dupe hash 阶段耗时为 0")
            if compare_ms < 0:
                errors.append("dupe compare 阶段耗时为负")
        if dupe["items"] < batch_n:
            errors.append(f"dupe walked 不足（{dupe['items']} < {batch_n}）")
        if dupe["hashed"] < min(batch_n, 20000):
            errors.append(f"dupe hashed 不足（{dupe['hashed']}）")
        if dupe["verified"] < 2:
            errors.append(f"dupe verified 不足（{dupe['verified']}）")
        if dupe["unverified"] != 0:
            errors.append(f"dupe unverified 不为 0（{dupe['unverified']}）")
        if batch_n <= 20000 and dupe["partial"]:
            errors.append("dupe partial 为 true（默认规模不该到上限）")
    if mode == "watch":
        if watch.get("events", 0) <= 0:
            errors.append("watch.events 为 0")
        if watch.get("reloads", 0) < 3:
            errors.append(f"watch.reloads 不足（{watch.get('reloads')} < 3）")
        if watch.get("debounce_ms", 0.0) <= 0:
            errors.append("watch.debounce_ms 为 0")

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
for jkind in jobs.get("by_kind", []):
    print(
        f"  job {jkind['name']}: n={jkind['count']} queue_p50={jkind['queue_p50_ms']:.3f}ms "
        f"queue_p95={jkind['queue_p95_ms']:.3f}ms work_p50={jkind['work_p50_ms']:.3f}ms "
        f"work_p95={jkind['work_p95_ms']:.3f}ms"
    )
print(
    f"  io:     reads={io['reads']} read_bytes={io['read_bytes']} read_ms={io['read_ms']:.1f} "
    f"writes={io['writes']} write_bytes={io['write_bytes']} write_ms={io['write_ms']:.1f} "
    f"dir_loads={io['dir_loads']} dir_entries={io['dir_entries']} "
    f"dir_stat_calls={io['dir_stat_calls']} dir_ms={io['dir_ms']:.1f}"
)
if mode == "browse":
    print(
        f"  partial: count={usage['partial_count']} records={partial['records']} "
        f"scanned={partial['scanned']} scan_ms={partial['scan_ms']:.1f} "
        f"merge_ms={partial.get('merge_ms', 0.0):.1f} "
        f"compact_ms={partial['compact_ms']:.1f} load_ms={partial['load_ms']:.1f} "
        f"write_ms={partial.get('write_ms', 0.0):.1f} "
        f"read_ms={partial.get('read_ms', 0.0):.1f} "
        f"total_ms={partial['total_ms']:.1f} write_bytes={partial['write_bytes']} "
        f"read_bytes={partial['read_bytes']}"
    )
    if full:
        print(
            f"  full:    records={full['records']} scan_ms={full['scan_ms']:.1f} "
            f"load_ms={full['load_ms']:.1f} load_bytes={full['load_bytes']} "
            f"write_ms={full['write_ms']:.1f} write_bytes={full['write_bytes']} "
            f"compact_ms={full['compact_ms']:.1f} compact_bytes={full['compact_bytes']}"
        )
print(
    f"  thumbs: hits={thumbs['hits']} misses={thumbs['misses']} "
    f"bytes={thumbs['bytes']} evictions={thumbs['evictions']} "
    f"decode_reads={thumbs.get('decode_reads', 0)} "
    f"decode_bytes={thumbs.get('decode_bytes', 0)} "
    f"decode_ms={thumbs.get('decode_ms', 0.0):.1f}"
)
if disk:
    print(
        f"  disk:   lookups={disk['lookups']} hits={disk['hits']} misses={disk['misses']} "
        f"writes={disk['writes']} entries={disk['entries']} bytes={disk['bytes']} "
        f"io_errors={disk.get('io_errors', 0)} corrupt={disk.get('corrupt', 0)}"
    )
print(f"  json:   {out_path}")
print(
    f"  env:    os={environment['os']} arch={environment['arch']} "
    f"fixture={environment['fixture']} scenario={environment['scenario']} "
    f"startup_kind={environment.get('startup_kind', '')}"
)
print(
    f"  resources: footprint_bytes={resources['footprint_bytes']} "
    f"user_cpu_ms={resources['user_cpu_ms']:.1f} system_cpu_ms={resources['system_cpu_ms']:.1f} "
    f"cpu_baseline_ms={resources['cpu_baseline_user_ms']:.1f}/{resources['cpu_baseline_system_ms']:.1f} "
    f"cpu_total_ms={resources['cpu_total_user_ms']:.1f}/{resources['cpu_total_system_ms']:.1f}"
)
print(
    f"  startup: first_frame_ms={startup['first_frame_ms']:.1f} "
    f"loaded_ms={startup['loaded_ms']:.1f} footprint={memory['rss_or_footprint_bytes']}"
)
print(
    f"  watch:  events={watch['events']} reloads={watch['reloads']} "
    f"patches={watch.get('patches', 0)} fallbacks={watch.get('fallbacks', 0)} "
    f"throttled={watch.get('throttled', 0)} debounce_ms={watch['debounce_ms']:.1f}"
)
for batch in batches:
    phases = " ".join(f"{p['name']}={p['work_ms']:.1f}ms" for p in batch.get("phases", []))
    phase_text = f" phases={phases}" if phases else ""
    print(
        f"  batch {batch['name']}: n={batch['count']} items={batch['items']} "
        f"bytes={batch['bytes']} queue_p50={batch['queue_p50_ms']:.1f}ms "
        f"work_p50={batch['work_p50_ms']:.1f}ms work_p95={batch['work_p95_ms']:.1f}ms "
        f"cancelled={batch['cancelled']} hashed={batch.get('hashed', 0)} "
        f"verified={batch.get('verified', 0)} partial={batch.get('partial', False)}{phase_text}"
    )
PY
            then
                echo "[bench] mode=$MODE${KIND:+ kind=$KIND} size=$size repeat=$repeat 结果校验失败" >&2
                tail -n 40 "$OUT" >&2
                tail -n 40 "$ERR" >&2
                FAILED=1
                cleanup_cross
                repeat=$((repeat + 1))
                continue
            fi
            cleanup_cross
            if [ "${AFE_BENCH_DEBUG:-0}" = 1 ]; then
                sed -n 's/^BENCH /  /p' "$OUT"
            else
                sed -n 's/^BENCH phase=\(startup\|load\|sort\|subdir_sort\|filter\|filter_off\|query\|query2\|marquee\|query_off\|media_load\|thumbs\|root_return\|columns_open\|columns_sort\|columns_filter\|columns_filter_off\|root_clean\|usage_scan\|usage_panel\|usage_refresh\|batch_prepare\|batch_copy\|batch_delete\|dupe_scan\|watch_create\|watch_rename\|watch_delete\|watch_churn\|done\)/  /p' "$OUT"
            fi
            repeat=$((repeat + 1))
        done
    done

    if [ "$REPEATS" -gt 1 ]; then
        python3 - "$SUMMARY" "$MODE" "$KIND" "$REPEAT_START" "$REPEATS" "$OUT_DIR" "$PREFIX" "$SIZES" <<'PY'
import json
import statistics
import sys

summary_path, mode, kind, repeat_start_text, repeats_text, out_dir, prefix, sizes_text = sys.argv[1:]
repeat_start = int(repeat_start_text)
repeats = int(repeats_text)
sizes = [int(value) for value in sizes_text.replace(",", " ").split()]
keys = {
    "startup.first_frame_ms", "startup.loaded_ms",
    "memory.rss_or_footprint_bytes",
    "resources.user_cpu_ms", "resources.system_cpu_ms",
    "resources.cpu_baseline_user_ms", "resources.cpu_baseline_system_ms",
    "io.dir_ms", "io.dir_entries", "io.dir_stat_calls",
    "io.read_bytes", "io.write_bytes",
    "thumbs.disk.bytes", "thumbs.disk.entries",
}
summary = {
    "version": 2,
    "mode": mode,
    "repeats": repeats,
    "repeat_start": repeat_start,
    "statistics": "median",
    "sizes": {},
}
if kind:
    summary["startup_kind"] = kind
for size in sizes:
    docs = []
    for repeat in range(repeat_start, repeat_start + repeats):
        path = f"{out_dir}/{prefix}-bench-{size}.r{repeat}.json"
        try:
            with open(path, encoding="utf-8") as fp:
                docs.append(json.load(fp))
        except FileNotFoundError:
            continue
    if not docs:
        continue
    result = {"repeats": len(docs), "metrics": {}, "ranges": {}, "phases": {}}
    for key in sorted(keys):
        values = []
        for doc in docs:
            value = doc
            for part in key.split("."):
                value = value.get(part) if isinstance(value, dict) else None
            values.append(value)
        values = [value for value in values if isinstance(value, (int, float))]
        if values:
            result["metrics"][key] = statistics.median(values)
            result["ranges"][key] = {"min": min(values), "max": max(values)}
    for doc in docs:
        for batch in doc.get("batches", []):
            entry = result["phases"].setdefault(batch["name"], {
                "work_p50_ms": [], "work_p95_ms": [], "items": [], "bytes": [],
                "hashed": [], "verified": [], "_phase_ms": {},
            })
            entry["work_p50_ms"].append(batch.get("work_p50_ms"))
            entry["work_p95_ms"].append(batch.get("work_p95_ms"))
            entry["items"].append(batch.get("items"))
            entry["bytes"].append(batch.get("bytes"))
            if "hashed" in batch:
                entry["hashed"].append(batch.get("hashed"))
            if "verified" in batch:
                entry["verified"].append(batch.get("verified"))
            for phase in batch.get("phases", []):
                entry["_phase_ms"].setdefault(phase.get("name"), []).append(phase.get("work_ms"))
    for name in list(result["phases"]):
        entry = result["phases"][name]
        phase_ms = {}
        for pname, values in entry["_phase_ms"].items():
            nums = [v for v in values if isinstance(v, (int, float))]
            if nums:
                phase_ms[pname] = statistics.median(nums)
        def median_of(key):
            vals = [v for v in entry[key] if isinstance(v, (int, float))]
            return statistics.median(vals) if vals else None
        result["phases"][name] = {
            "work_p50_ms": median_of("work_p50_ms"),
            "work_p95_ms": median_of("work_p95_ms"),
            "items": median_of("items"),
            "bytes": median_of("bytes"),
            "hashed": median_of("hashed"),
            "verified": median_of("verified"),
            "phase_ms": phase_ms,
        }
    watch = {}
    for field in ("events", "reloads", "patches", "fallbacks", "throttled", "debounce_ms"):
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
done

exit "$FAILED"
