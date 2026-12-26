#ifndef AFE_QUICKLOOK_H
#define AFE_QUICKLOOK_H

#include "nav.h"
#include <cui/cui.h>

/* 快速预览（quicklook.c、ui_quicklook.c）。面板里现在画的是什么 */
enum { AFE_QL_CLOSED = 0, AFE_QL_LOADING, AFE_QL_IMAGE, AFE_QL_PDF, AFE_QL_TEXT, AFE_QL_FOLDER, AFE_QL_INFO, AFE_QL_FAILED };
typedef struct afe_ql_line { int32_t off, len; } afe_ql_line;    /* 一行文本在 text 里的位置和长度 */
/* 渲染好的一页 PDF：翻回去的时候不用再渲染 */
typedef struct afe_ql_page { cui_texture tex; int w, h, page; } afe_ql_page;
#define AFE_QL_PAGES 3

typedef struct afe_ql {
    bool open;                      /* 面板开着 */
    bool native;                    /* macOS 上用系统的快速预览面板（native_mac.m），面板自己画、自己管大小 */
    int tab;                        /* 开面板时是哪一页标签：面板里列的就是这一页的目录（换页就收起来）*/
    int native_index;               /* 原生面板现在显示第几行：上次同步过去的值，对上了就不用动 */
    int mode;                       /* AFE_QL_* */
    char path[AFE_PATH_MAX];
    char base[150];                 /* 名字下面那行小字的基本部分：种类、大小、时间（发起时就写好）*/
    char extra[90];                 /* 那行小字里读完才知道的部分：尺寸、页数、行数……*/
    uint8_t kind;
    uint64_t size;
    int64_t mtime;
    uint64_t gen;                   /* 每换一个要预览的项目加一；比它旧的后台结果都扔掉 */
    afe_job *job;                   /* 正在为它干活的后台任务，NULL 没有。换了项目就叫它别干了 */
    bool loading;                   /* 内容还在后台读 */
    bool removing;
    bool resync;                    /* 正在预览的这一项刚移到了废纸篓：列表重新读完以后换成光标落上的那一项 */
    bool del_held;                  /* delete 键按着没松：松开以前不再删下一项 */
    /* 图片：一张贴图。PDF：现在显示的贴图在 pages 里 */
    cui_texture tex;  int tex_w, tex_h;
    afe_ql_page pages[AFE_QL_PAGES];
    int page, want_page, pages_total;   /* PDF：开着第几页（1 起）、正在渲染第几页、一共几页 */
    bool page_loading;
    /* 文本 */
    char *text;  afe_ql_line *lines;  int line_count;  bool truncated;
    /* 文件夹 */
    afe_dir dir;  int shown;
    /* 画面（ui_quicklook.c）：缩放是"屏幕点 / 图片像素"，<= 0 是整幅放下；中心对着的图片坐标 */
    float zoom, cx, cy;
    float vzoom, vcx, vcy;          /* 现在画到的位置，平滑地靠近上面三个；vzoom <= 0 是还没定下来 */
    float fit;                      /* 整幅放下时的缩放（ui_quicklook.c 每帧按画面大小更新）*/
} afe_ql;

static inline const char *afe_ql_name(const afe_ql *q) {
    return q->path[0] ? afe_path_last(q->path) : "";
}

/* ------------------------------------------------------------------ */
/* quicklook.c —— 快速预览：选中一项按空格，弹出一个面板看它的内容      */
/* ------------------------------------------------------------------ */
/* 空格：开着就关；没开就预览光标所在的那一项（什么都没选中时提示一声）*/
void afe_quicklook_toggle(afe_app *a);
void afe_quicklook_close(afe_app *a);
/* 面板开着的时候按 delete 键：正在预览的这一项移到废纸篓，不弹确认框；接着预览挨着的那一项
 * （下一项，删的是最后一项就是上一项），文件夹空了就收起来。挪走的只有正在看的这一项 */
void afe_quicklook_trash(afe_app *a);
/* 面板开着时的按键（空格/esc 关闭，方向键换项目或翻页，+ - 0 1 缩放，delete 移到废纸篓），别的按键都拦下。
 * 要在其它快捷键之前调用 */
void afe_quicklook_keys(cui_ctx *ui, afe_app *a);
/* PDF 翻到第 page 页（1 起）；不在范围内就不动 */
void afe_quicklook_page(afe_app *a, int page);
/* 图片缩放：factor 乘在现在的缩放上（1.5 放大，1/1.5 缩小）；传 0 是整幅放下 */
void afe_quicklook_zoom(afe_app *a, float factor);
/* 退出之前、图形环境还在的时候调用：把贴图放掉（ui_quicklook.c 画面板）*/
void afe_quicklook_release(afe_app *a);
/* 自测的转储用：AFE_QL_* 各是什么 */
const char *afe_ql_mode_name(int mode);

/* macOS 的原生快速预览面板（QLPreviewPanel，native_mac.m 接的）：窗口多大、边框多窄、
 * 放什么按钮都归系统，应用只递上「有哪些项目、现在看第几个」。别的平台没有，一调就返回失败 */
bool afe_native_ql_supported(void);
void afe_native_ql_open(void);                  /* 面板亮出来（数据源已经设好，项目从 quicklook.c 拿）*/
void afe_native_ql_close(void);                 /* 收起来（面板是全应用一份的，只藏不销毁）*/
bool afe_native_ql_visible(void);
int  afe_native_ql_index(void);                 /* 面板此刻显示第几项（0 起，数据源的次序），没有是 -1 */
void afe_native_ql_set_index(int row);
void afe_native_ql_reload(void);                /* 目录重新读过（删了东西、后台搬完文件）之后叫面板重问一遍 */
/* 面板那边递过来的按键（native_mac.m 的 handleEvent，界面线程上调用）：
 * key 是 AFE_QLKEY_*，mods 是 CUI_MOD_* 的位组合 */
enum { AFE_QLKEY_SPACE, AFE_QLKEY_ESCAPE, AFE_QLKEY_RETURN, AFE_QLKEY_BACKSPACE, AFE_QLKEY_DELETE };
void afe_quicklook_native_key(afe_app *a, int key, bool down, int mods);
/* 数据源：面板要枚举的项目就是预览时那一页标签的目录列表（quicklook.c 里实现）*/
int  afe_ql_native_count(afe_app *a);
bool afe_ql_native_path(afe_app *a, int row, char *out, size_t cap);
/* 面板亮出来、收起来时的缩放动画从哪儿起：正在看的这一项在文件区域里的矩形（窗口坐标，界面
 * 的左上角是原点）。量不到（那项滚出了屏幕）返回 false，面板改用淡入淡出 */
bool afe_ql_native_item_rect(afe_app *a, const char *name, cui_rect *out);

void afe_quicklook_frame(cui_ctx *ui, afe_app *a);      /* ui_quicklook.c：快速预览的面板，对话框那一层 */

#endif /* AFE_QUICKLOOK_H */
