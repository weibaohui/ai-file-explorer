#include "internal.h"

static uint64_t usage_meta_hash(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ull;
    }
    return h;
}

/* 读某根路径落盘的 meta：1 已完成过扫描，2 带 dirty 标记。 */
static int usage_meta_state(const char *root) {
    const char *dir = getenv("AFE_USAGE_DIR");
    if (!dir || !*dir) return 0;
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s/%016llx.meta", dir,
             (unsigned long long)usage_meta_hash(root));
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    char line[512];
    bool present = false, dirty = false;
    while (fgets(line, sizeof line, fp)) {
        if (!strncmp(line, "last_complete=", 14) && strtoll(line + 14, NULL, 10) > 0)
            present = true;
        else if (!strncmp(line, "dirty=1", 7))
            dirty = true;
    }
    fclose(fp);
    return (present ? 1 : 0) | (dirty ? 2 : 0);
}

static bool usage_write_saved_meta(const char *root) {
    const char *dir = getenv("AFE_USAGE_DIR");
    if (!dir || !*dir) return false;
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s/%016llx.meta", dir,
             (unsigned long long)usage_meta_hash(root));
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    int n = fprintf(fp, "version=1\nroot=%s\nlast_complete=1\nlast_full=1\ndirty=0\n", root);
    bool ok = n > 0 && fclose(fp) == 0;
    return ok;
}

static int analyzer_node_path(afe_app *a, const char *path) {
    for (int i = 0; i < a->usage.tree_count; i++) {
        char got[AFE_PATH_MAX];
        if (!afe_usage_node_path(a, i, got, sizeof got)) continue;
        if (!strcmp(got, path)) return i;
    }
    return -1;
}

static bool analyzer_has_visible_cat(afe_app *a, int cat) {
    for (int i = 1; i < a->usage.tree_count; i++) {
        const afe_usage_node *n = &a->usage.tree[i];
        if (n->visible && !n->removed && n->category == cat) return true;
    }
    return false;
}

static bool analyzer_has_visible_name(afe_app *a, const char *name) {
    for (int i = 1; i < a->usage.tree_count; i++) {
        const afe_usage_node *n = &a->usage.tree[i];
        if (n->visible && !n->removed && !strcmp(n->name, name)) return true;
    }
    return false;
}

static void usage_window_outside(afe_app *a) {
    /* 窗口故意设在两分钟以后：手动重新分析不该被窗口或刚发生的点击取消 */
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    int now = lt.tm_hour * 60 + lt.tm_min;
    int start = (now + 2) % (24 * 60), end = (start + 1) % (24 * 60);
    char win[16];
    snprintf(win, sizeof win, "%02d:%02d-%02d:%02d",
             start / 60, start % 60, end / 60, end % 60);
    afe_settings_set(a, "usage.window", win);
}

/* 把 .delta 第一行的快照代号改成 0（真实代号永不为 0），保持长度不变以便只改头部。 */
static bool poison_delta_generation(const char *root) {
    const char *dir = getenv("AFE_USAGE_DIR");
    if (!dir || !*dir) return false;
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s/%016llx.delta", dir,
             (unsigned long long)usage_meta_hash(root));
    FILE *fp = fopen(path, "r+b");
    if (!fp) return false;
    char line[64];
    bool ok = false;
    if (fgets(line, sizeof line, fp)) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) + 1 : 0;
        if (!strncmp(line, "S\t", 2) && len >= 6 && len <= 32) {
            char repl[64];
            int n = snprintf(repl, sizeof repl, "S\t%0*llu\n", (int)(len - 3), 0ull);
            if (n > 0 && (size_t)n == len && fseek(fp, 0, SEEK_SET) == 0 &&
                fwrite(repl, 1, len, fp) == len)
                ok = true;
        }
    }
    if (fclose(fp) != 0) ok = false;
    return ok;
}

bool selftest_usage(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    if (strncmp(what, "usage", 5)) return false;
    bool view_check = !strcmp(what, "usagecheck");
    bool view_corrupt = !strcmp(what, "usagecheckcorrupt");
    bool view_recovery = !strcmp(what, "usagerecover");
    bool gen_load = !strcmp(what, "usagegenload");
    bool gen_fold = !strcmp(what, "usagegenfold");
    bool view_only = view_check || view_corrupt || view_recovery || gen_load || gen_fold;
    bool panel = !strcmp(what, "usagepanel") || view_only;
    bool manual = !strcmp(what, "usagemanual");
    bool analyzer = !strcmp(what, "usageanalyzer");
    const char *zip_name = analyzer ? getenv("AFE_USAGE_TEST_ZIP") : NULL;
    if (!zip_name) zip_name = "big.zip";
    bool volume = !strcmp(what, "usagevolroot");
    bool volume_scan = !strcmp(what, "usagevolume");
    bool firstrun = !strcmp(what, "usagefirstrun");
    bool warn = !strcmp(what, "usagewarn");
    bool reanalyze = !strcmp(what, "usagereanalyze");
    bool refresh_tree = !strcmp(what, "usagerefresh");
    bool refresh_file = !strcmp(what, "usagerefreshfile");
    bool refresh_removed = !strcmp(what, "usagerefreshremoved");
    bool refresh_many = !strcmp(what, "usagerefreshmany");
    bool refresh_compact = !strcmp(what, "usagerefreshcompact");
    bool refresh_limit = !strcmp(what, "usagedeltalimit") || !strcmp(what, "usagedeltafail");
    bool sync_parent = !strcmp(what, "usagesyncparent");
    bool note_removed = !strcmp(what, "usagenoteremoved");
    bool refresh = refresh_tree || refresh_file || refresh_removed ||
                   refresh_many || refresh_compact || refresh_limit;
    bool tree_refresh = refresh_tree || refresh_many || refresh_compact || refresh_limit;
    bool edges = !strcmp(what, "usageedges");
    bool cancel = !strcmp(what, "usagecancel");
    bool ui_test = !strcmp(what, "usageui");
    static int phase;
    static bool trash_started;
    static int ui_phase, ui_search_stage, ui_cat_stage;
    static uint64_t ui_cat_input_at;
    static uint64_t ui_input_at;
    if (frame == 5) {
        a->test.dump_after = 1000000;
        if (firstrun) {
            /* 默认配置：usage.enabled 不写；窗口放到两分钟以后，验证面板开始不等窗口 */
            usage_window_outside(a);
            afe_settings_set(a, "usage.stale_days", "7");
            afe_usage_open(a);
        } else if (warn) {
            afe_settings_set(a, "usage.enabled", "1");
            usage_window_outside(a);
            afe_settings_set(a, "usage.stale_days", "7");
            afe_usage_open(a);
        } else {
            afe_settings_set(a, "usage.enabled", "1");
            if (manual || cancel || volume_scan || note_removed || refresh_limit || sync_parent) {
                usage_window_outside(a);
            } else if (view_only) {
                usage_window_outside(a);
            } else {
                afe_settings_set(a, "usage.window", "00:00-00:00");
            }
            afe_settings_set(a, "usage.stale_days", "7");
            if (reanalyze) {
                a->usage.dbg_scans = 0;
                afe_usage_reanalyze(a);
            }
            if (analyzer) {
                a->usage.dbg_scans = 0;
                a->usage.dbg_workspace_checks = 0;
                a->usage.dbg_protected_blocked = 0;
                afe_usage_reanalyze(a);
            }
            if (panel || analyzer || volume || volume_scan || refresh || ui_test || sync_parent)
                afe_usage_open(a);
            if (volume || volume_scan) afe_usage_set_volume_root(a, paths->in);
            if (note_removed) {
                char monitor[AFE_PATH_MAX];
                if (afe_path_parent(paths->in, monitor, sizeof monitor)) {
                    afe_usage_open(a);
                    afe_usage_set_volume_root(a, monitor);
                }
            }
            if (manual) {
                a->usage.dbg_scans = 0;
                afe_usage_reanalyze(a);
                afe_usage_tick(ui, a);
                a->usage.dbg_manual_cancel =
                    a->usage.job && afe_job_cancelled(a->usage.job) ? 1 : 0;
            }
            if (cancel) {
                a->usage.level = 1;
                snprintf(a->usage.root, sizeof a->usage.root, "%s", paths->in);
                __atomic_store_n(&a->usage.dbg_hold_progress, 1, __ATOMIC_RELAXED);
                __atomic_store_n(&a->usage.dbg_held, 0, __ATOMIC_RELAXED);
                afe_usage_reanalyze(a);
                a->usage.root[0] = 0;
                a->usage.level = 0;
            }
        }
    }
    if (!a->test.dumped) {
        if (sync_parent) {
            if (frame > 20 && phase == 0 && !a->usage.job && a->usage.view_state == 2) {
                const char *drop = getenv("AFE_USAGE_TEST_DROP_DELTA");
                if (drop && *drop) unlink(drop);
                __atomic_store_n(&a->usage.last_input_ms, (int64_t)afe_now_ms(), __ATOMIC_RELAXED);
                afe_usage_set_window(a, "00:00-00:00");
                afe_usage_tick(ui, a);
                phase = 1;
            } else if (phase == 1 && !a->usage.job && a->usage.roster_index > 0) {
                phase = 2;
                a->test.dump_after = frame + 2;
            }
            if (a->usage.job || a->usage.view_state == 1) cui_request_wakeup(ui, 0.02f);
            return true;
        }
        if (refresh_limit) {
            if (frame > 20 && phase == 0 && !a->usage.job && a->usage.view_state == 2) {
                afe_usage *u = &a->usage;
                char dir_a[AFE_PATH_MAX];
                snprintf(dir_a, sizeof dir_a, "%s/dirA", paths->in);
                int node = analyzer_node_path(a, dir_a);
                if (node >= 0) {
                    char file[AFE_PATH_MAX], dir[AFE_PATH_MAX];
                    snprintf(file, sizeof file, "%s/dirA/sub/b.bin", paths->in);
                    unlink(file);
                    snprintf(dir, sizeof dir, "%s/dirA/sub", paths->in);
                    (void)rmdir(dir);
                    u->sel_node = node;
                    afe_usage_refresh_node(a, node);
                    phase = 1;
                } else {
                    phase = 2;
                    a->test.dump_after = frame + 2;
                }
            } else if (phase == 1 && !a->usage.job && !a->usage.refreshing) {
                afe_usage *u = &a->usage;
                if (u->tree_count > 0 && u->tree[0].bytes == 30000u &&
                    u->tree[0].files == 2 && u->tree[0].dirs == 2 &&
                    u->dbg_refresh_open_calls == 1)
                    u->dbg_workspace_checks |= AFE_USAGE_CHECK_REFRESH_TREE;
                phase = 2;
                a->test.dump_after = frame + 2;
            }
            if (a->usage.job || a->usage.view_state == 1) cui_request_wakeup(ui, 0.02f);
            return true;
        }
        bool ready = !a->usage.job;
        if (firstrun)
            ready = ready && a->dialogs.usage && a->usage.view_state == 2 && phase == 2;
        else if (warn)
            ready = ready && a->dialogs.usage && a->usage.view_state == 2 &&
                    a->usage.tree_count > 0;
        else if (!volume && !view_only) ready = ready && a->usage.dbg_scans > 0;
        if (refresh && phase == 2) ready = ready && a->usage.view_state == 2;
        if (panel) ready = ready && a->usage.view_state == 2 && a->usage.row_count > 0;
        if (analyzer || volume)
            ready = ready && a->dialogs.usage && a->usage.view_state == 2 &&
                    a->usage.tree_count > 0;
        if (ready && frame > 10 && !analyzer && !view_only && !edges && !cancel && !volume_scan &&
            !ui_test && !note_removed && !view_recovery &&
            (!refresh || (phase == 2 && !refresh_compact)))
            a->test.dump_after = frame + 2;
        if (ready && frame > 10 && analyzer && phase == 3)
            a->test.dump_after = frame + 2;
        if (a->usage.job || a->usage.view_state == 1) cui_request_wakeup(ui, 0.02f);
        if (edges) {
            if (phase == 0 && !a->usage.job && a->usage.dbg_scans > 0) {
                afe_usage_open(a);
                phase = 1;
            } else if (phase == 1 && a->dialogs.usage && !a->usage.job &&
                       a->usage.view_state == 2 && a->usage.tree_count > 0) {
                a->test.dump_after = frame + 2;
                phase = 2;
            }
        }
        if (cancel && frame > 5) {
            if (phase == 0) {
                if (__atomic_load_n(&a->usage.dbg_held, __ATOMIC_RELAXED)) {
                    afe_usage_note_removed(a, paths->in);
                    for (int i = 0; i < a->usage.dirty_root_count; i++)
                        if (!strcmp(a->usage.dirty_roots[i], paths->in))
                            a->usage.dbg_workspace_checks |= AFE_USAGE_CHECK_NOTE_REMOVED_ACTIVE;
                    __atomic_store_n(&a->usage.dbg_hold_progress, 0, __ATOMIC_RELAXED);
                    afe_usage_stop(a);
                    phase = 1;
                } else if (!a->usage.job) {
                    a->test.dump_after = frame + 2;
                    phase = 2;
                }
            } else if (phase == 1 && !a->usage.job) {
                a->test.dump_after = frame + 2;
                phase = 2;
            }
        }
        if (volume_scan) {
            if (phase == 0 && !a->usage.job && !strcmp(a->usage.root, paths->in)) {
                afe_usage_reanalyze(a);
                phase = 1;
            } else if (phase == 1 && a->dialogs.usage && !a->usage.job &&
                       a->usage.dbg_scans > 0 && a->usage.view_state == 2 &&
                       a->usage.tree_count > 0) {
                a->test.dump_after = frame + 2;
                phase = 2;
            }
        }
        if (note_removed) {
            /* 先分别给监控根 M 和非默认卷根 V 建好索引，再删父目录 P：
             * P/Contents (M) 与 P/Contents/Library (V) 都必须落盘 dirty。 */
            afe_usage *u = &a->usage;
            char volume[AFE_PATH_MAX], monitor[AFE_PATH_MAX], deleted[AFE_PATH_MAX];
            snprintf(volume, sizeof volume, "%s", paths->in);
            bool ok_paths = afe_path_parent(volume, monitor, sizeof monitor) &&
                            afe_path_parent(monitor, deleted, sizeof deleted);
            if (ok_paths && phase == 0) {
                if (!u->job && !strcmp(u->root, monitor)) {
                    afe_usage_reanalyze(a);
                    phase = 1;
                }
            } else if (ok_paths && phase == 1) {
                if (!u->job && u->dbg_scans > 0 && !strcmp(u->tree_index_root, monitor) &&
                    (usage_meta_state(monitor) & 1)) {
                    afe_usage_set_volume_root(a, volume);
                    phase = 2;
                }
            } else if (ok_paths && phase == 2) {
                if (!u->job && !strcmp(u->root, volume)) {
                    afe_usage_reanalyze(a);
                    phase = 3;
                }
            } else if (ok_paths && phase == 3) {
                if (!u->job && u->dbg_scans > 1 && !strcmp(u->tree_index_root, volume) &&
                    (usage_meta_state(volume) & 1)) {
                    char unloaded[AFE_PATH_MAX];
                    snprintf(unloaded, sizeof unloaded, "%s/Unloaded", volume);
                    bool fake = usage_write_saved_meta(unloaded);
                    int before_u = usage_meta_state(unloaded) & 2;
                    int before_m = usage_meta_state(monitor) & 2;
                    int before_v = usage_meta_state(volume) & 2;
                    afe_usage_note_removed(a, deleted);
                    int after_m = usage_meta_state(monitor) & 2;
                    int after_v = usage_meta_state(volume) & 2;
                    int after_u = usage_meta_state(unloaded) & 2;
                    if (fake && !before_u && !before_m && !before_v &&
                        after_m && after_v && after_u)
                        u->dbg_workspace_checks |= AFE_USAGE_CHECK_NOTE_REMOVED;
                    if (fake && !before_u && after_u)
                        u->dbg_workspace_checks |= AFE_USAGE_CHECK_NOTE_REMOVED_UNLOADED;
                    phase = 4;
                    a->test.dump_after = frame + 2;
                }
            }
            if (phase < 4 && !u->job) cui_request_wakeup(ui, 0.02f);
        }
        if (firstrun) {
            if (phase == 0) {
                if (!a->usage.job && a->usage.view_state == 2 && a->usage.tree_index_missing &&
                    a->usage.dbg_start_disabled >= 0) {
                    afe_usage *u = &a->usage;
                    if (a->dialogs.usage && !afe_usage_enabled(a) &&
                        !u->view_meta.present && !u->view_meta.stale &&
                        !u->view_meta.incomplete && !u->tree_incomplete &&
                        u->tree_index_missing && u->tree_count == 1 && !u->tree_truncated &&
                        u->level == 1)
                        u->dbg_workspace_checks |= AFE_USAGE_CHECK_FIRST_RUN_EMPTY;
                    if (a->dialogs.usage && !afe_usage_enabled(a) && !u->view_meta.present &&
                        u->dbg_start_disabled == 0)
                        u->dbg_workspace_checks |= AFE_USAGE_CHECK_FIRST_RUN_BUTTON;
                    afe_usage_reanalyze(a);
                    afe_usage_tick(ui, a);
                    u->dbg_manual_cancel =
                        u->job && afe_job_cancelled(u->job) ? 1 : 0;
                    phase = 1;
                }
            } else if (phase == 1) {
                if (!a->usage.job && a->usage.dbg_scans > 0 &&
                    a->usage.view_state == 2 && !a->usage.tree_index_missing &&
                    a->usage.view_meta.present && a->usage.tree_count > 1) {
                    afe_usage *u = &a->usage;
                    if (afe_usage_enabled(a) && u->view_meta.present && !u->view_meta.stale &&
                        !u->view_meta.incomplete && !u->tree_incomplete &&
                        u->tree_count > 1)
                        u->dbg_workspace_checks |= AFE_USAGE_CHECK_FIRST_RUN_START;
                    phase = 2;
                    a->test.dump_after = frame + 2;
                }
            }
        } else if (analyzer) {
            if (ready && phase == 0 && a->usage.dbg_treemap_tiles > 0) {
                afe_usage *u = &a->usage;
                char trash[AFE_PATH_MAX], video[AFE_PATH_MAX], zip[AFE_PATH_MAX];
                char dev[AFE_PATH_MAX], modules[AFE_PATH_MAX];
                snprintf(trash, sizeof trash, "%s/.Trash", paths->in);
                snprintf(video, sizeof video, "%s/video", paths->in);
                snprintf(zip, sizeof zip, "%s/archive/%s", paths->in, zip_name);
                snprintf(dev, sizeof dev, "%s/dev", paths->in);
                snprintf(modules, sizeof modules, "%s/dev/node_modules", paths->in);
                int ntrash = analyzer_node_path(a, trash);
                int nvideo = analyzer_node_path(a, video);
                int nzip = analyzer_node_path(a, zip);
                int ndev = analyzer_node_path(a, dev);

                char level4[AFE_PATH_MAX], level5[AFE_PATH_MAX];
                snprintf(level4, sizeof level4, "%s/level1/level2/level3/level4", paths->in);
                snprintf(level5, sizeof level5, "%s/level1/level2/level3/level4/level5", paths->in);
                int nlevel4 = analyzer_node_path(a, level4);
                int nlevel5 = analyzer_node_path(a, level5);
                if (u->tree_depth == AFE_USAGE_TREE_DEPTH && nlevel4 >= 0 && nlevel5 < 0)
                    u->dbg_workspace_checks |= AFE_USAGE_CHECK_TREE_DEPTH;
                if (u->dbg_treemap_tiles > 0)
                    u->dbg_workspace_checks |= AFE_USAGE_CHECK_TREEMAP;

                int before = u->pick_count;
                int blocked = u->dbg_protected_blocked;
                if (ntrash >= 0) afe_usage_pick_toggle(a, ntrash);
                if (ntrash >= 0 && u->pick_count == before &&
                    u->dbg_protected_blocked == blocked + 1)
                    u->dbg_workspace_checks |= AFE_USAGE_CHECK_PROTECTED;

                bool cats = true;
                static const int filters[] = {
                    AFE_USAGE_CAT_MEDIA, AFE_USAGE_CAT_ARCHIVE,
                    AFE_USAGE_CAT_CACHE, AFE_USAGE_CAT_DOCS,
                    AFE_USAGE_CAT_SYSTEM,
                };
                static const char *const filter_hidden[] = {
                    "readme.md", "readme.md", "readme.md", "movie.mp4", "readme.md",
                };
                for (size_t i = 0; i < sizeof filters / sizeof filters[0]; i++) {
                    afe_usage_set_filter(a, filters[i]);
                    if (!u->tree[0].visible || !analyzer_has_visible_cat(a, filters[i]) ||
                        analyzer_has_visible_name(a, filter_hidden[i]))
                        cats = false;
                }
                if (cats) u->dbg_workspace_checks |= AFE_USAGE_CHECK_CATEGORIES;
                afe_usage_set_filter(a, AFE_USAGE_CAT_ALL);

                snprintf(u->search, sizeof u->search, "readme");
                afe_usage_recompute_filter(a);
                if (u->tree[0].visible && analyzer_has_visible_name(a, "readme.md") &&
                    !analyzer_has_visible_name(a, "movie.mp4"))
                    u->dbg_workspace_checks |= AFE_USAGE_CHECK_SEARCH;
                u->search[0] = 0;
                afe_usage_recompute_filter(a);

                if (nvideo >= 0 && nzip >= 0) {
                    afe_usage_pick_toggle(a, nvideo);
                    afe_usage_pick_toggle(a, nzip);
                }
                if (u->pick_count == 2 && u->pick_bytes > 0 && u->pick_disk > 0)
                    u->dbg_workspace_checks |= AFE_USAGE_CHECK_PICKS;

                phase = 1;
                if (ndev >= 0) {
                    afe_usage_drill_node(a, ndev);
                } else {
                    phase = 2;
                }
            } else if (ready && phase == 1) {
                afe_usage *u = &a->usage;
                char dev[AFE_PATH_MAX], modules[AFE_PATH_MAX];
                snprintf(dev, sizeof dev, "%s/dev", paths->in);
                snprintf(modules, sizeof modules, "%s/dev/node_modules", paths->in);
                int nmodules = analyzer_node_path(a, modules);
                if (!strcmp(u->tree_root, dev) && u->tree_count > 1)
                    u->dbg_workspace_checks |= AFE_USAGE_CHECK_DRILL;
                afe_usage_set_view_mode(a, AFE_USAGE_VIEW_COLUMNS);
                if (nmodules >= 0) {
                    afe_usage_col_choose(a, 0, nmodules);
                    if (u->col_count >= 2 && u->col_stack[1] == nmodules)
                        u->dbg_workspace_checks |= AFE_USAGE_CHECK_COLUMNS;
                }
                phase = 2;
            } else if (ready && phase == 2) {
                afe_usage *u = &a->usage;
                if (!u->trashing) {
                    if (!trash_started) {
                        trash_started = true;
                        afe_usage_trash_picks(a);
                    } else {
                        char video[AFE_PATH_MAX], zip[AFE_PATH_MAX];
                        snprintf(video, sizeof video, "%s/video", paths->in);
                        snprintf(zip, sizeof zip, "%s/archive/%s", paths->in, zip_name);
                        if (u->dbg_trash_ok == 2 && u->dbg_trash_failed == 0 &&
                            u->pick_count == 0 && access(video, F_OK) != 0 &&
                            access(zip, F_OK) != 0)
                            u->dbg_workspace_checks |= AFE_USAGE_CHECK_TRASH;
                        if (u->view_meta.stale && u->view_meta.dirty &&
                            u->recon_stale)
                            u->dbg_workspace_checks |= AFE_USAGE_CHECK_STALE;
                        phase = 3;
                        a->test.dump_after = frame + 2;
                    }
                }
            }
        } else if (volume && ready && phase == 0) {
            afe_usage *u = &a->usage;
            if (!strcmp(u->root, paths->in))
                u->dbg_workspace_checks |= AFE_USAGE_CHECK_VOLUME_ROOT;
            if (u->tree_index_missing && u->tree_count == 1)
                u->dbg_workspace_checks |= AFE_USAGE_CHECK_INDEX_MISSING;
            phase = 1;
            a->test.dump_after = frame + 2;
        }
        if (view_only && !gen_fold && ready && phase == 0 && frame > 20) {
            afe_usage *u = &a->usage;
            char dir_a[AFE_PATH_MAX], dir_b[AFE_PATH_MAX], sub[AFE_PATH_MAX];
            snprintf(dir_a, sizeof dir_a, "%s/dirA", paths->in);
            snprintf(dir_b, sizeof dir_b, "%s/dirB", paths->in);
            snprintf(sub, sizeof sub, "%s/dirA/sub", paths->in);
            int ndir_a = analyzer_node_path(a, dir_a);
            int ndir_b = analyzer_node_path(a, dir_b);
            int nsub = analyzer_node_path(a, sub);
            if (view_recovery) {
                const char *expect = getenv("AFE_USAGE_TEST_EXPECT");
                bool after = expect && !strcmp(expect, "after");
                bool legacy = expect && !strcmp(expect, "legacy");
                bool folded = expect && !strcmp(expect, "folded");
                bool ok = ndir_a >= 0 && ndir_b >= 0 && u->tree[ndir_b].bytes == 10000u && nsub < 0;
                if (after) {
                    ok = ok && u->tree[0].bytes == 50000u && u->tree[0].files == 2 &&
                         u->tree[0].dirs == 2 && u->tree[ndir_a].bytes == 40000u &&
                         u->tree[ndir_a].files == 1 && u->tree[ndir_a].dirs == 0 &&
                         !u->dbg_delta_pending;
                } else if (legacy) {
                    ok = ok && u->tree[0].bytes == 10000u && u->tree[0].files == 1 &&
                         u->tree[0].dirs == 2 && u->tree[ndir_a].bytes == 0 &&
                         u->dbg_delta_pending;
                } else if (folded) {
                    ok = ndir_a >= 0 && ndir_b >= 0 && nsub < 0 &&
                         u->tree[0].bytes == 42222u && u->tree[0].files == 2 &&
                         u->tree[0].dirs == 2 &&
                         u->tree[ndir_a].bytes == 20000u && u->tree[ndir_b].bytes == 22222u &&
                         !u->dbg_delta_pending;
                } else {
                    ok = ok && u->tree[0].bytes == 30000u && u->tree[0].files == 2 &&
                         u->tree[0].dirs == 2 && u->tree[ndir_a].bytes == 20000u &&
                         u->dbg_delta_pending;
                }
                if (ok) u->dbg_workspace_checks |= AFE_USAGE_CHECK_RECOVERY;
            } else if (gen_load) {
                bool ok = ndir_a >= 0 && ndir_b >= 0 && nsub >= 0 &&
                          u->tree[0].bytes == 30005u && u->tree[0].files == 3 &&
                          u->tree[0].dirs == 3 && u->tree[ndir_a].bytes == 20005u &&
                          u->tree[ndir_a].files == 2 && u->tree[ndir_a].dirs == 1 &&
                          u->tree[ndir_b].bytes == 10000u && u->tree[nsub].bytes == 20000u &&
                          !u->dbg_delta_pending;
                if (ok) u->dbg_workspace_checks |= AFE_USAGE_CHECK_RECOVERY;
            } else if (view_check) {
                bool ok = u->tree[0].bytes == 10005u && u->tree[0].files == 2 &&
                          u->tree[0].dirs == 2 && ndir_a >= 0 &&
                          u->tree[ndir_a].bytes == 5u && u->tree[ndir_a].files == 1 &&
                          u->tree[ndir_a].dirs == 0 && ndir_b >= 0 &&
                          u->tree[ndir_b].bytes == 10000u && nsub < 0;
                if (ok) u->dbg_workspace_checks |= AFE_USAGE_CHECK_DELTA;
            } else {
                bool ok = u->tree[0].bytes == 30005u && u->tree[0].files == 3 &&
                          u->tree[0].dirs == 3 && ndir_a >= 0 &&
                          u->tree[ndir_a].bytes == 20005u && u->tree[ndir_a].files == 2 &&
                          u->tree[ndir_a].dirs == 1 && ndir_b >= 0 &&
                          u->tree[ndir_b].bytes == 10000u && nsub >= 0 &&
                          u->tree[nsub].bytes == 20000u;
                if (ok) u->dbg_workspace_checks |= AFE_USAGE_CHECK_CORRUPT;
            }
            phase = 1;
            a->test.dump_after = frame + 2;
        }
        if (gen_fold) {
            afe_usage *u = &a->usage;
            char dir_a[AFE_PATH_MAX], dir_b[AFE_PATH_MAX], sub[AFE_PATH_MAX];
            snprintf(dir_a, sizeof dir_a, "%s/dirA", paths->in);
            snprintf(dir_b, sizeof dir_b, "%s/dirB", paths->in);
            snprintf(sub, sizeof sub, "%s/dirA/sub", paths->in);
            int ndir_a = analyzer_node_path(a, dir_a);
            int ndir_b = analyzer_node_path(a, dir_b);
            int nsub = analyzer_node_path(a, sub);
            if (phase == 0 && ready && frame > 20) {
                /* 先确认兼容代际的增量已经加载进内存，再把磁盘上的 .delta 改成不兼容代际 */
                bool loaded = u->tree[0].bytes == 42222u && ndir_b >= 0 &&
                              u->tree[ndir_b].bytes == 22222u && u->dbg_delta_pending;
                bool poisoned = loaded && poison_delta_generation(paths->in);
                if (poisoned) {
                    __atomic_store_n(&a->usage.last_input_ms, (int64_t)afe_now_ms(),
                                     __ATOMIC_RELAXED);
                    afe_usage_set_window(a, "00:00-00:00");
                    afe_usage_tick(ui, a);
                    phase = 1;
                } else {
                    phase = 2;
                    a->test.dump_after = frame + 2;
                }
            } else if (phase == 1 && !u->job && u->roster_index > 0 && u->view_state == 2) {
                bool ok = u->dbg_scans >= 1 && u->tree[0].bytes == 30005u &&
                          u->tree[0].files == 3 && u->tree[0].dirs == 3 &&
                          ndir_a >= 0 && u->tree[ndir_a].bytes == 20005u &&
                          ndir_b >= 0 && u->tree[ndir_b].bytes == 10000u &&
                          nsub >= 0 && u->tree[nsub].bytes == 20000u &&
                          !u->dbg_delta_pending;
                if (ok) u->dbg_workspace_checks |= AFE_USAGE_CHECK_RECOVERY;
                phase = 2;
                a->test.dump_after = frame + 2;
            }
            if (u->job || phase == 0 || phase == 1) cui_request_wakeup(ui, 0.02f);
        }
        if (refresh && ready && phase == 0 && frame > 40) {
            afe_usage *u = &a->usage;
            char target[AFE_PATH_MAX];
            snprintf(target, sizeof target, "%s%s",
                     paths->in, refresh_file ? "/dirA/a.bin" : "/dirA");
            int node = analyzer_node_path(a, target);
            if (frame > 40 && node < 0) u->dbg_refresh_open_calls = -2;
            if (frame > 40 && node >= 0) u->dbg_refresh_open_calls = 0;
            if (node >= 0) {
                u->sel_node = node;
                if (tree_refresh) {
                    char file[AFE_PATH_MAX], dir[AFE_PATH_MAX];
                    snprintf(file, sizeof file, "%s/dirA/sub/b.bin", paths->in);
                    unlink(file);
                    snprintf(dir, sizeof dir, "%s/dirA/sub", paths->in);
                    (void)rmdir(dir);
                } else if (refresh_file) {
                    char file[AFE_PATH_MAX];
                    snprintf(file, sizeof file, "%s/dirA/a.bin", paths->in);
                    FILE *fp = fopen(file, "wb");
                    if (fp) {
                        fputs("12345", fp);
                        fclose(fp);
                    }
                } else {
                    char file[AFE_PATH_MAX], dir[AFE_PATH_MAX];
                    snprintf(file, sizeof file, "%s/dirA/a.bin", paths->in);
                    unlink(file);
                    snprintf(dir, sizeof dir, "%s/dirA", paths->in);
                    (void)rmdir(dir);
                }
                afe_usage_refresh_node(a, node);
                phase = 1;
            } else {
                phase = 2;
            }
        } else if (refresh && phase == 1 && !a->usage.job && !a->usage.refreshing) {
            afe_usage *u = &a->usage;
            int node = analyzer_node_path(a, paths->in);
            if (node == 0) {
                bool totals = false;
                if (refresh_tree) {
                    char dir_a[AFE_PATH_MAX], dir_b[AFE_PATH_MAX], child[AFE_PATH_MAX];
                    snprintf(dir_a, sizeof dir_a, "%s/dirA", paths->in);
                    snprintf(dir_b, sizeof dir_b, "%s/dirB", paths->in);
                    snprintf(child, sizeof child, "%s/dirA/sub", paths->in);
                    int sub = analyzer_node_path(a, dir_a);
                    int other = analyzer_node_path(a, dir_b);
                    totals = u->tree[0].bytes == 30000u && u->tree[0].files == 2 &&
                             u->tree[0].dirs == 2 && sub >= 0 && !u->tree[sub].removed &&
                             u->tree[sub].bytes == 20000u && u->tree[sub].files == 1 &&
                             u->tree[sub].dirs == 0 && other >= 0 &&
                             u->tree[other].bytes == 10000u &&
                             analyzer_node_path(a, child) < 0 &&
                             u->dbg_refresh_open_calls == 1 && u->sel_node == sub;
                } else if (refresh_file) {
                    char file[AFE_PATH_MAX];
                    snprintf(file, sizeof file, "%s/dirA/a.bin", paths->in);
                    int sub = analyzer_node_path(a, file);
                    totals = u->tree[0].bytes == 5u && u->tree[0].files == 1 &&
                             u->tree[0].dirs == 1 && sub >= 0 && !u->tree[sub].removed &&
                             u->tree[sub].bytes == 5u && u->tree[sub].files == 1 &&
                             u->dbg_refresh_open_calls == 0 && u->sel_node == sub;
                } else {
                    char dir_a[AFE_PATH_MAX];
                    snprintf(dir_a, sizeof dir_a, "%s/dirA", paths->in);
                    int sub = analyzer_node_path(a, dir_a);
                    totals = u->tree[0].bytes == 0u && u->tree[0].files == 0 &&
                             u->tree[0].dirs == 0 && (sub < 0 || u->tree[sub].removed) &&
                             u->view_meta.dirty && u->view_meta.stale &&
                             u->dbg_refresh_open_calls == 0;
                }
                if (totals) {
                    if (refresh_tree) u->dbg_workspace_checks |= AFE_USAGE_CHECK_REFRESH_TREE;
                    else if (refresh_file) u->dbg_workspace_checks |= AFE_USAGE_CHECK_REFRESH_FILE;
                    else u->dbg_workspace_checks |= AFE_USAGE_CHECK_REFRESH_REMOVED;
                }
                if (refresh_many) {
                    bool many_ok = u->tree[0].bytes == 30000u && u->tree[0].files == 2 &&
                                   u->tree[0].dirs == 202 && u->dbg_refresh_open_calls == 201 &&
                                   u->dbg_partial_scanned == 201;
                    if (many_ok) u->dbg_workspace_checks |= AFE_USAGE_CHECK_INCREMENTAL;
                }
                if (refresh_compact) {
                    bool compact_ok = u->tree[0].bytes == 30000u && u->tree[0].files == 2 &&
                                      u->tree[0].dirs == 2 && u->dbg_refresh_open_calls == 1;
                    if (compact_ok) u->dbg_workspace_checks |= AFE_USAGE_CHECK_REFRESH_TREE;
                }
            }
            phase = 2;
            a->test.dump_after = refresh_compact ? 1000000 : frame + 2;
        } else if (refresh_compact && phase == 2) {
            afe_usage *u = &a->usage;
            a->test.dump_after = 1000000;
            if (u->dbg_compacts == 0 && u->dbg_delta_pending) {
                int64_t old = (int64_t)(afe_now_ms() - 1000000.0);
                __atomic_store_n(&u->last_input_ms, old, __ATOMIC_RELAXED);
                afe_usage_tick(ui, a);
            } else if (u->dbg_compacts >= 1 && u->dbg_delta_pending == 0) {
                u->dbg_workspace_checks |= AFE_USAGE_CHECK_IDLE_COMPACT;
                phase = 3;
                a->test.dump_after = frame + 2;
            } else if (u->dbg_compacts == 0 && !u->dbg_delta_pending) {
                phase = 3;
                a->test.dump_after = frame + 2;
            }
        }
        if (ui_test && !a->test.dumped) {
            char target[AFE_PATH_MAX];
            snprintf(target, sizeof target, "%s/level1", paths->in);
            if (ui_phase == 0 && !a->usage.job && a->dialogs.usage &&
                a->usage.view_state == 2 && a->usage.tree_count > 1) {
                int node = analyzer_node_path(a, target);
                if (node >= 0) afe_usage_drill_node(a, node);
                ui_phase = 1;
            } else if (ui_phase == 1 && !a->usage.job && a->dialogs.usage &&
                       a->usage.view_state == 2 && a->usage.tree_count > 0 &&
                       !strcmp(a->usage.path, target)) {
                ui_phase = 2;
                ui_search_stage = ui_cat_stage = 0;
                ui_cat_input_at = 0;
                ui_input_at = 0;
            } else if (ui_phase == 2) {
                cui_vec2 vp = cui_viewport_size(ui);
                if (vp.x <= 720.0f) {
                    if (ui_search_stage == 0) {
                        a->usage.search_open = false;
                        a->usage.search[0] = 0;
                        cui_focus_id(ui, 0);
                        ui_search_stage = 1;
                    } else if (ui_search_stage == 1) {
                        if (ui_input_at == 0 && !a->usage.search_open &&
                            !a->test.usage_search_focus && a->test.usage_search_icon.w > 0) {
                            ui_input_at = frame + 3;
                        }
                        if (ui_input_at > 0) {
                            selftest_click_rect(ui, a->test.usage_search_icon, frame, ui_input_at);
                            if (frame > ui_input_at + 2) {
                                ui_input_at = 0;
                                ui_search_stage = 2;
                            }
                        }
                    } else if (ui_search_stage == 2) {
                        if (frame >= ui_input_at + 5 && a->test.usage_search_focus) {
                            a->test.usage_search_click = 1;
                            a->usage.search_open = false;
                            a->usage.search[0] = 0;
                            cui_focus_id(ui, 0);
                            a->test.usage_search_focus = 0;
                            ui_search_stage = 3;
                        }
                    } else if (ui_search_stage == 3) {
                        if (!a->usage.search_open && !a->test.usage_search_focus &&
                            a->test.usage_search_icon.w > 0) {
                            cui_input_key(ui, CUI_KEY_K, true, CUI_MOD_PRIMARY);
                            ui_input_at = frame;
                            ui_search_stage = 4;
                        }
                    } else if (ui_search_stage == 4) {
                        if (frame > ui_input_at) {
                            cui_input_key(ui, CUI_KEY_K, false, 0);
                            ui_input_at = 0;
                            ui_search_stage = 5;
                        }
                    } else if (ui_search_stage == 5) {
                        if (frame > ui_input_at + 2 && a->test.usage_search_focus) {
                            a->test.usage_search_k = 1;
                            a->usage.search_open = false;
                            a->usage.search[0] = 0;
                            cui_focus_id(ui, 0);
                            a->test.usage_search_focus = 0;
                            ui_search_stage = 6;
                        }
                    } else if (ui_search_stage == 6) {
                        if (!a->usage.search_open && !a->test.usage_search_focus &&
                            a->test.usage_search_icon.w > 0) {
                            cui_input_key(ui, CUI_KEY_F, true, CUI_MOD_PRIMARY);
                            ui_input_at = frame;
                            ui_search_stage = 7;
                        }
                    } else if (ui_search_stage == 7) {
                        if (frame > ui_input_at) {
                            cui_input_key(ui, CUI_KEY_F, false, 0);
                            ui_input_at = 0;
                            ui_search_stage = 8;
                        }
                    } else if (ui_search_stage == 8) {
                        if (frame > ui_input_at + 2 && a->test.usage_search_focus) {
                            a->test.usage_search_f = 1;
                            a->usage.search_open = false;
                            a->usage.search[0] = 0;
                            cui_focus_id(ui, 0);
                            a->test.usage_search_focus = 0;
                            ui_search_stage = 9;
                        }
                    } else if (ui_search_stage == 9) {
                        /* 等搜索图标重新渲染出来再转储 */
                        if (!a->usage.search_open && !a->test.usage_search_focus &&
                            a->test.usage_search_icon.w > 0) {
                            ui_phase = 3;
                        }
                    }
                } else if (vp.x <= 900.0f) {
                    static const int cats[] = {
                        AFE_USAGE_CAT_ALL, AFE_USAGE_CAT_MEDIA, AFE_USAGE_CAT_ARCHIVE,
                        AFE_USAGE_CAT_CACHE, AFE_USAGE_CAT_SYSTEM, AFE_USAGE_CAT_DOCS,
                        AFE_USAGE_CAT_OTHER,
                    };
                    if (ui_cat_stage == 0) {
                        afe_usage_set_filter(a, cats[0]);
                        if (a->test.usage_category_trigger_id)
                            cui_focus_id(ui, a->test.usage_category_trigger_id);
                        ui_cat_stage = 1;
                    } else if (ui_cat_stage == 1) {
                        if (cui_focused_id(ui) == a->test.usage_category_trigger_id) {
                            cui_input_key(ui, CUI_KEY_DOWN, true, 0);
                            ui_cat_stage = 2;
                        }
                    } else if (ui_cat_stage == 2) {
                        cui_input_key(ui, CUI_KEY_DOWN, false, 0);
                        ui_cat_stage = 3;
                    } else if (ui_cat_stage == 3) {
                        if (a->test.usage_cat_popover &&
                            a->test.usage_menu_focus == 0) {
                            cui_input_key(ui, CUI_KEY_DOWN, true, 0);
                            ui_cat_stage = 4;
                        }
                    } else if (ui_cat_stage == 4) {
                        cui_input_key(ui, CUI_KEY_DOWN, false, 0);
                        ui_cat_stage = 5;
                    } else if (ui_cat_stage == 5) {
                        if (a->test.usage_cat_popover &&
                            a->test.usage_menu_focus == 1) {
                            cui_input_key(ui, CUI_KEY_ENTER, true, 0);
                            ui_cat_stage = 6;
                        }
                    } else if (ui_cat_stage == 6) {
                        cui_input_key(ui, CUI_KEY_ENTER, false, 0);
                        ui_cat_stage = 7;
                    } else if (ui_cat_stage == 7) {
                        if (a->usage.filter == cats[1]) {
                            a->test.usage_cat_keyboard = 1;
                            ui_cat_stage = 8;
                        }
                    } else if (ui_cat_stage == 8) {
                        /* 回车选中后：弹层关了、焦点回到触发按钮 */
                        if (!a->test.usage_cat_popover && a->test.usage_cat_selected &&
                            a->test.usage_category_trigger_id &&
                            cui_focused_id(ui) == a->test.usage_category_trigger_id) {
                            a->test.usage_cat_selected = 0;
                            ui_cat_input_at = frame + 3;
                            ui_cat_stage = 9;
                        }
                    } else if (ui_cat_stage == 9) {
                        if (ui_cat_input_at > 0) {
                            selftest_click_rect(ui, a->test.usage_category_button,
                                                frame, ui_cat_input_at);
                            if (frame > ui_cat_input_at + 2) {
                                ui_cat_input_at = 0;
                                ui_cat_stage = 10;
                            }
                        } else if (a->test.usage_cat_popover && a->test.usage_menu_item_rect.w > 0) {
                            ui_cat_stage = 10;
                        }
                    } else if (ui_cat_stage == 10) {
                        if (a->test.usage_cat_popover && a->test.usage_menu_item_rect.w > 0) {
                            a->test.usage_cat_selected = 0;
                            ui_cat_input_at = frame + 3;
                            ui_cat_stage = 11;
                        }
                    } else if (ui_cat_stage == 11) {
                        if (ui_cat_input_at > 0) {
                            selftest_click_rect(ui, a->test.usage_menu_item_rect,
                                                frame, ui_cat_input_at);
                            if (frame > ui_cat_input_at + 2) {
                                ui_cat_input_at = 0;
                                ui_cat_stage = 12;
                            }
                        } else if (!a->test.usage_cat_popover && a->test.usage_cat_selected) {
                            ui_cat_input_at = frame + 3;
                            ui_cat_stage = 12;
                        }
                    } else if (ui_cat_stage == 12) {
                        if (ui_cat_input_at > 0) {
                            selftest_click_rect(ui, a->test.usage_category_button,
                                                frame, ui_cat_input_at);
                            if (frame > ui_cat_input_at + 2) {
                                ui_cat_input_at = 0;
                                ui_cat_stage = 13;
                            }
                        } else {
                            ui_cat_input_at = frame + 3;
                        }
                    } else if (ui_cat_stage == 13) {
                        if (a->test.usage_cat_popover) {
                            cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);
                            ui_cat_stage = 14;
                        }
                    } else if (ui_cat_stage == 14) {
                        cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
                        ui_cat_stage = 15;
                    } else if (ui_cat_stage == 15) {
                        /* Escape 关弹层后焦点交回触发按钮 */
                        if (!a->test.usage_cat_popover &&
                            a->test.usage_category_trigger_id &&
                            cui_focused_id(ui) == a->test.usage_category_trigger_id) {
                            a->test.usage_cat_full = 1;
                            ui_phase = 3;
                        }
                    }
                } else {
                    /* 1280px：卷菜单选中后关闭，焦点回触发按钮 */
                    static int vol_stage;
                    if (vol_stage == 0) {
                        if (a->test.usage_volume_trigger_id &&
                            a->test.usage_volume_trigger_id) {
                            cui_focus_id(ui, a->test.usage_volume_trigger_id);
                            vol_stage = 1;
                        }
                    } else if (vol_stage == 1) {
                        if (cui_focused_id(ui) == a->test.usage_volume_trigger_id) {
                            cui_input_key(ui, CUI_KEY_DOWN, true, 0);
                            vol_stage = 2;
                        }
                    } else if (vol_stage == 2) {
                        cui_input_key(ui, CUI_KEY_DOWN, false, 0);
                        vol_stage = 3;
                    } else if (vol_stage == 3) {
                        if (a->test.usage_vol_popover && a->test.usage_menu_focus >= 0) {
                            /* 弹层开着时路径不能被无条件重置回默认根（回归守卫） */
                            if (a->test.usage_crumbs < 2) {
                                a->test.usage_vol_selected = -1;
                                ui_phase = 3;
                                vol_stage = 99;
                            }
                            a->test.usage_vol_selected = 0;
                            cui_input_key(ui, CUI_KEY_ENTER, true, 0);
                            vol_stage = 4;
                        }
                    } else if (vol_stage == 4) {
                        cui_input_key(ui, CUI_KEY_ENTER, false, 0);
                        vol_stage = 5;
                    } else if (vol_stage == 5) {
                        if (!a->test.usage_vol_popover && a->test.usage_vol_selected &&
                            a->test.usage_volume_trigger_id &&
                            cui_focused_id(ui) == a->test.usage_volume_trigger_id) {
                            a->test.usage_vol_selected = 0;
                            /* 卷根选择会重置视图，重新下钻让面包屑断言继续成立 */
                            char target[AFE_PATH_MAX];
                            snprintf(target, sizeof target, "%s/level1", paths->in);
                            int node = analyzer_node_path(a, target);
                            if (node >= 0) afe_usage_drill_node(a, node);
                            vol_stage = 6;
                        }
                    } else if (vol_stage == 6) {
                        if (!a->usage.job && a->usage.view_state == 2 &&
                            a->usage.tree_count > 0 && a->usage.path[0] &&
                            strcmp(a->usage.path, paths->in)) {
                            ui_phase = 3;
                        }
                    }
                }
            } else if (ui_phase == 3) {
                a->test.dump_after = frame + 2;
                ui_phase = 4;
            }
        }
    }
    return true;
}
