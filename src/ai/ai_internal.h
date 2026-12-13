/*
 * ai_internal.h —— AI 模块内部共用的类型和函数
 *
 * 只有 src/ai/ 和 tests/selftest.c 用；程序别的地方只认 ai.h。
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
#include "../afe.h"
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>

#define AFE_AI_MAX_FILES   200     /* 一个任务最多带这么多文件 */
#define AFE_AI_BATCH        40     /* 一次请求带几个文件：分批发，请求和回答都不会太长 */
#define AFE_AI_REASON_MAX   96     /* 一条建议的理由最多这么长（字节）*/
#define AFE_AI_HEAD_MAX    1024    /* 附带正文时每个文件最多读这么多字节 */
#define AFE_AI_KEY_MAX     256
#define AFE_AI_JOURNAL_MAX  50     /* 操作记录最多留这么多份，多的从最旧的删 */

/* ------------------------------------------------------------------ */
/* 配置（ai_config.c）                                                 */
/* ------------------------------------------------------------------ */
typedef struct afe_ai_cfg {
    bool enabled;
    char url[256];                 /* 接口地址，不带结尾的 /chat/completions */
    char model[64];
    char key[AFE_AI_KEY_MAX];      /* 明文，只在本进程和设置文件里 */
    char effort[16];               /* 思考力度 low / medium / high；none 是不传 */
    bool have_temp;  float temperature;   /* 采样温度（ai.temperature，空是不传）*/
    int max_tokens;                /* 单次回复的 token 上限（ai.max_tokens，载入时算好）*/
} afe_ai_cfg;

void afe_ai_cfg_load(const afe_app *a, afe_ai_cfg *c);        /* 从设置里读，没填的补上默认值 */
const char *afe_ai_default_url(void);                         /* 没填接口地址时用的 */
const char *afe_ai_default_model(void);                       /* 没填模型时用的 */
bool afe_ai_ready(const afe_app *a);                          /* 开关开着，地址和模型有效，密钥不为空 */
/* 对话历史留几场（settings.conf 的 ai.history，默认 4；0 是不留，最多 8）*/
int  afe_ai_history_max(const afe_app *a);
/* 记下的模型名单（settings.conf 的 ai.models，一行逗号分隔，最多 8 个）。
 * load 把「当前模型、默认模型」也并进去（去重），names 每个有 64 字节 */
int  afe_ai_models_load(const afe_app *a, char names[][64], int max);
int  afe_ai_models_load(const afe_app *a, char names[][64], int max);
bool afe_ai_model_remember(afe_app *a, const char *name);         /* 记一个模型（去重，新的在前，最多 8 个）*/
bool afe_ai_model_use(afe_app *a, const char *name);              /* 换当前模型（存 ai.model，记进名单）*/
/* 接口地址合不合规矩：https；http 只许本机回环地址；不带用户名密码、? 和 #。
 * 合规矩时 host 里写上「主机名」或「主机名:端口」（面板上告诉用户数据发去哪里），返回 true */
bool afe_ai_url_check(const char *url, char *host, size_t hostcap, char *err, size_t errcap);
int  afe_ai_timeout(void);                                     /* 一次请求最多等几秒 */
int  afe_ai_follow_turns(const afe_app *a);                    /* 追问带最近几轮（ai.follow_turns，默认 8）*/
bool afe_ai_vision(const afe_app *a);                          /* 接口支不支持图片（ai.vision，默认支持）*/
int  afe_ai_max_tokens(const afe_app *a);                      /* 单次回复的 token 上限（ai.max_tokens，默认 8192）*/
long afe_ai_context_limit(const afe_app *a);                   /* 上下文长度（ai.context，0 是不知道：面板不画占用）*/

/* ------------------------------------------------------------------ */
/* 网络（ai_http_mac.m）                                               */
/* ------------------------------------------------------------------ */
#include "ai_http.h"

/* ------------------------------------------------------------------ */
/* 模型请求（ai_client.c）                                             */
/* ------------------------------------------------------------------ */
/* 发一轮对话，把回答的正文放进 *text（malloc 的，调用方放掉）。
 * 出错时 err 里是给用户看的一句话，已经把密钥从服务端的原话里抹掉 */
bool afe_ai_chat(const afe_ai_cfg *c, const char *system, const char *user, int max_tokens,
                 const volatile int *cancel, char **text, char *err, size_t errcap);
/* 同上，多带一张图片（data URL，data:image/png;base64,… 那种）：content 用数组那套发出去。
 * 技能的 input=image 走这一个；不带图的一律走 afe_ai_chat */
bool afe_ai_chat_image(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                       int max_tokens, const volatile int *cancel, char **text, char *err, size_t errcap);
/* 「测试连接」：同一次最短的对话。成功时 err 是空的 */
bool afe_ai_ping(const afe_ai_cfg *c, const volatile int *cancel, char *err, size_t errcap);

/* 流式的一轮对话（OpenAI 兼容接口的 stream:true，SSE）：回答一段一段到，
 * 每到一段就追加进 st（st->mx 保护着，界面线程随时能读快照）。
 * 服务器不支持流式（回的是整段 JSON）也能用：最后当成一次普通回答读出来。 */
typedef struct afe_ai_stream {
    pthread_mutex_t mx;
    char *text;                    /* 到目前为止的回答（读写都在 mx 里）*/
    size_t len, cap;
    long prompt_tok, completion_tok;   /* 服务器报的 token 用量（有就记下，没有是 0）*/
} afe_ai_stream;

void afe_ai_stream_init(afe_ai_stream *st);
void afe_ai_stream_free(afe_ai_stream *st);
void afe_ai_stream_reset(afe_ai_stream *st);                   /* 清空重来（新一轮回答）*/
/* 界面线程读快照：拷进 buf（截到 cap - 1），返回此刻的字节数。随时可调 */
size_t afe_ai_stream_snapshot(const afe_ai_stream *st, char *buf, size_t cap);
/* 接管累积好的全文（malloc 的整块移交给调用方，st 清回空）：回答收完的时候用 */
char *afe_ai_stream_take(afe_ai_stream *st);
/* 这轮回答的 token 用量（服务器的 usage；没报是 0）*/
void afe_ai_stream_usage(const afe_ai_stream *st, long *prompt_tok, long *completion_tok);

bool afe_ai_chat_stream(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                        int max_tokens, const volatile int *cancel, afe_ai_stream *st, char *err, size_t errcap);

/* ------------------------------------------------------------------ */
/* 正文（ai_extract.c）                                                */
/* ------------------------------------------------------------------ */
/* 这个文件适不适合把正文开头附上：只有几种纯文本文档，不是隐藏文件，也不太大 */
bool afe_ai_text_file(const char *name, uint64_t size);
/* 读文件的开头（最多 cap - 1 个字节）。不是完整的 UTF-8、或者看着像二进制返回 false */
bool afe_ai_read_head(int dfd, const char *name, char *out, size_t cap);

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
} afe_ai_file;

/* 方案里的一条，核对的结果也在上面 */
enum { AFE_AI_C_NONE = 0, AFE_AI_C_ILLEGAL, AFE_AI_C_SAME, AFE_AI_C_TAKEN, AFE_AI_C_DUP, AFE_AI_C_EXT, AFE_AI_C_GONE };
enum { AFE_AI_S_PENDING = 0, AFE_AI_S_DONE, AFE_AI_S_FAILED, AFE_AI_S_SKIPPED, AFE_AI_S_UNDONE, AFE_AI_S_UNDO_FAILED };

typedef struct afe_ai_op {
    int file;                      /* files 里的下标 */
    char from[AFE_NAME_MAX], to[AFE_NAME_MAX];
    char orig_to[AFE_NAME_MAX];    /* 模型给的建议（原样留着，「重置」用它）*/
    char reason[AFE_AI_REASON_MAX];
    afe_ai_fp fp;  bool have_fp;
    int conflict;                  /* AFE_AI_C_*，0 是没问题（这一项不能改）*/
    char why[128];                 /* 有问题时的一句说明 */
    int disk;  char disk_why[96];  /* 上一次连磁盘一起核对时查出来的问题（文件不在了、名字被占）。
                                    * 用户改名字只重新算不用碰磁盘的那几项，这两样留着 */
    bool selected;                 /* 用户勾上的才改 */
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
    char system[8192];             /* 发给模型的 system 提示词：kind=rename 的技能把它写成 SKILL.md。
                                    * 空着用内置的那份契约（老入口、自测直接 begin 的场景）*/
    int state;
    int strategy;  char project[64];  bool send_text;   /* 用户选的 */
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
typedef struct afe_ai_sugg { int file; char to[AFE_NAME_MAX]; char reason[AFE_AI_REASON_MAX]; } afe_ai_sugg;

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
    char skill_slug[AFE_NAME_MAX]; /* 技能的文件夹名（重新生成时认它）*/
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
    char id[AFE_NAME_MAX];         /* 包唯一标识（meta.json 的 id，缺省为目录名）*/
    char slug[AFE_NAME_MAX];                 /* 所在文件夹名 */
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
    char slug[AFE_NAME_MAX];                 /* 技能的文件夹名 */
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
    bool is_rename;                /* manifest 的 kind："rename" 是任务型技能——回答不走「一段话」，
                                    * 走重命名方案的全套（清单、面板逐条确认、操作记录、撤销）。
                                    * SKILL.md 是发给模型的 system 提示词；菜单项对「选中 ≥1」显示 */
} afe_ai_skill;

struct afe_ai {                      /* 不透明的类型在 app.h 里已经声明过了（typedef struct afe_ai afe_ai）*/
    bool panel;                    /* 右边的面板开着 */
    afe_ai_result *result;         /* 面板上挂着的技能对话（output=panel；当前的一场）*/
    unsigned result_version;       /* 每份新结果有自己的滚动位置 */
    /* 对话历史：最近用过的在前，最多 ai.history 场（默认 4，设置里改）。
     * 全在内存里，退出就没——对话里带着文件正文和模型的回答，不落盘 */
    afe_ai_result *hist[8];
    int hist_n;
    afe_ai_stream stream;          /* 正在到货的回答（技能首答、追问共用；一次只有一个流式任务）*/
    char live_skill[64];           /* 正在跑的技能（面板的「生成中」一屏用它）*/
    char live_src[AFE_NAME_MAX];   /* 它处理的源文件名 */
    float panel_w;                 /* 面板的宽度（拖左缘的把手改；0 是还没拖过）*/
    bool split_drag;               /* 正在拖面板的宽度 */
    bool split_hot;                /* 鼠标悬在把手上（上一帧）*/
    float split_w0, split_mx0;     /* 拖动开始时的宽度和鼠标位置 */
    afe_ai_task *task;             /* 现在这个任务；NULL 没有 */
    afe_job *job;                  /* 正在给它干活的后台任务 */
    int opt_strategy;  char opt_project[64];  bool opt_text;   /* 开始分析那一屏里选的 */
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
    bool reveal;                   /* 设置框画出来以后要把 AI 那一栏滚进可见范围 */
    cui_id sec_id;                 /* 设置框里 AI 那一栏的编号 */
    cui_rect dbg_sec;              /* 自测：那一栏上一帧的矩形 */
    afe_job *ping;  bool ping_ok;  char ping_msg[192];   /* 「测试连接」 */
    /* 声明式技能（ai_skill.c）：支持技能包（meta.json + skills/）与散装单技能（manifest.json + SKILL.md），
     * 级联菜单打开或设置里点重新扫描时扫描，放进去新技能包菜单立刻就有 */
    afe_ai_pack packs[16];         /* 识别到的技能包，最多 16 个 */
    int pack_n;
    afe_ai_skill skills[32];       /* 加载好的技能，最多 32 个 */
    int skill_n;                   /* 加载了几个 */
    afe_job *skill_job;            /* 正在后台转换的那个（一次一个）*/
    bool skills_scanned;           /* 这一次级联打开已经扫过 skills 文件夹（关掉就清，下次再扫）*/
    /* 自测：上一帧各块的矩形（高为 0 是这一帧没画出来）*/
    cui_rect dbg_btn;              /* 标题栏里的 AI 按钮 */
    cui_rect dbg_start, dbg_confirm, dbg_undo, dbg_reset, dbg_cancel, dbg_done;   /* 面板里的几个按钮 */
    cui_rect dbg_copy, dbg_result_done;   /* 结果屏的「复制」「完成」 */
    cui_rect dbg_composer;         /* 追问输入框（上一帧的矩形，自测要去点它）*/
    cui_rect dbg_model;            /* 模型选择器（面板、设置里都有）*/
    cui_rect dbg_text;              /* 「附带文本文件的开头」那个勾选框 */
    cui_rect dbg_chk, dbg_edit;    /* 方案里第一行的勾选框、新名字的输入框（上一帧的矩形）*/
    cui_id dbg_chk0;               /* 那个勾选框的编号（画完它以后才知道）*/
    cui_rect dbg_row;              /* 右键菜单里「AI 智能操作」那一项 */
    cui_rect dbg_item, dbg_item2;  /* 级联菜单里的「智能重命名…」「AI 设置…」*/
    cui_rect dbg_skill[4];         /* 级联菜单里的技能项（最多记 4 个）*/
    int dbg_skill_n;               /* 这一帧画出来几个技能项 */
    cui_rect dbg_test;             /* 设置框里的「测试连接」*/
    cui_rect dbg_switch;           /* 设置框里的「启用 AI 功能」*/
    cui_rect dbg_url;              /* 设置框里的接口地址 */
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
/* 把 s 截短到 cap - 1 个字节以内，不切断一个汉字（buf 至少有 cap 这么大）*/
void afe_ai_cut_utf8(char *s, size_t cap);
/* 名字能不能当文件名用：不能时 why 里说原因 */
bool afe_ai_name_ok(const char *s, char *why, size_t cap);
/* 文件的建议丢了扩展名、或者把扩展名写成了别的：换回原来的（文件夹没有扩展名的说法，原样保留）*/
void afe_ai_op_fix_ext(afe_ai_op *op, uint8_t kind);
/* 核对整个方案，有问题的那一条标出来、去掉勾选。
 * dfd >= 0（打开着的那个文件夹）时连磁盘一起看：名字是不是已经被占了、文件还在不在、还是不是
 * 分析时的那一个。只能在后台线程上调。dfd < 0 只做不用碰磁盘的那几项（用户每敲一个字都会调，
 * 在界面线程上）；上一次在磁盘上查出来的问题原样留着 */
void afe_ai_plan_validate(afe_ai_task *t, int dfd);
void afe_ai_fp_of(const struct stat *st, afe_ai_fp *fp);
bool afe_ai_fp_same(const afe_ai_fp *a, const afe_ai_fp *b);
const char *afe_ai_state_name(int state);
const char *afe_ai_conflict_name(int c);

/* 清单里能改名的项目在盘上该长什么样：普通文件或者文件夹（替身在建清单时就挡掉了，
 * 这里挡的是别的东西冒名，比如被换成fifo）。核对、执行用的都是它 */
static inline bool afe_ai_rename_stat_ok(const struct stat *st) {
    return S_ISREG(st->st_mode) || S_ISDIR(st->st_mode);
}

/* ------------------------------------------------------------------ */
/* ai_journal.c：操作记录                                              */
/* ------------------------------------------------------------------ */
/* 改盘上的东西之前先写它，之后每改一项再写一次，撤销也靠它。
 * 写在 ~/.FileExplorer/ai-tasks/<任务编号>.json（自测用 AFE_AI_TASKS_DIR 指到沙盒里）。
 * 后台线程只拿自己那份拷贝来写（任务本身只在界面线程上碰），所以传进来的是一行一项的值 */
typedef struct afe_ai_row {
    const char *from, *to, *reason;
    afe_ai_fp fp;  bool have_fp;
    int status;                    /* AFE_AI_S_* */
    const char *error;
} afe_ai_row;
/* ------------------------------------------------------------------ */
/* ai_skill.c：声明式技能（manifest.json + SKILL.md → 右键菜单项）       */
/* ------------------------------------------------------------------ */

void afe_skills_rescan(afe_app *a);               /* 重新扫 skills 文件夹（级联菜单每次打开都扫）*/
bool afe_skills_dir_path(char *out, size_t cap);  /* 扩展目录路径（~/.FileExplorer/skills 或 AFE_SKILLS_DIR）*/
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

/* ------------------------------------------------------------------ */
/* ai_task.c：一个任务从头到尾                                         */
/* ------------------------------------------------------------------ */
void afe_ai_task_begin(afe_app *a, afe_pane *p);       /* 右键菜单里的「智能重命名…」*/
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
int  afe_ai_task_selected(const afe_ai_task *t);
/* 分析 / 改名进行到了多少秒（agent 状态条用）；没在跑返回 0 */
float afe_ai_task_an_seconds(const afe_ai_task *t);
float afe_ai_task_ex_seconds(const afe_ai_task *t);       /* 勾上了几项 */

/* 自测：改名的时候每改一项睡这么久（毫秒），好在中途点「叫停」。平时是 0 */
extern int afe_ai_test_delay_ms;

/* ------------------------------------------------------------------ */
/* 界面（ui_ai_panel.c）                                               */
/* ------------------------------------------------------------------ */
void afe_ai_panel(cui_ctx *ui, afe_app *a);            /* 右边那一整块（afe_ai_frame 调）*/
void afe_ai_panel_toggle(afe_app *a);                  /* 开关面板 */
void afe_ai_model_picker(cui_ctx *ui, afe_app *a, const char *id, bool ghost);   /* 模型选择器（面板、设置共用）*/

#endif /* AFE_AI_INTERNAL_H */
