#include "internal.h"
#include "../../src/photos/photos.h"

/* 自测打印用：矩形写成 "x y w h" */
static void print_rect(const char *name, cui_rect r) { printf("SET %s=%.0f %.0f %.0f %.0f\n", name, r.x, r.y, r.w, r.h); }
/* 自测的转储（AFE_DUMP_VIEW）：当前视图、后台任务、设置……的快照，一行一项，给 selftest.sh 核对。
 * 平时在场景走到点、后台任务都跑完的那一帧打（见 afe_selftest_step 开头）；到了帧数上限还没打上的时候
 * main.c 临走前也打一份，别让自测拿到一手空（机器特别忙时启动时检测终端的那个任务会拖过帧数上限）*/
void selftest_dump(afe_app *a, uint64_t frame) {
    afe_pane *p = afe_active(a);
    printf("VIEW %d %.3f %.3f %.3f %.3f\n", p->dir.view_count, p->dir.load_ms,
           a->status.frame_ms_avg, a->status.frame_ms_max, a->status.frame_ms_max_steady);
    for (int r = 0; r < p->dir.view_count && r < 500; r++) {
        int i = p->dir.view[r];
        printf("%s%s\n", p->sel.flags[i] ? "* " : "", afe_entry_name(&p->dir, i));
    }
    for (afe_job *j = a->jobs; j; j = j->app_next) {
        uint64_t db = 0, tb = 0;
        int di = 0, ti = 0;
        bool measured = false;
        afe_job_read(j, &db, &tb, &di, &ti, &measured);
        printf("JOB %s | %llu / %llu 字节 | %d / %d 项 | %s\n", j->title,
               (unsigned long long)db, (unsigned long long)tb, di, ti, measured ? "已统计" : "统计中");
    }
    afe_tasks_dump(a);             /* SET tasks… / TASK / HIST 行：任务管理器的快照和历史 */
    for (int i = 0; i < a->bookmarks.count; i++) printf("BM %s\n", a->bookmarks.items[i].path);
    for (int i = 0; i < a->bookmarks.count; i++) printf("BMN %d %s\n", i, a->bookmarks.items[i].name);   /* 自己起的名字，没起的是空的 */
    /* 收藏夹的管理窗口（bmgr* 场景）：开没开、选中的是第几个、列出来的是第几个（按顺序，空格隔开）、
     * 名字、路径两栏里的字，路径那一栏的报错，搜索框里的字，标成「不在了」的是第几个、还有几个没看过，
     * 上一帧画出来几行，AFE_SELFTEST_PICK 里还剩几个没用 */
    printf("SET bm_open=%d\n", a->bookmarks.manager.open ? 1 : 0);
    printf("SET bm_sel=%d\n", a->bookmarks.manager.sel);
    {
        char line[AFE_BOOKMARKS_MAX * 4];
        size_t used = 0;
        line[0] = 0;
        for (int i = 0; i < a->bookmarks.manager.shown_n && used < sizeof line; i++)
            used += (size_t)snprintf(line + used, sizeof line - used, "%s%d", i ? " " : "", a->bookmarks.manager.shown[i]);
        printf("SET bm_shown=%s\n", line);
        used = 0; line[0] = 0;
        int unknown = 0, rows = 0;
        for (int i = 0; i < a->bookmarks.count && used < sizeof line; i++) {
            if (!((a->bookmarks.manager.checked >> i) & 1u)) unknown++;
            else if (!((a->bookmarks.manager.exists >> i) & 1u)) used += (size_t)snprintf(line + used, sizeof line - used, "%s%d", used ? " " : "", i);
            rows += a->bookmarks.manager.dbg_rows[i].h > 0;
        }
        printf("SET bm_gone=%s\n", line);
        printf("SET bm_unknown=%d\n", unknown);
        printf("SET bm_rows=%d\n", rows);
    }
    printf("SET bm_name=%s\n", a->bookmarks.manager.edit_name);
    printf("SET bm_path=%s\n", a->bookmarks.manager.edit_path);
    printf("SET bm_err=%s\n", a->bookmarks.manager.path_err);
    printf("SET bm_search=%s\n", a->bookmarks.manager.search);
    printf("SET bm_picks=%d\n", a->bookmarks.manager.dbg_pick_todo);
    printf("SET bm_checks=%d\n", a->bookmarks.manager.checks);   /* 这个进程里一共看过几回它们在不在 */
    /* 每一项的权限（exec*、sortmode 场景）：视图里的顺序，一项是 名字:权限:ls -l 那一串:带不带执行位。
     * 权限是 chmod 的写法（755、644，带 setuid 这些位的四位），指向的东西读不到的替身是「—」。
     * execbadge：看得见的头一个可执行文件，它的「可执行」徽标上一帧画出来没有；
     * cols：列表视图画了哪几列（位号同 afe_sort_key，窄窗口里会收起几列）；sort：按哪一列排、降不降序 */
    printf("SET modes=");
    for (int r = 0; r < p->dir.view_count && r < 500; r++) {
        int i = p->dir.view[r];
        char mode[16], rwx[12];
        afe_fmt_mode(p->dir.items[i].mode, mode, sizeof mode);
        afe_mode_string(p->dir.items[i].mode, rwx);
        printf("%s%s:%s:%s:%d", r ? " " : "", afe_entry_name(&p->dir, i), mode,
               p->dir.items[i].mode ? rwx : "-", p->dir.items[i].is_exec ? 1 : 0);
    }
    printf("\n");
    printf("SET execbadge=%d\n", a->test.exec.h > 0 ? 1 : 0);
    printf("SET cols=%u\n", a->test.list_cols);
    printf("SET list_order=");
    for (int i = 0; i < AFE_SORT_COUNT; i++) printf("%s%d", i ? "," : "", a->test.list_order[i]);
    printf("\nSET list_insert=%d\n", a->test.list_insert);
    printf("SET list_drag=%d\n", a->test.list_drag);
    printf("SET list_hdrs=");
    for (int i = 0; i < AFE_SORT_COUNT; i++)
        printf("%s%.0f,%.0f,%.0f,%.0f", i ? "|" : "", a->test.list_hdr[i].x,
               a->test.list_hdr[i].y, a->test.list_hdr[i].w, a->test.list_hdr[i].h);
    printf("\n");
    printf("SET sort=%d %d\n", (int)p->sort, p->sort_desc ? 1 : 0);
    /* 所在子目录：视图里每一项的「名字:相对路径:层数」。路径是读目录时就算好的，界面只读指针 */
    printf("SET subdirs=");
    for (int r = 0; r < p->dir.view_count && r < 500; r++) {
        int i = p->dir.view[r];
        printf("%s%s:%s:%d", r ? " " : "", afe_entry_name(&p->dir, i),
               afe_entry_subdir(&p->dir, i), afe_entry_depth(&p->dir, i));
    }
    printf("\n");
    /* 外观（theme*、accent* 场景）：设置里选的是哪种明暗（system / light / dark）、界面此刻是不是深色（1 / 0）；
     * 现在用的主题色，竖线隔开三栏：CUI 给它起的名字、设置里代表它的色块画的颜色、界面上实际用的颜色（rrggbb）——
     * 对比默认主题色的色块和界面实际配色。 */
    if (a->ui) {                     /* 每一帧开头都记下了当帧的上下文；一帧都没画过就不打这两行 */
        cui_ctx *ui = a->ui;
        printf("SET theme=%s %d\n", afe_theme_mode_name(afe_theme_mode(a)), cui_get_theme_mode(ui) == CUI_THEME_DARK);
        cui_accent acc = cui_get_accent(ui);
        cui_color sw = afe_theme_swatch(ui, acc), used = cui_token_color(ui, CUI_TOKEN_ACCENT);
        printf("SET accent=%s|%02x%02x%02x|%02x%02x%02x\n", cui_accent_name(acc), sw.r, sw.g, sw.b, used.r, used.g, used.b);
        cui_color bg = cui_token_color(ui, CUI_TOKEN_BACKGROUND);
        printf("SET palette=%s|%02x%02x%02x\n", afe_theme_preset_label(a, afe_theme_preset(a)), bg.r, bg.g, bg.b);
        printf("SET themescan=%d|%d\n", a->theme.scan_truncated ? 1 : 0, a->theme.ext_n);
        cui_color surface = cui_token_color(ui, CUI_TOKEN_SURFACE);
        printf("SET surface=%02x%02x%02x\n", surface.r, surface.g, surface.b);
        print_rect("themeopen", a->test.theme_open);
        print_rect("themerescan", a->test.theme_rescan);
        print_rect("themedownload", a->test.theme_download);
        print_rect("aiskillsopen", a->test.ai_skills_open);
        print_rect("aiskillsrescan", a->test.ai_skills_rescan);
        print_rect("aiskillsdownload", a->test.ai_skills_download);
    }
    {
        bool dark = cui_get_theme_mode(a->ui) == CUI_THEME_DARK;
        int loaded = 0;
        for (int kind = 0; kind < AFE_ICON_KIND_COUNT; kind++)
            loaded += a->icons.images[kind][dark].tex ? 1 : 0;
        printf("SET iconpack=%s|%s|%d|%d|%d\n", a->icons.active_id[0] ? a->icons.active_id : "-",
               a->icons.active_missing ? "missing" : a->icons.active_default ? "default" : "pack",
               afe_icons_count(a), afe_icons_active_ready(a), loaded);
        printf("SET iconpacktruncated=%d\n", a->icons.scan_truncated ? 1 : 0);
        print_rect("iconpackrect", a->test.icon_pack);
        if (p->dir.view_count > 0) {
            const afe_entry *entry = &p->dir.items[p->dir.view[0]];
            printf("SET iconentry=%d|%d\n", afe_entry_pack_texture(a, entry) ? 1 : 0, entry->kind);
        }
    }
    {
        afe_fonts_state *f = &a->fonts;
        printf("SET font=%s|%s|%s|%d|%d|%d|%d|%d\n", f->selected, f->effective, f->source,
               f->embedded_loaded, f->local_active ? 1 : 0, f->local_has_icon ? 1 : 0,
               f->local_fallback_missing ? 1 : 0, f->local_fallback_load ? 1 : 0);
        printf("SET fontinstalled=%d\n", f->installed_count);
        printf("SET fontbodyfb=%d\n", f->body_fallbacks_attached ? 1 : 0);
        if (a->ui) {
            printf("SET fontglyph=%d%d%d|%d%d%d\n",
                   afe_fonts_glyph_visible(a, CUI_FONT_BODY, "\xee\x82\xa0"),
                   afe_fonts_glyph_visible(a, CUI_FONT_BODY, "\xe4\xb8\xad"),
                   afe_fonts_glyph_visible(a, CUI_FONT_BODY, "A"),
                   afe_fonts_glyph_visible(a, CUI_FONT_MONO, "\xee\x82\xa0"),
                   afe_fonts_glyph_visible(a, CUI_FONT_MONO, "\xe4\xb8\xad"),
                   afe_fonts_glyph_visible(a, CUI_FONT_MONO, "A"));
            print_rect("fontselect", a->test.font_select);
        }
    }
    printf("SET terminal=%s\n", afe_terminal_command(a));   /* 实际生效的命令 */
    printf("SET show_perf=%d\n", a->status.show_perf);
    printf("SET resident=%d\n", afe_resident_on(a));        /* 常驻状态栏开着没有 */
    printf("SET anim=%d\n", afe_anim_on(a));                /* 动画开着没有（默认关）*/
    printf("SET residentnat=%d\n", afe_native_test_resident_active());   /* 原生这头真的换过去了没有 */
    printf("SET winshown=%d\n", afe_native_window_visible());   /* 窗口显示着没有（常驻的 residentclose 场景要看）*/
    printf("SET policy=%d\n", afe_native_activation_policy());   /* 应用此刻的身份：0 Regular 1 Accessory（cmdh 场景要看）*/
    printf("SET cmdh_mid=%d|%d\n", a->test.cmdh_mid[0], a->test.cmdh_mid[1]);   /* cmdhshow：unhide 前那一刻（证明本进程里 hide 生效过）*/
    /* 「打开文件夹」的默认处理人（defapp、sysopen 场景）：现在系统把它交给谁（自测那头按记账
     * 回答，不真的查每台机器不一样的 LaunchServices）、设默认 / 恢复被调了几次和最后一次要设成谁、
     * 系统发来路径开标签被调了几次和最近一次的路径表（| 隔开）、调出主窗口被要了几次（自测里
     * 不真的显示）。dbg_defappbtn 是设置框里那个按钮上一帧的矩形 */
    printf("SET defapp=%s\n", afe_native_default_folder_app() ? "ours" : "finder");
    printf("SET defset=%d %s\n", a->test.defapp_calls, a->test.defapp_last[0] ? a->test.defapp_last : "-");
    printf("SET sysopen=%d %s\n", a->test.sysopen_calls, a->test.sysopen_last[0] ? a->test.sysopen_last : "-");
    printf("SET disk_auth=%d|%d|%d|%s|%d|%d\n", a->dialogs.disk_auth_open, (int)a->dialogs.disk_auth,
           (int)a->dialogs.disk_auth_kind, a->dialogs.disk_auth_path, a->dialogs.disk_auth_attempts,
           a->dialogs.disk_auth_error);
    printf("SET disk_auth_native=%d %s\n", a->test.disk_auth_calls,
           a->test.disk_auth_last[0] ? a->test.disk_auth_last : "-");
    printf("SET disk_auth_settings=%d\n", a->test.disk_settings_calls);
    printf("SET disk_settings_last=%s\n", a->test.disk_settings_last[0] ? a->test.disk_settings_last : "-");
    printf("SET disk_settings_log=%s\n", a->test.disk_settings_log[0] ? a->test.disk_settings_log : "-");
    printf("SET disk_auth_buttons=%d %d %d\n", a->test.disk_auth_copy.h > 0,
           a->test.disk_auth_settings.h > 0, a->test.disk_auth_retry.h > 0);
    printf("SET disk_auth_display=%s\n", a->test.disk_auth_display);
    printf("SET disk_auth_scope=%s\n", a->test.disk_auth_scope);
    /* 设置 →「权限」：六项状态（自测键名和界面文字）、原始错误码、未授权按钮上一帧的位置、
     * 「重新检测」按钮、探测任务启动/完成次数、启动失败有没有被观察到 */
    printf("SET perm_status=");
    for (int i = 0; i < AFE_PERM_COUNT; i++)
        printf("%s%s", i ? "|" : "", afe_perm_status_key(a->permissions.status[i]));
    printf("\n");
    printf("SET perm_text=");
    for (int i = 0; i < AFE_PERM_COUNT; i++)
        printf("%s%s", i ? "|" : "", afe_perm_status_label(a->permissions.status[i]));
    printf("\n");
    printf("SET perm_errors=");
    for (int i = 0; i < AFE_PERM_COUNT; i++)
        printf("%s%d", i ? "|" : "", a->permissions.error[i]);
    printf("\n");
    printf("SET perm_buttons=");
    for (int i = 0; i < AFE_PERM_COUNT; i++)
        printf("%s%d", i ? " " : "", a->test.perm_btn[i].h > 0 ? 1 : 0);
    printf("\n");
    print_rect("permrecheck", a->test.perm_recheck);
    printf("SET perm_probe=%d|%d\n", a->test.perm_probe_starts, a->test.perm_probe_runs);
    printf("SET perm_start_fail=%d\n", a->test.perm_start_fail_seen);
    printf("SET perm_cancel=%d|%d|%s|%d\n", a->permissions.job == NULL, a->permissions.runs,
           afe_perm_status_key(a->permissions.status[0]), a->permissions.error[0]);
    printf("SET perm_cancel_at=%d|%s|%d\n", a->test.perm_cancel_seen,
           afe_perm_status_key(a->test.perm_cancel_status), a->test.perm_cancel_error);
    printf("SET perm_done=%d\n", a->test.perm_done_calls);
    printf("SET showreq=%d\n", a->test.show_calls);
    if (a->test.set_defaultbtn.w > 0) print_rect("dbg_defappbtn", a->test.set_defaultbtn);
    printf("SET pane_loading=%d\n", p->loading);
    printf("SET watch=%ld\n", afe_watch_reload_count());   /* 文件监听（别的程序动文件夹）触发过几次重扫 */
    printf("SET watch_patch=%ld|%ld|%ld\n", afe_watch_patch_count(),
           afe_watch_fallback_count(), afe_watch_throttled_count());
    printf("SET watch_fallback_reason=%d\n", afe_watch_fallback_reason());
    if (a->test.resident.w > 0) print_rect("dbg_resident", a->test.resident);   /* 设置框里的「常驻系统状态栏」勾选框 */
    /* 运行状态（status* 场景）：状态栏右下角那个内存占用量画出来没有、「运行状态」小窗开着没有、
     * 问到的内存是多少（字节；-1 是问不到），还有小窗里那几行数，竖线隔开：读盘耗时、帧耗时、
     * 最近 60 帧里最慢的一帧、当前文件夹所在磁盘的可用空间（没有这项信息时最后一栏是 -1）*/
    printf("SET mempill=%d\n", a->test.status_pill.h > 0 ? 1 : 0);
    printf("SET status_open=%d\n", a->status.open);
    printf("SET mem=%lld\n", (long long)a->status.mem_bytes);
    printf("SET perf=%.3f|%.3f|%.3f|%lld\n", p->dir.load_ms, a->status.frame_ms_avg, a->status.frame_ms_max,
           p->dir.have_space ? (long long)p->dir.free_bytes : -1LL);
    /* 本程序自己的 CPU 占用（selfres、selfbusy 场景）：百分数乘 10 取整（-10 是还没量出来） */
    printf("SET self=%d\n", (int)(a->status.self_cpu < 0.0f ? -10.0f : a->status.self_cpu * 10.0f + 0.5f));
    const afe_conflicts *conflicts = afe_paste_conflicts(a);
    printf("SET paste_conflicts=%d %d %d\n", a->dialogs.conflict, conflicts ? conflicts->count : 0,
           conflicts ? conflicts->shown : 0);
    printf("SET internal_clip=%d %d %s\n", a->transfers.clip.cut, a->transfers.clip.count,
           a->transfers.clip.count ? a->transfers.clip.names[0] : "-");
    printf("SET transfer_total=%d\n", a->test.transfer_total_items);
    printf("SET settings_open=%d\n", a->dialogs.settings);
    printf("SET set_tab=%d\n", a->settings.tab);
    printf("SET pick=%d\n", a->test.pick > 0 ? a->test.pick - 1 : 0);
    printf("SET session_restore=%d\n", afe_session_restore_on(a));
    printf("SET tab_menu_open=%d\n", a->test.fg[0]);
    printf("SET tab_pick=%d\n", a->test.tabcolor);   /* 给标签页挑颜色：1 正在挑，2 选择框开着，4 这次运行里它开出来过 */
    /* 「前往文件夹」的对话框还开没开、里面是什么、上次回车时说了什么 */
    printf("SET goto_open=%d\n", a->dialogs.goto_open);
    printf("SET goto_err=%s\n", a->dialogs.goto_err);
    printf("SET goto_text=%s\n", a->dialogs.goto_text);
    /* 标签页右键菜单的级联菜单这一帧画出来没有（看它第一项的矩形）；bmname 是每个收藏显示的名字 */
    printf("SET jump=%d\n", a->test.fav[1].h > 0);
    /* 路径栏的分隔箭头菜单（pathmenu* 场景）：开没开（收起的淡出也算）、画了几项、哪一项标着当前（-1 没有） */
    printf("SET pathmenu=%d %d %d\n", a->test.pathmenu_open ? 1 : 0, a->test.pathitem_n, a->test.pathitem_checked);
    print_rect("pathmenu_rect", a->test.pathmenu_panel);
    print_rect("pathmenu_first", a->test.pathitem[0]);
    print_rect("pathmenu_last", a->test.pathitem_last);
    for (int i = 0; i < a->bookmarks.count; i++) {
        char label[AFE_NAME_MAX + 96];
        afe_bookmark_label(a, i, label, sizeof label);
        printf("SET bmname%d=%s\n", i, label);
    }
    /* 个人收藏里现在进侧栏的那几项，按顺序 */
    char fav[128];
    size_t used = 0;
    fav[0] = 0;
    for (int i = 0; i < afe_favorite_count; i++)
        if (afe_favorite_shown(a, i)) used += (size_t)snprintf(fav + used, sizeof fav - used, "%s%s", used ? "," : "", afe_favorites[i].id);
    printf("SET fav=%s\n", fav);
    printf("SET blankmenu=%d\n", a->test.menu[0].h > 0);         /* 空白处的右键菜单这一帧画出来没有 */
    printf("SET view=%d\n", (int)p->view);                      /* 0 列表，1 图标，2 缩略图，3 照片，4 多栏 */
    printf("SET col_count=%d\n", p->col_count);
    printf("SET col_trail=");
    for (int i = 0; i < p->col_count; i++) printf("%s|", p->cols[i].dir.path);
    printf("%s\n", p->dir.path);
    printf("SET col_widths=");
    for (int i = 0; i < p->col_count; i++) printf("%s%d", i ? "|" : "", (int)(p->cols[i].width + 0.5f));
    printf("\n");
    printf("SET thumb=%d %d %d\n", a->images.count, a->images.queue.count, afe_thumb_active(a));   /* 缓存里几张、还排着几张、正在解几张 */
    {
        afe_thumb_cache_stats tc;
        afe_thumb_cache_snapshot(&a->images.disk_cache, &tc);
        printf("SET thumbcache=lookups:%llu hits:%llu misses:%llu corrupt:%llu io_errors:%llu "
               "writes:%llu write_bytes:%llu write_errors:%llu evictions:%llu expired:%llu "
               "bytes:%llu entries:%llu limit_bytes:%llu max_days:%d max_entries:%d disabled:%d\n",
               (unsigned long long)tc.lookups, (unsigned long long)tc.hits,
               (unsigned long long)tc.misses, (unsigned long long)tc.corrupt,
               (unsigned long long)tc.io_errors, (unsigned long long)tc.writes,
               (unsigned long long)tc.write_bytes, (unsigned long long)tc.write_errors,
               (unsigned long long)tc.evictions, (unsigned long long)tc.expired,
               (unsigned long long)tc.bytes, (unsigned long long)tc.entries,
               (unsigned long long)tc.limit_bytes, tc.max_days, tc.max_entries,
               tc.disabled ? 1 : 0);
    }
    printf("SET thumbcell=%.0f %.0f\n", a->test.thumb.w, a->test.thumb.h);   /* 缩略图视图头一个格子的大小 */
    {
        int known = 0, images = 0;
        const afe_pane *dp = p;
        for (int i = 0; i < dp->dir.count; i++)
            if (dp->dir.items[i].kind == AFE_KIND_IMAGE) {
                images++;
                if (dp->photos && i < dp->photos->count && dp->photos->sizes[i].w) known++;
            }
        printf("SET photo=%d %d\n", known, images);            /* 尺寸扫出来几张 / 一共有几张图片 */
        printf("SET photocell=%.0f %.0f\n", a->test.photo.w, a->test.photo.h);   /* 照片视图头一张照片的大小 */
    }
    printf("SET key0=%d key1=%d\n", a->test.key[0], a->test.key[1]);  /* ⌘ 键被谁接走了（nkey 场景）*/
    /* 图标/缩略图视图方向键（gridkeys 场景）：列数|↓ 后|↑ 后|→ 后|行尾 → 后|Shift+↓ 选中数|Shift+↓ 后|
     * 清空后两次 Shift+→ 的选中数|光标行 */
    printf("SET gridkeys=%d|%d|%d|%d|%d|%d|%d|%d|%d\n", a->test.gridkeys[0], a->test.gridkeys[1], a->test.gridkeys[2],
           a->test.gridkeys[3], a->test.gridkeys[4], a->test.gridkeys[5], a->test.gridkeys[6],
           a->test.gridkeys[7], a->test.gridkeys[8]);
    printf("SET filtermenu=%d\n", a->test.filter_menu ? 1 : 0);
    printf("SET filterpicked=%d\n", a->test.filter_picked);
    printf("SET filter=%d %d %d %d\n", p->filter.type, p->filter.size, p->filter.date, a->filter.open);
    printf("SET sidebar=%d %.0f\n", a->sidebar.hidden, a->filearea.x);
    print_rect("filearea", a->filearea);
    {
        printf("SET sidebarwidth=%d %.0f %.0f\n", a->sidebar.width > 0, a->sidebar.width,
               a->sidebar.hidden ? 0.0f : (a->test.list.w > 0 ? 1.0f : 0.0f));
    }
    printf("SET nmenu=%d\n", a->menu.native);                        /* 屏幕顶上的系统菜单栏建出来了没有 */
    /* 没有标题栏的窗口：红黄绿按钮占的那块地方（没有就是 none），标题栏那一行和里面三个控件上一帧的矩形，
     * 以及那一行上几个地方按鼠标算不算空白处（titlehit 场景写进 dbg_title）*/
    {
        cui_rect l;
        if (afe_native_lights(&l)) print_rect("lights", l);
        else printf("SET lights=none\n");
        print_rect("title", a->title.row);
        print_rect("ttools", a->title.tools);
        print_rect("tsearch", a->title.search);
        print_rect("tgear", a->title.gear);
        printf("SET thits=%d\n", a->test.title);
    }
    /* 框选：上一帧看得见的行、选了几项、矩形正在不在画、矩形的形状；
     * 多选以后右键：「重命名」点没点得出对话框、在访达中显示的那条命令带了几个参数 */
    printf("SET vis=%d %d\n", p->vis_first, p->vis_last);
    printf("SET sel=%d\n", p->sel.count);
    printf("SET ctrl=%d\n", afe_native_test_ctrl_taken());        /* ⌃ 点被截下来几次（按下、松开各算一次）*/
    printf("SET menuseen=%d\n", a->test.menu_seen ? 1 : 0);                     /* modclick：这中间右键菜单开过没有 */
    printf("SET mq=%d\n", a->mq.active ? 1 : 0);
    print_rect("mqrect", a->mq.rect);
    /* 打开方式：右键菜单里「打开方式 ›」开没开、这一帧画出来没有、列了哪些应用（OW 行，头一行是「打开」
     * 会用的那个）；OWRULE 行是设置里的规则（扩展名 应用）；设置框那一栏里的内容；
     * 自测里启动命令只记参数不真的启动：launches 是几次，args0 / args1 是头一次和最近一次的参数 */
    printf("SET owopen=%d\n", a->ow.open ? 1 : 0);
    printf("SET owshown=%d\n", a->test.ow[0].rect.h > 0 ? 1 : 0);
    printf("SET owlist=%d\n", a->test.ow_count);
    printf("SET owtextedit=%d\n", a->test.ow_textedit ? 1 : 0);
    for (int i = 0; i < a->test.ow_count && i < 12; i++) printf("OW %d %s\n", i, a->test.ow[i].path);
    for (int i = 0; i < afe_open_rule_count(a); i++) {
        char ext[40], app[AFE_PATH_MAX];
        if (afe_open_rule_at(a, i, ext, sizeof ext, app, sizeof app)) printf("OWRULE %s %s\n", ext, app);
    }
    printf("SET owext=%s\n", a->ow.ext);
    printf("SET owerr=%s\n", a->ow.err);
    printf("SET owsel=%d\n", a->ow.sel);
    printf("SET owselpath=%s\n", a->test.ow_sel_path);
    printf("SET owfirst=%s\n", a->test.ow_first_path);
    printf("SET owinst=%d\n", a->ow.installed_count);
    printf("SET launches=%d\n", a->test.launches);
    printf("SET args0=%s\n", a->test.args[0]);
    printf("SET args1=%s\n", a->test.args[1]);
    printf("SET ctx=%d\n", (uint64_t)frame <= a->menu.open_frame + 1 ? 1 : 0);   /* 行的右键菜单此刻开没开（上一帧还画着就是开着）*/
    /* 属性面板（prop* 场景）：开没开、说的是哪个文件夹；基本信息（读到没有|权限位|所有者|群组|直接包含几项|
     * 隐藏|锁着|创建时间|修改时间|读不了时的 errno|是不是替身|替身指向哪里）；大小（状态|字节|磁盘占用|文件数|文件夹数|没读到的|
     * 最近这一次是不是被叫停的|它看了几项）；量的几个数（这一趟统计用了多久|期间界面出了多少帧|最慢的一帧|
     * 从叫停到工作线程收手隔了多久）*/
    printf("SET props=%d\n", a->dialogs.props);
    printf("SET about_open=%d\n", a->dialogs.about);
    printf("SET about_version=%s\n", afe_native_app_version());
    printf("SET prop_path=%s\n", a->props.path);
    printf("SET prop_info=%d|%o|%s|%s|%d|%d|%d|%lld|%lld|%d|%d|%s|%llu|%d\n", a->props.state, (unsigned)(a->props.info.mode & 07777),
           a->props.info.owner, a->props.info.group, a->props.info.direct, a->props.info.hidden ? 1 : 0,
           a->props.info.locked ? 1 : 0, (long long)a->props.info.birth, (long long)a->props.info.mtime, a->props.info.err,
           a->props.info.is_link ? 1 : 0, a->props.info.target,
           (unsigned long long)a->props.info.size, a->props.info.is_dir ? 1 : 0);
    printf("SET prop_size=%d|%llu|%llu|%d|%d|%d|%d|%d\n", a->props.size_state,
           (unsigned long long)a->props.size.bytes, (unsigned long long)a->props.size.disk, a->props.size.files,
           a->props.size.dirs, a->props.size.unreadable, a->props.dbg_stopped, a->props.dbg_seen);
    printf("SET prop_meas=%.0f|%d|%.3f|%.1f\n", a->test.props_scan_ms, a->test.props_scan_frames,
           a->test.props_scan_peak_ms, a->props.dbg_stop_ms);
    /* 闲时占用索引（usage* 场景）：开关、任务状态、最近一次扫描 opendir / 命中跳过的次数、
     * 索引条数、默认根的 meta（有没有|上次完整遍历|字节|磁盘|不完整）、面板视图（级数|状态|行数|路径|
     * 第一行的名字和磁盘占用） */
    printf("SET usage_enabled=%d\n", afe_usage_enabled(a));
    printf("SET usage_state=%d\n", a->usage.job_kind);
    printf("SET usage_scans=%d\n", a->usage.dbg_scans);
    printf("SET usage_manual_cancel=%d\n", a->usage.dbg_manual_cancel);
    printf("SET usage_refresh_open=%d\n", a->usage.dbg_refresh_open_calls);
    printf("SET usage_refresh_ready=%d|%d|%d|%d\n", a->dialogs.usage,
           a->usage.view_state, a->usage.tree_count, a->usage.dbg_scans);
    printf("SET usage_refresh_phase=%llu\n", (unsigned long long)frame);
    printf("SET usage_refresh_checks=%d\n", a->usage.dbg_workspace_checks);
    printf("SET usage_refresh_state=%d|%d|%d\n", a->usage.job_kind, a->usage.refreshing ? 1 : 0,
           a->usage.refresh_node);
    printf("SET usage_partial=%d|%d|%d|%.3f|%.3f|%.3f|%.3f|%llu|%llu|%.3f|%.3f|%.3f|%.3f\n",
           a->usage.dbg_partial_updated, a->usage.dbg_partial_scanned,
           a->usage.dbg_partial_records, a->usage.dbg_partial_scan_ms,
           a->usage.dbg_partial_compact_ms, a->usage.dbg_partial_load_ms,
           a->usage.dbg_partial_total_ms, (unsigned long long)a->usage.dbg_partial_bytes,
           (unsigned long long)a->usage.dbg_partial_load_bytes,
           a->usage.dbg_partial_write_ms, a->usage.dbg_partial_read_ms,
           a->usage.dbg_partial_merge_ms, a->usage.dbg_delta_pending ? 1.0 : 0.0);
    printf("SET usage_full=%d|%.3f|%.3f|%llu|%.3f|%llu|%.3f|%llu\n",
           a->usage.dbg_full_records, a->usage.dbg_full_scan_ms,
           a->usage.dbg_full_load_ms, (unsigned long long)a->usage.dbg_full_load_bytes,
           a->usage.dbg_full_write_ms, (unsigned long long)a->usage.dbg_full_write_bytes,
           a->usage.dbg_full_compact_ms, (unsigned long long)a->usage.dbg_full_compact_bytes);
    printf("SET usage_delta_pending=%d\n", a->usage.dbg_delta_pending);
    printf("SET usage_delta_limit=%llu|%d|%d\n",
           (unsigned long long)a->usage.dbg_delta_bytes, a->usage.dbg_delta_ops,
           a->usage.dbg_delta_compacted);
    printf("SET usage_compacts=%d\n", a->usage.dbg_compacts);
    printf("SET usage_scan=%d|%d|%d|%d\n", a->usage.dbg_open_calls, a->usage.dbg_skip_calls,
           a->usage.dbg_records, a->usage.dbg_finished);
    printf("SET usage_meta=%d|%lld|%llu|%llu|%d|%d\n", a->usage.meta.present ? 1 : 0,
           (long long)a->usage.meta.last_complete, (unsigned long long)a->usage.meta.bytes,
           (unsigned long long)a->usage.meta.disk, a->usage.meta.incomplete ? 1 : 0,
           a->usage.meta.dirty ? 1 : 0);
    printf("SET usage_panel=%d|%d|%d|%d|%s\n", a->dialogs.usage ? 1 : 0, a->usage.level,
           a->usage.view_state, a->usage.row_count, a->usage.path);
    if (a->usage.row_count > 0)
        printf("SET usage_top=%s|%llu\n", a->usage.rows[0].name, (unsigned long long)a->usage.rows[0].disk);
    printf("SET usage_meta_view=%d|%lld|%llu|%llu|%d|%d\n", a->usage.view_meta.present ? 1 : 0,
           (long long)a->usage.view_meta.last_complete, (unsigned long long)a->usage.view_meta.bytes,
           (unsigned long long)a->usage.view_meta.disk, a->usage.view_meta.stale ? 1 : 0,
           a->usage.view_meta.dirty ? 1 : 0);
    printf("SET usage_root=%s\n", a->usage.root);
    printf("SET usage_missing=%d\n", a->usage.tree_index_missing ? 1 : 0);
    printf("SET usage_tree_incomplete=%d\n", a->usage.tree_incomplete ? 1 : 0);
    printf("SET usage_view_incomplete=%d\n", a->usage.view_meta.incomplete ? 1 : 0);
    printf("SET usage_start_disabled=%d\n", a->usage.dbg_start_disabled);
    printf("SET usage_truncated=%d\n", a->usage.tree_truncated ? 1 : 0);
    printf("SET usage_meta_dirty=%d\n", a->usage.view_meta.dirty ? 1 : 0);
    printf("SET usage_tree=%d|%d|%d\n", a->usage.tree_count, a->usage.tree_depth,
           a->usage.dbg_tree_match);
    printf("SET usage_view=%d|%d|%s\n", a->usage.view_mode, a->usage.filter, a->usage.search);
    {
        char path[AFE_PATH_MAX] = "";
        afe_usage_node_path(a, a->usage.sel_node, path, sizeof path);
        printf("SET usage_sel=%d|%s\n", a->usage.sel_node, path);
    }
    printf("SET usage_tiles=%d\n", a->usage.dbg_treemap_tiles);
    printf("SET usage_picks=%d|%llu|%llu\n", a->usage.pick_count,
           (unsigned long long)a->usage.pick_bytes, (unsigned long long)a->usage.pick_disk);
    printf("SET usage_trash=%d|%d\n", a->usage.dbg_trash_ok, a->usage.dbg_trash_failed);
    printf("SET usage_debug=%d|%d|%d\n", a->usage.dbg_filter_match, a->usage.dbg_search_match,
           a->usage.dbg_protected_blocked);
    printf("SET usage_cols=%d|%d|%d\n", a->usage.col_count, a->usage.col_stack[0],
           a->usage.col_stack[1]);
    printf("SET usage_checks=%d\n", a->usage.dbg_workspace_checks);
    print_rect("usage_toolbar", a->test.usage_toolbar);
    print_rect("usage_filter", a->test.usage_filter);
    print_rect("usage_status", a->test.usage_status);
    print_rect("usage_capacity", a->test.usage_capacity);
    print_rect("usage_search", a->test.usage_search);
    print_rect("usage_search_icon", a->test.usage_search_icon);
    print_rect("usage_view_icon0", a->test.usage_view_icon[0]);
    print_rect("usage_view_icon1", a->test.usage_view_icon[1]);
    print_rect("usage_category_button", a->test.usage_category_button);
    print_rect("usage_menu_item_rect", a->test.usage_menu_item_rect);
    printf("SET usage_ui=%d|%d|%d|%d|%d|%d|%d|%d|%d\n", a->test.usage_search_focus,
           a->test.usage_view_icons, a->test.usage_cat_compact,
           a->test.usage_status_compact, a->test.usage_crumbs,
           a->test.usage_search_click, a->test.usage_search_k,
           a->test.usage_search_f, a->test.usage_cat_keyboard);
    printf("SET usage_cat_full=%d\n", a->test.usage_cat_full);
    printf("SET usage_menu_close=%d|%d|%d|%d|%d|%d\n", a->test.usage_cat_popover,
           a->test.usage_vol_popover, a->test.usage_cat_selected,
           a->test.usage_vol_selected,
           a->test.usage_cat_trigger_focus, a->test.usage_vol_trigger_focus);
    {
        afe_global_search *g = &a->globalsearch;
        int entries = 0;
        for (int i = 0; i < g->root_count; i++)
            if (g->db[i]) entries += (int)afe_index_entry_count(g->db[i]);
        printf("SET index=%d|%d|%d|%d|%d|%d|%d\n", g->enabled ? 1 : 0, g->root_count,
               entries, g->result_count, g->job_kind, g->need_rebuild ? 1 : 0,
               g->stat_dropped > 0 ? 1 : 0);
        printf("SET index_scope=%d|%s\n", g->scope, g->query);
        printf("SET index_debug=%d|%d|%d|%d|%d\n", g->dbg_jobs, g->dbg_cancelled,
               g->dbg_queries, g->dbg_results, g->dbg_corrupt);
        printf("SET index_power=%d|%d|%llu|%d|%llu\n", g->dbg_power_blocked, g->dbg_idle_blocked,
               (unsigned long long)g->stat_updates, g->dirty_count,
               (unsigned long long)g->stat_rebuilds);
        printf("SET index_rootmatch=%d|%d\n",
               afe_global_search_root_indexed(a, "/Users/afe-probe"),
               afe_global_search_root_indexed(a, "/Usersafe"));
        printf("SET index_rootprobe=%d|%d|%d\n", g->dbg_root_slash, g->dbg_root_users,
               g->dbg_root_usersafe);
        printf("SET index_meta=%d|%d|%d|%lld|%llu\n",
               g->root_count ? g->roots[0].meta.present : 0,
               g->root_count ? g->roots[0].meta.incomplete : 0,
               g->root_count ? g->roots[0].loaded : 0,
               (long long)(g->root_count ? g->roots[0].meta.last_full_sec : 0),
               (unsigned long long)(g->root_count ? g->roots[0].meta.entries : 0));
        if (g->root_count) printf("SET index_root=%s\n", g->roots[0].path);
        printf("SET index_uiquit=%d|%d\n", g->dbg_uiquit_kept, g->exclude_count);
        printf("SET index_file_set=%d\n", g->dbg_file_set);
        printf("SET index_trunc=%d|%llu\n", g->dbg_trunc_disk_ok,
               (unsigned long long)g->dbg_trunc_disk_entries);
        printf("SET index_truncprep=%d\n", g->dbg_trunc_prep);
        printf("SET index_excluderebuild=%d\n", g->dbg_exclude_rebuild);
        printf("SET index_setfail=%d\n", g->dbg_settings_fail);
        printf("SET index_settings=%d|%d|%d\n", g->auto_rebuild ? 1 : 0,
               g->idle_sec, g->stale_days);
        printf("SET index_flow=%d|%d|%d|%d|%d|%d\n", g->dbg_jobs, g->dbg_done,
               g->dbg_cancelled, g->test_save_ready, g->test_save_done, g->dbg_save_acted);
        printf("SET index_watch=%d\n", g->dbg_watch_attempts);
        printf("SET index_identity=%d\n", g->dbg_identity_ok);
        printf("SET index_restore=%d\n", g->dbg_restore_safe);
        printf("SET index_disable=%d\n", g->dbg_disable_kept);
        printf("SET index_release=%d|%d|%d|%d\n", g->dbg_release_disk,
               g->dbg_release_pending, g->dbg_release_start, g->dbg_release_recovered);
        printf("SET index_watchsave=%d\n", g->dbg_watchsave);
        printf("SET index_watchsave_restart=%d\n", g->dbg_watchsave_restart);
        if (g->root_count) {
            afe_index_meta dm;
            afe_index_status ds = afe_index_read_meta(g->roots[0].file, &dm);
            printf("SET index_disk=%d|%d|%llu\n", ds == AFE_INDEX_OK && dm.present ? 1 : 0,
                   dm.incomplete ? 1 : 0, (unsigned long long)dm.entries);
        }
        if (g->result_count > 0) printf("SET index_first=%s|%s\n", afe_index_result_name(&g->results[0]), g->results[0].path);
    }
    printf("SET rename_open=%d\n", a->dialogs.rename);
    printf("SET rename_target=%s\n", a->dialogs.target);
    printf("SET rename_text=%s\n", a->dialogs.text);
    printf("SET rename_conflict=%d %d %d\n", a->dialogs.rename_conflict,
           !a->dialogs.rename_conflict ? 0 :
           a->dialogs.rename_check.kind == AFE_CHECK_TARGET_EXISTS ? 1 :
           a->dialogs.rename_check.kind == AFE_CHECK_TARGET_UNWRITABLE ? 2 :
           a->dialogs.rename_check.kind == AFE_CHECK_CROSS_VOLUME ? 3 : 0,
           a->dialogs.rename_conflict && a->dialogs.rename_check.replaceable ? 1 : 0);
    printf("SET ai_disk=%s\n", a->test.ai_disk);
    printf("SET ql_delete_open=%d\n", a->dialogs.ql_delete);   /* 快速预览里 ⌥⌘⌫ 弹出来的确认框 */
    printf("SET dbg_eject_n=%d\n", a->test.eject_before_click);
    printf("SET dbg_imgready=%d\n", a->test.img_click_at);   /* 双击图片场景：贴图哪一帧就绪（0=点击窗口内一直没就绪）*/
    printf("SET owiconjobs=%d\n", a->ow.icon_jobs);
    printf("SET owiconloaded=%d\n", a->ow.icon_loaded);
    printf("SET owiconfailed=%d\n", a->ow.icon_failed);
    printf("SET owicondenied=%d\n", a->ow.icon_denied);
    printf("SET owiconreplaced=%d\n", a->ow.icon_evicted);
    printf("SET owiconretries=%d\n", a->ow.icon_retries);
    printf("SET owiconlive=%d\n", a->ow.icon_live);
    printf("SET owicontextedit=%d\n", a->test.ow_textedit_icon ? 1 : 0);
    printf("SET owicontexteditpaint=%d\n", a->test.ow_textedit_paint ? 1 : 0);
    printf("SET owicontexteditloads=%d\n", a->test.ow_textedit_loads);
    printf("SET owfirsticon=%d\n", a->test.ow_first_icon);
    printf("SET reveal=%d\n", a->test.argv);
    if (getenv("AFE_DUMP_MENU")) afe_native_menu_dump();        /* NMENU 行：系统菜单栏里此刻有什么 */
    /* QL <开没开> <面板里是什么> <项目名> <贴图宽> <贴图高> <第几页> <共几页> <行数> <文件夹列了几项> <抽查值> <缩放×1000> */
    printf("QL %d %s %s %d %d %d %d %d %d %d %d\n", a->ql.open, afe_ql_mode_name(a->ql.mode), afe_ql_name(&a->ql),
           a->ql.tex_w, a->ql.tex_h, a->ql.page, a->ql.pages_total, a->ql.line_count, a->ql.shown, a->test.q,
           (int)(a->ql.zoom * 1000.0f));
    /* TAB <序号> <是不是开着的 0/1> <锁没锁 0/1> <颜色序号> <文件夹> */
    for (int i = 0; i < a->browser.count; i++)
        printf("TAB %d %d %d %d %s\n", i, i == a->browser.active, a->browser.tabs[i].locked, a->browser.tabs[i].color,
               a->browser.tabs[i].dir.path);
    /* <序号> <名字> <bundle id> <装没装> <命令里带着自己的 bundle id> */
    for (int i = 0; i < afe_terminal_count; i++)
        printf("TERM %d %s %s %d %d\n", i, afe_terminals[i].label, afe_terminals[i].bundle,
               (a->terminal.found & (1u << i)) != 0,
               strstr(afe_terminals[i].command, afe_terminals[i].bundle) != NULL);
    if (a->notice.text[0]) printf("NOTE %s\n", a->notice.text);
    if (a->ext_update)
        printf("SET extupdate=%d|%d|%s\nSET extupdatestate=%d\n",
               afe_ext_update_is_theme(a->ext_update) ? 1 : 0,
               afe_ext_update_running(a->ext_update) ? 1 : 0, afe_ext_update_error(a->ext_update),
               (int)afe_ext_update_state_of(a->ext_update));
    if (a->ext_update)
        printf("SET extupdateversion=%s|%s\nSET extupdatesource=%s\nSET extupdateasset=%s\n"
               "SET extupdatesha=%s\nSET extupdatebackup=%s\nSET extupdateverified=%d\n",
               afe_ext_update_current_version(a->ext_update), afe_ext_update_target_version(a->ext_update),
               afe_ext_update_source(a->ext_update), afe_ext_update_asset(a->ext_update),
               afe_ext_update_sha256(a->ext_update), afe_ext_update_backup(a->ext_update),
               afe_ext_update_verified(a->ext_update) ? 1 : 0);
#ifdef AFE_ENABLE_AI
    afe_ai_dump(a);                /* SET ai… 和 AIOP 行（密钥只说有没有、多长，不打印本身）*/
#endif
    fflush(stdout);
}
