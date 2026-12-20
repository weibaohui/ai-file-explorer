/*
 * diagnostics.c —— 性能诊断的汇总和可选 JSON
 *
 * 以往 AFE_DIAGNOSTICS 只在任务、慢帧和缩略图释放时各打一行。这里把同一批观测
 * 收集成一份进程退出摘要：帧和任务的排队/执行耗时分布（P50/P95）、最近 N 条慢
 * 任务/慢帧、磁盘 I/O 摘要，以及空间分析局部刷新里 compact + reload 的成本。
 * 诊断默认关闭；关闭时所有入口只做一次 pthread_once 后的模式判断，不读时钟、
 * 不分配内存，也不申请唤醒。界面和任务线程都能调用，计数用同一把锁保护。
 */
#include "diagnostics.h"
#include "jobs.h"
#include "monotonic.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/utsname.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#define DIAG_OFF             0
#define DIAG_TEXT            1
#define DIAG_JSON            2

#define DIAG_HISTORY         32
#define DIAG_FRAME_CAP       200000
#define DIAG_JOB_CAP         65536
#define DIAG_JOB_KINDS       16
#define DIAG_SLOW_JOB_MS     200.0
#define DIAG_SLOW_FRAME_MS   50.0

typedef struct {
    uint64_t seq;
    double at_ms;
    double ui_ms;
} frame_sample;

typedef struct {
    uint64_t seq;
    double at_ms;
    double queue_ms, work_ms;
    int kind;
    bool cancelled;
} job_sample;

typedef struct {
    uint64_t seq;
    double at_ms;
    double scan_ms, merge_ms, compact_ms, load_ms, write_ms, read_ms, total_ms;
    int scanned, records;
    uint64_t write_bytes, read_bytes;
    bool updated;
} partial_event;

typedef struct {
    uint64_t seq;
    double at_ms;
    double scan_ms, load_ms, write_ms, compact_ms, total_ms;
    int records;
    uint64_t load_bytes, write_bytes, compact_bytes;
    bool updated;
} full_event;

typedef struct {
    uint64_t reads, read_bytes, writes, write_bytes;
    uint64_t dir_loads, dir_entries, dir_name_bytes;
    double read_ms, write_ms, dir_ms;
} io_stats;

typedef struct {
    uint64_t hits, misses, bytes, evictions;
    uint64_t decode_reads, decode_bytes;
    double decode_ms;
} thumb_stats;

typedef struct {
    uint64_t events, reloads, patches, fallbacks, throttled;
    double debounce_ms;
} watch_stats;

typedef struct {
    uint64_t roots, entries, build_ms, update_ms, query_ms, events, dropped, bytes;
    bool incomplete, enabled;
} index_stats;

typedef struct {
    uint64_t count, items, bytes, cancelled;
    uint64_t hashed, verified, unverified;
    bool partial;
    double queue_p50, queue_p95, queue_max;
    double work_p50, work_p95, work_max;
} batch_kind;

#define DIAG_BATCH_KINDS 8

typedef struct {
    char name[24];
    size_t samples;
    double *queue_ms;
    double *work_ms;
    batch_kind summary;
} batch_entry;

static char g_os_name[96];
static char g_arch_name[32];
static char g_error[192];

static void diag_error(const char *message) {
    if (!message || !*message || (g_error[0] && strstr(g_error, message))) return;
    size_t used = strlen(g_error);
    snprintf(g_error + used, sizeof g_error - used, "%s%s", used ? "; " : "", message);
}

static void read_system_identity(void) {
    struct utsname uts;
    if (uname(&uts) != 0) return;
    snprintf(g_os_name, sizeof g_os_name, "%s %s", uts.sysname, uts.release);
    snprintf(g_arch_name, sizeof g_arch_name, "%s", uts.machine);
}

static void json_string(char *out, size_t cap, const char *text) {
    size_t used = 0;
    if (!cap) return;
    for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; p++) {
        char escape = 0;
        switch (*p) {
        case '"': escape = '"'; break;
        case '\\': escape = '\\'; break;
        case '\b': escape = 'b'; break;
        case '\f': escape = 'f'; break;
        case '\n': escape = 'n'; break;
        case '\r': escape = 'r'; break;
        case '\t': escape = 't'; break;
        default: break;
        }
        if (escape) {
            if (used + 2 >= cap) break;
            out[used++] = '\\';
            out[used++] = escape;
        } else if (*p < 0x20) {
            if (used + 6 >= cap) break;
            used += (size_t)snprintf(out + used, cap - used, "\\u%04x", *p);
        } else {
            if (used + 1 >= cap) break;
            out[used++] = (char)*p;
        }
    }
    out[used] = 0;
}

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_mode = DIAG_OFF;
static double g_started_ms;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_finished;

static frame_sample *g_frame_samples;
static uint64_t g_frame_total;
static size_t g_frame_stored;
static size_t g_frame_pos;
static frame_sample g_slow_frames[DIAG_HISTORY];
static size_t g_slow_frame_head, g_slow_frame_count;
static uint64_t g_slow_frame_total;

static job_sample *g_job_samples;
static uint64_t g_job_total;
static size_t g_job_stored;
static size_t g_job_pos;
static job_sample g_recent_jobs[DIAG_HISTORY];
static size_t g_recent_job_head, g_recent_job_count;
static job_sample g_slow_jobs[DIAG_HISTORY];
static size_t g_slow_job_head, g_slow_job_count;
static uint64_t g_slow_job_total;

static partial_event g_partials[DIAG_HISTORY];
static size_t g_partial_head, g_partial_count;
static uint64_t g_partial_total;
static full_event g_fulls[DIAG_HISTORY];
static size_t g_full_head, g_full_count;
static uint64_t g_full_total;

static io_stats g_io;
static thumb_stats g_thumbs;
static afe_thumb_cache_stats g_thumb_cache;
static watch_stats g_watch;
static index_stats g_index;
static double g_startup_first_frame_ms = -1.0;
static double g_startup_loaded_ms = -1.0;
static int64_t g_memory_bytes = -1;
static batch_entry g_batches[DIAG_BATCH_KINDS];
static uint64_t g_stat_calls;
static afe_resource_sample g_cpu_baseline;
static afe_resource_sample g_cpu_total;

void afe_diag_resource_baseline(afe_resource_sample sample) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) g_cpu_baseline = sample;
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_resource_total(afe_resource_sample sample) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) g_cpu_total = sample;
    pthread_mutex_unlock(&g_lock);
}

static void init_diagnostics(void) {
    const char *v = getenv("AFE_DIAGNOSTICS");
    if (v && !strcmp(v, "1")) g_mode = DIAG_TEXT;
    else if (v && !strcmp(v, "json")) g_mode = DIAG_JSON;
    else if (v && *v) diag_error("AFE_DIAGNOSTICS=1|json");
    if (g_mode != DIAG_OFF) read_system_identity();
    if (g_mode != DIAG_OFF) g_started_ms = afe_now_ms();
}

bool afe_diagnostics(void) {
    pthread_once(&g_once, init_diagnostics);
    return g_mode != DIAG_OFF;
}

bool afe_diagnostics_json(void) {
    pthread_once(&g_once, init_diagnostics);
    return g_mode == DIAG_JSON;
}

static double diag_at_ms(void) {
    return afe_now_ms() - g_started_ms;
}

static double clean_ms(double v) {
    return (v >= 0.0 && v < 1e15) ? v : 0.0;
}

static size_t ring_index(size_t head, size_t count, size_t cap, size_t i) {
    return (head + cap - count + i) % cap;
}

static const char *job_kind_name(int kind) {
    switch (kind) {
    case AFE_JOB_LOAD: return "LOAD";
    case AFE_JOB_TRANSFER: return "TRANSFER";
    case AFE_JOB_DELETE: return "DELETE";
    case AFE_JOB_LAUNCH: return "LAUNCH";
    case AFE_JOB_QUICKLOOK: return "QUICKLOOK";
    case AFE_JOB_PROPS: return "PROPS";
    case AFE_JOB_AI: return "AI";
    case AFE_JOB_PREFLIGHT: return "PREFLIGHT";
    case AFE_JOB_INDEX: return "INDEX";
    case AFE_JOB_DUPE: return "DUPE";
    case AFE_JOB_SCAN: return "SCAN";
    case AFE_JOB_USAGE: return "USAGE";
    default: return "OTHER";
    }
}

void afe_diag_frame(double ui_ms) {
    if (!afe_diagnostics()) return;
    ui_ms = clean_ms(ui_ms);
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        if (!g_frame_samples)
            g_frame_samples = calloc(DIAG_FRAME_CAP, sizeof *g_frame_samples);
        uint64_t seq = ++g_frame_total;
        frame_sample s = { .seq = seq, .at_ms = diag_at_ms(), .ui_ms = ui_ms };
        if (g_frame_samples) {
            if (g_frame_stored < DIAG_FRAME_CAP) g_frame_samples[g_frame_stored] = s;
            else {
                g_frame_samples[g_frame_pos] = s;
                g_frame_pos = (g_frame_pos + 1) % DIAG_FRAME_CAP;
            }
            g_frame_stored++;
        }
        if (ui_ms >= DIAG_SLOW_FRAME_MS) {
            g_slow_frames[g_slow_frame_head] = s;
            g_slow_frame_head = (g_slow_frame_head + 1) % DIAG_HISTORY;
            if (g_slow_frame_count < DIAG_HISTORY) g_slow_frame_count++;
            g_slow_frame_total++;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_job(int kind, double queue_ms, double work_ms, bool cancelled) {
    if (!afe_diagnostics()) return;
    queue_ms = clean_ms(queue_ms);
    work_ms = clean_ms(work_ms);
    double total_ms = queue_ms + work_ms;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        if (!g_job_samples)
            g_job_samples = calloc(DIAG_JOB_CAP, sizeof *g_job_samples);
        uint64_t seq = ++g_job_total;
        job_sample s = { .seq = seq, .at_ms = diag_at_ms(), .queue_ms = queue_ms,
                         .work_ms = work_ms, .kind = kind, .cancelled = cancelled };
        if (g_job_samples) {
            if (g_job_stored < DIAG_JOB_CAP) g_job_samples[g_job_stored] = s;
            else {
                g_job_samples[g_job_pos] = s;
                g_job_pos = (g_job_pos + 1) % DIAG_JOB_CAP;
            }
            g_job_stored++;
        }
        g_recent_jobs[g_recent_job_head] = s;
        g_recent_job_head = (g_recent_job_head + 1) % DIAG_HISTORY;
        if (g_recent_job_count < DIAG_HISTORY) g_recent_job_count++;
        if (total_ms >= DIAG_SLOW_JOB_MS) {
            g_slow_jobs[g_slow_job_head] = s;
            g_slow_job_head = (g_slow_job_head + 1) % DIAG_HISTORY;
            if (g_slow_job_count < DIAG_HISTORY) g_slow_job_count++;
            g_slow_job_total++;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_io_read(uint64_t bytes, double ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_io.reads++;
        g_io.read_bytes += bytes;
        g_io.read_ms += clean_ms(ms);
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_io_write(uint64_t bytes, double ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_io.writes++;
        g_io.write_bytes += bytes;
        g_io.write_ms += clean_ms(ms);
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_io_dir(int entries, uint64_t name_bytes, uint64_t stat_calls, double ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_io.dir_loads++;
        g_io.dir_entries += entries > 0 ? (uint64_t)entries : 0;
        g_io.dir_name_bytes += name_bytes;
        g_io.dir_ms += clean_ms(ms);
        g_stat_calls += stat_calls;
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_io_patch(uint64_t stat_calls, double ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_stat_calls += stat_calls;
        g_io.dir_ms += clean_ms(ms);
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_usage_partial(double scan_ms, double merge_ms, double write_ms, double read_ms,
                            double compact_ms, double load_ms, double total_ms,
                            int scanned, int records, uint64_t write_bytes, uint64_t read_bytes,
                            bool updated) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        partial_event e = {
            .seq = ++g_partial_total,
            .at_ms = diag_at_ms(),
            .scan_ms = clean_ms(scan_ms),
            .merge_ms = clean_ms(merge_ms),
            .compact_ms = clean_ms(compact_ms),
            .load_ms = clean_ms(load_ms),
            .write_ms = clean_ms(write_ms),
            .read_ms = clean_ms(read_ms),
            .total_ms = clean_ms(total_ms),
            .scanned = scanned > 0 ? scanned : 0,
            .records = records > 0 ? records : 0,
            .write_bytes = write_bytes,
            .read_bytes = read_bytes,
            .updated = updated,
        };
        g_partials[g_partial_head] = e;
        g_partial_head = (g_partial_head + 1) % DIAG_HISTORY;
        if (g_partial_count < DIAG_HISTORY) g_partial_count++;
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_usage_full(double scan_ms, double load_ms, double write_ms, double compact_ms,
                         double total_ms, int records, uint64_t load_bytes, uint64_t write_bytes,
                         uint64_t compact_bytes, bool updated) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        full_event e = {
            .seq = ++g_full_total,
            .at_ms = diag_at_ms(),
            .scan_ms = clean_ms(scan_ms),
            .load_ms = clean_ms(load_ms),
            .write_ms = clean_ms(write_ms),
            .compact_ms = clean_ms(compact_ms),
            .total_ms = clean_ms(total_ms),
            .records = records > 0 ? records : 0,
            .load_bytes = load_bytes,
            .write_bytes = write_bytes,
            .compact_bytes = compact_bytes,
            .updated = updated,
        };
        g_fulls[g_full_head] = e;
        g_full_head = (g_full_head + 1) % DIAG_HISTORY;
        if (g_full_count < DIAG_HISTORY) g_full_count++;
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_thumb_decode(uint64_t bytes, double ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_thumbs.decode_reads++;
        g_thumbs.decode_bytes += bytes;
        g_thumbs.decode_ms += clean_ms(ms);
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_thumbs(uint64_t hits, uint64_t misses, size_t bytes, uint64_t evictions) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_thumbs.hits = hits;
        g_thumbs.misses = misses;
        g_thumbs.bytes = bytes;
        g_thumbs.evictions = evictions;
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_thumb_cache(const afe_thumb_cache_stats *stats) {
    if (!afe_diagnostics() || !stats) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_thumb_cache = *stats;
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_memory(int64_t bytes) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) g_memory_bytes = bytes;
    pthread_mutex_unlock(&g_lock);
}

int64_t afe_diag_memory_bytes(void) {
    pthread_once(&g_once, init_diagnostics);
    pthread_mutex_lock(&g_lock);
    int64_t bytes = g_memory_bytes;
    pthread_mutex_unlock(&g_lock);
    return bytes;
}

void afe_diag_startup(double first_frame_ms, double loaded_ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        if (first_frame_ms >= 0.0) g_startup_first_frame_ms = clean_ms(first_frame_ms);
        if (loaded_ms >= 0.0) g_startup_loaded_ms = clean_ms(loaded_ms);
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_watch(uint64_t events, uint64_t reloads, uint64_t patches,
                    uint64_t fallbacks, uint64_t throttled, double debounce_ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_watch.events = events;
        g_watch.reloads = reloads;
        g_watch.patches = patches;
        g_watch.fallbacks = fallbacks;
        g_watch.throttled = throttled;
        g_watch.debounce_ms = clean_ms(debounce_ms);
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_index(uint64_t roots, uint64_t entries, uint64_t build_ms, uint64_t update_ms,
                    uint64_t query_ms, uint64_t events, uint64_t dropped, uint64_t bytes,
                    bool incomplete, bool enabled) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        g_index.roots = roots;
        g_index.entries = entries;
        g_index.build_ms = (uint64_t)clean_ms((double)build_ms);
        g_index.update_ms = (uint64_t)clean_ms((double)update_ms);
        g_index.query_ms = (uint64_t)clean_ms((double)query_ms);
        g_index.events = events;
        g_index.dropped = dropped;
        g_index.bytes = bytes;
        g_index.incomplete = incomplete;
        g_index.enabled = enabled;
    }
    pthread_mutex_unlock(&g_lock);
}

static batch_entry *batch_entry_for(const char *name) {
    for (size_t i = 0; i < DIAG_BATCH_KINDS; i++)
        if (g_batches[i].samples && !strcmp(g_batches[i].name, name)) return &g_batches[i];
    for (size_t i = 0; i < DIAG_BATCH_KINDS; i++)
        if (!g_batches[i].samples) return &g_batches[i];
    return NULL;
}

void afe_diag_batch(const char *name, double queue_ms, double work_ms,
                    int items, uint64_t bytes, bool cancelled) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        batch_entry *e = batch_entry_for(name);
        if (e) {
            if (e->samples == 0) snprintf(e->name, sizeof e->name, "%s", name);
            size_t next = e->samples + 1;
            double *q = realloc(e->queue_ms, next * sizeof *q);
            if (!q) {
                diag_error("batch sample allocation failed");
            } else {
                e->queue_ms = q;
                double *w = realloc(e->work_ms, next * sizeof *w);
                if (!w) {
                    diag_error("batch sample allocation failed");
                } else {
                    e->work_ms = w;
                    e->queue_ms[e->samples] = clean_ms(queue_ms);
                    e->work_ms[e->samples] = clean_ms(work_ms);
                    e->samples++;
                    e->summary.count++;
                    e->summary.items += items > 0 ? (uint64_t)items : 0;
                    e->summary.bytes += bytes;
                    if (cancelled) e->summary.cancelled++;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
}

void afe_diag_dupe(int walked, int hashed, int verified, int unverified, bool partial,
                   double scan_ms, double hash_ms, double compare_ms) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (!g_finished) {
        batch_entry *e = batch_entry_for("dupe");
        if (e) {
            snprintf(e->name, sizeof e->name, "%s", "dupe");
            if (e->samples == 0) {
                double *q = calloc(3, sizeof *q);
                double *w = calloc(3, sizeof *w);
                if (q && w) { e->queue_ms = q; e->work_ms = w; }
                else { free(q); free(w); }
            }
            if (e->queue_ms && e->work_ms) {
                double values[3] = {clean_ms(scan_ms), clean_ms(hash_ms), clean_ms(compare_ms)};
                for (size_t i = 0; i < 3; i++) {
                    e->queue_ms[i] = 0.0;
                    e->work_ms[i] = values[i];
                }
                e->samples = 3;
                e->summary.count = 1;
                e->summary.items = (uint64_t)walked;
                e->summary.hashed = (uint64_t)hashed;
                e->summary.verified = (uint64_t)verified;
                e->summary.unverified = (uint64_t)unverified;
                e->summary.partial = partial;
                e->summary.bytes = 0;
                e->summary.cancelled = 0;
            }
            else diag_error("duplicate phase allocation failed");
        }
    }
    pthread_mutex_unlock(&g_lock);
}

typedef struct {
    char *data;
    size_t len, cap;
} jbuf;

static bool jb_reserve(jbuf *b, size_t add) {
    if (add > SIZE_MAX - b->len - 1) return false;
    size_t need = b->len + add + 1;
    if (need <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 512;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    char *p = realloc(b->data, cap);
    if (!p) return false;
    b->data = p;
    b->cap = cap;
    return true;
}

static void jb_printf(jbuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n < 0 || !jb_reserve(b, (size_t)n)) { va_end(ap); return; }
    vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
    b->len += (size_t)n;
    va_end(ap);
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

static double percentile(const double *sorted, size_t n, double p) {
    if (!n) return 0.0;
    if (n == 1) return sorted[0];
    double pos = p * (double)(n - 1);
    size_t lo = (size_t)pos;
    size_t hi = lo + 1 < n ? lo + 1 : lo;
    double frac = pos - (double)lo;
    return sorted[lo] + (sorted[hi] - sorted[lo]) * frac;
}

static double mean_sorted(const double *v, size_t n) {
    if (!n) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) sum += v[i];
    return sum / (double)n;
}

typedef struct {
    uint64_t count;
    double queue_p50, queue_p95, queue_max;
    double work_p50, work_p95, work_max;
} kind_summary;

static void job_json(jbuf *b, const job_sample *s) {
    double total = s->queue_ms + s->work_ms;
    jb_printf(b, "{\"seq\":%llu,\"at_ms\":%.3f,\"kind\":%d,\"name\":\"%s\","
              "\"queue_ms\":%.3f,\"work_ms\":%.3f,\"total_ms\":%.3f,"
              "\"cancelled\":%s,\"slow\":%s}",
              (unsigned long long)s->seq, clean_ms(s->at_ms), s->kind, job_kind_name(s->kind),
              clean_ms(s->queue_ms), clean_ms(s->work_ms), clean_ms(total),
              s->cancelled ? "true" : "false", total >= DIAG_SLOW_JOB_MS ? "true" : "false");
}

static int cmp_batch(const void *a, const void *b) {
    const batch_entry *x = a, *y = b;
    if (!x->samples != !y->samples) return x->samples ? -1 : 1;
    return strcmp(x->name, y->name);
}

static void batch_percentiles(batch_entry *e) {
    if (!e->samples) return;
    double *q = malloc(e->samples * sizeof *q);
    double *w = malloc(e->samples * sizeof *w);
    if (!q || !w) { free(q); free(w); diag_error("batch percentile allocation failed"); return; }
    memcpy(q, e->queue_ms, e->samples * sizeof *q);
    memcpy(w, e->work_ms, e->samples * sizeof *w);
    qsort(q, e->samples, sizeof *q, cmp_double);
    qsort(w, e->samples, sizeof *w, cmp_double);
    e->summary.queue_p50 = percentile(q, e->samples, 0.50);
    e->summary.queue_p95 = percentile(q, e->samples, 0.95);
    e->summary.queue_max = q[e->samples - 1];
    e->summary.work_p50 = percentile(w, e->samples, 0.50);
    e->summary.work_p95 = percentile(w, e->samples, 0.95);
    e->summary.work_max = w[e->samples - 1];
    free(q);
    free(w);
}

void afe_diag_finish(void) {
    if (!afe_diagnostics()) return;
    pthread_mutex_lock(&g_lock);
    if (g_finished) { pthread_mutex_unlock(&g_lock); return; }
    g_finished = true;

    size_t nf = g_frame_samples
                    ? (g_frame_stored < DIAG_FRAME_CAP ? g_frame_stored : DIAG_FRAME_CAP)
                    : 0;
    double *frame_ms = nf ? malloc(nf * sizeof *frame_ms) : NULL;
    if (frame_ms) {
        for (size_t i = 0; i < nf; i++) frame_ms[i] = g_frame_samples[i].ui_ms;
        qsort(frame_ms, nf, sizeof *frame_ms, cmp_double);
    }
    double frame_avg = frame_ms ? mean_sorted(frame_ms, nf) : 0.0;
    double frame_p50 = frame_ms ? percentile(frame_ms, nf, 0.50) : 0.0;
    double frame_p95 = frame_ms ? percentile(frame_ms, nf, 0.95) : 0.0;
    double frame_p99 = frame_ms ? percentile(frame_ms, nf, 0.99) : 0.0;
    double frame_max = frame_ms && nf ? frame_ms[nf - 1] : 0.0;

    size_t nj = g_job_samples
                    ? (g_job_stored < DIAG_JOB_CAP ? g_job_stored : DIAG_JOB_CAP)
                    : 0;
    double *job_q = nj ? malloc(nj * sizeof *job_q) : NULL;
    double *job_w = nj ? malloc(nj * sizeof *job_w) : NULL;
    double queue_p50 = 0.0, queue_p95 = 0.0, queue_max = 0.0;
    double work_p50 = 0.0, work_p95 = 0.0, work_max = 0.0;
    if (job_q && job_w && nj) {
        for (size_t i = 0; i < nj; i++) {
            job_q[i] = g_job_samples[i].queue_ms;
            job_w[i] = g_job_samples[i].work_ms;
        }
        qsort(job_q, nj, sizeof *job_q, cmp_double);
        qsort(job_w, nj, sizeof *job_w, cmp_double);
        queue_p50 = percentile(job_q, nj, 0.50);
        queue_p95 = percentile(job_q, nj, 0.95);
        queue_max = job_q[nj - 1];
        work_p50 = percentile(job_w, nj, 0.50);
        work_p95 = percentile(job_w, nj, 0.95);
        work_max = job_w[nj - 1];
    }

    kind_summary kinds[DIAG_JOB_KINDS];
    memset(kinds, 0, sizeof kinds);
    if (g_job_samples) {
        size_t kc[DIAG_JOB_KINDS] = {0};
        for (size_t i = 0; i < nj; i++) {
            int k = g_job_samples[i].kind;
            if (k >= 0 && k < DIAG_JOB_KINDS) kc[k]++;
        }
        double *kq[DIAG_JOB_KINDS] = {0}, *kw[DIAG_JOB_KINDS] = {0};
        for (int k = 0; k < DIAG_JOB_KINDS; k++) {
            if (!kc[k]) continue;
            kq[k] = malloc(kc[k] * sizeof **kq);
            kw[k] = malloc(kc[k] * sizeof **kw);
        }
        size_t at[DIAG_JOB_KINDS] = {0};
        for (size_t i = 0; i < nj; i++) {
            int k = g_job_samples[i].kind;
            if (k < 0 || k >= DIAG_JOB_KINDS || !kq[k] || !kw[k]) continue;
            kq[k][at[k]] = g_job_samples[i].queue_ms;
            kw[k][at[k]] = g_job_samples[i].work_ms;
            at[k]++;
        }
        for (int k = 0; k < DIAG_JOB_KINDS; k++) {
            if (!kc[k] || !kq[k] || !kw[k]) { free(kq[k]); free(kw[k]); continue; }
            qsort(kq[k], kc[k], sizeof **kq, cmp_double);
            qsort(kw[k], kc[k], sizeof **kw, cmp_double);
            kinds[k].count = kc[k];
            kinds[k].queue_p50 = percentile(kq[k], kc[k], 0.50);
            kinds[k].queue_p95 = percentile(kq[k], kc[k], 0.95);
            kinds[k].queue_max = kq[k][kc[k] - 1];
            kinds[k].work_p50 = percentile(kw[k], kc[k], 0.50);
            kinds[k].work_p95 = percentile(kw[k], kc[k], 0.95);
            kinds[k].work_max = kw[k][kc[k] - 1];
            free(kq[k]);
            free(kw[k]);
        }
    }

    for (size_t i = 0; i < DIAG_BATCH_KINDS; i++) batch_percentiles(&g_batches[i]);
    qsort(g_batches, DIAG_BATCH_KINDS, sizeof g_batches[0], cmp_batch);
    uint64_t footprint_bytes = g_memory_bytes < 0 ? 0 : (uint64_t)g_memory_bytes;
    int64_t final_memory = g_memory_bytes;
    bool cpu_valid = g_cpu_baseline.valid && g_cpu_total.valid &&
                     g_cpu_total.user_cpu_ns >= g_cpu_baseline.user_cpu_ns &&
                     g_cpu_total.system_cpu_ns >= g_cpu_baseline.system_cpu_ns;
    if (!cpu_valid) diag_error("resource CPU sample unavailable or invalid");
    uint64_t user_cpu_ns = cpu_valid ? g_cpu_total.user_cpu_ns - g_cpu_baseline.user_cpu_ns : 0;
    uint64_t system_cpu_ns = cpu_valid ? g_cpu_total.system_cpu_ns - g_cpu_baseline.system_cpu_ns : 0;

    jbuf out = {0};
    jb_printf(&out,
              "afe diag frames count=%llu avg_ms=%.1f p50_ms=%.1f p95_ms=%.1f max_ms=%.1f slow=%llu\n"
              "afe diag jobs count=%llu queue_p50_ms=%.1f queue_p95_ms=%.1f work_p50_ms=%.1f work_p95_ms=%.1f slow=%llu\n"
              "afe diag io reads=%llu read_bytes=%llu read_ms=%.1f writes=%llu write_bytes=%llu write_ms=%.1f "
              "dir_loads=%llu dir_entries=%llu dir_stat_calls=%llu dir_ms=%.1f\n"
              "afe diag thumbs decode_reads=%llu decode_bytes=%llu decode_ms=%.1f\n",
              (unsigned long long)g_frame_total, clean_ms(frame_avg), clean_ms(frame_p50),
              clean_ms(frame_p95), clean_ms(frame_max), (unsigned long long)g_slow_frame_total,
              (unsigned long long)g_job_total, clean_ms(queue_p50), clean_ms(queue_p95),
              clean_ms(work_p50), clean_ms(work_p95), (unsigned long long)g_slow_job_total,
              (unsigned long long)g_io.reads, (unsigned long long)g_io.read_bytes,
              clean_ms(g_io.read_ms), (unsigned long long)g_io.writes,
              (unsigned long long)g_io.write_bytes, clean_ms(g_io.write_ms),
              (unsigned long long)g_io.dir_loads, (unsigned long long)g_io.dir_entries,
              (unsigned long long)g_stat_calls, clean_ms(g_io.dir_ms),
              (unsigned long long)g_thumbs.decode_reads,
              (unsigned long long)g_thumbs.decode_bytes, clean_ms(g_thumbs.decode_ms));
    jb_printf(&out,
              "afe diag thumb_cache lookups=%llu hits=%llu misses=%llu corrupt=%llu io_errors=%llu "
              "writes=%llu write_bytes=%llu write_errors=%llu evictions=%llu expired=%llu "
              "bytes=%llu entries=%llu limit_bytes=%llu max_days=%d max_entries=%d disabled=%d\n",
              (unsigned long long)g_thumb_cache.lookups,
              (unsigned long long)g_thumb_cache.hits,
              (unsigned long long)g_thumb_cache.misses,
              (unsigned long long)g_thumb_cache.corrupt,
              (unsigned long long)g_thumb_cache.io_errors,
              (unsigned long long)g_thumb_cache.writes,
              (unsigned long long)g_thumb_cache.write_bytes,
              (unsigned long long)g_thumb_cache.write_errors,
              (unsigned long long)g_thumb_cache.evictions,
              (unsigned long long)g_thumb_cache.expired,
              (unsigned long long)g_thumb_cache.bytes,
              (unsigned long long)g_thumb_cache.entries,
              (unsigned long long)g_thumb_cache.limit_bytes,
              g_thumb_cache.max_days, g_thumb_cache.max_entries,
              g_thumb_cache.disabled ? 1 : 0);
    for (size_t i = 0; i < DIAG_BATCH_KINDS && g_batches[i].samples; i++) {
        const batch_kind *s = &g_batches[i].summary;
        jb_printf(&out, "afe diag batch %s count=%llu items=%llu bytes=%llu "
                  "queue_p50_ms=%.1f queue_p95_ms=%.1f work_p50_ms=%.1f work_p95_ms=%.1f cancelled=%llu\n",
                  g_batches[i].name, (unsigned long long)s->count, (unsigned long long)s->items,
                  (unsigned long long)s->bytes, clean_ms(s->queue_p50), clean_ms(s->queue_p95),
                  clean_ms(s->work_p50), clean_ms(s->work_p95), (unsigned long long)s->cancelled);
    }
    if (g_watch.reloads || g_watch.events)
        jb_printf(&out, "afe diag watch events=%llu reloads=%llu patches=%llu "
                  "fallbacks=%llu throttled=%llu debounce_ms=%.1f\n",
                  (unsigned long long)g_watch.events, (unsigned long long)g_watch.reloads,
                  (unsigned long long)g_watch.patches, (unsigned long long)g_watch.fallbacks,
                  (unsigned long long)g_watch.throttled,
                  clean_ms(g_watch.debounce_ms));
    if (g_index.enabled || g_index.events)
        jb_printf(&out, "afe diag index enabled=%d roots=%llu entries=%llu build_ms=%llu "
                  "update_ms=%llu query_ms=%llu events=%llu dropped=%llu bytes=%llu incomplete=%d\n",
                  g_index.enabled ? 1 : 0, (unsigned long long)g_index.roots,
                  (unsigned long long)g_index.entries, (unsigned long long)g_index.build_ms,
                  (unsigned long long)g_index.update_ms, (unsigned long long)g_index.query_ms,
                  (unsigned long long)g_index.events, (unsigned long long)g_index.dropped,
                  (unsigned long long)g_index.bytes, g_index.incomplete ? 1 : 0);
    for (size_t i = 0; i < g_slow_job_count; i++) {
        const job_sample *s = &g_slow_jobs[ring_index(g_slow_job_head, g_slow_job_count,
                                                      DIAG_HISTORY, i)];
        jb_printf(&out, "afe diag slow job seq=%llu kind=%s queue_ms=%.1f work_ms=%.1f total_ms=%.1f cancelled=%d\n",
                  (unsigned long long)s->seq, job_kind_name(s->kind), clean_ms(s->queue_ms),
                  clean_ms(s->work_ms), clean_ms(s->queue_ms + s->work_ms),
                  s->cancelled ? 1 : 0);
    }
    for (size_t i = 0; i < g_slow_frame_count; i++) {
        const frame_sample *s = &g_slow_frames[ring_index(g_slow_frame_head, g_slow_frame_count,
                                                           DIAG_HISTORY, i)];
        jb_printf(&out, "afe diag slow frame seq=%llu at_ms=%.1f ui_ms=%.1f\n",
                  (unsigned long long)s->seq, clean_ms(s->at_ms), clean_ms(s->ui_ms));
    }
    if (g_mode == DIAG_JSON) {
        char error_json[192];
        json_string(error_json, sizeof error_json, g_error);
        char fixture_json[8192], scenario_json[1024], startup_kind_json[128];
        json_string(fixture_json, sizeof fixture_json, getenv("AFE_BENCH_FIXTURE"));
        json_string(scenario_json, sizeof scenario_json, getenv("AFE_BENCH_SCENARIO"));
        json_string(startup_kind_json, sizeof startup_kind_json, getenv("AFE_BENCH_STARTUP_KIND"));
        jb_printf(&out, "AFE_DIAG_JSON {\"version\":2,\"elapsed_ms\":%.3f,"
                  "\"recent_limit\":%d,\"thresholds\":{\"slow_job_ms\":%.1f,\"slow_frame_ms\":%.1f},"
                  "\"frames\":{\"count\":%llu,\"sampled\":%zu,\"avg_ms\":%.3f,\"p50_ms\":%.3f,"
                  "\"p95_ms\":%.3f,\"p99_ms\":%.3f,\"max_ms\":%.3f,\"slow\":%llu},",
                  clean_ms(diag_at_ms()), DIAG_HISTORY, DIAG_SLOW_JOB_MS, DIAG_SLOW_FRAME_MS,
                  (unsigned long long)g_frame_total, nf, clean_ms(frame_avg), clean_ms(frame_p50),
                  clean_ms(frame_p95), clean_ms(frame_p99), clean_ms(frame_max),
                  (unsigned long long)g_slow_frame_total);
        jb_printf(&out, "\"environment\":{\"os\":\"%s\",\"arch\":\"%s\",\"fixture\":\"%s\","
                  "\"scenario\":\"%s\",\"startup_kind\":\"%s\"},"
                  "\"resources\":{\"footprint_bytes\":%llu,\"user_cpu_ms\":%.3f,\"system_cpu_ms\":%.3f,"
                  "\"cpu_valid\":%s,\"cpu_baseline_user_ms\":%.3f,\"cpu_baseline_system_ms\":%.3f,"
                  "\"cpu_total_user_ms\":%.3f,\"cpu_total_system_ms\":%.3f},"
                  "\"startup\":{\"first_frame_ms\":%.3f,\"loaded_ms\":%.3f},"
                  "\"memory\":{\"rss_or_footprint_bytes\":%lld},"
                  "\"watch\":{\"events\":%llu,\"reloads\":%llu,\"patches\":%llu,"
                  "\"fallbacks\":%llu,\"throttled\":%llu,\"debounce_ms\":%.3f},"
                  "\"index\":{\"enabled\":%s,\"roots\":%llu,\"entries\":%llu,\"build_ms\":%llu,"
                  "\"update_ms\":%llu,\"query_ms\":%llu,\"events\":%llu,\"dropped\":%llu,"
                  "\"bytes\":%llu,\"incomplete\":%s},"
                  "\"errors\":\"%s\",\"batches\":[",
                  g_os_name, g_arch_name,
                  fixture_json, scenario_json, startup_kind_json,
                  (unsigned long long)footprint_bytes,
                  user_cpu_ns / 1000000.0, system_cpu_ns / 1000000.0,
                  cpu_valid ? "true" : "false",
                  g_cpu_baseline.user_cpu_ns / 1000000.0,
                  g_cpu_baseline.system_cpu_ns / 1000000.0,
                  g_cpu_total.user_cpu_ns / 1000000.0,
                  g_cpu_total.system_cpu_ns / 1000000.0,
                  clean_ms(g_startup_first_frame_ms), clean_ms(g_startup_loaded_ms),
                  (long long)final_memory,
                  (unsigned long long)g_watch.events,
                  (unsigned long long)g_watch.reloads,
                  (unsigned long long)g_watch.patches,
                  (unsigned long long)g_watch.fallbacks,
                  (unsigned long long)g_watch.throttled,
                  clean_ms(g_watch.debounce_ms),
                  g_index.enabled ? "true" : "false",
                  (unsigned long long)g_index.roots, (unsigned long long)g_index.entries,
                  (unsigned long long)g_index.build_ms, (unsigned long long)g_index.update_ms,
                  (unsigned long long)g_index.query_ms, (unsigned long long)g_index.events,
                  (unsigned long long)g_index.dropped, (unsigned long long)g_index.bytes,
                  g_index.incomplete ? "true" : "false",
                  error_json);
        bool first_batch = true;
        for (size_t i = 0; i < DIAG_BATCH_KINDS && g_batches[i].samples; i++) {
            const batch_entry *e = &g_batches[i];
            const batch_kind *s = &e->summary;
            if (!first_batch) jb_printf(&out, ",");
            first_batch = false;
            jb_printf(&out, "{\"name\":\"%s\",\"count\":%llu,\"items\":%llu,\"bytes\":%llu,"
                      "\"queue_p50_ms\":%.3f,\"queue_p95_ms\":%.3f,\"queue_max_ms\":%.3f,"
                      "\"work_p50_ms\":%.3f,\"work_p95_ms\":%.3f,\"work_max_ms\":%.3f,"
                      "\"cancelled\":%llu,\"hashed\":%llu,\"verified\":%llu,"
                      "\"unverified\":%llu,\"partial\":%s,\"phases\":[",
                      e->name, (unsigned long long)s->count, (unsigned long long)s->items,
                      (unsigned long long)s->bytes, clean_ms(s->queue_p50),
                      clean_ms(s->queue_p95), clean_ms(s->queue_max), clean_ms(s->work_p50),
                      clean_ms(s->work_p95), clean_ms(s->work_max),
                      (unsigned long long)s->cancelled,
                      (unsigned long long)e->summary.hashed,
                      (unsigned long long)e->summary.verified,
                      (unsigned long long)e->summary.unverified,
                      e->summary.partial ? "true" : "false");
            static const char *const phase_names[] = {"walk", "hash", "compare"};
            bool dupe = !strcmp(e->name, "dupe");
            size_t phase_n = dupe ? 3 : e->samples;
            for (size_t p = 0; p < phase_n; p++) {
                if (p) jb_printf(&out, ",");
                jb_printf(&out, "{\"name\":\"%s\",\"work_ms\":%.3f}",
                          dupe ? phase_names[p] : "op", clean_ms(e->work_ms[p]));
            }
            jb_printf(&out, "]}");
        }
        jb_printf(&out, "],\"slow_frames\":[");
        for (size_t i = 0; i < g_slow_frame_count; i++) {
            const frame_sample *s = &g_slow_frames[ring_index(g_slow_frame_head, g_slow_frame_count,
                                                                DIAG_HISTORY, i)];
            if (i) jb_printf(&out, ",");
            jb_printf(&out, "{\"seq\":%llu,\"at_ms\":%.3f,\"ui_ms\":%.3f}",
                      (unsigned long long)s->seq, clean_ms(s->at_ms), clean_ms(s->ui_ms));
        }
        jb_printf(&out, "],\"jobs\":{\"count\":%llu,\"sampled\":%zu,\"queue_p50_ms\":%.3f,"
                  "\"queue_p95_ms\":%.3f,\"queue_max_ms\":%.3f,\"work_p50_ms\":%.3f,"
                  "\"work_p95_ms\":%.3f,\"work_max_ms\":%.3f,\"slow\":%llu,\"by_kind\":[",
                  (unsigned long long)g_job_total, nj, clean_ms(queue_p50), clean_ms(queue_p95),
                  clean_ms(queue_max), clean_ms(work_p50), clean_ms(work_p95), clean_ms(work_max),
                  (unsigned long long)g_slow_job_total);
        bool first_kind = true;
        for (int k = 0; k < DIAG_JOB_KINDS; k++) {
            if (!kinds[k].count) continue;
            if (!first_kind) jb_printf(&out, ",");
            first_kind = false;
            jb_printf(&out, "{\"kind\":%d,\"name\":\"%s\",\"count\":%llu,\"queue_p50_ms\":%.3f,"
                      "\"queue_p95_ms\":%.3f,\"queue_max_ms\":%.3f,\"work_p50_ms\":%.3f,"
                      "\"work_p95_ms\":%.3f,\"work_max_ms\":%.3f}",
                      k, job_kind_name(k), (unsigned long long)kinds[k].count,
                      clean_ms(kinds[k].queue_p50), clean_ms(kinds[k].queue_p95),
                      clean_ms(kinds[k].queue_max), clean_ms(kinds[k].work_p50),
                      clean_ms(kinds[k].work_p95), clean_ms(kinds[k].work_max));
        }
        jb_printf(&out, "]},\"recent_jobs\":[");
        for (size_t i = 0; i < g_recent_job_count; i++) {
            const job_sample *s = &g_recent_jobs[ring_index(g_recent_job_head, g_recent_job_count,
                                                            DIAG_HISTORY, i)];
            if (i) jb_printf(&out, ",");
            job_json(&out, s);
        }
        jb_printf(&out, "],\"slow_jobs\":[");
        for (size_t i = 0; i < g_slow_job_count; i++) {
            const job_sample *s = &g_slow_jobs[ring_index(g_slow_job_head, g_slow_job_count,
                                                          DIAG_HISTORY, i)];
            if (i) jb_printf(&out, ",");
            job_json(&out, s);
        }
        jb_printf(&out, "],\"io\":{\"reads\":%llu,\"read_bytes\":%llu,\"read_ms\":%.3f,"
                  "\"writes\":%llu,\"write_bytes\":%llu,\"write_ms\":%.3f,"
                  "\"dir_loads\":%llu,\"dir_entries\":%llu,\"dir_name_bytes\":%llu,"
                  "\"dir_stat_calls\":%llu,\"dir_ms\":%.3f},",
                  (unsigned long long)g_io.reads, (unsigned long long)g_io.read_bytes,
                  clean_ms(g_io.read_ms), (unsigned long long)g_io.writes,
                  (unsigned long long)g_io.write_bytes, clean_ms(g_io.write_ms),
                  (unsigned long long)g_io.dir_loads, (unsigned long long)g_io.dir_entries,
                  (unsigned long long)g_io.dir_name_bytes, (unsigned long long)g_stat_calls,
                  clean_ms(g_io.dir_ms));
        jb_printf(&out, "\"usage\":{\"partial_count\":%llu,\"partial\":[",
                  (unsigned long long)g_partial_total);
        for (size_t i = 0; i < g_partial_count; i++) {
            const partial_event *e = &g_partials[ring_index(g_partial_head, g_partial_count,
                                                            DIAG_HISTORY, i)];
            if (i) jb_printf(&out, ",");
            jb_printf(&out, "{\"seq\":%llu,\"at_ms\":%.3f,\"scanned\":%d,\"records\":%d,"
                      "\"scan_ms\":%.3f,\"merge_ms\":%.3f,\"compact_ms\":%.3f,\"load_ms\":%.3f,"
                      "\"write_ms\":%.3f,\"read_ms\":%.3f,\"total_ms\":%.3f,"
                      "\"write_bytes\":%llu,\"read_bytes\":%llu,\"updated\":%s}",
                      (unsigned long long)e->seq, clean_ms(e->at_ms), e->scanned, e->records,
                      clean_ms(e->scan_ms), clean_ms(e->merge_ms), clean_ms(e->compact_ms),
                      clean_ms(e->load_ms), clean_ms(e->write_ms), clean_ms(e->read_ms),
                      clean_ms(e->total_ms), (unsigned long long)e->write_bytes,
                      (unsigned long long)e->read_bytes, e->updated ? "true" : "false");
        }
        jb_printf(&out, "],\"full_count\":%llu,\"full\":[", (unsigned long long)g_full_total);
        for (size_t i = 0; i < g_full_count; i++) {
            const full_event *e = &g_fulls[ring_index(g_full_head, g_full_count,
                                                      DIAG_HISTORY, i)];
            if (i) jb_printf(&out, ",");
            jb_printf(&out, "{\"seq\":%llu,\"at_ms\":%.3f,\"records\":%d,\"scan_ms\":%.3f,"
                      "\"load_ms\":%.3f,\"write_ms\":%.3f,\"compact_ms\":%.3f,\"total_ms\":%.3f,"
                      "\"load_bytes\":%llu,\"write_bytes\":%llu,\"compact_bytes\":%llu,"
                      "\"updated\":%s}",
                      (unsigned long long)e->seq, clean_ms(e->at_ms), e->records,
                      clean_ms(e->scan_ms), clean_ms(e->load_ms), clean_ms(e->write_ms),
                      clean_ms(e->compact_ms), clean_ms(e->total_ms),
                      (unsigned long long)e->load_bytes,
                      (unsigned long long)e->write_bytes,
                      (unsigned long long)e->compact_bytes,
                      e->updated ? "true" : "false");
        }
        jb_printf(&out, "]},\"thumbs\":{\"hits\":%llu,\"misses\":%llu,\"bytes\":%llu,"
                  "\"evictions\":%llu,\"decode_reads\":%llu,\"decode_bytes\":%llu,"
                  "\"decode_ms\":%.3f,\"disk\":{\"lookups\":%llu,\"hits\":%llu,"
                  "\"misses\":%llu,\"corrupt\":%llu,\"io_errors\":%llu,\"writes\":%llu,"
                  "\"write_bytes\":%llu,\"write_errors\":%llu,\"evictions\":%llu,"
                  "\"expired\":%llu,\"bytes\":%llu,\"entries\":%llu,\"limit_bytes\":%llu,"
                  "\"max_days\":%d,\"max_entries\":%d,\"disabled\":%s}}}",
                  (unsigned long long)g_thumbs.hits, (unsigned long long)g_thumbs.misses,
                  (unsigned long long)g_thumbs.bytes, (unsigned long long)g_thumbs.evictions,
                  (unsigned long long)g_thumbs.decode_reads,
                  (unsigned long long)g_thumbs.decode_bytes, clean_ms(g_thumbs.decode_ms),
                  (unsigned long long)g_thumb_cache.lookups,
                  (unsigned long long)g_thumb_cache.hits,
                  (unsigned long long)g_thumb_cache.misses,
                  (unsigned long long)g_thumb_cache.corrupt,
                  (unsigned long long)g_thumb_cache.io_errors,
                  (unsigned long long)g_thumb_cache.writes,
                  (unsigned long long)g_thumb_cache.write_bytes,
                  (unsigned long long)g_thumb_cache.write_errors,
                  (unsigned long long)g_thumb_cache.evictions,
                  (unsigned long long)g_thumb_cache.expired,
                  (unsigned long long)g_thumb_cache.bytes,
                  (unsigned long long)g_thumb_cache.entries,
                  (unsigned long long)g_thumb_cache.limit_bytes,
                  g_thumb_cache.max_days, g_thumb_cache.max_entries,
                  g_thumb_cache.disabled ? "true" : "false");
    }
    if (out.len) jb_printf(&out, "\n");
    free(job_q);
    free(job_w);
    free(frame_ms);
    pthread_mutex_unlock(&g_lock);

    if (out.len && out.data) {
        fwrite(out.data, 1, out.len, stderr);
        fflush(stderr);
    }
    free(out.data);
}
