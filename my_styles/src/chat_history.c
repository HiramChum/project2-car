/*
 * 本地聊天记录实现
 *
 * 内存：一个环形缓冲，只留最近 CHAT_HISTORY_MAX 条。
 * 磁盘：一行一条，追加写。
 *
 * 文件格式（| 分隔，字段内部再做转义）：
 *   kind|mine|target|from|HH:MM|正文
 *   L = 大厅（target 空）
 *   R = 群聊（target 是群名）
 *   P = 私聊（target 是对方昵称）
 *
 * 为什么不用 JSON？
 *   这里只有自己读自己写，没有跨进程约定。行文本用肉眼看就能懂，
 *   出问题直接打开文件就知道哪条坏了，比引一堆解析代码划算。
 *   而且 cJSON 那套还得管内存，这里一行 fprintf 就完事。
 *
 * 为什么正文要转义？
 *   分隔符是 '|'，用户完全可能打出"a|b"。不转义的话字段就串了，
 *   读回来会变成一条完全不认识的消息。所以 '|' 存成 "\p"、
 *   '\' 存成 "\\"。只要正文里出现反斜杠或竖线，就一定能原样还原。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "chat_history.h"
#include "chat_user.h"

/* 文件行数上限。超过就按内存里的环形缓冲重写一遍，把最老的挤掉 */
#define FILE_LINES_MAX 400

/* 一行序列化后的最大长度：正文 320 转义后最多翻一倍，留足余量 */
#define LINE_MAX       1024

typedef struct {
    chat_kind_t kind;
    bool        mine;
    char        target[CHAT_ROOM_NAME_LEN];
    char        from[USER_NICK_LEN];
    char        text[CHAT_HISTORY_TEXT_LEN];
    char        tm[8];
} hist_msg_t;

static hist_msg_t s_ring[CHAT_HISTORY_MAX];
static int        s_count;      /* 有效条数，最多 CHAT_HISTORY_MAX */
static int        s_head;       /* 下一条要写的槽位 */
static int        s_lines;      /* 磁盘上当前有多少行（估算，用于触发压缩） */

/* ==================== 环形缓冲 ==================== */

static void ring_push(const hist_msg_t *m)
{
    s_ring[s_head] = *m;
    s_head = (s_head + 1) % CHAT_HISTORY_MAX;

    if (s_count < CHAT_HISTORY_MAX)
        s_count++;
}

/* 按"从旧到新"取第 i 条。i=0 是最老的 */
static const hist_msg_t *ring_at(int i)
{
    int idx;

    if (i < 0 || i >= s_count)
        return NULL;

    idx = (s_head - s_count + i) % CHAT_HISTORY_MAX;
    if (idx < 0)
        idx += CHAT_HISTORY_MAX;

    return &s_ring[idx];
}

/* ==================== 字段转义 ==================== */

static void escape_field(const char *in, char *out, int out_len)
{
    int j = 0;

    if (in == NULL)
        in = "";

    for (; *in != '\0' && j < out_len - 2; in++) {
        if (*in == '\\' || *in == '|') {
            out[j++] = '\\';
            out[j++] = (*in == '|') ? 'p' : '\\';
        } else if (*in == '\n' || *in == '\r') {
            /* 一行一条记录，正文里的换行必须压成空格 */
            out[j++] = ' ';
        } else {
            out[j++] = *in;
        }
    }

    out[j] = '\0';
}

static void unescape_field(const char *in, char *out, int out_len)
{
    int j = 0;

    while (*in != '\0' && j < out_len - 1) {
        if (*in == '\\' && in[1] != '\0') {
            in++;
            out[j++] = (*in == 'p') ? '|' : *in;
            in++;
        } else {
            out[j++] = *in++;
        }
    }

    out[j] = '\0';
}

/* ==================== 序列化 / 解析 ==================== */

static void build_line(const hist_msg_t *m, char *out, int out_len)
{
    char t_target[CHAT_ROOM_NAME_LEN * 2];
    char t_from[USER_NICK_LEN * 2];
    char t_text[CHAT_HISTORY_TEXT_LEN * 2];

    escape_field(m->target, t_target, (int)sizeof(t_target));
    escape_field(m->from, t_from, (int)sizeof(t_from));
    escape_field(m->text, t_text, (int)sizeof(t_text));

    snprintf(out, (size_t)out_len, "%c|%d|%s|%s|%s|%s",
             (m->kind == CHAT_KIND_ROOM)    ? 'R' :
             (m->kind == CHAT_KIND_PRIVATE) ? 'P' : 'L',
             m->mine ? 1 : 0,
             t_target, t_from, m->tm, t_text);
}

/*
 * 按未转义的 '|' 切字段。返回切出来的个数。
 * 遇到 '\' 就跳过下一个字符，保证被转义的 '|' 不会被当成分隔符。
 */
static int split_line(char *line, char **out, int max)
{
    int n = 0;
    char *p = line;

    out[n++] = p;

    while (*p != '\0' && n < max) {
        if (*p == '\\' && p[1] != '\0') {
            p += 2;
            continue;
        }
        if (*p == '|') {
            *p = '\0';
            out[n++] = p + 1;
        }
        p++;
    }

    return n;
}

static bool parse_line(char *line, hist_msg_t *m)
{
    char *f[6];
    int n;

    if (line == NULL || m == NULL)
        return false;

    n = split_line(line, f, 6);
    if (n < 6)
        return false;       /* 字段不全，当坏行丢掉 */

    switch (f[0][0]) {
    case 'R': m->kind = CHAT_KIND_ROOM;    break;
    case 'P': m->kind = CHAT_KIND_PRIVATE; break;
    case 'L': m->kind = CHAT_KIND_LOBBY;   break;
    default:  return false;
    }

    m->mine = (atoi(f[1]) != 0);

    unescape_field(f[2], m->target, (int)sizeof(m->target));
    unescape_field(f[3], m->from, (int)sizeof(m->from));
    unescape_field(f[5], m->text, (int)sizeof(m->text));

    snprintf(m->tm, sizeof(m->tm), "%s", f[4]);

    return (m->text[0] != '\0');
}

/* ==================== 落盘 ==================== */

static int append_line(const char *line)
{
    FILE *f = fopen(CHAT_HISTORY_FILE, "a");

    if (f == NULL) {
        printf("[history] 写不了 %s，聊天记录只在内存里\n", CHAT_HISTORY_FILE);
        return -1;
    }

    fprintf(f, "%s\n", line);
    fclose(f);

    return 0;
}

/* 用内存里的环形缓冲整体重写文件，把过老的记录挤掉 */
static void rewrite_all(void)
{
    FILE *f = fopen(CHAT_HISTORY_FILE, "w");
    char line[LINE_MAX];
    int i;

    if (f == NULL) {
        printf("[history] 重写 %s 失败\n", CHAT_HISTORY_FILE);
        return;
    }

    for (i = 0; i < s_count; i++) {
        const hist_msg_t *m = ring_at(i);

        if (m == NULL)
            continue;

        build_line(m, line, (int)sizeof(line));
        fprintf(f, "%s\n", line);
    }

    fclose(f);
    s_lines = s_count;
}

/* ==================== 对外接口 ==================== */

static void now_hm(char *out, int out_len)
{
    time_t t = time(NULL);
    struct tm *lt = localtime(&t);

    if (lt == NULL) {
        out[0] = '\0';
        return;
    }

    strftime(out, (size_t)out_len, "%H:%M", lt);
}

int chat_history_load(void)
{
    FILE *f = fopen(CHAT_HISTORY_FILE, "r");
    char line[LINE_MAX];
    hist_msg_t m;
    int loaded = 0;

    s_count = 0;
    s_head  = 0;
    s_lines = 0;

    if (f == NULL)
        return -1;          /* 第一次跑没这个文件，正常 */

    while (fgets(line, (int)sizeof(line), f) != NULL) {
        size_t n = strlen(line);

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';

        if (n == 0)
            continue;

        memset(&m, 0, sizeof(m));

        if (!parse_line(line, &m))
            continue;

        ring_push(&m);
        loaded++;
    }

    fclose(f);

    /*
     * 读的时候可能塞了 400 行进来，内存只留了 200 条。
     * 这里立刻重写一次，让磁盘和内存对齐，顺便把超龄记录清掉 ——
     * 否则文件会一直长，板子上 flash 越读越慢。
     */
    rewrite_all();

    printf("[history] 载入 %d 条，保留最近 %d 条\n", loaded, s_count);

    return 0;
}

/*
 * 这条记录是不是当前会话的。
 *
 * 每个联系人、每个群都各自一个聊天窗口，切换窗口时 chat_page 会清空列表
 * 再调本函数重放。如果这里不过滤，一换窗口就把别处聊过的东西全糊上来，
 * 看起来像"串台"。
 */
static bool replay_match(const hist_msg_t *m)
{
    const char *cur_room = chat_page_get_room();
    const char *cur_peer = chat_page_get_target();

    switch (m->kind) {
    case CHAT_KIND_ROOM:
        return (cur_room != NULL && strcmp(cur_room, m->target) == 0);

    case CHAT_KIND_PRIVATE:
        return (cur_peer != NULL && strcmp(cur_peer, m->target) == 0);

    case CHAT_KIND_LOBBY:
    default:
        /*
         * 大厅聊天已取消：这类没有接收者的老记录不再重放。
         * 文件里仍然保留（不删用户数据），只是不再显示出来。
         */
        return false;
    }
}

void chat_history_replay(void)
{
    int i;
    int drawn = 0;

    if (s_count <= 0)
        return;

    /*
     * 先把布局算一遍。add_chat_line 要用"列表当前宽度"去算气泡最大宽度，
     * 而页面刚建出来还没跑过布局时宽度是 0，气泡会被压成 80px 的窄条，
     * 200 条历史全变成竖着的细长条 —— 这个坑很隐蔽，只在重启时才看得见。
     */
    lv_obj_update_layout(lv_scr_act());

    for (i = 0; i < s_count; i++) {
        const hist_msg_t *m = ring_at(i);

        if (m == NULL)
            continue;

        if (!replay_match(m))
            continue;

        drawn++;

        /*
         * 走回放入口而不是 chat_page_add_group_msg：
         * 后者要靠 chat_client_my_nick() 判断归属，而此刻还没连上服务器，
         * 昵称是空的，自己发的消息会被画成别人发的。
         */
        chat_page_add_replay_msg(m->kind, m->target, m->from, m->text,
                                 m->mine, m->tm);
    }

    /*
     * 回放时每条都会滚到底，但此刻聊天页还没被显示过，
     * 列表高度可能还在变，最后一次滚动会被 clamp 到旧高度。
     * 所以回放完再补一次"滚到底"，保证用户切到聊天页看到的是最新一条。
     */
    chat_page_scroll_to_bottom();

    printf("[history] 回放 %d/%d 条\n", drawn, s_count);
}

void chat_history_record(chat_kind_t kind, const char *target,
                         const char *from, const char *text, bool mine)
{
    hist_msg_t m;
    char line[LINE_MAX];

    if (text == NULL || text[0] == '\0')
        return;

    memset(&m, 0, sizeof(m));
    m.kind = kind;
    m.mine = mine;

    snprintf(m.target, sizeof(m.target), "%s", (target != NULL) ? target : "");
    snprintf(m.from, sizeof(m.from), "%s", (from != NULL) ? from : "?");
    snprintf(m.text, sizeof(m.text), "%s", text);
    now_hm(m.tm, sizeof(m.tm));

    ring_push(&m);

    build_line(&m, line, (int)sizeof(line));

    if (append_line(line) == 0) {
        s_lines++;

        /* 文件涨到上限就压缩一次，把内存里已经丢掉的那些从磁盘也清掉 */
        if (s_lines > FILE_LINES_MAX)
            rewrite_all();
    }
}

void chat_history_clear(void)
{
    s_count = 0;
    s_head  = 0;
    s_lines = 0;

    remove(CHAT_HISTORY_FILE);
}