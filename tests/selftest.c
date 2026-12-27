/* 离屏场景、样本、输入注入和状态转储。与 selftest.sh 的 run/airun 配套。 */
#include "scenarios/internal.h"

static selftest_scenario *const scenarios[] = {
    selftest_files,
    selftest_settings,
    selftest_tabs,
    selftest_bookmarks,
    selftest_navigation,
#ifdef AFE_ENABLE_AI
    selftest_ai,
#endif
    selftest_interaction,
    selftest_openwith,
    selftest_properties,
    selftest_tasks,
    selftest_appclean,
    selftest_watch,
    selftest_selection,
    selftest_media,
    selftest_appearance,
    selftest_usage,
    selftest_index,
    selftest_columns,
    selftest_bench,
};

void afe_selftest_step(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame) {
    if (!what) return;
    a->test.enabled = true;
    const char *arg = getenv("AFE_SELFTEST_ARG");    /* 第二个文件夹：粘贴、移动的目标 */
    if (!arg) arg = afe_active(a)->dir.path;
    /* 会动文件的场景只在当前目录确实是调用方指定的沙盒时才跑（AFE_SELFTEST_IN 是起始文件夹）：
     * 启动目录不对的时候宁可不跑，也别在别处拷贝、删除 */
    const char *in = getenv("AFE_SELFTEST_IN");
    bool in_src = in && !strcmp(in, afe_active(a)->dir.path);
    bool in_dst = !strcmp(arg, afe_active(a)->dir.path);

    /* AFE_DUMP_VIEW：把当前视图、后台任务进度和设置打到标准输出，给 selftest.sh 核对。
     * VIEW 行是统计，其后每行一个项目，选中的前面带 *；JOB 行是还在跑的后台任务；
     * BM 行是收藏夹里的文件夹，BMN 行是它的序号和自己起的名字（没起的是空的）；SET 行是设置里的值；
     * TERM 行是终端表（装没装、命令对不对得上）；
     * TAB 行是开着的标签页；NOTE 行是最近一次提示条的内容。
     * 默认等到第 40 帧之后、且没有要盯的后台任务的第一帧再打（结果不依赖机器快慢）；
     * 设了 AFE_DUMP_FRAME 就在那一帧准时打，用来看进行中的进度 */
    bool dump_now = false;
    if (getenv("AFE_DUMP_VIEW")) {
        if (getenv("AFE_DUMP_FRAME")) dump_now = (long)frame == atol(getenv("AFE_DUMP_FRAME"));
        else if (frame >= 40 && (long)frame >= a->test.dump_after && !a->test.dumped &&
                 !afe_jobs_waiting(a) && !afe_thumb_busy(a)) { dump_now = true; a->test.dumped = true; }
    }
    if (dump_now) selftest_dump(a, frame);

    const selftest_paths paths = {in, arg, in_src, in_dst};
    for (size_t i = 0; i < sizeof scenarios / sizeof scenarios[0]; i++)
        if (scenarios[i](ui, a, what, frame, &paths)) break;

    /* 放在最后：场景代码还要用上一帧记下的矩形，清早了就读到 0 */
    memset(a->test.fav, 0, sizeof a->test.fav);   /* 这几格只说明"上一帧画没画"，每帧重新记 */
    memset(a->test.menu, 0, sizeof a->test.menu);
    memset(a->test.perm_btn, 0, sizeof a->test.perm_btn);
    a->test.perm_recheck = (cui_rect){ 0, 0, 0, 0 };
}


void afe_selftest_finish(afe_app *a, const char *scenario) {
    /* 后台任务拖过截图截止帧时仍然给脚本一个快照。 */
    if (scenario && getenv("AFE_DUMP_VIEW") && !getenv("AFE_DUMP_FRAME") && !a->test.dumped) {
        cui_color base_palette[CUI_TOKEN_COUNT];
        afe_theme_begin_palette(a, base_palette);
        selftest_dump(a, cui_frame_count(cui_app_ui(a->ca)));
    }
}
