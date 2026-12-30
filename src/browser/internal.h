#ifndef AFE_BROWSER_INTERNAL_H
#define AFE_BROWSER_INTERNAL_H

#include "../app.h"
#include "../alloc.h"

/* 目录条目换代时，先重置选择，再按名字恢复。restore 消费名单。 */
void afe_selection_reset(afe_pane *p);
void afe_selection_prune_to_view(afe_pane *p);
void afe_selection_restore_names(afe_pane *p, afe_name_list *l);
void afe_selection_item_added(afe_pane *p, int item);
void afe_selection_item_removed(afe_pane *p, int item, uint64_t old_size);
void afe_selection_item_replaced(afe_pane *p, int item, uint64_t old_size);
void afe_selection_patch_batch(afe_pane *p, int old_count, const int *remap,
                               const afe_patch_plan *plans, int n);

/* 页签只管理槽位与顺序。加载、视图索引和标题由 pane.c 维护。 */
void afe_pane_create(afe_app *a, afe_pane *p, const char *path, afe_name_list *select, bool show_hidden, bool fallback);
void afe_pane_refresh_title(afe_pane *p, int index);
void afe_pane_rebuild(afe_app *a, afe_pane *p);
void afe_pane_fix_cursor(afe_pane *p);
#endif
