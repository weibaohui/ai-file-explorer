#include "internal.h"

bool selftest_files(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    const char *in = paths->in;
    bool in_src = paths->in_src;
    bool in_dst = paths->in_dst;
    cui_rect r = a->test.row_count > 0 ? a->test.row[0] : (cui_rect){0, 0, 0, 0};
    cui_rect r1 = a->test.row_count > 1 ? a->test.row[1] : r;
    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    float cx1 = r1.x + r1.w * 0.5f, cy1 = r1.y + r1.h * 0.5f;

    if (!strcmp(what, "click")) {
        if (frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 12) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "menu")) {
        if (frame == 10) cui_input_mouse_move(ui, cx1, cy1);
        if (frame == 11) { cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true); }
        if (frame == 12) { cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false); }
    } else if (!strcmp(what, "open")) {
        if (frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (frame == 11 || frame == 13) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 12 || frame == 14) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "opengrid") || !strcmp(what, "openthumb") || !strcmp(what, "openphoto")) {
        /* 双击头一个项目（sub）进文件夹：列表视图的「open」已经测过，这里测图标、缩略图、照片三个视图
         * 的双击——四个视图都走 afe_click_item，行为应该一样 */
        if (frame == 5) {
            a->test.dump_after = 160;
            afe_set_view(a, !strcmp(what, "opengrid") ? AFE_VIEW_GRID
                            : !strcmp(what, "openthumb") ? AFE_VIEW_THUMB : AFE_VIEW_PHOTOS);
        }
        if (!strcmp(what, "opengrid")) {
            selftest_click_item(ui, a, frame, 100, 0, true, 0);
            selftest_click_item(ui, a, frame, 103, 0, true, 0);
        } else {
            cui_rect cell = !strcmp(what, "openthumb") ? a->test.thumb : a->test.photo;
            selftest_click_rect(ui, cell, frame, 100);
            selftest_click_rect(ui, cell, frame, 103);
        }
    } else if (!strcmp(what, "grid")) {
        if (frame == 5) afe_set_view(a, AFE_VIEW_GRID);
    } else if (!strcmp(what, "hidden")) {
        if (frame == 5) afe_toggle_hidden(a);
    } else if (!strcmp(what, "query")) {
        if (frame == 5) afe_set_query(a, "e");
    } else if (!strcmp(what, "queryprune") || !strcmp(what, "queryprunerestore")) {
        if (in_src && frame == 5) {
            afe_select_by_name(a, "a.txt");
            for (int i = 0; i < afe_active(a)->dir.count; i++)
                if (!strcmp(afe_entry_name(&afe_active(a)->dir, i), "b.txt")) afe_select_toggle(a, i);
            afe_set_query(a, "a.txt");
            if (!strcmp(what, "queryprune")) afe_set_query(a, "");
            a->test.dump_after = 60;
        }
    } else if (!strcmp(what, "dialog")) {
        if (frame == 5) afe_new_folder(a);
    } else if (!strcmp(what, "tabs")) {
        if (frame == 5) afe_new_tab(a);
    } else if (!strcmp(what, "shortcuts")) {
        if (frame == 5) a->dialogs.shortcuts = true;
    } else if (!strcmp(what, "about")) {
        if (frame == 5) a->dialogs.about = true;
    } else if (!strcmp(what, "sort")) {
        if (frame == 5) afe_sort_click(a, AFE_SORT_MTIME);
    } else if (!strcmp(what, "sortmode") || !strcmp(what, "sortmodedesc")) {
        /* 按「权限」列排序：点表头一次升序，sortmodedesc 再点一次降序 */
        if (frame == 5) afe_sort_click(a, AFE_SORT_MODE);
        if (!strcmp(what, "sortmodedesc") && frame == 6) afe_sort_click(a, AFE_SORT_MODE);
    } else if (!strcmp(what, "subdircolumn")) {
        /* 点「所在子目录」表头：排序键在建快照时就算好，点一下只换索引。 */
        if (frame == 5) a->test.dump_after = 100;
        if (frame >= 20) {
            cui_rect hdr = cui_get_rect(ui, cui_make_id(ui, "hdr5"));
            selftest_click_rect(ui, hdr, frame, 40);
        }
    } else if (!strncmp(what, "listcol", 7)) {
        /* 列表列序和表头拖动。矩形是上一帧的，所以第 100 帧先挪、101 按下；
         * indicator 在拖过阈值后松手前转储，reorder/save 要等松手换序以后再转储。 */
        cui_rect size = a->test.list_hdr[AFE_SORT_SIZE];
        cui_rect kind = a->test.list_hdr[AFE_SORT_KIND];
        cui_rect subdir = a->test.list_hdr[AFE_SORT_SUBDIR];
        cui_rect hdr_name = a->test.list_hdr[AFE_SORT_NAME];
        bool press = !strcmp(what, "listcolindicator") || !strcmp(what, "listcolreorder") ||
                     !strcmp(what, "listcolsave");
        bool name_drag = !strcmp(what, "listcolnamedrag");
        if (frame == 5 && !strcmp(what, "listcolindicator")) a->test.dump_after = 1000000000;
        if (press) {
            if (frame == 100) cui_input_mouse_move(ui, size.x + size.w * 0.5f, size.y + size.h * 0.5f);
            if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 102) cui_input_mouse_move(ui, kind.x + kind.w * 0.5f, kind.y + kind.h * 0.5f);
            (void)subdir;
            if (!strcmp(what, "listcolindicator")) {
                if (frame == 102) a->test.dump_after = (int)frame + 2;
                if (frame == 600) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            } else {
                if (frame == 220) {
                    cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
                    a->test.dump_after = 260;
                }
            }
        } else if (!strcmp(what, "listcolclick")) {
            selftest_click_rect(ui, size, frame, 40);
            if (frame == 5) a->test.dump_after = 100;
        } else if (name_drag) {
            if (frame == 5) a->test.dump_after = 160;
            if (frame == 100) cui_input_mouse_move(ui, hdr_name.x + hdr_name.w * 0.5f,
                                                   hdr_name.y + hdr_name.h * 0.5f);
            if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 103) cui_input_mouse_move(ui, hdr_name.x + hdr_name.w + 12.0f,
                                                   hdr_name.y + hdr_name.h * 0.5f);
            if (frame == 120) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        }
    } else if (!strcmp(what, "execgrid") || !strcmp(what, "execnonegrid")) {
        /* 图标视图里可执行文件的徽标（execnonegrid 换到一个没有可执行文件的文件夹：不该有徽标）*/
        if (frame == 5) afe_set_view(a, AFE_VIEW_GRID);
    } else if (!strcmp(what, "execclick") || !strcmp(what, "execclickgrid")) {
        /* 点在「可执行」徽标上：和点在这一行（格子）别处一样，是选中这一项，徽标不吃掉这一下 */
        if (frame == 5) { a->test.dump_after = 160; if (!strcmp(what, "execclickgrid")) afe_set_view(a, AFE_VIEW_GRID); }
        selftest_click_rect(ui, a->test.exec, frame, 100);
    } else if (!strcmp(what, "empty")) {
        if (frame == 5) afe_set_query(a, "zzz-no-such-file");
    }
    else if (!strcmp(what, "cut")) {                 /* 以下都会动文件，见上面的 in_src / in_dst */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, true); }
    } else if (!strcmp(what, "gridcut")) {           /* 图标视图里剪切项的样子 */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, true); }
        if (frame == 6) afe_set_view(a, AFE_VIEW_GRID);
    } else if (!strcmp(what, "loadswitch")) {
        /* 模拟恢复标签页后立即切换路径。故意在同一帧发起两次读取，旧结果只能稍后返回。 */
        if (in_src && frame == 5 && a->browser.count < AFE_MAX_TABS) {
            int idx = a->browser.count++;
            afe_pane_create_async(a, &a->browser.tabs[idx], in);
            afe_switch_tab(a, idx);
            afe_go(a, arg, true);
        }
    } else if (!strcmp(what, "copy")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
    } else if (!strcmp(what, "batchcopy")) {
        /* 同一批几百项：走批量的规划 + 并行数据阶段 */
        static bool picked, went, pasted;
        if (in_src && !picked && !afe_active(a)->loading) {
            afe_select_all(a);
            afe_clip_copy(a, false);
            picked = true;
        }
        if (in_src && picked && !went) { afe_go(a, arg, true); went = true; }
        if (in_dst && went && !pasted && !afe_active(a)->loading) {
            afe_paste(a);
            pasted = true;
        }
    } else if (!strcmp(what, "batchdelete")) {
        static bool selected;
        if (in_src && !selected && !afe_active(a)->loading) {
            afe_select_all(a);
            afe_delete(a);
            selected = true;
        }
        if (selected && a->dialogs.delete) afe_delete_confirm(a);
    } else if (!strcmp(what, "move")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, true); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
    } else if (!strcmp(what, "cancel")) {          /* 粘贴后过一会儿点"取消" */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
        if (frame == 24) afe_job_cancel(a->jobs);
    } else if (!strcmp(what, "conflict")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 10) afe_paste(a);
    } else if (!strcmp(what, "keepboth")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 10) afe_paste(a);
        if (frame >= 14 && a->dialogs.conflict) afe_paste_resolve(a, AFE_CONFLICT_KEEP_BOTH);
    } else if (!strcmp(what, "keepbothreserve")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
        if (frame >= 14 && a->dialogs.conflict) afe_paste_resolve(a, AFE_CONFLICT_KEEP_BOTH);
    } else if (!strcmp(what, "xferreplace")) {
        if (in_src && frame == 5) {
            afe_select_by_name(a, "a.txt");
            for (int i = 0; i < afe_active(a)->dir.count; i++)
                if (!strcmp(afe_entry_name(&afe_active(a)->dir, i), "b.txt")) afe_select_toggle(a, i);
            afe_clip_copy(a, false);
        }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && a->dialogs.conflict) {
            /* 同名列表生成后，另一个程序新建了 b.txt。 */
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, arg, "b.txt");
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd >= 0) {
                if (write(fd, "late", 4) < 0) {}
                close(fd);
                afe_paste_resolve(a, AFE_CONFLICT_REPLACE);
            } else afe_paste_resolve(a, AFE_CONFLICT_ASK);
        } else if (in_dst && frame == 12) afe_paste(a);
    } else if (!strcmp(what, "xferclip") || !strcmp(what, "xfercancel") || !strcmp(what, "xferskip")) {
        if (in_src && frame == 5) { afe_select_by_name(a, "a.txt"); afe_clip_copy(a, true); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) {
            afe_paste(a);
            if (!strcmp(what, "xferclip")) {
                /* 工作线程即使已做完检查，完成回调也还没机会执行。 */
                afe_select_by_name(a, "fresh.txt");
                afe_clip_copy(a, false);
                afe_go(a, in, true);
            }
        }
        if (in_dst && a->dialogs.conflict)
            afe_paste_resolve(a, !strcmp(what, "xferskip") ? AFE_CONFLICT_SKIP : AFE_CONFLICT_ASK);
    } else if (!strcmp(what, "movesamevol") || !strcmp(what, "movesameskip") ||
               !strcmp(what, "copyrecursive") || !strcmp(what, "xferlongmove") ||
               !strcmp(what, "xferlongkeep")) {
        bool move = !strncmp(what, "move", 4) || !strcmp(what, "xferlongmove") || !strcmp(what, "xferlongkeep");
        if (in_src && frame == 5) afe_select_all(a), afe_clip_copy(a, move);
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
        if (in_dst && a->dialogs.conflict) afe_paste_resolve(a, !strcmp(what, "movesameskip") ? AFE_CONFLICT_SKIP : AFE_CONFLICT_KEEP_BOTH);
    } else if (!strcmp(what, "duplicate")) {
        if (in_src && frame == 5) { afe_select_by_name(a, "报告.pdf"); afe_duplicate(a); }
    } else if (!strcmp(what, "delete")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_delete(a); }
    } else if (!strcmp(what, "deletego")) {
        if (in_src && frame == 5) { afe_select_by_name(a, "a.txt"); afe_delete(a); }
        if (frame == 8) afe_delete_confirm(a);
    } else if (!strcmp(what, "deletefolder")) {
        /* 选中文件夹 sub 彻底删除：里面的 deeper、inner.txt 都得跟着没 */
        if (in_src && frame == 5) { afe_select_by_name(a, "sub"); afe_delete(a); }
        if (frame == 8) afe_delete_confirm(a);
    } else if (!strcmp(what, "newfile")) {
        if (in_src && frame == 5) afe_new_file(a);
    } else if (!strncmp(what, "renpreflight-late", 17)) {
        static int late_state = 0;
        if (in_src && frame == 5) {
            late_state = 0;
            a->test.dump_after = 110;
            afe_select_by_name(a, "a.txt");
            afe_rename(a);
            snprintf(a->dialogs.text, sizeof a->dialogs.text, "b.txt");
            afe_entry_submit(a, AFE_ENTRY_RENAME);
        }
        if (in_src && a->dialogs.rename_conflict && frame >= 6 && late_state == 0) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, "b.txt");
            unlink(path);
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd >= 0) { if (write(fd, "late", 4) < 0) {} close(fd); }
            late_state = 1;
            afe_entry_rename_resolve(a, AFE_CONFLICT_REPLACE);
        }
    } else if (!strcmp(what, "renpreflight-noperm")) {
        if (in_src && frame == 5) {
            char folder[AFE_PATH_MAX], path[AFE_PATH_MAX];
            afe_path_join(folder, sizeof folder, in, "noperm");
            afe_path_join(path, sizeof path, folder, "a.txt");
            mkdir(folder, 0755);
            int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) { if (write(fd, "alpha\n", 6) < 0) {} close(fd); }
            chmod(folder, 0555);
            a->test.dump_after = 100;
            snprintf(a->dialogs.target, sizeof a->dialogs.target, "%s", path);
            snprintf(a->dialogs.text, sizeof a->dialogs.text, "renamed.txt");
            afe_entry_submit(a, AFE_ENTRY_RENAME);
        }
        if (in_src && frame == 90) {
            char folder[AFE_PATH_MAX];
            afe_path_join(folder, sizeof folder, in, "noperm");
            chmod(folder, 0755);
        }
    } else if (!strcmp(what, "renpreflight-crossvol")) {
        /* 只验统一预检本身：/dev 在另一个卷上，够到跨卷那一支就停，不碰盘上的东西 */
        if (in_src && frame == 5) {
            a->test.dump_after = 60;
            int fd = open(in, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0) {
                afe_check c = afe_conflict_check_at(fd, "a.txt", "x.txt", "/dev", true, true, NULL);
                close(fd);
                a->dialogs.rename_check = (afe_rename_preflight){ c.kind, c.replaceable, {0}, {0} };
                a->dialogs.rename_conflict = true;
            }
        }
    } else if (!strcmp(what, "renpreflight-badname")) {
        if (in_src && frame == 5) {
            a->test.dump_after = 60;
            afe_select_by_name(a, "a.txt");
            afe_rename(a);
            snprintf(a->dialogs.text, sizeof a->dialogs.text, "../outside.txt");
            afe_entry_submit(a, AFE_ENTRY_RENAME);
        }
    } else if (!strncmp(what, "renpreflight", 12) && (what[12] == 0 || what[12] == '-')) {
        if (in_src && frame == 5) {
            a->test.dump_after = 90;
            afe_select_by_name(a, "a.txt");
            afe_rename(a);
            snprintf(a->dialogs.text, sizeof a->dialogs.text, "b.txt");
            afe_entry_submit(a, AFE_ENTRY_RENAME);
        }
        if (!strcmp(what, "renpreflight-replace") && a->dialogs.rename_conflict && frame >= 6)
            afe_entry_rename_resolve(a, AFE_CONFLICT_REPLACE);
        if (!strcmp(what, "renpreflight-keep") && a->dialogs.rename_conflict && frame >= 6)
            afe_entry_rename_resolve(a, AFE_CONFLICT_KEEP_BOTH);
        if (!strcmp(what, "renpreflight-cancel") && a->dialogs.rename_conflict && frame >= 6)
            afe_entry_rename_resolve(a, AFE_CONFLICT_ASK);
        if (!strcmp(what, "renpreflight-skip") && a->dialogs.rename_conflict && frame >= 6)
            afe_entry_rename_resolve(a, AFE_CONFLICT_SKIP);
    }
    /* 收藏夹：把第一行（sub 文件夹）按住拖到侧栏上再松手；(60, 300) 在侧栏里。
     * 书签文件由 AFE_BOOKMARKS_FILE 指到沙盒里，不会动到真的 */
    else if (!strcmp(what, "drag")) {
        if (in_src && frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (in_src && frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (in_src && frame == 12) cui_input_mouse_move(ui, 60, 300);
        if (in_src && frame == 16) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "dragmid")) {         /* 拖到侧栏上、还没松手：用来看浮层 */
        if (in_src && frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (in_src && frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (in_src && frame == 12) cui_input_mouse_move(ui, 60, 300);
    } else if (!strcmp(what, "dragfile")) {        /* 把第二行（a.txt）拖到侧栏上：文件加不了 */
        if (in_src && frame == 10) cui_input_mouse_move(ui, cx1, cy1);
        if (in_src && frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (in_src && frame == 12) cui_input_mouse_move(ui, 60, 300);
        if (in_src && frame == 16) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "finderdrop")) {      /* 访达拖进来两个东西，落在侧栏上 */
        if (in_src && frame == 10) {
            static char p1[AFE_PATH_MAX], p2[AFE_PATH_MAX];
            snprintf(p1, sizeof p1, "%s/sub", in);
            snprintf(p2, sizeof p2, "%s/a.txt", in);
            const char *paths[2] = {p1, p2};
            cui_input_file_hover(ui, true, 60, 300);
            cui_input_file_drop(ui, paths, 2, 60, 300);
        }
    } else if (!strcmp(what, "finderhover")) {     /* 访达的文件正拖着悬在侧栏上 */
        if (frame >= 10 && frame <= 60) cui_input_file_hover(ui, true, 60, 300);
    } else if (!strcmp(what, "finderout")) {       /* 访达拖进来的东西落在了列表上，不在侧栏上 */
        if (in_src && frame == 10) {
            static char p1[AFE_PATH_MAX];
            snprintf(p1, sizeof p1, "%s/sub", in);
            const char *paths[1] = {p1};
            cui_input_file_drop(ui, paths, 1, 700, 500);
        }
    } else if (!strcmp(what, "bmremove")) {        /* 加两个书签，再移除第一个 */
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, in);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_save(a);
        }
        if (frame == 8) afe_bookmarks_remove(a, 0);
    } else return false;
    return true;
}
