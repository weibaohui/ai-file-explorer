/*
 * ai_internal.h —— AI 模块内部共用的类型和函数
 *
 * 只有 src/ai/ 和 tests/scenarios/ 用；程序别的地方只认 ai.h。
 *
 * 一条数据流，从上到下：
 *   选中的项目（afe_pane）→ 文件清单（afe_ai_task.files：编号、名字、种类、大小、修改时间。
 *   真实的文件夹只在任务的 root 里有一份，发给模型的是编号）→ 模型 → 方案（编号 + 新名字）
 *   → 逐条核对（ai_plan.c：名字合不合法、会不会撞名、文件还是不是分析时的那一个）
 *   → 用户在面板里过目、改、勾选 → 「确认重命名」→ 后台先写下操作记录（ai_journal.c），
 *   再逐项改名（不覆盖任何已有的项目）→ 刷新文件夹 → 出结果，能撤销。
 */
#ifndef AFE_AI_INTERNAL_H
#define AFE_AI_INTERNAL_H

#include "ai.h"
#include "../app.h"
#include "client/client.h"
#include "core/text.h"
#include <sys/stat.h>
#include <sys/types.h>

#define AFE_AI_MAX_FILES   200     /* 一个任务最多带这么多文件 */
#define AFE_AI_BATCH        40     /* 一次请求带几个文件：分批发，请求和回答都不会太长 */
#define AFE_AI_BATCH_IMG    10     /* 带图的批次小一点：每张图都是几千 KB 的 base64 */
#define AFE_AI_IMG_BUDGET  (8u << 20)  /* 一个请求里图片总共最多这么多字节（base64 之后）*/
#define AFE_AI_REASON_MAX   96     /* 一条建议的理由最多这么长（字节）*/
#define AFE_AI_JOURNAL_MAX  50     /* 操作记录最多留这么多份，多的从最旧的删 */

/* ------------------------------------------------------------------ */
/* 任务：文件清单、方案、状态                                          */
/* ------------------------------------------------------------------ */
/* 文件的「指纹」：改名前对一遍，确认还是分析时的那一个文件（中间被换掉、改过内容的不动）*/
typedef struct afe_ai_fp {
    dev_t dev;  ino_t ino;
    off_t size;
    int64_t mtime_s;  long mtime_ns;
} afe_ai_fp;

typedef struct afe_ai_file {
    char id[8];                    /* f001、f002……给模型看的编号 */
    char name[AFE_NAME_MAX];
    uint8_t kind;                  /* afe_kind */
    uint64_t size;
    int64_t mtime;                 /* 秒 */
    afe_ai_fp fp;  bool have_fp;   /* 工作线程里 stat 来的 */
    char head[AFE_AI_HEAD_MAX + 4];/* 正文开头；没附就是空的 */
    char *image;                   /* 图片的 data URL（看图改名：kind 是图片、读成了才有，malloc 的）*/
    bool img_attached;  int img_seq;   /* 工作线程里的临时标记：这一批的请求里附没附、排第几张 */
} afe_ai_file;

/* 方案里的一条，核对的结果也在上面 */
enum { AFE_AI_C_NONE = 0, AFE_AI_C_ILLEGAL, AFE_AI_C_SAME, AFE_AI_C_TAKEN, AFE_AI_C_DUP, AFE_AI_C_EXT, AFE_AI_C_GONE, AFE_AI_C_NOSUCH };
enum { AFE_AI_S_PENDING = 0, AFE_AI_S_DONE, AFE_AI_S_FAILED, AFE_AI_S_SKIPPED, AFE_AI_S_UNDONE, AFE_AI_S_UNDO_FAILED };

/* 方案条目的动作。整理任务的 mkdir/move 也走这一套清单（rename 不用 target_dir）*/
enum { AFE_AI_A_RENAME = 0, AFE_AI_A_MKDIR, AFE_AI_A_MOVE, AFE_AI_A_TRASH };
/* 任务的种类：改名是选中项换名字；整理是整个文件夹归组（建目录 + 挪位置，不改名字）*/
enum { AFE_AI_TASK_RENAME = 0, AFE_AI_TASK_ORGANIZE };

typedef struct afe_ai_op {
    int file;                      /* files 里的下标（mkdir 没有：-1）*/
    int action;                    /* AFE_AI_A_* */
    char from[AFE_NAME_MAX], to[AFE_NAME_MAX];
    char target_dir[AFE_NAME_MAX]; /* move：挪进去的那个文件夹（一层名字，不带 /）*/
    char orig_to[AFE_NAME_MAX];    /* 模型给的建议（原样留着，「重置」用它）*/
    char reason[AFE_AI_REASON_MAX];
    afe_ai_fp fp;  bool have_fp;
    int conflict;                  /* AFE_AI_C_*，0 是没问题（这一项不能改）*/
    char why[128];                 /* 有问题时的一句说明 */
    int disk;  char disk_why[96];  /* 上一次连磁盘一起核对时查出来的问题（文件不在了、名字被占）。
                                    * 用户改名字只重新算不用碰磁盘的那几项，这两样留着 */
    dev_t mk_dev;  ino_t mk_ino;   /* mkdir 建成的那一个的身份（撤销时核对：位置上被换了别的文件夹就不收）*/
    bool have_mk, selected;        /* 用户勾上的才改 */
    int status;                    /* AFE_AI_S_* */
    char error[128];               /* 失败的原因 */
} afe_ai_op;

typedef struct afe_ai_opres { int status; char error[128]; } afe_ai_opres;   /* 工作线程里的结果 */

enum {
    AFE_AI_CREATED = 0,            /* 清单建好了，等用户选命名策略、开始分析 */
    AFE_AI_ANALYZING,              /* 后台在问模型 */
    AFE_AI_REVIEWING,              /* 方案出来了，等用户过目 */
    AFE_AI_EXECUTING,              /* 后台在改名 */
    AFE_AI_DONE, AFE_AI_PARTIAL,   /* 改完了：全都成了 / 有几项没成 */
    AFE_AI_FAILED,                 /* 分析没成，或者一项都没改 */
    AFE_AI_CANCELLED,              /* 分析叫停了 */
    AFE_AI_RECOVERY,               /* 改到一半操作记录写不进去了：剩下的没做，能撤销 */
};
enum { AFE_AI_STRAT_PROJECT = 0, AFE_AI_STRAT_DATE, AFE_AI_STRAT_PLAIN, AFE_AI_STRAT_COUNT };

typedef struct afe_ai_task {
    uint64_t seq;                  /* 每建一个任务加一：后台回来时靠它认任务（放掉以后的内存会被重新分配，指针会对不上）*/
    char id[48];                   /* 操作记录的文件名用它 */
    char root[AFE_PATH_MAX];       /* 这些文件所在的文件夹 */
    int kind;                      /* AFE_AI_TASK_*：改名 / 整理 */
    char system[8192];             /* 发给模型的 system 提示词：kind=rename 的技能把它写成 SKILL.md。
                                    * 空着用内置的那份契约（老入口、自测直接 begin 的场景）*/
    int state;
    int strategy;  char project[64];  bool send_text;  bool send_images;   /* 用户选的 */
    afe_ai_file *files;  int n;
    afe_ai_op *ops;  int op_n;
    int revision;                  /* 用户每改一笔方案加一：批下来的方案认这个号 */
    int approved_revision;
    int batch, batches;            /* 分析到第几批 */
    int64_t an_start_ms, ex_start_ms;   /* 开始分析 / 开始改名的时间（毫秒）：agent 状态条上数秒用 */
    char message[320];             /* 失败、出错时说一声 */
    int ok, failed, skipped;
    int an_ms;                     /* 分析用了多久（毫秒）：报性能用 */
    char journal[AFE_PATH_MAX];    /* 操作记录的文件；空是没有 */
    uint64_t pane_uid;             /* 完成以后要刷新的页签 */
} afe_ai_task;

/* 模型给的一条建议 */
typedef struct afe_ai_sugg {
    int file;                      /* files 里的下标（mkdir 没有：-1）*/
    int action;                    /* AFE_AI_A_* */
    char to[AFE_NAME_MAX];         /* rename：新名字；mkdir：要建的文件夹名 */
    char target_dir[AFE_NAME_MAX]; /* move：挪进去的文件夹 */
    char reason[AFE_AI_REASON_MAX];
} afe_ai_sugg;

/* 技能回答的去向（manifest 的 output）：缺省按 sibling 处理——落成源文件旁边的「原名.md」；
 * clipboard 是只复制进剪贴板，不落盘；panel 是挂进右边的 AI 面板（Markdown 渲染，能复制）。
 * 写了别的值也按 sibling */
enum { AFE_SKILL_OUT_SIBLING = 0, AFE_SKILL_OUT_CLIPBOARD = 1, AFE_SKILL_OUT_PANEL = 2 };

/* 面板对话里的一轮：mine 是用户说的话（右对齐），否则是模型的回答（Markdown 渲染）。
 * text 和 model（这条回答实际用的模型，追问可能换模型）是 malloc 的；
 * tokens 是这条回答的 completion token 数（服务器的 usage，没报是 0）*/
typedef struct afe_ai_turn { bool mine; char *text; char *model; long tokens; } afe_ai_turn;

/* 面板上挂着的技能对话（output=panel 的技能）。当前一场 + 最近几场的历史（都在内存，
 * 退出就没，见 afe_ai 里的 hist）。turn 0 是这次请求（技能名 + 文件），后面是模型的
 * 回答，追问一轮就多两个 turn。system/user0 是第一轮发出去的话：追问接着它拼，
 * 重新生成按它重发 */
typedef struct afe_ai_result {
    char skill[64];                /* 哪个技能出的（manifest 的 name，面板标题用它）*/
    char src[AFE_NAME_MAX];        /* 源文件的名字 */
    char src_path[AFE_PATH_MAX];   /* 源文件的完整路径（追问、重新生成时用）*/
    char model[64];                /* 这次回答用的模型（回答气泡的头像/署名用它）*/
    int skill_idx;                 /* 跑的时候的技能下标（重新生成时按名字再认一遍）*/
    char skill_slug[AFE_UTF8_NAME_CAP]; /* 技能的文件夹名（重新生成时认它）*/
    char system[8192];             /* 第一轮的 system（技能的 SKILL.md）*/
    char *user0;                   /* 第一轮的 user 消息（malloc）*/
    afe_ai_turn *turns;  int turn_n, turn_cap;
    int vote;                      /* 回复操作条上的赞踩：1 / -1 / 0 */
    long ctx_used;                 /* 最近一次请求的总 token（≈当前上下文占用，上下文长度的表用）*/
    bool in_image;                 /* 首答带图（input=image）：重新生成第一轮时要重新读图附上 */
    char draft[2048];              /* 追问输入框里的草稿 */
    afe_job *follow;               /* 正在跑的追问 */
} afe_ai_result;

typedef struct {
    char id[AFE_UTF8_NAME_CAP];    /* 包唯一标识（meta.json 的 id，缺省为目录名）*/
    char slug[AFE_UTF8_NAME_CAP];                 /* 所在文件夹名 */
    char name[64];                 /* 显示名称（meta.json 的 name）*/
    char desc[160];                /* 描述（meta.json 的 description）*/
    char version[24];              /* 版本（meta.json 的 version）*/
    char author[48];               /* 作者（meta.json 的 author）*/
    bool default_enabled;          /* meta.json 的 enabled（缺省 true）*/
    bool enabled;                  /* 结合用户设置后的当前是否启用 */
    bool valid;                    /* meta.json 合法且 skills/ 目录存在 */
    char err[96];                  /* 无效时的错误提示 */
    int skill_count;               /* 该包下加载的技能数 */
} afe_ai_pack;

typedef struct {
    char name[64];                 /* 菜单文案（manifest 的 name）*/
    char slug[AFE_UTF8_NAME_CAP];                 /* 技能的文件夹名 */
    int pack_idx;                  /* 所属技能包下标（-1 表示散装单技能）*/
    bool default_enabled;          /* manifest 的 enabled（缺省 true）*/
    bool enabled;                  /* 当前是否启用 */
    char accept[8][16];            /* 适用扩展名（小写、不带点；"*" 是任意文件）*/
    int accept_n;
    bool top;                      /* manifest 的 position：top 排在「智能重命名」前面，默认排后面 */
    char prompt[8192];             /* SKILL.md 的任务说明，发给模型当 system */
    char user_tpl[8192];           /* manifest 的 user：user 消息模板，{{filename}} {{ext}} {{size}}
                                    * {{content}} 换成值，认不得的原样保留。空串是没写：照旧用拼好的
                                    * 默认消息，老技能的行为一个字不变 */
    int out_mode;                  /* manifest 的 output：AFE_SKILL_OUT_*，缺省（和别的值）落盘 */
    bool in_image;                 /* manifest 的 input："image" 是把选中的文件当图片发给模型
                                    * （base64 附在请求里）；没写（或别的值）走正文那一路 */
    bool dir_input;                /* manifest 的 input："dirlisting" 是文件夹技能——只对选中的
                                    * 单个文件夹显示，{{dirlisting}} 换成目录清单文本 */
    bool is_rename;                /* manifest 的 kind："rename" 是任务型技能——回答不走「一段话」，
                                    * 走重命名方案的全套（清单、面板逐条确认、操作记录、撤销）。
                                    * SKILL.md 是发给模型的 system 提示词；菜单项对「选中 ≥1」显示 */
} afe_ai_skill;

typedef struct {
    afe_ai_pack packs[16];         /* 识别到的技能包，最多 16 个 */
    int pack_n;
    afe_ai_skill skills[32];       /* 加载好的技能，最多 32 个 */
    int skill_n;                   /* 加载了几个 */
    bool partial;                  /* 扫描碰到数量上限，结果可能不完整 */
} afe_skill_catalog;

struct afe_ai;                      /* 不透明的类型在 app.h 里已经声明过了（typedef struct afe_ai afe_ai）*/

/* ------------------------------------------------------------------ */
/* 重复文件清理（dupe.c）：本地扫描找完全重复，AI 建议保留哪份，勾选后进废纸篓 */
/* ------------------------------------------------------------------ */
#define AFE_DUPE_MAX_GROUPS 64     /* 最多报这么多组（超出部分连同成员数记在 partial 里）*/
#define AFE_DUPE_MAX_MEMBERS 24    /* 一组最多列这么多份：真有几十份相同的也够看了 */
enum { AFE_DUPE_SCANNING = 0, AFE_DUPE_ANALYZING, AFE_DUPE_REVIEWING, AFE_DUPE_EXECUTING,
       AFE_DUPE_DONE, AFE_DUPE_PARTIAL, AFE_DUPE_FAILED, AFE_DUPE_CANCELLED };
typedef struct afe_dupe_member {
    char path[1024];               /* 相对 root 的路径（子文件夹里的就是 sub/a.txt 那种）*/
    uint64_t size;
    afe_ai_fp fp;  bool have_fp;
    bool keep;                     /* 这组建议保留的一份（默认最旧的；AI 的建议算数）*/
    bool selected;                 /* 勾上 = 移到废纸篓（保留的那份勾不了）*/
    int status;                    /* AFE_AI_S_*（执行之后）*/
    char error[128];
} afe_dupe_member;
typedef struct afe_dupe_group {
    afe_dupe_member member[AFE_DUPE_MAX_MEMBERS];
    int n;                         /* 这一组列出来的份数 */
    uint64_t save_bytes;           /* 全勾上能省多少（可省 = 份数 - 1 份的大小总和，按列出来的算）*/
} afe_dupe_group;
typedef struct afe_ai_dupe {
    uint64_t seq;
    char id[48], root[AFE_PATH_MAX];
    int state;
    afe_dupe_group group[AFE_DUPE_MAX_GROUPS];
    int group_n;
    bool partial_scan;             /* 扫描被上限截断了：结果不完整，明说 */
    bool unverified_scan;          /* 有文件在扫描时没能核对（被换掉、读不出）：结果也不算完整 */
    bool ai_advised;               /* AI 的保留建议用上了 */
    char message[256];
    int ok, failed, skipped, selected;   /* 执行后的计数 */
    int dbg_walked, dbg_hashed, dbg_full, dbg_verified;   /* 自测：最近一次扫描的统计 */
    int64_t start_ms;              /* 扫描开始（状态条数秒）*/
    char journal[AFE_PATH_MAX];
    uint64_t pane_uid;
    /* 自测：上一帧的矩形（高 0 是没画出来）*/
    cui_rect dbg_confirm, dbg_done, dbg_chk;
    cui_id dbg_chk0;
} afe_ai_dupe;

/* ------------------------------------------------------------------ */
/* 操作记录历史（journal_view.c）与保守恢复（recover.c）               */
/* ------------------------------------------------------------------ */
#define AFE_AI_JHIST_MAX 50
typedef struct afe_ai_jsum {
    char file[AFE_PATH_MAX];       /* 记录文件的完整路径 */
    char name[64];                 /* 文件名（不含目录）*/
    char id[64];                   /* 记录里的 id（没有就用文件名）*/
    char root[AFE_PATH_MAX];       /* 这些文件所在的文件夹 */
    char state[24];                /* done / partial / executing / undoing / undone / corrupt */
    int64_t time;
    long mtime;
    bool corrupt;                  /* JSON 坏了或者格式不对：只列出、不恢复 */
    char error[192];               /* 损坏 / 不合法时的一句话 */
    int op_n, done, failed, skipped, undone, undo_failed, pending;
    bool recoverable;              /* 有已改好、且可保守恢复的项 */
} afe_ai_jsum;

typedef struct afe_ai_joprec {
    int action;                    /* AFE_AI_A_* */
    char from[AFE_NAME_MAX], to[AFE_NAME_MAX];
    char reason[AFE_AI_REASON_MAX];
    int status;                    /* AFE_AI_S_* */
    char error[160];
    afe_ai_fp fp;  bool have_fp;
    bool have_mk;  dev_t mk_dev;  ino_t mk_ino;
} afe_ai_joprec;

typedef struct afe_ai_jview {
    bool open, loaded;
    int index;                     /* 在历史列表里的位置 */
    afe_ai_jsum sum;
    afe_ai_joprec *ops;
    int op_n;
    char msg[256];                 /* 恢复结果 / 拒绝原因 */
} afe_ai_jview;

struct afe_ai {                      /* 不透明的类型在 app.h 里已经声明过了（typedef struct afe_ai afe_ai）*/
    bool panel;                    /* 右边的面板开着 */
    afe_ai_result *result;         /* 面板上挂着的技能对话（output=panel；当前的一场）*/
    unsigned result_version;       /* 每份新结果有自己的滚动位置 */
    /* 对话历史：最近用过的在前，最多 ai.history 场（默认 4，设置里改）。
     * 全在内存里，退出就没——对话里带着文件正文和模型的回答，不落盘 */
    afe_ai_result *hist[8];
    int hist_n;
    afe_ai_stream *stream;         /* 仅界面线程访问此指针，流缓冲区归当前请求所有 */
    char live_skill[64];           /* 正在跑的技能（面板的「生成中」一屏用它）*/
    char live_src[AFE_NAME_MAX];   /* 它处理的源文件名 */
    afe_ai_dupe *dupe;             /* 重复文件清理任务（dupe.c）：开着时面板整个是它的；NULL 没有 */
    afe_job *dupe_job, *advise_job, *dupe_ex_job;   /* 它的扫描、AI 建议、执行 */
    /* AI 筛选（ui_ai_filter.c）：一句话 → 模型翻译成筛选条件 → 本地 afe_set_filter */
    afe_job *filter_job;           /* 正在问模型的那个请求 */
    uint64_t filter_seq;
    char filter_q[256];            /* 弹层输入框里的话 */
    char filter_msg[192];          /* 失败、叫停、没启用时的一句说明 */
    char filter_summary[160];      /* 应用成功的条件人话（面板显示用）*/
    bool filter_applied;           /* 上一次的条件应用上了 */
    uint64_t filter_pane;          /* 条件落在了哪个页签上（清除的时候清的是它，不是碰巧开着的那个）*/
    bool filter_open;              /* 它的弹层这一帧开着（afe_title_blank 要知道：开着时标题栏不拖窗口）*/
    cui_rect dbg_filter_btn, dbg_filter_input, dbg_filter_go;   /* 自测要点的那几个 */
    float panel_w;                 /* 面板的宽度（拖左缘的把手改；0 是还没拖过）*/
    bool split_drag;               /* 正在拖面板的宽度 */
    bool split_hot;                /* 鼠标悬在把手上（上一帧）*/
    float split_w0, split_mx0;     /* 拖动开始时的宽度和鼠标位置 */
    afe_ai_task *task;             /* 现在这个任务；NULL 没有 */
    afe_job *job;                  /* 正在给它干活的后台任务 */
    int opt_strategy;  char opt_project[64];  bool opt_text;  bool opt_images;   /* 开始分析那一屏里选的 */
    int scroll;                    /* 预览列表滚到了哪 */
    char err[192];                 /* 点「确认」时拦下来的原因 */
    /* 级联菜单「AI 智能操作 ›」（同 afe_openwith 里的那一套）*/
    bool open, dismiss, btn;  int wait;  uint64_t last_frame;  cui_rect box;
    bool menu_drawn;              /* 这个菜单画出来过没有（自测的转储用）*/
    bool ready;                   /* 上一次画菜单的时候「智能重命名…」能不能点 */
    char hint[128];               /* 那时它下面的一行说明 */
    /* 设置框里正在编辑的几项；s_filled：打开设置框时已经抄过一次 */
    char s_url[256], s_model[64], s_key[AFE_AI_KEY_MAX];
    char s_temp[16], s_max[8], s_hist[8], s_follow[8], s_ctx[16];   /* 温度、回复上限、历史场数、追问轮数、上下文长度 */
    bool s_filled;
    /* API 密钥缓存：优先来自钥匙串；钥匙串不可用时退回 settings.conf */
    char key[AFE_AI_KEY_MAX];
    bool key_loaded, key_degraded;
    char key_src[12];              /* keychain / settings / none */
    /* 操作记录历史与保守恢复：列表只读；详情按需读一份；恢复在后台跑 */
    afe_ai_jsum *jlist;
    int jlist_n;
    int jlist_parsed;              /* 上一次列表重载实际解析了几份（自测用） */
    bool jlist_loaded, jlist_dirty;
    afe_ai_jview jview;
    afe_job *jhist_job;
    bool reveal;                   /* 设置框画出来以后要把 AI 那一栏滚进可见范围 */
    cui_id sec_id;                 /* 设置框里 AI 那一栏的编号 */
    cui_rect dbg_sec;              /* 自测：那一栏上一帧的矩形 */
    afe_job *ping;  bool ping_ok;  char ping_msg[192];   /* 「测试连接」 */
    afe_skill_catalog catalog;
    afe_job *scan_job, *skill_job;
    double scan_after;
    bool scan_notify;
    /* 自测：上一帧各块的矩形（高为 0 是这一帧没画出来）*/
    cui_rect dbg_btn;              /* 标题栏里的 AI 按钮 */
    cui_rect dbg_start, dbg_confirm, dbg_undo, dbg_reset, dbg_cancel, dbg_done;   /* 面板里的几个按钮 */
    cui_rect dbg_copy, dbg_result_done;   /* 结果屏的「复制」「完成」 */
    cui_rect dbg_composer;         /* 追问输入框（上一帧的矩形，自测要去点它）*/
    cui_rect dbg_model;            /* 模型选择器（面板、设置里都有）*/
    cui_rect dbg_text;              /* 「附带文本文件的开头」那个勾选框 */
    cui_rect dbg_images;            /* 「附带图片内容」那个勾选框 */
    cui_rect dbg_chk, dbg_edit;    /* 方案里第一行的勾选框、新名字的输入框（上一帧的矩形）*/
    cui_id dbg_chk0;               /* 那个勾选框的编号（画完它以后才知道）*/
    cui_rect dbg_row;              /* 右键菜单里「AI 智能操作」那一项 */
    cui_rect dbg_item, dbg_item2;  /* 级联菜单里的「智能重命名…」「AI 设置…」*/
    cui_rect dbg_skill[4];         /* 级联菜单里的技能项（最多记 4 个）*/
    int dbg_skill_n;               /* 这一帧画出来几个技能项 */
    cui_rect dbg_test;             /* 设置框里的「测试连接」*/
    cui_rect dbg_switch;           /* 设置框里的「启用 AI 功能」*/
    cui_rect dbg_url;              /* 设置框里的接口地址 */
    cui_rect dbg_key;              /* 设置框里的 API 密钥输入框 */
    cui_rect dbg_jitem;            /* 面板历史列表里的第一项 */
    cui_rect dbg_jback;            /* 历史详情里的「返回」 */
    cui_rect dbg_jrecover;         /* 历史详情里的「恢复」 */
    cui_rect dbg_jcancel;          /* 恢复进行中的「叫停」 */
    cui_rect dbg_pack_sw[4];       /* 设置框「AI 菜单」里前 4 个包开关的矩形 */
};

/* ------------------------------------------------------------------ */
/* ai_plan.c：读方案、核对                                             */
/* ------------------------------------------------------------------ */
/* 把模型的回答读成建议，写进 out（最多 max 条）。只是没建议返回 0，有建议返回条数。
 * 回答不合法（不是 JSON、不是规定的格式、动作不认识、字段的类型不对、编号不存在、
 * 同一个文件出现两次、条数超了）就整体不要，返回 -1，err 里说原因 */
int  afe_ai_plan_parse(const char *text, const afe_ai_file *files, int n, int base,
                       afe_ai_sugg *out, int max, char *err, size_t errcap);
/* 整理任务的方案：动作只有 mkdir（target_name 是要建的文件夹）和 move（file_id + target_dir）。
 * 一条不合格整份拒绝，和改名那份一个立场 */
int  afe_ai_plan_parse_organize(const char *text, const afe_ai_file *files, int n, int base,
                                afe_ai_sugg *out, int max, char *err, size_t errcap);
/* 名字能不能当文件名用：不能时 why 里说原因 */
bool afe_ai_name_ok(const char *s, char *why, size_t cap);
/* 记录里的单层名字/「文件夹/名字」拆开核对：不能是 . 或 ..、不能带多余斜杠和控制字符 */
bool afe_ai_component_ok(const char *s);
bool afe_ai_split_move_to(const char *to, char *dir, size_t dircap, char *name, size_t namecap);
/* 文件的建议丢了扩展名、或者把扩展名写成了别的：换回原来的（文件夹没有扩展名的说法，原样保留）*/
void afe_ai_op_fix_ext(afe_ai_op *op, uint8_t kind);
/* 核对整个方案，有问题的那一条标出来、去掉勾选。
 * dfd >= 0（打开着的那个文件夹）时连磁盘一起看：名字是不是已经被占了、文件还在不在、还是不是
 * 分析时的那一个。只能在后台线程上调。dfd < 0 只做不用碰磁盘的那几项（用户每敲一个字都会调，
 * 在界面线程上）；上一次在磁盘上查出来的问题原样留着 */
void afe_ai_plan_validate(afe_ai_task *t, int dfd);
void afe_ai_fp_of(const struct stat *st, afe_ai_fp *fp);
bool afe_ai_fp_same(const afe_ai_fp *a, const afe_ai_fp *b);
bool afe_ai_fp_matches(const struct stat *st, const afe_ai_fp *fp);
int afe_ai_disk_check(int dfd, int action, const char *from, const char *to,
                      const char *target_dir, bool planned_dir,
                      const afe_ai_fp *fp, bool have_fp, bool exec, const char **why);
const char *afe_ai_state_name(int state);
const char *afe_ai_op_action_name(int action);           /* rename / mkdir / move / trash（转储、操作记录用）*/
const char *afe_ai_conflict_name(int c);

/* 清单里能改名的项目在盘上该长什么样：普通文件或者文件夹（替身在建清单时就挡掉了，
 * 这里挡的是别的东西冒名，比如被换成fifo）。核对、执行用的都是它 */
static inline bool afe_ai_rename_stat_ok(const struct stat *st) {
    return S_ISREG(st->st_mode) || S_ISDIR(st->st_mode);
}

/* 撤销收尾统一用这一套：还改着的（欠一次撤销）和撤销失败的都算数，别只看这一轮新失败的项 */
static inline void afe_ai_undo_count(int status, int *left, int *failed) {
    if (status == AFE_AI_S_DONE) (*left)++;
    else if (status == AFE_AI_S_UNDO_FAILED) (*failed)++;
}

/* ------------------------------------------------------------------ */
/* ai_journal.c：操作记录                                              */
/* ------------------------------------------------------------------ */
/* 改盘上的东西之前先写它，之后每改一项再写一次，撤销也靠它。
 * 写在 ~/.FileExplorer/ai-tasks/<任务编号>.json（自测用 AFE_AI_TASKS_DIR 指到沙盒里）。
 * 后台线程只拿自己那份拷贝来写（任务本身只在界面线程上碰），所以传进来的是一行一项的值 */
typedef struct afe_ai_row {
    const char *from, *to, *reason;
    int action;                    /* AFE_AI_A_*（写进操作记录的 action 字段）*/
    afe_ai_fp fp;  bool have_fp;
    bool have_mk;  dev_t mk_dev;  ino_t mk_ino;   /* mkdir 建成的是哪一个（恢复时核对）*/
    int status;                    /* AFE_AI_S_* */
    const char *error;
} afe_ai_row;
/* ------------------------------------------------------------------ */
/* skills/catalog.c：声明式技能（manifest.json + SKILL.md → 右键菜单项）       */
/* ------------------------------------------------------------------ */

void afe_skills_refresh(afe_app *a, bool manual);
bool afe_skills_dir_path(char *out, size_t cap);  /* 扩展目录路径（~/.FileExplorer/skills 或 AFE_SKILLS_DIR）*/
bool afe_skills_extension_dir_path(char *out, size_t cap);
int afe_skills_count(const afe_app *a);
int afe_skills_enabled_count(const afe_app *a);
bool afe_skills_enabled(const afe_app *a, int i);
const char *afe_skills_name(const afe_app *a, int i);
bool afe_skills_top(const afe_app *a, int i);
bool afe_skills_accepts(const afe_app *a, int i, const char *ext);   /* ext：小写、不带点 */
bool afe_skills_accept_name(const afe_app *a, int i, const char *name);   /* 按文件名查它的扩展名再问 */
bool afe_pack_set_enabled(afe_app *a, int pack_idx, bool on);
bool afe_standalone_skill_set_enabled(afe_app *a, int skill_idx, bool on);
void afe_skill_run(afe_app *a, int i);            /* 点了菜单项：后台把选中的文件转成 .md */
void afe_skill_release(afe_app *a);               /* 退出收尾：把没跑完的转换任务叫停 */
void afe_ai_result_release(afe_app *a);           /* 放掉面板上挂着的技能结果（换新、完成、退出）*/
/* 面板对话的追问：把问题挂成一轮（mine），后台接着原来的对话问模型，回答流式回来。
 * skillpanel 的「发送」和自测走同一个入口。q 为空、对话没了、上一次还没问完：不动 */
void afe_ai_result_follow(afe_app *a, const char *q);
/* 重新生成最后一条回答：还没有追问过就按第一轮的原话重发一次；追问过就重发最后一个问题 */
void afe_ai_result_regenerate(afe_app *a);
/* 「完成」：当前这场对话收进历史（能切回来），面板收起 */
void afe_ai_result_finish(afe_app *a);
/* 对话历史：留了几场、第 i 场是什么、切到第 i 场（当前场进历史， picked 成为当前） */
int  afe_ai_history_count(const afe_app *a);
const afe_ai_result *afe_ai_history_at(const afe_app *a, int i);
bool afe_ai_history_pick(afe_app *a, int i);
void afe_ai_hist_clear(afe_app *a);               /* 历史整个放掉（退出收尾用）*/
bool afe_ai_streaming(const afe_app *a);          /* 有流式回答正在到货（技能首答或追问）*/
bool afe_ai_journal_save(const char *id, const char *root, const char *state, const afe_ai_row *rows, int n,
                         char *file_out, size_t cap, char *err, size_t errcap);
bool afe_ai_journal_dir(char *out, size_t cap);   /* 操作记录放在哪个文件夹 */
const char *afe_ai_status_name(int s);            /* pending/done/failed/skipped/undone/undo_failed */

/* ------------------------------------------------------------------ */
/* 密钥（ai_config.c）与操作记录历史/恢复                               */
/* ------------------------------------------------------------------ */
void afe_ai_key_init(afe_app *a);                  /* 启动：钥匙串优先，旧 settings.conf 迁移，失败退回 */
bool afe_ai_key_store(afe_app *a, const char *key);/* 设置框改了密钥：写钥匙串；不可用时退回设置文件 */
bool afe_ai_key_degraded(const afe_app *a);

void afe_ai_jhist_list_ensure(afe_app *a);         /* 需要时读 ai-tasks 里的记录（只读）*/
void afe_ai_jhist_list_reload(afe_app *a);
bool afe_ai_jhist_open(afe_app *a, int index);     /* 读一份记录的详情（只读）*/
void afe_ai_jhist_close(afe_app *a);
void afe_ai_jhist_release(afe_app *a);
const char *afe_ai_jhist_state_label(const char *state);
bool afe_ai_jhist_can_recover(const afe_ai_jview *v, char *why, size_t whycap);
bool afe_ai_jhist_recover(afe_app *a);             /* 起后台任务，保守恢复 */
void afe_ai_jhist_cancel(afe_app *a);

/* ------------------------------------------------------------------ */
/* dupe.c：重复文件清理                                                   */
/* ------------------------------------------------------------------ */
void afe_ai_dupe_begin(afe_app *a, afe_pane *p);  /* 空白处右键的「查找重复文件…」*/
void afe_ai_dupe_cancel(afe_app *a);              /* 扫描、AI 建议、执行中的叫停 */
void afe_ai_dupe_dismiss(afe_app *a);             /* 关掉（结果屏的「完成」）*/
void afe_ai_dupe_toggle_keep(afe_app *a, int row);/* 展示行第 row 行：换这一组的保留份 */
void afe_ai_dupe_confirm(afe_app *a);             /* 把勾上的移到废纸篓 */
int  afe_ai_dupe_rows(const afe_ai_dupe *d);      /* 展示行数（组头 + 成员）*/
bool afe_ai_dupe_is_header(const afe_ai_dupe *d, int row);  /* 这一展示行是不是组头 */
int  afe_ai_dupe_row_group(const afe_ai_dupe *d, int row);  /* 展示行属于哪一组 */
int  afe_ai_dupe_row_member(const afe_ai_dupe *d, int row); /* 展示行是组里的第几个成员（组头是 -1）*/
void afe_ai_dupe_release(afe_app *a);             /* 退出收尾：后台任务叫停、内存放掉 */
void afe_ai_dupe_dump(const afe_ai_dupe *d);      /* 自测的转储：SET ai.dupest… 和 DUPE 行 */
float afe_ai_dupe_seconds(const afe_ai_dupe *d);  /* 扫描进行了几秒（状态条上数秒用）*/

/* ------------------------------------------------------------------ */
/* ui_ai_filter.c：AI 自然语言筛选                                       */
/* ------------------------------------------------------------------ */
void afe_ai_filter_ask(afe_app *a, const char *q);   /* 把输入框里那句话发去问模型 */
bool afe_ai_filter_busy(const afe_app *a);           /* 正在问模型（弹层显示用）*/
void afe_ai_filter_clear(afe_app *a);                /* 清除筛选（同漏斗的重置）*/

/* ------------------------------------------------------------------ */
/* rename/task.c：一个任务从头到尾                                         */
/* ------------------------------------------------------------------ */
void afe_ai_task_begin(afe_app *a, afe_pane *p);       /* 右键菜单里的「智能重命名…」*/
void afe_ai_organize_begin(afe_app *a, afe_pane *p);   /* 空白处右键的「AI 整理此文件夹…」*/
void afe_ai_task_begin_kind(afe_app *a, afe_pane *p, int kind);
bool afe_ai_task_is_result(int state);
void afe_ai_task_retry(afe_app *a);                    /* 分析失败回到选项，执行失败回到已有方案 */
void afe_ai_task_start(afe_app *a);                    /* 「开始分析」：后台去问模型 */
void afe_ai_task_cancel(afe_app *a);                   /* 叫停分析 */
void afe_ai_task_confirm(afe_app *a);                  /* 「确认重命名」：后台去改 */
void afe_ai_task_undo(afe_app *a);                     /* 「撤销」：后台改回去 */
void afe_ai_task_dismiss(afe_app *a);                  /* 「完成」、收起面板：这个任务不要了 */
void afe_ai_workers_wait(int ms);                       /* 等还在跑的工作线程收手（最多 ms 毫秒）：退出的时候用 */
void afe_ai_task_toggle(afe_app *a, int i, bool on);   /* 勾上、去掉一项 */
void afe_ai_task_select_all(afe_app *a, bool on);     /* 全选、全不选（有问题的那几项选不上）*/
void afe_ai_task_blur(afe_app *a, int i);             /* 第 i 项的输入框失焦：补上丢掉的扩展名 */
void afe_ai_task_edited(afe_app *a, int i, const char *name);   /* 用户改了第 i 项的新名字 */
void afe_ai_task_reset(afe_app *a);                    /* 「重置」：回到模型给的建议 */
void afe_ai_task_free(afe_ai_task *t);
void afe_ai_files_free(afe_ai_file *files, int n);     /* 清单里的图片（看图改名）连同数组一起放掉 */
int  afe_ai_task_selected(const afe_ai_task *t);
/* 分析 / 改名进行到了多少秒（agent 状态条用）；没在跑返回 0 */
float afe_ai_task_an_seconds(const afe_ai_task *t);
float afe_ai_task_ex_seconds(const afe_ai_task *t);       /* 勾上了几项 */

/* 自测：改名的时候每改一项睡这么久（毫秒），好在中途点「叫停」。平时是 0 */
extern int afe_ai_test_delay_ms;
extern _Atomic int afe_ai_journal_save_calls;

/* ------------------------------------------------------------------ */
/* 界面（ui_ai_panel.c）                                               */
/* ------------------------------------------------------------------ */
void afe_ai_panel(cui_ctx *ui, afe_app *a);            /* 右边那一整块（afe_ai_frame 调）*/
void afe_ai_panel_toggle(afe_app *a);                  /* 开关面板 */
void afe_ai_model_picker(cui_ctx *ui, afe_app *a, const char *id, bool ghost);   /* 模型选择器（面板、设置共用）*/

#endif /* AFE_AI_INTERNAL_H */
