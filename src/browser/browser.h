#ifndef AFE_BROWSER_BROWSER_H
#define AFE_BROWSER_BROWSER_H

#define AFE_WATCH_CHILD_REMOVE 1u

#include "../nav.h"

typedef struct afe_folder_view afe_folder_view;

typedef struct {
    afe_folder_view *folder_views;
    afe_pane tabs[AFE_MAX_TABS];
    int count, active;
    uint64_t next_uid;                /* 给新页签发稳定身份 */
    float column_w[AFE_COLUMN_MAX];   /* 多栏视图各栏宽度（按栏序号，启动时从设置读回）*/
    bool session_dirty;               /* 开着的标签页变了，session 还没存盘 */
} afe_browser_state;

/* ------------------------------------------------------------------ */
/* session.c —— 上次开着哪些标签页                                     */
/* ------------------------------------------------------------------ */
bool afe_session_restore_on(const afe_app *a);   /* 设置里有没有开"启动时恢复上次的标签页"（默认开）*/
/* 按存盘文件把标签页恢复出来（都在后台线程上读，界面线程不等任何磁盘）。
 * 一个都没有返回 false，调用方照常开一个默认的 */
bool afe_session_restore(afe_app *a);
/* 标签页有变化时存盘。设置关着就不存 */
void afe_session_flush(afe_app *a);

afe_pane *afe_active(afe_app *a);
void afe_open_start_tab(afe_app *a, const char *path);
void afe_pane_leave_volume(afe_app *a, int index);
/* 给一个空槽位建标签页，目录只在后台线程上读（恢复上次的标签页用：网络盘、已经不在的卷
 * 都不会卡住启动）。调用前 browser.count 要已经把它算进去 */
void afe_pane_create_async(afe_app *a, afe_pane *p, const char *path);
void afe_pane_free(afe_pane *p);

/* 读目录时界面只显示占位内容，禁止对旧快照执行文件操作。 */
bool afe_directory_ready(afe_app *a);
bool afe_go(afe_app *a, const char *path, bool push_history);   /* 读取任务真的启动了吗 */
void afe_back(afe_app *a);
void afe_forward(afe_app *a);
void afe_up(afe_app *a);
void afe_reload(afe_app *a);
void afe_open_item(afe_app *a, int item);
void afe_open_selected(afe_app *a);      /* 「打开」：只选了一项就打开它，选了几项就都打开 */
void afe_defer_open_selected(afe_app *a); /* 同上，留到下一帧开头（在菜单里选的）*/

/* 刷新一个页签。select 为 NULL 时尽量保住原来的选中项；不为 NULL 时读完后改选这些名字
 * （函数接管数组，调用后别再用）*/
void afe_pane_reload(afe_app *a, afe_pane *p, afe_name_list *select);
void afe_pane_bench_load_gate(afe_pane *p, bool enabled);
bool afe_pane_bench_load_gate_on(const afe_pane *p);
bool afe_pane_bench_gate_match(const char *path);
void afe_pane_rebuild_uid(afe_app *a, uint64_t uid);       /* 按页签身份重建视图索引（任务管理器重跑 INDEX）*/
void afe_reload_select(afe_app *a, const char *name);       /* 刷新当前页签并选中这个名字 */
void afe_pane_reload_uid(afe_app *a, uint64_t uid);         /* 后台任务做完后同步现场 */
/* 同一路径可打开多次，返回标签栏里第一个匹配项。 */
afe_pane *afe_pane_by_path(afe_app *a, const char *path);
afe_pane *afe_pane_by_uid(afe_app *a, uint64_t uid);
int  afe_pane_index(const afe_app *a, const afe_pane *p);
void afe_pane_watch_clear(afe_pane *p);
bool afe_pane_apply_children(afe_app *a, afe_pane *p, const char *const *names,
                             const uint32_t *flags, const afe_child_stat *stats, int n);

void afe_select_only(afe_app *a, int item);
void afe_select_toggle(afe_app *a, int item);
void afe_select_range(afe_app *a, int item);
void afe_select_all(afe_app *a);
void afe_selection_capture(afe_name_list *l, const afe_pane *p);
void afe_clear_selection(afe_app *a);
void afe_select_by_name(afe_app *a, const char *name);
/* 框选时每一帧调用：选中的 = base（按下那一刻的选择；加选时才带着，否则 NULL）并上 hit 说圈住的那些
 * （视图里的第 first 到 last 个项目）。光标落在圈住的第一项上，锚点在最后一项；一项都没圈住就是 -1 */
typedef bool (*afe_view_hit_fn)(int view_index, void *user);
/* 框选：selection = base（加选时）并上 [first, last) 里碰到的项目。
 * reset 为真时整份按 base 重建；否则只把上一帧碰过的 [prev_first, prev_last) 还原成 base 再重算 ——
 * 按视图顺序遍历传入的候选区间，允许照片视图覆盖离屏的选区 */
void afe_select_marquee(afe_app *a, const uint8_t *base, int first, int last,
                        bool reset, int prev_first, int prev_last, afe_view_hit_fn hit, void *user);
void afe_restore_selection(afe_app *a, afe_pane *p, const uint8_t *flags, int cursor, int anchor);
void afe_move_cursor(afe_app *a, int delta_rows, bool extend);
void afe_move_cursor_spatial(afe_app *a, int dx, int dy, bool extend);
void afe_cursor_to(afe_app *a, int item, bool extend);

void afe_set_view(afe_app *a, afe_view_mode v);
void afe_columns_open_item(afe_app *a, int item);
void afe_columns_activate(afe_app *a, int column, int item);
void afe_toggle_hidden(afe_app *a);
void afe_set_sort(afe_app *a, afe_sort_key key);
void afe_sort_click(afe_app *a, afe_sort_key key);
void afe_columns_load_widths(afe_app *a);
bool afe_columns_save_widths(afe_app *a, const afe_pane *p);
void afe_index_tick(afe_app *a);
void afe_set_query(afe_app *a, const char *q);
void afe_set_filter(afe_app *a, const afe_filter *filter);
void afe_pane_set_filter(afe_app *a, afe_pane *p, const afe_filter *filter);   /* 给指定的页签设（后台任务回来时用：不一定是当前页签）*/
void afe_folder_views_load(afe_app *a);
void afe_folder_views_free(afe_app *a);
afe_view_mode afe_folder_view_get(const afe_app *a, const char *path);
void afe_folder_view_save(afe_app *a, const char *path, afe_view_mode view);

void afe_new_tab(afe_app *a);
void afe_close_tab(afe_app *a, int index);
void afe_switch_tab(afe_app *a, int index);
void afe_move_tab(afe_app *a, int from, int to);
void afe_tabs_retitle(afe_app *a);
/* 在 at 这个位置插入一个新标签页并切过去（at = 标签页个数就是加在最后）。
 * 路径不先检查：读不出来的话标签页里会写明原因。满了返回 -1 */
int  afe_tab_insert(afe_app *a, const char *path, int at);
/* 关掉 index 这一页之外的一批：其他的、左边的或右边的。锁定的标签页不动，至少留一个。
 * 返回关掉了几个 */
typedef enum { AFE_CLOSE_OTHERS = 0, AFE_CLOSE_LEFT, AFE_CLOSE_RIGHT } afe_close_which;
int  afe_closable_count(const afe_app *a, int index, afe_close_which which);   /* 这一批里有几个关得掉 */
int  afe_close_tabs(afe_app *a, int index, afe_close_which which);
/* 按这一页再开一页：同一个文件夹，排序、视图这些设置也带过去（锁定和颜色不带）*/
void afe_duplicate_tab(afe_app *a, int index);
void afe_set_tab_locked(afe_app *a, int index, bool locked);
void afe_set_tab_color(afe_app *a, int index, int color);   /* 0..AFE_TAB_COLORS */
/* 把一组文件夹各开成一个新标签页（拖到标签栏上的落下处）。after_tab >= 0：开在它右边，
 * -1：开在最后。不是文件夹的跳过，开满了就停，最后提示一声 */
void afe_tabs_drop(afe_app *a, const afe_name_list *folders, int skipped, int after_tab);
/* 只重建视图索引（排序/过滤/隐藏项变了但目录没变时用） */
void afe_refresh_view(afe_app *a);

bool afe_tab_open(afe_app *a, const char *path, const char *select_name);   /* select_name：到了以后选中的那一项，NULL 不选；返回读取任务是否启动 */

/* 文件夹的自动刷新（watch.c）：盯住每个页签的目录，别的程序增删改了里面的东西就重扫。
 * update 每帧调：页签集合变了重建监听流；tick 每帧调：监听报过变动的页签重扫一遍 */
void afe_watch_resolve(const char *path, char *out, size_t cap);
void afe_watch_update(afe_app *a);
void afe_watch_tick(afe_app *a);
void afe_watch_release(afe_app *a);                      /* 退出时停掉监听（afe_app_free）*/
bool afe_watch_tracking(const char *path);
void afe_watch_reset(const char *path);
int afe_watch_pending_reloads(const char *path);
void afe_watch_bench_arm(bool enabled);                  /* 基准专用：暂停监听，进入监听阶段时清零统计并开启 */
long afe_watch_reload_count(void);                       /* 监听触发过几次重扫（自测的转储用）*/
long afe_watch_patch_count(void);
long afe_watch_fallback_count(void);
int afe_watch_fallback_reason(void);
long afe_watch_throttled_count(void);
void afe_watch_test_lost(afe_app *a);                    /* 自测专用：模拟事件丢失 */
void afe_watch_test_flood(afe_app *a, int count, bool unique);   /* 自测专用：直接喂直接子项事件 */

#endif /* AFE_BROWSER_BROWSER_H */
