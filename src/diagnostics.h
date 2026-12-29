#ifndef AFE_DIAGNOSTICS_H
#define AFE_DIAGNOSTICS_H

#include "thumb_cache.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 诊断（diagnostics.c）：AFE_DIAGNOSTICS=1 保留原有的逐条文本输出并增加退出摘要；
 * AFE_DIAGNOSTICS=json 额外输出一行 AFE_DIAG_JSON {...} 供脚本读取。默认关闭。 */
bool afe_diagnostics(void);
bool afe_diagnostics_json(void);
typedef struct {
    bool valid;
    uint64_t user_cpu_ns, system_cpu_ns;
} afe_resource_sample;
void afe_diag_memory(int64_t bytes);
void afe_diag_resource_baseline(afe_resource_sample sample);
void afe_diag_resource_total(afe_resource_sample sample);
int64_t afe_diag_memory_bytes(void);
void afe_diag_startup(double first_frame_ms, double loaded_ms);
void afe_diag_watch(uint64_t events, uint64_t reloads, uint64_t patches,
                    uint64_t fallbacks, uint64_t throttled, double debounce_ms);
void afe_diag_index(uint64_t roots, uint64_t entries, uint64_t build_ms, uint64_t update_ms,
                    uint64_t query_ms, uint64_t events, uint64_t dropped, uint64_t bytes,
                    bool incomplete, bool enabled);
void afe_diag_batch(const char *name, double queue_ms, double work_ms,
                    int items, uint64_t bytes, bool cancelled);
void afe_diag_dupe(int walked, int hashed, int verified, int unverified, bool partial,
                   double scan_ms, double hash_ms, double compare_ms);

void afe_diag_frame(double ui_ms);
void afe_diag_job(int kind, double queue_ms, double work_ms, bool cancelled);
void afe_diag_io_read(uint64_t bytes, double ms);
void afe_diag_io_write(uint64_t bytes, double ms);
void afe_diag_io_dir(int entries, uint64_t name_bytes, uint64_t stat_calls, double ms);
void afe_diag_io_patch(uint64_t stat_calls, double ms);
void afe_diag_usage_partial(double scan_ms, double merge_ms, double write_ms, double read_ms,
                            double compact_ms, double load_ms, double total_ms,
                            int scanned, int records, uint64_t write_bytes, uint64_t read_bytes,
                            bool updated);
void afe_diag_usage_full(const char *reason, double scan_ms, double load_ms, double write_ms,
                         double compact_ms, double total_ms, int records, uint64_t load_bytes,
                         uint64_t write_bytes, uint64_t compact_bytes, bool updated);
void afe_diag_thumb_decode(uint64_t bytes, double ms);
void afe_diag_thumbs(uint64_t hits, uint64_t misses, size_t bytes, uint64_t evictions);
void afe_diag_thumb_cache(const afe_thumb_cache_stats *stats);
void afe_diag_finish(void);

#endif /* AFE_DIAGNOSTICS_H */
