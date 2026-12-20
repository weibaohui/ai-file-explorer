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
    bool settings_fail = !strcmp(what, "indexsettingsfail");
    if (!on && !off && !cancel && !lost && !corrupt && !wake && !power && !root &&
        !perm && !events && !lostjob && !clearjob && !removejob && !canceljob && !exclude &&
        !uiquit && !truncate_prep && !truncate_check && !disabled_prep && !disabled_clear &&
        !disabled_remove && !disabled_same && !exclude_reenable && !settings_fail)
        return false;
    static int phase, f0;
    static bool acted;
    static uint64_t rebuilds_before;
    static double t0;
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
            exclude_reenable || settings_fail) {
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
                /* 事件丢失后把资源门限关掉：让 index_done 留下的不完整/待重建标记
                 * 停在原处，别被 tick 紧接着启动的自动重建掩盖。 */
                setenv("AFE_INDEX_IDLE_SEC", "0", 1);
                afe_global_search_mark_lost(a);
            }
        }
        if ((clearjob || removejob || canceljob) && a->globalsearch.test_save_ready && !acted) {
            acted = true;
            if (clearjob) afe_global_search_clear(a);
            else if (removejob) afe_global_search_remove_root(a, 0);
            else afe_global_search_cancel(a);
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
        if (!a->globalsearch.job && a->globalsearch.need_rebuild &&
            a->globalsearch.roots[0].incomplete && a->globalsearch.roots[0].meta.incomplete) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
        }
        if (afe_now_ms() - t0 > 15000.0) { a->test.dump_after = (int)frame + 2; phase = 9; }
    } else if (phase == 14) {
        if (!a->globalsearch.job && a->globalsearch.dbg_cancelled > 0) {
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
    }
    cui_request_wakeup(ui, 0.05f);
    return true;
}
