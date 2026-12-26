/*
 * ui_quicklook.c —— 快速预览的自绘面板（仅 macOS 以外的平台；macOS 用系统自带的那一个，
 * native_mac.m 接的 QLPreviewPanel，这里什么都不画）
 *
 * 面板是一个对话框：开着的时候别的输入都进不来，按键在 afe_quicklook_keys 里处理。
 * 最上面一行是项目名和几样操作（缩放、翻页、关闭），中间按类型画：
 *   图片、PDF  一张贴图，可以缩放拖动。这是自己用画布画的：CUI 自带的图片查看器会抢
 *              键盘焦点，方向键就成了挪图片，和"换一项"冲突
 *   文本      虚拟列表，一帧只建看得见的那二三十行，几十万行的日志也不卡
 *   文件夹    里面有什么，一行放几个，也是虚拟列表
 *   别的      信息卡
 *
 * 缩放和平滑移动都是朝着目标一点一点靠近的，没到位的时候约下一帧，到位就停，
 * 不会一直重画。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/native.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define QL_W        760.0f     /* 面板多宽 */
#define QL_ROW_H     22.0f     /* 文本一行多高 */
#define QL_CELL_MIN 128.0f     /* 文件夹网格一格至少多宽；多出来的宽度大家平分 */
#define QL_CELL_H     84.0f
#define QL_LINE_BUF  2048      /* 一行最多画这么多字节 */

const char *afe_ql_mode_name(int mode) {
    switch (mode) {
    case AFE_QL_LOADING: return "loading";
    case AFE_QL_IMAGE:   return "image";
    case AFE_QL_PDF:     return "pdf";
    case AFE_QL_TEXT:    return "text";
    case AFE_QL_FOLDER:  return "folder";
    case AFE_QL_INFO:    return "info";
    case AFE_QL_FAILED:  return "failed";
    default:             return "closed";
    }
}

/* ------------------------------------------------------------------ */
/* 居中的一句提示                                                      */
/* ------------------------------------------------------------------ */

static void message(cui_ctx *ui, const char *icon, const char *text, const char *detail) {
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
               .justify = CUI_JUSTIFY_CENTER, .gap = 8, .pad = 24) {
        if (icon) cui_icon(ui, icon, 36, cui_color_of(ui, CUI_COLOR_TEXT_MUTED));
        cui_text(ui, text, .size = 14, .color = CUI_COLOR_TEXT_SECONDARY);
        if (detail) cui_text(ui, detail, .size = 12, .color = CUI_COLOR_TEXT_MUTED, .align = CUI_TEXT_CENTER);
    }
}

/* ------------------------------------------------------------------ */
/* 图片、PDF：一张可以缩放拖动的贴图                                  */
/* ------------------------------------------------------------------ */

typedef struct {
    cui_texture tex;
    int w, h;
    float z, cx, cy;
    cui_id wheel;
    bool show;
} afe_ql_pic;

static void paint_picture(cui_ctx *ui, cui_rect rect, void *user) {
    const afe_ql_pic *d = user;
    if (d->show) {
        /* 图片上 (cx, cy) 那一点落在画面正中 */
        cui_rect r = { rect.x + rect.w * 0.5f - d->cx * d->z, rect.y + rect.h * 0.5f - d->cy * d->z, d->w * d->z, d->h * d->z };
        cui_draw_image(ui, d->tex, r, (cui_rect){ 0, 0, 1, 1 }, CUI_CORNERS(0), CUI_TRANSPARENT);
    }
    /* 边框画在画面里面：图片正好填满画面，不会被外框裁掉一条 */
    cui_draw_rect_border(ui, (cui_rect){ rect.x + 0.5f, rect.y + 0.5f, rect.w - 1, rect.h - 1 }, CUI_CORNERS(10),
                         CUI_TRANSPARENT, cui_color_of(ui, CUI_COLOR_BORDER_SUBTLE), 1);
    /* 这块画面上的滚轮归这里：既不放给底下的列表，也不让对话框跟着滚 */
    cui_wheel_region(ui, d->wheel, rect);
}

static struct {
    uint64_t gen;               /* 这些状态是属于哪个项目的；换了一个就重来 */
    bool drag;                  /* 正拖着画面 */
    double press_t;             /* 上一次按下的时间和位置：连着按两次是双击 */
    float press_x, press_y;
    float x0, y0, cx0, cy0;
    float last_x, last_y;       /* 上一帧指针：松手时把速度交给弹簧 */
    double last_move_t;
    float vx, vy;               /* 画面中心的速度（图片坐标/秒） */
    double last_t;
} s_pic;

static void spring_to(float *x, float *v, float target, float dt) {
    const float k = 180.0f, c = 26.8f;      /* 临界阻尼：默认不过冲 */
    int steps = (int)(dt / 0.008f) + 1;
    if (steps > 8) steps = 8;
    float h = dt / (float)steps;
    for (int i = 0; i < steps; i++) {
        float a = k * (target - *x) - c * *v;
        *v += a * h;
        *x += *v * h;
    }
}

/* 画面中心落在哪里：放大之后图片比画面大，就不让图片的边露出画面外；比画面小就居中 */
static float clamp_center(float c, float img, float view, float z) {
    float shown = view / z;
    if (shown >= img) return img * 0.5f;
    return AFE_MAX(shown * 0.5f, AFE_MIN(img - shown * 0.5f, c));
}

/* 缩放到 z_now 下的 z_new：鼠标指着的那一点（相对画面左上角）在图片上不动 */
static void zoom_at(afe_ql *q, float z_new, float z_now, float vw, float vh, cui_vec2 m) {
    float px = q->vcx + (m.x - vw * 0.5f) / z_now, py = q->vcy + (m.y - vh * 0.5f) / z_now;
    q->zoom = z_new;
    q->cx = px - (m.x - vw * 0.5f) / z_new;
    q->cy = py - (m.y - vh * 0.5f) / z_new;
}

static void picture(cui_ctx *ui, afe_app *a, bool pdf) {
    afe_ql *q = &a->ql;
    if (s_pic.gen != q->gen) {
        memset(&s_pic, 0, sizeof s_pic);
        s_pic.gen = q->gen;
    }
    float tw = (float)AFE_MAX(1, q->tex_w), th = (float)AFE_MAX(1, q->tex_h);
    cui_rect view = cui_get_rect(ui, cui_make_id(ui, "qlpic"));    /* 上一帧画面的大小 */
    if (view.w <= 0 || view.h <= 0) {
        /* 画面是这一帧才出现的，有多大下一帧才知道。先空着：不然按猜的尺寸算出缩放，
         * 下一帧再改回真实尺寸，会白白做一段动画、多画几十帧 */
        cui_id w0 = cui_make_id(ui, "qlwheel");
        afe_ql_pic empty = { 0, 0, 0, 0, 0, 0, w0, false };
        cui_canvas(ui, "qlpic", CUI_FILL, CUI_FILL, paint_picture, &empty, sizeof empty);
        return;
    }
    float vw = view.w, vh = view.h;
    float fit = AFE_MIN(vw / tw, vh / th);
    q->fit = fit;
    if (q->vzoom <= 0) {                       /* 刚换了一张图：从"整幅放下"开始 */
        q->vzoom = fit;
        q->vcx = q->cx = tw * 0.5f;
        q->vcy = q->cy = th * 0.5f;
    }
    float lo = AFE_MIN(fit, 1.0f), hi = AFE_MAX(16.0f, fit * 4);
    float z = q->zoom > 0 ? AFE_MAX(lo, AFE_MIN(hi, q->zoom)) : fit;

    /* 滚轮。PDF 上直接滚是翻页，按住 ⌘（触控板上双指捏合，系统会当成 ⌃滚轮）滚才是缩放 */
    cui_vec2 d;
    if (cui_wheel_take(ui, cui_make_id(ui, "qlwheel"), &d)) {
        cui_vec2 mouse = cui_mouse_pos(ui);
        cui_vec2 m = { mouse.x - view.x, mouse.y - view.y };
        bool pinch = (cui_key_mods(ui) & (CUI_MOD_PRIMARY | CUI_MOD_CTRL)) != 0;
        if (pdf && !pinch) afe_quicklook_page(a, q->page + (d.y > 0 ? -1 : 1));
        else zoom_at(q, AFE_MAX(lo, AFE_MIN(hi, q->vzoom * powf(1.2f, d.y))), q->vzoom, vw, vh, m);
    }

    /* 画布。按下了没有、拖到哪儿了，要等它建完才拿得到 */
    cui_id wheel = cui_make_id(ui, "qlwheel");
    afe_ql_pic pic = { q->tex, q->tex_w, q->tex_h, q->vzoom, q->vcx, q->vcy, wheel, q->tex != 0 };
    cui_canvas_result c = cui_canvas(ui, "qlpic", CUI_FILL, CUI_FILL, paint_picture, &pic, sizeof pic);
    if (a->test.enabled) a->test.ql = c.rect;

    /* 拖动：按住挪，图片跟着走 */
    cui_vec2 mp = cui_mouse_pos(ui);
    double now = cui_time(ui);
    if (cui_mouse_down(ui, CUI_MOUSE_LEFT) && c.pressed) {
        if (!s_pic.drag) {
            s_pic.drag = true;
            s_pic.x0 = mp.x;
            s_pic.y0 = mp.y;
            s_pic.cx0 = q->zoom > 0 ? q->cx : tw * 0.5f;
            s_pic.cy0 = q->zoom > 0 ? q->cy : th * 0.5f;
            s_pic.last_x = mp.x;
            s_pic.last_y = mp.y;
            s_pic.last_move_t = now;
            s_pic.vx = s_pic.vy = 0;
            /* 双击：整幅放下和原始大小之间切换（以鼠标指的地方为中心）*/
            if (now - s_pic.press_t < 0.4 && fabsf(mp.x - s_pic.press_x) < 6 && fabsf(mp.y - s_pic.press_y) < 6) {
                s_pic.drag = false;
                cui_vec2 m = { mp.x - c.rect.x, mp.y - c.rect.y };
                if (q->zoom > 0 && q->vzoom >= 0.999f) q->zoom = 0;
                else zoom_at(q, 1.0f, q->vzoom, c.rect.w, c.rect.h, m);
                s_pic.press_t = 0;
            } else {
                s_pic.press_t = now;
                s_pic.press_x = mp.x;
                s_pic.press_y = mp.y;
            }
        }
        if (s_pic.drag) {
            q->zoom = z;
            q->cx = s_pic.cx0 - (mp.x - s_pic.x0) / z;
            q->cy = s_pic.cy0 - (mp.y - s_pic.y0) / z;
            float mdt = (float)(now - s_pic.last_move_t);
            if (mdt > 0.001f && mdt < 0.1f) {
                s_pic.vx = -(mp.x - s_pic.last_x) / mdt / z;
                s_pic.vy = -(mp.y - s_pic.last_y) / mdt / z;
            }
            s_pic.last_x = mp.x;
            s_pic.last_y = mp.y;
            s_pic.last_move_t = now;
        }
    } else {
        s_pic.drag = false;
    }

    float cx = clamp_center(q->cx, tw, vw, z), cy = clamp_center(q->cy, th, vh, z);
    /* 平滑地靠近目标位置。拖着的时候直接跟手；松手时把释放速度交给弹簧 */
    bool reduced = !afe_anim_on(a) || afe_native_reduce_motion();
    float dt = s_pic.last_t > 0 ? (float)(now - s_pic.last_t) : 0.016f;
    if (dt > 0.1f) dt = 0.1f;
    s_pic.last_t = now;
    if (s_pic.drag) {
        q->vzoom = z;
        q->vcx = cx;
        q->vcy = cy;
    } else if (reduced) {
        q->vzoom = z;
        q->vcx = cx;
        q->vcy = cy;
        s_pic.vx = s_pic.vy = 0;
    } else {
        float k = 1.0f - expf(-dt * 22.0f);
        q->vzoom += (z - q->vzoom) * k;
        spring_to(&q->vcx, &s_pic.vx, cx, dt);
        spring_to(&q->vcy, &s_pic.vy, cy, dt);
    }
    bool moving = fabsf(z - q->vzoom) > z * 0.0005f || fabsf(cx - q->vcx) > 0.02f ||
                  fabsf(cy - q->vcy) > 0.02f || fabsf(s_pic.vx) > 0.5f || fabsf(s_pic.vy) > 0.5f;
    if (moving) cui_request_wakeup(ui, 1.0f / 120.0f);       /* 还没到位：约下一帧接着挪 */
    else { q->vzoom = z; q->vcx = cx; q->vcy = cy; s_pic.vx = s_pic.vy = 0; }
}

/* ------------------------------------------------------------------ */
/* 文本                                                                */
/* ------------------------------------------------------------------ */

/* 把第 i 行抄出来：tab 换成 4 个空格，太长的截短。截短不能把一个汉字切成两半 */
static void line_text(char *out, size_t cap, const afe_ql *q, int i) {
    const char *s = q->text + q->lines[i].off;
    int n = q->lines[i].len;
    size_t o = 0;
    for (int k = 0; k < n && o + 4 < cap; k++) {
        if (s[k] == '\t') {
            for (int t = 0; t < 4 && o + 4 < cap; t++) out[o++] = ' ';
        } else {
            out[o++] = s[k];
        }
    }
    while (o > 0 && ((unsigned char)out[o - 1] & 0xC0) == 0x80) o--;   /* 末尾的续字节 */
    while (o > 0 && ((unsigned char)out[o - 1] & 0xC0) == 0xC0) o--;   /* 落单的开头字节 */
    out[o] = 0;
}

static void text_view(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    if (q->line_count <= 0) {
        message(ui, NULL, "空文件", NULL);
        return;
    }
    int first, last;
    cui_virtual_list(ui, "qltext", q->line_count, QL_ROW_H, CUI_FILL, &first, &last) {
        for (int i = first; i < last; i++) {
            cui_row(ui, .width = CUI_FILL, .height = CUI_PX(QL_ROW_H), .align = CUI_ALIGN_CENTER,
                    .pad_left = 8, .gap = 12) {
                char num[16], line[QL_LINE_BUF];
                snprintf(num, sizeof num, "%d", i + 1);
                cui_text(ui, num, .font = CUI_FONT_MONO, .size = 12, .color = CUI_COLOR_TEXT_MUTED,
                         .width = CUI_PX(56), .align = CUI_TEXT_RIGHT, .tabular = true);
                line_text(line, sizeof line, q, i);
                cui_text(ui, line, .font = CUI_FONT_MONO, .size = 13, .nowrap = true, .width = CUI_FILL);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 文件夹：里面有什么                                                  */
/* ------------------------------------------------------------------ */

static void folder_view(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    if (q->shown <= 0) {
        message(ui, CUI_ICON_FOLDER, "空文件夹", NULL);
        return;
    }
    /* 一行放几个：按上一帧这块区域有多宽算，格子把宽度铺满 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "qlgrid"));
    float usable = area.w > 0 ? area.w - 12 : 588.0f;
    int cols = AFE_MAX(1, (int)(usable / QL_CELL_MIN));
    float cell_w = usable / cols;
    int rows = (q->shown + cols - 1) / cols;
    int more = q->dir.view_count - q->shown;           /* 没列出来的 */
    int first, last;
    cui_virtual_list(ui, "qlgrid", rows + (more > 0 ? 1 : 0), QL_CELL_H, CUI_FILL, &first, &last) {
        for (int r = first; r < last; r++) {
            if (r == rows) {
                char msg[64];
                snprintf(msg, sizeof msg, "项目太多，还有 %d 项没有列出", more);
                message(ui, NULL, msg, NULL);
                continue;
            }
            cui_row(ui, .width = CUI_FILL, .height = CUI_PX(QL_CELL_H), .pad_left = 6) {
                for (int c = 0; c < cols; c++) {
                    int i = r * cols + c;
                    if (i >= q->shown) break;
                    int item = q->dir.view[i];
                    afe_kind kind = (afe_kind)q->dir.items[item].kind;
                    cui_column(ui, .width = CUI_PX(cell_w), .height = CUI_FILL, .gap = 6,
                               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
                        cui_texture pack = afe_kind_pack_texture(a, kind);
                        if (pack) cui_image(ui, pack, .width = CUI_PX(30), .height = CUI_PX(30));
                        else cui_icon(ui, afe_kind_icon(kind), 30, afe_kind_color(ui, kind));
                        cui_text(ui, afe_entry_name(&q->dir, item), .size = 12, .nowrap = true,
                                 .align = CUI_TEXT_CENTER, .width = CUI_FILL, .line_height = 1.3f);
                    }
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 信息卡                                                              */
/* ------------------------------------------------------------------ */

typedef struct { const char *icon; cui_color color; } afe_ql_bigicon;

static void paint_big_icon(cui_ctx *ui, cui_rect rect, void *user) {
    const afe_ql_bigicon *d = user;
    cui_draw_icon(ui, d->icon, rect, 68, d->color);
}

static void info_card(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    afe_kind kind = (afe_kind)q->kind;
    char sz[32], tm[32];
    afe_fmt_size(q->size, sz, sizeof sz);
    afe_fmt_time(q->mtime, tm, sizeof tm);
    cui_texture pack = afe_kind_pack_texture(a, kind);
    afe_ql_bigicon bi = { afe_kind_icon(kind), afe_kind_color(ui, kind) };
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
               .justify = CUI_JUSTIFY_CENTER, .gap = 6, .pad = 24) {
        if (pack) cui_image(ui, pack, .width = CUI_PX(84), .height = CUI_PX(84));
        else cui_canvas(ui, "qlbigicon", CUI_PX(84), CUI_PX(84), paint_big_icon, &bi, sizeof bi);
        cui_text(ui, afe_kind_label(kind), .font = CUI_FONT_MEDIUM, .size = 15, .color = CUI_COLOR_TEXT_SECONDARY);
        if (kind != AFE_KIND_FOLDER) cui_textf(ui, "大小 %s · 修改 %s", sz, tm);
        else cui_textf(ui, "修改 %s", tm);
        cui_text(ui, q->path, .size = 12, .color = CUI_COLOR_TEXT_MUTED, .align = CUI_TEXT_CENTER, .width = CUI_PX(600));
    }
}

/* ------------------------------------------------------------------ */
/* 面板                                                                */
/* ------------------------------------------------------------------ */

/* 一条操作提示：键帽，后面跟一句说明 */
static void hint(cui_ctx *ui, const char *keys, const char *what) {
    cui_row(ui, .gap = 6, .align = CUI_ALIGN_CENTER) {
        cui_kbd(ui, keys);
        cui_text(ui, what, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
    }
}

/* 最下面一行：这个面板上能按什么 */
static void footer(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    cui_row(ui, .width = CUI_FILL, .gap = 18, .align = CUI_ALIGN_CENTER) {
        hint(ui, "空格", "关闭");
        if (q->mode == AFE_QL_PDF) {
            hint(ui, "↑ ↓", "翻页");
            hint(ui, "← →", "换一项");
            hint(ui, "滚轮", "翻页");
            hint(ui, K_CMD "滚轮", "缩放");
        } else if (q->mode == AFE_QL_IMAGE) {
            hint(ui, "↑ ↓ ← →", "换一项");
            hint(ui, "滚轮", "缩放");
            hint(ui, "双击", "原始大小");
        } else {
            hint(ui, "↑ ↓ ← →", "换一项");
        }
        hint(ui, "Delete", "移到废纸篓");
        hint(ui, K_OPT K_CMD "⌫", "彻底删除");
        cui_spacer(ui);
    }
}

static void footer(cui_ctx *ui, afe_app *a);

static void header(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    bool picture_mode = q->mode == AFE_QL_IMAGE || q->mode == AFE_QL_PDF;
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, afe_kind_icon((afe_kind)q->kind), 20, afe_kind_color(ui, (afe_kind)q->kind));
        cui_text(ui, afe_ql_name(q), .font = CUI_FONT_MEDIUM, .size = 15, .nowrap = true, .width = CUI_FILL);

        if (picture_mode) {
            float lo = AFE_MIN(q->fit, 1.0f), hi = AFE_MAX(16.0f, q->fit * 4);
            bool at_min = q->zoom > 0 ? q->zoom <= lo + 0.0001f : q->fit <= lo + 0.0001f;
            bool at_max = q->zoom > 0 && q->zoom >= hi - 0.0001f;
            if (cui_icon_button(ui, CUI_ICON_MINUS, .size = CUI_SIZE_SM, .tooltip = "缩小（-）", .disabled = at_min))
                afe_quicklook_zoom(a, 1.0f / 1.5f);
            char pct[16];
            snprintf(pct, sizeof pct, "%.0f%%", q->vzoom * 100.0f);
            cui_text(ui, pct, .font = CUI_FONT_MONO, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY,
                     .width = CUI_PX(52), .align = CUI_TEXT_CENTER, .tabular = true);
            if (cui_icon_button(ui, CUI_ICON_PLUS, .size = CUI_SIZE_SM, .tooltip = "放大（+）", .disabled = at_max))
                afe_quicklook_zoom(a, 1.5f);
            if (cui_icon_button(ui, CUI_ICON_MAXIMIZE_2, .size = CUI_SIZE_SM, .tooltip = "整幅放下（0）"))
                afe_quicklook_zoom(a, 0);
        }
        if (q->mode == AFE_QL_PDF) {
            if (cui_icon_button(ui, CUI_ICON_CHEVRON_LEFT, .size = CUI_SIZE_SM, .tooltip = "上一页（↑）", .disabled = q->page <= 1))
                afe_quicklook_page(a, q->page - 1);
            char pg[48];
            snprintf(pg, sizeof pg, "%d / %d%s", q->page, q->pages_total, q->page_loading ? " …" : "");
            cui_text(ui, pg, .font = CUI_FONT_MONO, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY,
                     .width = CUI_PX(76), .align = CUI_TEXT_CENTER, .tabular = true);
            if (cui_icon_button(ui, CUI_ICON_CHEVRON_RIGHT, .size = CUI_SIZE_SM, .tooltip = "下一页（↓）",
                                .disabled = q->page >= q->pages_total))
                afe_quicklook_page(a, q->page + 1);
        }
        if (cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM, .tooltip = "关闭（空格）")) afe_quicklook_close(a);
    }
    char sub[256];
    if (q->extra[0]) snprintf(sub, sizeof sub, "%s · %s", q->extra, q->base);
    else snprintf(sub, sizeof sub, "%s", q->base);
    cui_text(ui, sub, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
}

static void content(cui_ctx *ui, afe_app *a, float h) {
    afe_ql *q = &a->ql;
    /* 换了一个项目：列表的滚动位置回到顶上 */
    static uint64_t gen;
    if (gen != q->gen) {
        gen = q->gen;
        cui_scroll_to(ui, "qltext", 0);
        cui_scroll_to(ui, "qlgrid", 0);
    }
    bool picture_mode = q->mode == AFE_QL_IMAGE || q->mode == AFE_QL_PDF;
    cui_box(ui, .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_PX(h), .bg = CUI_COLOR_BACKGROUND,
            .border = picture_mode ? 0 : 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 10, .clip = true) {
        /* 图片和 PDF 的边框由画面自己画（见 paint_picture），别让图片被外框裁掉 */
        switch (q->mode) {
        case AFE_QL_IMAGE:  picture(ui, a, false); break;
        case AFE_QL_PDF:    picture(ui, a, true);  break;
        case AFE_QL_TEXT:   text_view(ui, a);      break;
        case AFE_QL_FOLDER: folder_view(ui, a);    break;
        case AFE_QL_INFO:   info_card(ui, a);      break;
        case AFE_QL_FAILED: message(ui, CUI_ICON_FILE, "打不开这个文件", q->path); break;
        default:            message(ui, NULL, "正在读取…", NULL); break;
        }
    }
}

void afe_quicklook_frame(cui_ctx *ui, afe_app *a) {
    if (a->ql.native) return;   /* macOS：面板是系统的那一个（native_mac.m），窗口里什么都不画 */
    afe_ql *q = &a->ql;
    if (!q->open) {
        /* 对话框自己关掉了（比如点了外面）：占着的内存要放掉 */
        if (q->mode != AFE_QL_CLOSED) afe_quicklook_close(a);
        return;
    }
    cui_vec2 vp = cui_viewport_size(ui);
    float content_h = AFE_MAX(240.0f, AFE_MIN(470.0f, vp.y - 330.0f));
    /* 对话框自己就是"开着才画"的作用域控件（不能套在 if 里）*/
    cui_dialog(ui, "快速预览", &q->open, .width = QL_W, .no_close_button = true) {
        header(ui, a);
        content(ui, a, content_h);
        footer(ui, a);
    }
}
