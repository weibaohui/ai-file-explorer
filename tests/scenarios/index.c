#include "internal.h"
#include <sys/stat.h>

static bool same_dir(const char *a, const char *b) {
    if (!a || !b) return false;
    char ra[AFE_PATH_MAX], rb[AFE_PATH_MAX];
    const char *pa = realpath(a, ra) ? ra : a;
    const char *pb = realpath(b, rb) ? rb : b;
    return !strcmp(pa, pb);
}

static bool touch_file(const char *path) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    return fclose(fp) == 0;
}

static bool seed_index_artifacts(const char *file) {
    char path[AFE_PATH_MAX + 32];
    if ((size_t)snprintf(path, sizeof path, "%s.corrupt", file) >= sizeof path) return false;
    if (!touch_file(path)) return false;
    if ((size_t)snprintf(path, sizeof path, "%s.tmp.LEAK", file) >= sizeof path) return false;
    return touch_file(path);
}

bool selftest_index(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    bool on = !strcmp(what, "globalsearch");
    bool off = !strcmp(what, "globalsearchoff");
    bool cancel = !strcmp(what, "globalsearchcancel");
    bool lost = !strcmp(what, "globalsearchlost");
    bool corrupt = !strcmp(what, "globalsearchcorrupt");
    bool wake = !strcmp(what, "indexwake");
    bool power = !strcmp(what, "indexpower");
    bool root = !strcmp(what, "indexroot");
    bool perm = !strcmp(what, "indexperm");
    bool events = !strcmp(what, "indexevents");
    bool lostjob = !strcmp(what, "indexlostjob");
    bool clearjob = !strcmp(what, "indexclear");
    bool removejob = !strcmp(what, "indexremove");
    bool canceljob = !strcmp(what, "indexcanceljob");
    bool exclude = !strcmp(what, "indexexclude");
    bool uiquit = !strcmp(what, "indexuiquit");
    bool truncate_prep = !strcmp(what, "indextruncate");
    bool truncate_check = !strcmp(what, "indextruncatecheck");
    bool disabled_prep = !strcmp(what, "indexdisabledprep");
    bool disabled_clear = !strcmp(what, "indexdisabledclear");
    bool disabled_remove = !strcmp(what, "indexdisabledremove");
    bool disabled_same = !strcmp(what, "indexdisabledsame");
    bool exclude_reenable = !strcmp(what, "indexexcludereenable");
    bool exclude_keep = !strcmp(what, "indexexcludekeep");
    bool settings_fail = !strcmp(what, "indexsettingsfail");
    bool watch_retry = !strcmp(what, "indexwatchretry");
    bool query_power = !strcmp(what, "indexquerypower");
    bool identity = !strcmp(what, "indexidentity");
    bool lost_cancel = !strcmp(what, "indexlostcancel");
    bool load_io = !strcmp(what, "indexloadio");
    bool restore_failure = load_io || !strcmp(what, "indexpermnomem");
    bool release_prep = !strcmp(what, "indexreleaseprep");
    bool release_check = !strcmp(what, "indexreleasecheck");
    bool watchsave_prep = !strcmp(what, "indexwatchsaveprep");
    bool watchsave_check = !strcmp(what, "indexwatchsavecheck");
    if (!on && !off && !cancel && !lost && !corrupt && !wake && !power && !root &&
        !perm && !events && !lostjob && !clearjob && !removejob && !canceljob && !exclude &&
        !uiquit && !truncate_prep && !truncate_check && !disabled_prep && !disabled_clear &&
        !disabled_remove && !disabled_same && !exclude_reenable && !exclude_keep &&
        !settings_fail &&
        !watch_retry && !query_power && !identity && !lost_cancel && !restore_failure &&
        !release_prep && !release_check && !watchsave_prep && !watchsave_check)
        return false;
    static int phase, f0;
    static bool acted;
    static uint64_t rebuilds_before;
    static int done_before;
    static double t0;
    static bool watch_seen, lost_sent, lost_canceled;
    static double watch_t0;
    static uint64_t restore_entries_before;
    static int queries_before;
    if (!paths->in_src && !same_dir(paths->in, afe_active(a)->dir.path)) {
        /* 这些场景会授权、改权限或写文件：只允许在调用方指定的沙盒里跑。 */
        a->test.dump_after = (int)frame + 2;
        cui_app_quit(NULL);
        return true;
    }
    if (wake) {
        if (frame == 2) { t0 = afe_now_ms(); phase = 1; }
        else if (phase == 1 && afe_now_ms() - t0 >= 1000.0) {
            f0 = (int)frame;
            t0 = afe_now_ms();
            phase = 2;
        } else if (phase == 2 && afe_now_ms() - t0 >= 900.0) {
            printf("INDEX_WAKE %d %d %d\n", (int)frame - f0,
                   afe_global_search_enabled(a) ? 1 : 0, a->globalsearch.root_count);
            fflush(stdout);
            phase = 3;
            cui_app_quit(NULL);
        }
        if (phase <= 2) cui_request_wakeup(ui, phase == 1 ? 1.0f : 0.9f);
        return true;
    }
    if (frame == 5) {
        a->test.dump_after = 1 << 30;
        if (truncate_prep || truncate_check || disabled_prep ||
            disabled_clear || disabled_remove || disabled_same ||
            exclude_reenable || exclude_keep || settings_fail || lostjob || watch_retry || query_power ||
            identity || lost_cancel || restore_failure || release_prep || release_check ||
            watchsave_prep || watchsave_check) {
            setenv("AFE_INDEX_IDLE_SEC", "3600", 1);
        }
        if (off) {
            afe_global_search_open(a);
            phase = 6;
        } else if (root) {
            afe_global_search_add_root(a, "/");
            a->globalsearch.dbg_root_slash =
                afe_global_search_root_indexed(a, "/Users/afe-probe");
            afe_global_search_remove_root(a, 0);
            afe_global_search_add_root(a, "/Users");
            a->globalsearch.dbg_root_users =
                afe_global_search_root_indexed(a, "/Users/afe-probe");
            a->globalsearch.dbg_root_usersafe =
                afe_global_search_root_indexed(a, "/Usersafe");
            phase = 10;
        } else if (uiquit) {
            afe_global_search_add_root(a, paths->in);
            afe_global_search_add_root(a, "/tmp");
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            afe_global_search_add_exclude(a, sub);
            afe_global_search_open(a);
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            phase = 20;
        } else if (truncate_prep || disabled_prep) {
            afe_global_search_add_root(a, paths->in);
            afe_global_search_set_enabled(a, true);
            phase = truncate_prep ? 30 : 31;
        } else if (truncate_check) {
            afe_global_search_open(a);
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            phase = 32;
        } else if (disabled_clear) {
            a->globalsearch.dbg_file_set =
                a->globalsearch.root_count > 0 && a->globalsearch.roots[0].file[0] ? 1 : 0;
            if (!afe_global_search_clear(a)) a->globalsearch.dbg_file_set = -1;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        } else if (disabled_remove) {
            a->globalsearch.dbg_file_set =
                a->globalsearch.root_count > 0 && a->globalsearch.roots[0].file[0] ? 1 : 0;
            if (!afe_global_search_remove_root(a, 0)) a->globalsearch.dbg_file_set = -1;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        } else if (disabled_same) {
            afe_global_search *s = &a->globalsearch;
            bool on_ok = afe_global_search_set_enabled(a, true);
            bool off_ok = afe_global_search_set_enabled(a, false);
            bool have = s->root_count > 0 && s->roots[0].file[0];
            bool seeded = have && seed_index_artifacts(s->roots[0].file);
            bool cleared = afe_global_search_clear(a);
            bool recreated = have && touch_file(s->roots[0].file) &&
                             seed_index_artifacts(s->roots[0].file);
            bool removed = afe_global_search_remove_root(a, 0);
            s->dbg_file_set = on_ok && off_ok && have && seeded && cleared && recreated &&
                              removed && s->root_count == 0 ? 1 : -1;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        } else if (settings_fail) {
            afe_global_search *s = &a->globalsearch;
            (void)afe_global_search_set_auto(a, false);
            (void)afe_global_search_set_idle_sec(a, 60);
            (void)afe_global_search_set_stale_days(a, 7);
            (void)afe_global_search_set_enabled(a, false);
            char blocker[AFE_PATH_MAX], file[AFE_PATH_MAX];
            snprintf(blocker, sizeof blocker, "%s/settings-blocker", paths->in);
            (void)touch_file(blocker);
            snprintf(file, sizeof file, "%s/settings.conf", blocker);
            setenv("AFE_SETTINGS_FILE", file, 1);
            bool auto_ok = afe_global_search_set_auto(a, true);
            bool idle_ok = afe_global_search_set_idle_sec(a, 17);
            bool stale_ok = afe_global_search_set_stale_days(a, 30);
            bool enabled_ok = afe_global_search_set_enabled(a, true);
            int mask = 0;
            if (!auto_ok && !afe_global_search_auto(a) &&
                !strcmp(afe_settings_get(a, "index.auto"), "0")) mask |= 1;
            if (!idle_ok && afe_global_search_idle_sec(a) == 60 &&
                !strcmp(afe_settings_get(a, "index.idle_sec"), "60")) mask |= 2;
            if (!stale_ok && afe_global_search_stale_days(a) == 7 &&
                !strcmp(afe_settings_get(a, "index.stale_days"), "7")) mask |= 4;
            if (!enabled_ok && !afe_global_search_enabled(a) &&
                !afe_settings_get(a, "index.enabled")[0]) mask |= 8;
            s->dbg_settings_fail = mask;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        } else if (exclude_reenable) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            afe_global_search_add_root(a, paths->in);
            (void)afe_global_search_add_exclude(a, sub);
            afe_global_search_set_enabled(a, true);
            phase = 34;
        } else if (exclude_keep) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            afe_global_search_add_root(a, paths->in);
            (void)afe_global_search_add_exclude(a, sub);
            afe_global_search_set_enabled(a, true);
            phase = 35;
        } else if (watch_retry) {
            setenv("AFE_INDEX_TEST_WATCH_FAIL", "1", 1);
            afe_global_search_add_root(a, paths->in);
            afe_global_search_set_enabled(a, true);
            (void)afe_global_search_set_auto(a, false);
            phase = 40;
        } else if (query_power) {
            setenv("AFE_INDEX_TEST_HOLD_MS", "800", 1);
            afe_global_search_add_root(a, paths->in);
            afe_global_search_set_enabled(a, true);
            phase = 50;
        } else if (identity) {
            char healthy[AFE_PATH_MAX];
            snprintf(healthy, sizeof healthy, "%s/sub", paths->in);
            afe_global_search_add_root(a, paths->in);
            afe_global_search_add_root(a, healthy);
            afe_global_search_set_enabled(a, true);
            afe_global_search *s = &a->globalsearch;
            s->roots[0].identity_changed = true;
            s->roots[0].available = false;
            s->roots[0].loaded = false;
            s->roots[0].incomplete = true;
            s->roots[0].meta.incomplete = true;
            s->need_rebuild = true;
            phase = 60;
        } else if (lost_cancel) {
            setenv("AFE_INDEX_TEST_HOLD_MS", "800", 1);
            setenv("AFE_INDEX_TEST_POSTSAVE_HOLD_MS", "800", 1);
            afe_global_search_add_root(a, paths->in);
            afe_global_search_set_enabled(a, true);
            phase = 70;
        } else if (restore_failure) {
            afe_global_search_add_root(a, paths->in);
            if (load_io) {
                char healthy[AFE_PATH_MAX];
                snprintf(healthy, sizeof healthy, "%s/healthy", paths->in);
                mkdir(healthy, 0755);
                afe_global_search_add_root(a, healthy);
            }
            afe_global_search_set_enabled(a, true);
            phase = 80;
        } else if (release_prep) {
            char dir[AFE_PATH_MAX], file[AFE_PATH_MAX];
            snprintf(dir, sizeof dir, "%s/release-a", paths->in);
            mkdir(dir, 0755);
            snprintf(file, sizeof file, "%s/alpha.txt", dir);
            (void)touch_file(file);
            snprintf(dir, sizeof dir, "%s/release-b", paths->in);
            mkdir(dir, 0755);
            snprintf(file, sizeof file, "%s/beta.txt", dir);
            (void)touch_file(file);
            snprintf(dir, sizeof dir, "%s/release-a", paths->in);
            afe_global_search_add_root(a, dir);
            snprintf(dir, sizeof dir, "%s/release-b", paths->in);
            afe_global_search_add_root(a, dir);
            afe_global_search_set_enabled(a, true);
            phase = 90;
        } else if (release_check) {
            afe_global_search *s = &a->globalsearch;
            s->dbg_release_start = s->root_count == 2 && s->dbg_init_incomplete == 2;
            phase = 100;
        } else if (watchsave_prep) {
            char dir[AFE_PATH_MAX], file[AFE_PATH_MAX];
            snprintf(dir, sizeof dir, "%s/watchsave", paths->in);
            mkdir(dir, 0755);
            snprintf(file, sizeof file, "%s/alpha.txt", dir);
            (void)touch_file(file);
            setenv("AFE_INDEX_TEST_WATCH_FAIL", "1", 1);
            setenv("AFE_INDEX_TEST_SAVE_HOLD_MS", "2500", 1);
            setenv("AFE_INDEX_TEST_POSTSAVE_HOLD_MS", "2500", 1);
            afe_global_search_add_root(a, dir);
            afe_global_search_set_enabled(a, true);
            phase = 110;
        } else if (watchsave_check) {
            afe_global_search *s = &a->globalsearch;
            (void)unsetenv("AFE_INDEX_TEST_WATCH_FAIL");
            s->dbg_watchsave_restart = s->dbg_init_incomplete == 1 ? 1 : 0;
            phase = 111;
        } else if (on || lost || corrupt || power || perm || events || lostjob || clearjob ||
                   removejob || canceljob || exclude) {
            afe_global_search_add_root(a, paths->in);
            afe_global_search_set_enabled(a, true);
            phase = 1;
        } else if (cancel) {
            afe_global_search_add_root(a, paths->in);
            afe_global_search_set_enabled(a, true);
            phase = 4;
        }
        t0 = afe_now_ms();
    }
    if (phase == 1) {
        if ((events || lostjob) && a->globalsearch.job && !acted) {
            acted = true;
            if (events) {
                char file[AFE_PATH_MAX];
                snprintf(file, sizeof file, "%s/during.txt", paths->in);
                FILE *fp = fopen(file, "w");
                if (fp) fclose(fp);
                afe_global_search_note_event(a, file, false);
            } else {
                /* 保留当前任务所需的电源/空闲条件，只关掉之后的自动重建，
                 * 这样验证的是成功保存路径，而不是取消路径。 */
                (void)afe_global_search_set_auto(a, false);
                done_before = a->globalsearch.dbg_done;
                rebuilds_before = a->globalsearch.stat_rebuilds;
                afe_global_search_mark_lost(a);
            }
        }
        if ((clearjob || removejob || canceljob) && a->globalsearch.test_save_ready && !acted) {
            acted = true;
            done_before = a->globalsearch.dbg_done;
            bool ok = true;
            if (clearjob) ok = afe_global_search_clear(a);
            else if (removejob) ok = afe_global_search_remove_root(a, 0);
            else afe_global_search_cancel(a);
            a->globalsearch.dbg_save_acted = ok ? 1 : -1;
            t0 = afe_now_ms();
            phase = 14;
        }
        if (!a->globalsearch.job && a->globalsearch.db[0]) {
            if (lost) {
                setenv("AFE_INDEX_IDLE_SEC", "0", 1);
                afe_global_search_mark_lost(a);
                t0 = afe_now_ms();
                phase = 2;
            } else if (perm) {
                char sub[AFE_PATH_MAX];
                snprintf(sub, sizeof sub, "%s/sub", paths->in);
                (void)chmod(sub, 0000);
                rebuilds_before = a->globalsearch.stat_rebuilds;
                afe_global_search_rebuild(a);
                t0 = afe_now_ms();
                phase = 11;
            } else if (events) {
                setenv("AFE_INDEX_IDLE_SEC", "3600", 1);
                t0 = afe_now_ms();
                phase = 12;
            } else if (lostjob) {
                t0 = afe_now_ms();
                phase = 13;
            } else if (power) {
                char file[AFE_PATH_MAX];
                snprintf(file, sizeof file, "%s/power-new.txt", paths->in);
                FILE *fp = fopen(file, "w");
                if (fp) fclose(fp);
                setenv("AFE_INDEX_POWER", "0", 1);
                afe_global_search_note_event(a, file, false);
                t0 = afe_now_ms();
                phase = 7;
            } else if (corrupt) {
                char junk[64];
                memset(junk, 0x5a, sizeof junk);
                FILE *fp = fopen(a->globalsearch.roots[0].file, "wb");
                if (fp) { fwrite(junk, 1, sizeof junk, fp); fclose(fp); }
                afe_index_free(a->globalsearch.db[0]);
                a->globalsearch.db[0] = NULL;
                a->globalsearch.roots[0].loaded = false;
                afe_global_search_set_enabled(a, false);
                afe_global_search_set_enabled(a, true);
                rebuilds_before = a->globalsearch.stat_rebuilds;
                afe_global_search_open(a);
                phase = 3;
            } else if (exclude) {
                char sub[AFE_PATH_MAX];
                snprintf(sub, sizeof sub, "%s/sub", paths->in);
                setenv("AFE_INDEX_IDLE_SEC", "0", 1);
                (void)afe_global_search_add_exclude(a, sub);
                afe_global_search_open(a);
                afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
                afe_global_search_set_query(a, "inner");
                afe_global_search_run(a);
                t0 = afe_now_ms();
                phase = 15;
            } else {
                afe_global_search_open(a);
                afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
                afe_global_search_set_query(a, "inner");
                phase = 2;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 2) {
        if (on) {
            if (a->globalsearch.result_count > 0) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        } else if (lost) {
            if (a->globalsearch.incomplete_pending == false &&
                a->globalsearch.roots[0].meta.incomplete) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 3) {
        if (!a->globalsearch.job && a->globalsearch.dbg_corrupt > 0 &&
            a->globalsearch.stat_rebuilds > rebuilds_before && a->globalsearch.db[0]) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            if (a->globalsearch.result_count > 0) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 4) {
        if (a->globalsearch.job) {
            afe_global_search_cancel(a);
            phase = 5;
        }
    } else if (phase == 5) {
        if (!a->globalsearch.job) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 6) {
        if (a->globalsearch.open && !a->globalsearch.job) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
    } else if (phase == 7) {
        if (a->globalsearch.job || afe_now_ms() - t0 > 1200.0) {
            if (a->globalsearch.job) a->globalsearch.dbg_power_blocked = -1;
            setenv("AFE_INDEX_POWER", "1", 1);
            setenv("AFE_INDEX_IDLE_SEC", "3600", 1);
            t0 = afe_now_ms();
            phase = 8;
        }
    } else if (phase == 8) {
        if (!a->globalsearch.job && a->globalsearch.stat_updates > 0 &&
            a->globalsearch.dirty_count == 0) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 9) {
        if (perm) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            (void)chmod(sub, 0755);
        }
        if (restore_failure) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            (void)chmod(sub, 0755);
            if (load_io) (void)chmod(a->globalsearch.roots[0].file, 0600);
            (void)unsetenv("AFE_INDEX_TEST_FAIL_RESTORE_REL");
        }
        cui_app_quit(NULL);
    } else if (phase == 10) {
        a->test.dump_after = (int)frame + 2;
        phase = 9;
    } else if (phase == 11) {
        if (!a->globalsearch.job && a->globalsearch.stat_rebuilds > rebuilds_before) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            (void)chmod(sub, 0755);
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            if (a->globalsearch.result_count > 0) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 12) {
        if (!a->globalsearch.job && a->globalsearch.stat_updates > 0 &&
            a->globalsearch.dirty_count == 0) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "during");
            afe_global_search_run(a);
            if (a->globalsearch.result_count > 0) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 13) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->dbg_done > done_before && s->stat_rebuilds > rebuilds_before &&
            s->db[0] && s->roots[0].loaded && s->dbg_cancelled == 0 &&
            s->need_rebuild && s->roots[0].incomplete &&
            s->roots[0].meta.incomplete) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 14) {
        if (!a->globalsearch.job && a->globalsearch.dbg_done > done_before) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 15) {
        if (!a->globalsearch.job && a->globalsearch.exclude_count == 1 &&
            a->globalsearch.result_count == 0) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 40) {
        afe_global_search *s = &a->globalsearch;
        if (s->dbg_watch_attempts >= 1) {
            if (!watch_seen) {
                watch_seen = true;
                watch_t0 = afe_now_ms();
            } else if (afe_now_ms() - watch_t0 >= 300.0) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 5000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 50) {
        afe_global_search *s = &a->globalsearch;
        if (!acted) {
            if (s->job && s->job_kind == AFE_INDEX_JOB_BUILD) {
                setenv("AFE_INDEX_POWER", "0", 1);
                afe_global_search_open(a);
                afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
                afe_global_search_set_query(a, "inner");
                queries_before = s->dbg_queries;
                acted = true;
                t0 = afe_now_ms();
            }
        } else if ((s->dbg_cancelled > 0 && s->dbg_queries > queries_before &&
                    !s->query_pending) || afe_now_ms() - t0 > 6000.0) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 7000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 60) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->stat_rebuilds > 0 && s->db[1] && s->roots[1].loaded &&
            !s->roots[0].loaded && s->roots[0].identity_changed && !s->need_rebuild) {
            s->dbg_identity_ok = 1;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 70) {
        afe_global_search *s = &a->globalsearch;
        /* 保存完成之后再丢事件并取消：单独覆盖取消分支补磁盘标记的路径。 */
        if (!lost_sent && s->job && s->job_kind == AFE_INDEX_JOB_BUILD &&
            s->test_save_done) {
            lost_sent = true;
            done_before = s->dbg_done;
            afe_global_search_mark_lost(a);
            /* 单独验证取消分支：清掉 pending，让磁盘标记只能由 index_done 的取消路径补回。 */
            s->incomplete_pending = false;
            (void)afe_global_search_set_auto(a, false);
            afe_global_search_cancel(a);
            s->dbg_save_acted = 1;
            lost_canceled = true;
        }
        if (lost_canceled && !s->job && s->dbg_done > done_before) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 80) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds > 0 &&
            !s->need_rebuild) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            (void)chmod(sub, 0000);
            rebuilds_before = s->stat_rebuilds;
            done_before = s->dbg_done;
            restore_entries_before = s->roots[0].meta.entries;
            if (load_io) (void)chmod(s->roots[0].file, 0000);
            else setenv("AFE_INDEX_TEST_FAIL_RESTORE_REL", "sub", 1);
            afe_global_search_rebuild(a);
            t0 = afe_now_ms();
            phase = 81;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 81) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->dbg_done > done_before) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", paths->in);
            (void)chmod(sub, 0755);
            if (load_io) (void)chmod(a->globalsearch.roots[0].file, 0600);
            (void)unsetenv("AFE_INDEX_TEST_FAIL_RESTORE_REL");
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            afe_index_meta disk_meta;
            bool disk_ok = afe_index_read_meta(s->roots[0].file, &disk_meta) == AFE_INDEX_OK &&
                           disk_meta.present && disk_meta.entries == restore_entries_before &&
                           disk_meta.entries > 0;
            int mask = 0;
            if (s->stat_rebuilds == rebuilds_before + (load_io ? 1 : 0)) mask |= 1;
            if (s->db[0] && s->roots[0].loaded) mask |= 2;
            if (s->result_count > 0) mask |= 4;
            if (disk_ok) mask |= 8;
            s->dbg_restore_safe = mask;
            if (load_io && s->root_count == 2 && s->roots[0].read_retry_ms > afe_now_ms()) {
                if (!s->roots[1].incomplete && !s->need_rebuild && !s->incomplete_pending &&
                    afe_index_read_meta(s->roots[1].file, &disk_meta) == AFE_INDEX_OK &&
                    !disk_meta.incomplete) s->dbg_restore_safe |= 16;
                /* 模拟退避结束，无需等待一分钟。 */
                s->roots[0].read_retry_ms = afe_now_ms() - 1;
                phase = 82;
            } else {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 82) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && !s->roots[0].read_retry_ms) {
            if (s->stat_rebuilds == rebuilds_before + 2 && !s->roots[0].incomplete &&
                !s->roots[1].incomplete && !s->need_rebuild) s->dbg_restore_safe |= 32;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 90) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->root_count == 2 && s->stat_rebuilds >= 2 &&
            s->db[0] && s->db[1] && s->roots[0].loaded && s->roots[1].loaded &&
            !s->need_rebuild && !s->roots[0].incomplete && !s->roots[1].incomplete) {
            setenv("AFE_INDEX_TEST_SAVE_HOLD_MS", "2500", 1);
            afe_global_search_rebuild(a);
            t0 = afe_now_ms();
            phase = 91;
        }
        if (afe_now_ms() - t0 > 20000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 91) {
        afe_global_search *s = &a->globalsearch;
        if (s->job && s->test_save_ready && !acted) {
            acted = true;
            afe_global_search_mark_lost(a);
            afe_global_search_release(a);
            afe_index_meta m0, m1;
            bool have0 = afe_index_read_meta(s->roots[0].file, &m0) == AFE_INDEX_OK && m0.present;
            bool have1 = s->root_count > 1 &&
                         afe_index_read_meta(s->roots[1].file, &m1) == AFE_INDEX_OK && m1.present;
            s->dbg_release_disk = (have0 && m0.incomplete ? 1 : 0) |
                                  (have1 && m1.incomplete ? 2 : 0);
            s->dbg_release_pending = s->incomplete_pending ? 1 : 0;
            /* release 已经取消任务；关掉本进程后续自动重建，避免退出前又写出完整索引。 */
            s->auto_rebuild = false;
            s->need_rebuild = false;
            s->dirty_count = 0;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 20000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 100) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->root_count == 2 && s->stat_rebuilds >= 2 &&
            s->db[0] && s->db[1] && s->roots[0].loaded && s->roots[1].loaded &&
            !s->need_rebuild && !s->roots[0].incomplete && !s->roots[1].incomplete &&
            s->dirty_count == 0) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "alpha");
            afe_global_search_run(a);
            afe_index_meta m0, m1;
            bool disk0 = afe_index_read_meta(s->roots[0].file, &m0) == AFE_INDEX_OK &&
                         m0.present && !m0.incomplete && m0.entries > 0;
            bool disk1 = afe_index_read_meta(s->roots[1].file, &m1) == AFE_INDEX_OK &&
                         m1.present && !m1.incomplete && m1.entries > 0;
            s->dbg_release_recovered = disk0 && disk1 && s->result_count > 0;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 25000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 110) {
        afe_global_search *s = &a->globalsearch;
        if (!acted) {
            if (s->watcher_failed) {
                afe_global_search_rebuild(a);
                acted = true;
                t0 = afe_now_ms();
            }
        } else if (s->job && s->test_save_done) {
            int mask = 0;
            if (s->watcher_failed) mask |= 1;
            if (s->incomplete_pending) mask |= 2;
            if (s->root_count > 0 && s->roots[0].incomplete) mask |= 4;
            afe_index_meta m;
            if (s->root_count > 0 &&
                afe_index_read_meta(s->roots[0].file, &m) == AFE_INDEX_OK &&
                m.present && m.incomplete) mask |= 8;
            if (s->need_rebuild) mask |= 16;
            s->dbg_watchsave = mask;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 20000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 111) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->root_count == 1 && s->stat_rebuilds >= 1 && s->db[0] &&
            s->roots[0].loaded && !s->need_rebuild && !s->roots[0].incomplete &&
            s->dirty_count == 0) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "alpha");
            afe_global_search_run(a);
            afe_index_meta m;
            bool disk_ok = afe_index_read_meta(s->roots[0].file, &m) == AFE_INDEX_OK &&
                           m.present && !m.incomplete && m.entries > 0;
            if (s->result_count > 0 && disk_ok) s->dbg_watchsave_restart |= 2;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 25000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 20) {
        if (a->globalsearch.root_count == 2 && a->globalsearch.exclude_count == 1 &&
            a->globalsearch.dbg_root_remove[1].h > 0) {
            t0 = afe_now_ms();
            phase = 21;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 21) {
        static uint64_t click_at;
        if (!click_at) click_at = frame;
        selftest_click_rect(ui, a->globalsearch.dbg_root_remove[1], frame, click_at);
        if (a->globalsearch.root_count == 1) {
            bool kept = same_dir(a->globalsearch.roots[0].path, paths->in);
            a->globalsearch.dbg_uiquit_kept = kept ? 1 : 0;
            if (!kept) fprintf(stderr, "uiquit removed the wrong root: %s\n",
                               a->globalsearch.roots[0].path);
            phase = 22;
            click_at = 0;
            t0 = afe_now_ms();
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 22) {
        static uint64_t click_at2;
        if (!click_at2) click_at2 = frame + 3;   /* 等根行消失后的布局稳定下来再点 */
        if (a->globalsearch.dbg_exclude_remove[0].h > 0)
            selftest_click_rect(ui, a->globalsearch.dbg_exclude_remove[0], frame, click_at2);
        if (a->globalsearch.exclude_count == 0) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 30) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds > 0 &&
            !s->need_rebuild) {
            /* 把已保存的索引截到只剩固定头+根路径，模拟掉电恰好截在记录边界。 */
            int fd = open(s->roots[0].file, O_RDONLY);
            uint8_t h[12];
            bool ok = fd >= 0 && read(fd, h, sizeof h) == (ssize_t)sizeof h;
            if (fd >= 0) close(fd);
            uint32_t hs = ok ? (uint32_t)h[8] | ((uint32_t)h[9] << 8) |
                               ((uint32_t)h[10] << 16) | ((uint32_t)h[11] << 24) : 0;
            struct stat st;
            bool cut = ok && stat(s->roots[0].file, &st) == 0 && st.st_size > (off_t)hs &&
                       truncate(s->roots[0].file, (off_t)hs) == 0 &&
                       stat(s->roots[0].file, &st) == 0 && st.st_size == (off_t)hs;
            if (!cut)
                fprintf(stderr, "indextruncate failed (hs=%u)\n", hs);
            else
                s->dbg_trunc_prep = 1;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 31) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->stat_rebuilds > 0 && !s->need_rebuild) {
            bool off_ok = afe_global_search_set_enabled(a, false);
            bool have = s->root_count > 0 && s->roots[0].file[0];
            bool seeded = have && seed_index_artifacts(s->roots[0].file);
            s->dbg_file_set = off_ok && have && seeded ? 1 : -1;
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 32) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds > 0 &&
            !s->need_rebuild && !s->roots[0].incomplete) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            if (s->result_count > 0) {
                afe_index_meta m;
                if (afe_index_read_meta(s->roots[0].file, &m) == AFE_INDEX_OK && m.present &&
                    !m.incomplete && m.entries > 0) {
                    s->dbg_trunc_disk_ok = 1;
                    s->dbg_trunc_disk_entries = m.entries;
                }
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 33) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds >= 2 &&
            !s->need_rebuild && s->dirty_count == 0) {
            if (!s->open) afe_global_search_open(a);
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            if (s->result_count > 0) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 34) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds == 1 &&
            !s->need_rebuild && s->dirty_count == 0) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            bool initial_empty = s->result_count == 0;
            bool off_ok = afe_global_search_set_enabled(a, false);
            bool remove_ok = afe_global_search_remove_exclude(a, 0);
            s->dbg_exclude_rebuild = off_ok && remove_ok && s->need_rebuild &&
                                      initial_empty ? 1 : 0;
            afe_global_search_set_enabled(a, true);
            phase = 33;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 35) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds == 1 &&
            !s->need_rebuild && s->dirty_count == 0) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            bool initial_empty = s->result_count == 0;
            bool remove_ok = afe_global_search_remove_exclude(a, 0);
            bool off_ok = afe_global_search_set_enabled(a, false);
            if (remove_ok && off_ok && initial_empty && s->need_rebuild)
                s->dbg_disable_kept |= 1;
            afe_global_search_set_enabled(a, true);
            t0 = afe_now_ms();
            phase = 36;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 36) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds >= 2 &&
            !s->need_rebuild && s->dirty_count == 0) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            if (s->result_count > 0) {
                t0 = afe_now_ms();
                phase = 37;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 37) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded && s->stat_rebuilds >= 2 &&
            !s->need_rebuild) {
            rebuilds_before = s->stat_rebuilds;
            afe_global_search_mark_lost(a);
            bool pending_before = s->incomplete_pending;
            bool off_ok = afe_global_search_set_enabled(a, false);
            if (pending_before && off_ok && s->need_rebuild && s->incomplete_pending)
                s->dbg_disable_kept |= 2;
            afe_global_search_set_enabled(a, true);
            t0 = afe_now_ms();
            phase = 38;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 38) {
        afe_global_search *s = &a->globalsearch;
        if (!s->job && s->db[0] && s->roots[0].loaded &&
            s->stat_rebuilds > rebuilds_before && !s->need_rebuild) {
            afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
            afe_global_search_set_query(a, "inner");
            afe_global_search_run(a);
            if (s->result_count > 0) {
                a->test.dump_after = (int)frame + 2;
                phase = 9;
            }
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    }
    cui_request_wakeup(ui, 0.05f);
    return true;
}
