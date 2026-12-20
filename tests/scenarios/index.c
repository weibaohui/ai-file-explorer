#include "internal.h"
#include <sys/stat.h>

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
    if (!on && !off && !cancel && !lost && !corrupt && !wake && !power && !root &&
        !perm && !events && !lostjob && !clearjob && !removejob && !canceljob) return false;
    static int phase, f0;
    static bool acted;
    static uint64_t rebuilds_before;
    static double t0;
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
        } else if (on || lost || corrupt || power || perm || events || lostjob || clearjob ||
                   removejob || canceljob) {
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
                a->globalsearch.manual = false;
                a->globalsearch.need_rebuild = false;
                afe_global_search_open(a);
                phase = 3;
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
        if (!a->globalsearch.job && a->globalsearch.dbg_corrupt > 0) {
            a->test.dump_after = (int)frame + 2;
            phase = 9;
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
    }
    cui_request_wakeup(ui, 0.05f);
    return true;
}
