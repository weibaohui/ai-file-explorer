#include "internal.h"

static int column_find_item(const afe_dir *d, const char *name) {
    for (int i = 0; i < d->count; i++)
        if (!strcmp(afe_entry_name(d, i), name)) return i;
    return -1;
}

static cui_rect column_split_rect(cui_ctx *ui, int column) {
    cui_push_id(ui, "colsplit");
    cui_push_id_int(ui, column);
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, "handle"));
    cui_pop_id(ui);
    cui_pop_id(ui);
    return r;
}

bool selftest_columns(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *in = paths->in;
    bool in_src = paths->in_src;

    if (!strcmp(what, "columnview")) {
        if (frame == 5) {
            afe_set_view(a, AFE_VIEW_COLUMNS);
            a->test.dump_after = 80;
        }
    } else if (!strcmp(what, "columnkey")) {
        if (frame == 5) a->test.dump_after = 80;
        if (frame == 10) cui_input_key(ui, CUI_KEY_5, true, CUI_MOD_PRIMARY);
        if (frame == 11) cui_input_key(ui, CUI_KEY_5, false, 0);
    } else if (!strcmp(what, "columnnav")) {
        static bool armed;
        static int stage = -1, at = -1;
        static char sub[AFE_PATH_MAX], deep[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            at = -1;
            snprintf(sub, sizeof sub, "%s/sub", in);
            snprintf(deep, sizeof deep, "%s/sub/deeper", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (armed && stage == 0) {
            if (frame >= 50 && p->view == AFE_VIEW_COLUMNS && !p->loading &&
                !strcmp(p->dir.path, in) && p->dir.view_count > 0 && a->test.row_count > 0) {
                if (at < 0) at = (int)frame;
                selftest_click_item(ui, a, frame, (uint64_t)at, 0, false, 0);
            }
            if (!p->loading && !strcmp(p->dir.path, sub)) {
                stage = 1;
                at = -1;
            }
        } else if (armed && stage == 1) {
            if (!p->loading && !strcmp(p->dir.path, sub) && p->dir.view_count > 0 &&
                a->test.row_count > 0 && !strcmp(afe_entry_name(&p->dir, p->dir.view[0]), "deeper")) {
                if (at < 0) at = (int)frame;
                selftest_click_item(ui, a, frame, (uint64_t)at, 0, false, 0);
            }
            if (!p->loading && !strcmp(p->dir.path, deep)) {
                stage = 2;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "columnleft")) {
        static bool armed;
        static int stage = -1;
        static char sub[AFE_PATH_MAX], deep[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            snprintf(sub, sizeof sub, "%s/sub", in);
            snprintf(deep, sizeof deep, "%s/sub/deeper", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (armed && !p->loading) {
            if (stage == 0 && p->view == AFE_VIEW_COLUMNS && !strcmp(p->dir.path, in) && p->dir.view_count > 0) {
                afe_columns_open_item(a, p->dir.view[0]);
                stage = 1;
            } else if (stage == 1 && !strcmp(p->dir.path, sub) && p->dir.view_count > 0) {
                afe_columns_open_item(a, p->dir.view[0]);
                stage = 2;
            } else if (stage == 2 && !strcmp(p->dir.path, deep) && p->col_count >= 2) {
                int item = column_find_item(&p->cols[0].dir, "sub");
                if (item >= 0) {
                    afe_columns_activate(a, 0, item);
                    stage = 3;
                }
            } else if (stage == 3 && !strcmp(p->dir.path, sub) && p->col_count >= 1) {
                int item = column_find_item(&p->cols[0].dir, "a.txt");
                if (item >= 0) {
                    afe_columns_activate(a, 0, item);
                    stage = 4;
                }
            } else if (stage == 4 && !strcmp(p->dir.path, in) && p->col_count == 0) {
                stage = 5;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "columnfilter")) {
        static bool armed;
        static int stage = -1;
        static char sub[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            snprintf(sub, sizeof sub, "%s/sub", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (armed && !p->loading) {
            if (stage == 0 && p->view == AFE_VIEW_COLUMNS && !strcmp(p->dir.path, in)) {
                afe_filter filter = {.type = AFE_TYPE_FOLDER};
                afe_set_filter(a, &filter);
                int item = column_find_item(&p->dir, "sub");
                if (item >= 0) {
                    afe_columns_open_item(a, item);
                    stage = 1;
                }
            } else if (stage == 1 && !strcmp(p->dir.path, sub) && p->col_count >= 1) {
                a->test.key[0] = p->cols[0].dir.view_count;
                a->test.key[1] = p->cols[0].dir.count;
                stage = 2;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "columnback")) {
        static bool armed;
        static int stage = -1;
        static char sub[AFE_PATH_MAX], deep[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            snprintf(sub, sizeof sub, "%s/sub", in);
            snprintf(deep, sizeof deep, "%s/sub/deeper", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (armed && !p->loading) {
            if (stage == 0 && p->view == AFE_VIEW_COLUMNS && !strcmp(p->dir.path, in) && p->dir.view_count > 0) {
                afe_columns_open_item(a, p->dir.view[0]);
                stage = 1;
            } else if (stage == 1 && !strcmp(p->dir.path, sub) && p->dir.view_count > 0) {
                afe_columns_open_item(a, p->dir.view[0]);
                stage = 2;
            } else if (stage == 2 && !strcmp(p->dir.path, deep)) {
                afe_up(a);
                stage = 3;
            } else if (stage == 3 && !strcmp(p->dir.path, sub)) {
                stage = 4;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "columnleftdir")) {
        static bool armed;
        static int stage = -1;
        static char sub[AFE_PATH_MAX], deep[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            snprintf(sub, sizeof sub, "%s/sub", in);
            snprintf(deep, sizeof deep, "%s/sub/deeper", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (armed && !p->loading) {
            if (stage == 0 && p->view == AFE_VIEW_COLUMNS && !strcmp(p->dir.path, in) && p->dir.view_count > 0) {
                afe_columns_open_item(a, p->dir.view[0]);
                stage = 1;
            } else if (stage == 1 && !strcmp(p->dir.path, sub) && p->dir.view_count > 0) {
                afe_columns_open_item(a, p->dir.view[0]);
                stage = 2;
            } else if (stage == 2 && !strcmp(p->dir.path, deep) && p->col_count >= 2) {
                int item = column_find_item(&p->cols[0].dir, "sub");
                if (item >= 0) {
                    afe_columns_activate(a, 0, item);
                    stage = 3;
                }
            } else if (stage == 3 && !strcmp(p->dir.path, sub)) {
                stage = 4;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "columnresize")) {
        static bool armed;
        static int stage = -1, drag_at = -1;
        static float x0, y0;
        static char sub[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            drag_at = -1;
            snprintf(sub, sizeof sub, "%s/sub", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (!armed || p->loading) return true;
        if (stage == 0 && p->view == AFE_VIEW_COLUMNS && !strcmp(p->dir.path, in)) {
            int item = column_find_item(&p->dir, "sub");
            if (item >= 0) {
                afe_columns_open_item(a, item);
                stage = 1;
            }
        } else if (stage == 1 && !strcmp(p->dir.path, sub) && p->col_count >= 1) {
            if (drag_at < 0) {
                cui_rect r = column_split_rect(ui, 0);
                if (r.w <= 0) return true;
                x0 = r.x + r.w * 0.5f;
                y0 = r.y + r.h * 0.5f;
                drag_at = (int)frame + 2;
            }
            if (frame == (uint64_t)drag_at) cui_input_mouse_move(ui, x0, y0);
            if (frame == (uint64_t)drag_at + 1) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == (uint64_t)drag_at + 2) cui_input_mouse_move(ui, x0 + 80.0f, y0);
            if (frame == (uint64_t)drag_at + 5) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            if (frame == (uint64_t)drag_at + 8) {
                a->test.key[0] = (int)(p->cols[0].width + 0.5f);
                stage = 2;
                drag_at = -1;
            }
        } else if (stage == 2 && p->col_count >= 1) {
            if (drag_at < 0) {
                cui_rect r = column_split_rect(ui, 0);
                if (r.w <= 0) return true;
                x0 = r.x + r.w * 0.5f;
                y0 = r.y + r.h * 0.5f;
                drag_at = (int)frame + 2;
            }
            if (frame == (uint64_t)drag_at) cui_input_mouse_move(ui, x0, y0);
            if (frame == (uint64_t)drag_at + 1) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == (uint64_t)drag_at + 2) cui_input_mouse_move(ui, x0 - 1000.0f, y0);
            if (frame == (uint64_t)drag_at + 5) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            if (frame == (uint64_t)drag_at + 8) {
                a->test.key[1] = (int)(p->cols[0].width + 0.5f);
                a->test.dump_after = (int)frame + 2;
                stage = 3;
            }
        }
    } else if (!strcmp(what, "columnpersistsave")) {
        static bool armed;
        static int stage = -1, drag_at = -1;
        static float x0, y0;
        static char sub[AFE_PATH_MAX], deep[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            drag_at = -1;
            snprintf(sub, sizeof sub, "%s/sub", in);
            snprintf(deep, sizeof deep, "%s/sub/deeper", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (!armed || p->loading) return true;
        if (stage == 0 && p->view == AFE_VIEW_COLUMNS && !strcmp(p->dir.path, in) && p->dir.view_count > 0) {
            afe_columns_open_item(a, p->dir.view[0]);
            stage = 1;
        } else if (stage == 1 && !strcmp(p->dir.path, sub) && p->dir.view_count > 0) {
            afe_columns_open_item(a, p->dir.view[0]);
            stage = 2;
        } else if (stage == 2 && !strcmp(p->dir.path, deep) && p->col_count == 2) {
            if (drag_at < 0) {
                cui_rect r = column_split_rect(ui, 0);
                if (r.w <= 0) return true;
                x0 = r.x + r.w * 0.5f;
                y0 = r.y + r.h * 0.5f;
                drag_at = (int)frame + 2;
            }
            if (frame == (uint64_t)drag_at) cui_input_mouse_move(ui, x0, y0);
            if (frame == (uint64_t)drag_at + 1) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == (uint64_t)drag_at + 2) cui_input_mouse_move(ui, x0 + 80.0f, y0);
            if (frame == (uint64_t)drag_at + 5) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            if (frame == (uint64_t)drag_at + 8) {
                a->test.key[0] = (int)(p->cols[0].width + 0.5f);
                stage = 3;
                drag_at = -1;
            }
        } else if (stage == 3 && p->col_count == 2) {
            if (drag_at < 0) {
                cui_rect r = column_split_rect(ui, 1);
                if (r.w <= 0) return true;
                x0 = r.x + r.w * 0.5f;
                y0 = r.y + r.h * 0.5f;
                drag_at = (int)frame + 2;
            }
            if (frame == (uint64_t)drag_at) cui_input_mouse_move(ui, x0, y0);
            if (frame == (uint64_t)drag_at + 1) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == (uint64_t)drag_at + 2) cui_input_mouse_move(ui, x0 - 1000.0f, y0);
            if (frame == (uint64_t)drag_at + 5) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            if (frame == (uint64_t)drag_at + 8) {
                a->test.key[1] = (int)(p->cols[1].width + 0.5f);
                a->test.dump_after = (int)frame + 2;
                stage = 4;
            }
        }
    } else if (!strcmp(what, "columnpersistcheck")) {
        static bool armed;
        static int stage = -1;
        static char sub[AFE_PATH_MAX], deep[AFE_PATH_MAX];
        if (frame == 5) {
            armed = in_src;
            stage = 0;
            snprintf(sub, sizeof sub, "%s/sub", in);
            snprintf(deep, sizeof deep, "%s/sub/deeper", in);
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (!armed || p->loading) return true;
        if (stage == 0 && p->view == AFE_VIEW_COLUMNS && !strcmp(p->dir.path, in) && p->dir.view_count > 0) {
            afe_columns_open_item(a, p->dir.view[0]);
            stage = 1;
        } else if (stage == 1 && !strcmp(p->dir.path, sub) && p->dir.view_count > 0) {
            afe_columns_open_item(a, p->dir.view[0]);
            stage = 2;
        } else if (stage == 2 && !strcmp(p->dir.path, deep) && p->col_count == 2) {
            a->test.dump_after = (int)frame + 2;
            stage = 3;
        }
    } else if (!strcmp(what, "columndeep")) {
        static int stage = -1;
        static char target[AFE_PATH_MAX];
        if (frame == 5) {
            stage = 0;
            size_t used = (size_t)snprintf(target, sizeof target, "%s", in);
            for (int i = 1; i <= 9; i++) {
                if (used >= sizeof target) break;
                int n = snprintf(target + used, sizeof target - used, "/d%d", i);
                if (n < 0) break;
                used += (size_t)n;
            }
            a->test.dump_after = 100000;
            afe_set_view(a, AFE_VIEW_COLUMNS);
        }
        afe_pane *p = afe_active(a);
        if (stage < 0 || p->loading || p->view != AFE_VIEW_COLUMNS) return true;
        if (stage < 9) {
            if (p->dir.view_count > 0) {
                int item = p->dir.view[0];
                if (p->dir.items[item].is_dir) {
                    afe_columns_open_item(a, item);
                    stage++;
                }
            }
        } else if (stage == 9 && !strcmp(p->dir.path, target) && p->col_count == AFE_COLUMN_MAX) {
            stage = 10;
            a->test.dump_after = (int)frame + 2;
        }
    } else return false;
    return true;
}
