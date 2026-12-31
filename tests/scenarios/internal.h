#ifndef AFE_SCENARIOS_H
#define AFE_SCENARIOS_H
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../../src/afe.h"
#include "../../src/extensions.h"
#include "../../src/monotonic.h"
#include "../../src/test_hooks.h"
#include "../../src/ai/ai.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

typedef struct {
    const char *in, *arg;
    bool in_src, in_dst;
} selftest_paths;

void selftest_dump(afe_app *a, uint64_t frame);
void selftest_title_hits(afe_app *a);
void selftest_tab_jump(cui_ctx *ui, afe_app *a, uint64_t frame, int tab);
void selftest_click_rect(cui_ctx *ui, cui_rect r, uint64_t frame, uint64_t at);
void selftest_click_item(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int row, bool grid, int kind);
void selftest_tab_color_open(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int tab);
void selftest_tab_swatch(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int swatch);
void selftest_ctx_click(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, cui_rect on, int item);
cui_vec2 selftest_blank_point(cui_ctx *ui, afe_app *a, int where);
void selftest_blank_right_click(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int where);
void selftest_goto(cui_ctx *ui, afe_app *a, uint64_t frame, const char *text);

/* 只要场景名匹配就返回 true，即使当前帧无需注入事件。 */
typedef bool selftest_scenario(cui_ctx *, afe_app *, const char *, uint64_t, const selftest_paths *);
selftest_scenario selftest_files;
selftest_scenario selftest_settings;
selftest_scenario selftest_tabs;
selftest_scenario selftest_bookmarks;
selftest_scenario selftest_navigation;
selftest_scenario selftest_ai;
selftest_scenario selftest_interaction;
selftest_scenario selftest_openwith;
selftest_scenario selftest_properties;
selftest_scenario selftest_tasks;
selftest_scenario selftest_appclean;
selftest_scenario selftest_watch;
selftest_scenario selftest_selection;
selftest_scenario selftest_media;
selftest_scenario selftest_appearance;
selftest_scenario selftest_usage;
selftest_scenario selftest_index;
selftest_scenario selftest_columns;
selftest_scenario selftest_bench;

#endif
