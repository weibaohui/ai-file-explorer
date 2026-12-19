#ifndef AFE_DIAGNOSTICS_H
#define AFE_DIAGNOSTICS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 诊断（diagnostics.c）：AFE_DIAGNOSTICS=1 保留原有的逐条文本输出并增加退出摘要；
 * AFE_DIAGNOSTICS=json 额外输出一行 AFE_DIAG_JSON {...} 供脚本读取。默认关闭。 */
bool afe_diagnostics(void);

void afe_diag_frame(double ui_ms);
void afe_diag_job(int kind, double queue_ms, double work_ms, bool cancelled);
void afe_diag_io_read(uint64_t bytes, double ms);
void afe_diag_io_write(uint64_t bytes, double ms);
void afe_diag_io_dir(int entries, uint64_t name_bytes, double ms);
void afe_diag_usage_partial(double scan_ms, double compact_ms, double load_ms, double total_ms,
                            int scanned, int records, uint64_t write_bytes, uint64_t read_bytes,
                            bool updated);
void afe_diag_thumb_decode(uint64_t bytes, double ms);
void afe_diag_thumbs(uint64_t hits, uint64_t misses, size_t bytes, uint64_t evictions);
void afe_diag_finish(void);

#endif /* AFE_DIAGNOSTICS_H */
