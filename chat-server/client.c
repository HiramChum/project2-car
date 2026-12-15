/*
 * 聊天室客户端（TCP，终端版）
 *
 * 线程分工（和 LVGL 版完全对应）：
 *   接收线程   ≈ net_thread      socket -> chat_queue_push     （绝不碰 UI）
 *   发送线程   ≈ 发送按钮回调     stdin  -> send                （LVGL 版里改成 push 发队列）
 *   主线程     ≈ LVGL 主循环     chat_queue_pop -> ui_show_message
 *
 * 协议：一行一个 JSON，'\n' 结尾，和服务器完全对称。
 *   上行 hello / set / msg / pm / friend / unfriend / friends
 *         / gcreate / gjoin / gmsg / gleave / groups
 *   下行 sys / err / msg / pm / roster / nick / friend / unfriend / friends
 *         / groups / gmsg
 *
 * 编译：make chat_client
 * 运行：./chat_client <服务器IP> [端口] [昵称]
 *       直接打字 = 大厅发言；"@昵称 空格 内容" = 私聊；
 *       "/help" 看全部命令；quit 退出
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "chat_queue.h"
#include "cJSON.h"

#define DEFAULT_PORT 8888
#define ACC_LEN      8192       /* 不小于 CHAT_MSG_LEN，能装下一条完整 roster */
#define UI_PERIOD    100        /* 相当于 lv_timer 的周期，单位 ms */
#define NICK_LEN     32

static int g_sock = -1;
static volatile int g_running = 1;
static chat_queue_t g_in;       /* 接收线程 -> 主线程 */

static char g_nick[NICK_LEN] = "终端用户";
static char g_server_nick[NICK_LEN];    /* 服务器最终确认的昵称（可能被去重改过） */

/* ================= JSON 小工具 ================= */

static const char *jstr(cJSON *obj, const char *key)
{
    cJSON *it;

    if (obj == NULL)
        return NULL;

    it = cJSON_GetObjectItem(obj, key);
    if (it == NULL || it->type != cJSON_String)
        return NULL;

    return it->valuestring;
}

/* 往 socket 写一行 JSON（本函数负责 Delete） */
static void send_obj(cJSON *obj)
{
    char *txt;
    char line[CHAT_MSG_LEN];

    if (obj == NULL)
        return;

    txt = cJSON_PrintUnformatted(obj);
    if (txt != NULL) {
        snprintf(line, sizeof(line), "%s\n", txt);
        send(g_sock, line, strlen(line), 0);
        free(txt);
    }

    cJSON_Delete(obj);
}

/* ================= 这一层就是要换成 LVGL 的地方 ================= */

/*
 * 相当于 lv_label_set_text。
 * 服务器发来的都是 JSON，直接 printf 是一坨括号，
 * 所以这里按 t 字段翻译成人话。
 */
static void ui_show_message(const char *text)
{
    cJSON *root;
    const char *t;

    if (text == NULL || text[0] == '\0')
        return;

    root = cJSON_Parse(text);

    /* 解析失败：纯文本提示，原样显示 */
    if (root == NULL) {
        printf("%s", text);
        fflush(stdout);
        return;
    }

    t = jstr(root, "t");

    if (t == NULL) {
        /* 没类型字段，不显示 */
    } else if (strcmp(t, "sys") == 0 || strcmp(t, "err") == 0) {
        printf("*** %s ***\n", jstr(root, "text") ? jstr(root, "text") : "");
    } else if (strcmp(t, "msg") == 0) {
        printf("%s: %s\n", jstr(root, "from"), jstr(root, "text"));
    } else if (strcmp(t, "pm") == 0) {
        cJSON *self = cJSON_GetObjectItem(root, "self");

        if (self != NULL && self->type == cJSON_True)
            printf("[私聊] 我 -> %s: %s\n", jstr(root, "to"), jstr(root, "text"));
        else
            printf("[私聊] %s: %s\n", jstr(root, "from"), jstr(root, "text"));
    } else if (strcmp(t, "gmsg") == 0) {
        printf("[群 %s] %s: %s", jstr(root, "room"), jstr(root, "from"),
               jstr(root, "text"));
        putchar(10);
    } else if (strcmp(t, "friend") == 0 || strcmp(t, "unfriend") == 0) {
        printf("*** %s %s ***", t[0] == 'f' ? "好友" : "解除好友",
               jstr(root, "who") ? jstr(root, "who") : "");
        putchar(10);
    } else if (strcmp(t, "friends") == 0) {
        cJSON *arr = cJSON_GetObjectItem(root, "list");
        int cnt = (arr != NULL) ? cJSON_GetArraySize(arr) : 0;

        printf("*** 好友 %d 个:", cnt);
        for (int i = 0; i < cnt; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);

            if (it != NULL && it->valuestring != NULL)
                printf(" %s", it->valuestring);
        }
        printf(" ***");
        putchar(10);
    } else if (strcmp(t, "groups") == 0) {
        cJSON *arr = cJSON_GetObjectItem(root, "list");
        int cnt = (arr != NULL) ? cJSON_GetArraySize(arr) : 0;

        /*
         * 群列表要连成员一起打出来，否则终端用户根本不知道
         * 群里都有谁，也就没法演示"多人在同一个群"。
         * 序号 [n] 是给人看的，方便直接用 /gjoin 第几个 —— 但群名才是主键，
         * 姐姐建议直接敲群名，序号只作参考。
         */
        printf("*** 群 %d 个 ***\n", cnt);

        for (int i = 0; i < cnt; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);
            cJSON *n;
            cJSON *c;
            cJSON *m;

            if (it == NULL)
                continue;

            /* 老版服务器只推字符串，新版推 {n,c,m}，两种都得认 */
            if (it->valuestring != NULL) {
                printf("  [%d] %s\n", i + 1, it->valuestring);
                continue;
            }

            n = cJSON_GetObjectItem(it, "n");
            c = cJSON_GetObjectItem(it, "c");
            m = cJSON_GetObjectItem(it, "m");

            printf("  [%d] %s (%d人)", i + 1,
                   (n != NULL && n->valuestring != NULL) ? n->valuestring : "?",
                   (c != NULL) ? (int)c->valueint : 0);

            if (m != NULL && m->type == cJSON_Array) {
                int mc = cJSON_GetArraySize(m);

                if (mc > 0) {
                    printf(" 成员:");
                    for (int k = 0; k < mc; k++) {
                        cJSON *mm = cJSON_GetArrayItem(m, k);

                        if (mm != NULL && mm->valuestring != NULL)
                            printf(" %s", mm->valuestring);
                    }
                }
            }
            printf("\n");
        }
        fflush(stdout);
    } else if (strcmp(t, "roster") == 0) {
        cJSON *users = cJSON_GetObjectItem(root, "users");
        int cnt = (users != NULL) ? cJSON_GetArraySize(users) : 0;
        int i;

        printf("*** 在线 %d 人:", cnt);
        for (i = 0; i < cnt; i++)
            printf(" %s", jstr(cJSON_GetArrayItem(users, i), "n"));
        printf(" ***\n");
    } else if (strcmp(t, "nick") == 0) {
        const char *n = jstr(root, "nick");

        if (n != NULL) {
            snprintf(g_server_nick, sizeof(g_server_nick), "%s", n);
            printf("*** 你的昵称是 %s ***\n", g_server_nick);
        }
    }

    cJSON_Delete(root);
    fflush(stdout);
}

/* 相当于 lv_timer 回调 */
static void ui_timer_cb(void)
{
    chat_msg_t m;

    while (chat_queue_pop(&g_in, &m))
        ui_show_message(m.text);
}

/* ================= 网络层 ================= */

static void *recv_thread(void *arg)
{
    char acc[ACC_LEN];
    int acc_len = 0;

    (void)arg;

    while (g_running) {
        int n = recv(g_sock, acc + acc_len, ACC_LEN - acc_len - 1, 0);
        char *start;
        char *nl;
        int rest;

        if (n <= 0)
            break;

        acc_len += n;
        acc[acc_len] = '\0';

        /* 按 '\n' 切分：一次可能来好几条，也可能只有半条 */
        start = acc;
        while ((nl = strchr(start, '\n')) != NULL) {
            int len = (int)(nl - start);

            if (len > 0) {
                char line[CHAT_MSG_LEN];
                int cp = (len < CHAT_MSG_LEN) ? len : CHAT_MSG_LEN - 1;

                memcpy(line, start, cp);
                line[cp] = '\0';

                if (!chat_queue_push(&g_in, line))
                    printf("[警告] 显示队列已满，丢弃一条消息\n");
            }
            start = nl + 1;
        }

        rest = acc_len - (int)(start - acc);
        memmove(acc, start, rest);
        acc_len = rest;
    }

    /* 服务器断开或本地主动退出，都走这里 */
    chat_queue_close(&g_in);
    g_running = 0;
    return NULL;
}

/* ================= 斜杠命令（补上和图形界面同等的操作能力） ================= */

/*
 * 图形界面点按钮做的事，这里都用一条命令对应上。
 * 命令表放在这里，是为了和 chat_page.c 里那排按钮一一对照：
 *   建群按钮   -> /gcreate
 *   加群按钮   -> /gjoin
 *   退群按钮   -> /gleave
 *   群内发送   -> /g
 *   加/删好友  -> /friend /unfriend
 *   改昵称     -> /nick
 *
 * 为什么命令用 '/' 开头而不是直接写 "gcreate xxx"：
 *   大厅里说话是最高频的操作，不能让"以 g 开头的句子"被当成命令吃掉。
 *   加上 '/' 之后，普通消息永远不会和命令撞车。
 */

static void cmd_help(void)
{
    printf(
        "可用命令（都以 / 开头，单独一行回车发送）:\n"
        "  /help              看这份帮助\n"
        "  /nick 新昵称        改昵称\n"
        "  /friend 昵称        加好友（对方必须在线）\n"
        "  /unfriend 昵称      删好友\n"
        "  /friends           查看好友列表\n"
        "  /gcreate 群名       建群，建完自己就是成员\n"
        "  /gjoin 群名         加入已有群\n"
        "  /gleave 群名        退群（最后一个人退出时群自动解散）\n"
        "  /g 群名 内容        在群里发言\n"
        "  /groups            查看群列表和成员\n"
        "  @昵称 内容          私聊\n"
        "  quit               退出\n"
        "\n"
        "群名和昵称里不能带空格；消息内容可以带空格（只按第一个空格切分）。\n"
        "昵称也可以写成序号，比如 @1 你好 —— 服务器会按在线名单解析。\n");
    fflush(stdout);
}

/* 只有 t 和 key/value 两个字段的报文，用这个统一发 */
static void send_kv(const char *t, const char *key, const char *val)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", t);
    if (key != NULL)
        cJSON_AddStringToObject(o, key, val);

    send_obj(o);
}

/* 只有 t 字段的报文（groups / friends 这类查询） */
static void send_t_only(const char *t)
{
    send_kv(t, NULL, NULL);
}

/*
 * 把 "/g 群名 内容" 这种两个参数的命令切开。
 * 返回 0 = 参数不够，已经把用法打出来了。
 */
static int split2(char *arg, char **a, char **b, const char *usage)
{
    char *sp;

    if (arg == NULL || arg[0] == '\0') {
        printf("%s\n", usage);
        return 0;
    }

    sp = strchr(arg, ' ');
    if (sp == NULL) {
        printf("%s\n", usage);
        return 0;
    }

    *sp = '\0';
    *a = arg;

    sp++;
    while (*sp == ' ')
        sp++;

    if (sp[0] == '\0') {
        printf("%s\n", usage);
        return 0;
    }

    *b = sp;
    return 1;
}

/*
 * 处理一行以 '/' 开头的输入。
 *
 * 注意：这个函数会被多个客户端进程各自调用，但它只做"组包 + 塞 socket"，
 * 不碰任何共享状态，所以不需要加锁 —— 发送本来就只在发送线程里做。
 */
static void handle_command(char *line)
{
    char *name = line + 1;      /* 跳过开头的 '/' */
    char *arg;
    char *sp = strchr(name, ' ');

    if (sp != NULL) {
        *sp = '\0';
        arg = sp + 1;
        while (*arg == ' ')
            arg++;
    } else {
        arg = NULL;
    }

    if (strcmp(name, "help") == 0 || strcmp(name, "h") == 0 || name[0] == '\0') {
        cmd_help();
        return;
    }

    if (strcmp(name, "nick") == 0) {
        if (arg == NULL || arg[0] == '\0') {
            printf("用法: /nick 新昵称\n");
            return;
        }
        send_kv("set", "nick", arg);
        return;
    }

    if (strcmp(name, "friend") == 0) {
        if (arg == NULL || arg[0] == '\0') {
            printf("用法: /friend 昵称\n");
            return;
        }
        /* 注意字段名是 to，不是 who —— 下行回执里才叫 who */
        send_kv("friend", "to", arg);
        return;
    }

    if (strcmp(name, "unfriend") == 0) {
        if (arg == NULL || arg[0] == '\0') {
            printf("用法: /unfriend 昵称\n");
            return;
        }
        send_kv("unfriend", "to", arg);
        return;
    }

    if (strcmp(name, "friends") == 0) {
        send_t_only("friends");
        return;
    }

    if (strcmp(name, "groups") == 0) {
        send_t_only("groups");
        return;
    }

    if (strcmp(name, "gcreate") == 0) {
        if (arg == NULL || arg[0] == '\0') {
            printf("用法: /gcreate 群名\n");
            return;
        }
        send_kv("gcreate", "room", arg);
        return;
    }

    if (strcmp(name, "gjoin") == 0) {
        if (arg == NULL || arg[0] == '\0') {
            printf("用法: /gjoin 群名\n");
            return;
        }
        send_kv("gjoin", "room", arg);
        return;
    }

    if (strcmp(name, "gleave") == 0) {
        if (arg == NULL || arg[0] == '\0') {
            printf("用法: /gleave 群名\n");
            return;
        }
        send_kv("gleave", "room", arg);
        return;
    }

    if (strcmp(name, "g") == 0 || strcmp(name, "gmsg") == 0) {
        char *room;
        char *text;

        if (!split2(arg, &room, &text, "用法: /g 群名 内容"))
            return;

        {
            cJSON *o = cJSON_CreateObject();

            if (o == NULL)
                return;

            cJSON_AddStringToObject(o, "t", "gmsg");
            cJSON_AddStringToObject(o, "room", room);
            cJSON_AddStringToObject(o, "text", text);
            send_obj(o);
        }
        return;
    }

    printf("不认识的命令: /%s（输入 /help 看全部命令）\n", name);
    fflush(stdout);
}

/*
 * 发送线程：读一行 stdin，包成 JSON 再发。
 * 终端打不出中文昵称，所以 "@数字 内容" 在服务器那边还会再做一次兜底解析。
 */
static void *send_thread(void *arg)
{
    char line[CHAT_MSG_LEN];

    (void)arg;

    while (g_running) {
        cJSON *o;
        size_t n;

        if (fgets(line, sizeof(line), stdin) == NULL)
            break;

        /* 去掉行尾换行 */
        n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';

        if (n == 0)
            continue;

        if (strcmp(line, "quit") == 0)
            break;

        /*
         * 斜杠命令在最前面拦下来：
         * 它不走"发一条聊天消息"那条路，而是自己组不同的报文。
         */
        if (line[0] == '/') {
            handle_command(line);
            continue;
        }

        o = cJSON_CreateObject();
        if (o == NULL)
            continue;

        if (line[0] == '@' && strchr(line, ' ') != NULL) {
            char to[NICK_LEN];
            const char *sp = strchr(line, ' ');
            int len = (int)(sp - line - 1);

            if (len > 0 && len < NICK_LEN) {
                memcpy(to, line + 1, (size_t)len);
                to[len] = '\0';

                cJSON_AddStringToObject(o, "t", "pm");
                cJSON_AddStringToObject(o, "to", to);
                cJSON_AddStringToObject(o, "text", sp + 1);
                send_obj(o);
                continue;
            }
        }

        cJSON_AddStringToObject(o, "t", "msg");
        cJSON_AddStringToObject(o, "text", line);
        send_obj(o);
    }

    g_running = 0;
    shutdown(g_sock, SHUT_RDWR);
    return NULL;
}

/* 连上先自报家门，服务器才知道该怎么称呼你 */
static void send_hello(void)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "hello");
    cJSON_AddStringToObject(o, "nick", g_nick);
    cJSON_AddStringToObject(o, "sign", "终端来的");
    cJSON_AddStringToObject(o, "color", "#7A6BB5");

    send_obj(o);
}

int main(int argc, char **argv)
{
    const char *ip;
    int port;
    struct sockaddr_in addr;
    pthread_t recv_tid;
    pthread_t send_tid;

    if (argc < 2) {
        printf("用法: %s <服务器IP> [端口] [昵称]\n", argv[0]);
        return -1;
    }

    ip = argv[1];
    port = (argc > 2) ? atoi(argv[2]) : DEFAULT_PORT;

    if (argc > 3)
        snprintf(g_nick, sizeof(g_nick), "%s", argv[3]);

    chat_queue_init(&g_in);

    g_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (g_sock < 0) {
        perror("socket");
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        printf("IP 地址格式不对: %s\n", ip);
        close(g_sock);
        return -1;
    }

    if (connect(g_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(g_sock);
        return -1;
    }

    printf("已连接 %s:%d\n", ip, port);
    printf("直接打字=大厅发言，@昵称 空格 内容=私聊，/help=全部命令，quit=退出\n\n");
    fflush(stdout);

    /* hello 必须在起线程之前发：顺序清楚，调试时少一个变量 */
    send_hello();

    /*
     * 上线顺手把群列表和好友列表拉一遍。
     * 图形界面也是这么干的 —— 不然终端用户连"现在有哪些群"都不知道，
     * 还得先手动敲一次 /groups，很别扭。
     */
    send_t_only("groups");
    send_t_only("friends");

    if (pthread_create(&recv_tid, NULL, recv_thread, NULL) != 0) {
        printf("创建接收线程失败\n");
        close(g_sock);
        return -1;
    }

    if (pthread_create(&send_tid, NULL, send_thread, NULL) != 0) {
        printf("创建发送线程失败\n");
        g_running = 0;
        shutdown(g_sock, SHUT_RDWR);
        pthread_join(recv_tid, NULL);
        close(g_sock);
        return -1;
    }

    /* 这就是 LVGL 的主循环：只碰队列和 UI，绝不碰 socket */
    while (g_running) {
        ui_timer_cb();
        usleep(UI_PERIOD * 1000);
    }

    shutdown(g_sock, SHUT_RDWR);
    pthread_join(recv_tid, NULL);
    pthread_cancel(send_tid);
    pthread_join(send_tid, NULL);

    /* 把队列里剩的消息显示完，一条都不丢 */
    ui_timer_cb();

    close(g_sock);
    chat_queue_destroy(&g_in);
    printf("\n已退出聊天室\n");
    return 0;
}