/*
 * 聊天室服务器（TCP）
 *
 * 结构：
 *   主线程        —— accept 循环，等新客户端接入
 *   每客户端一线程 —— recv 收消息，解析 JSON，按类型分发
 *
 * 协议：一行一个 JSON，用 '\n' 结尾（和客户端完全对称）。
 *
 *   上行：hello / set / msg / pm / friend / unfriend / friends
 *         / gcreate / gjoin / gmsg / gleave / groups
 *   下行：sys / err / msg / pm / roster / nick / friend / unfriend / friends
 *         / groups / gmsg
 *
 * 落盘：
 *   群表 rooms.dat、好友表 friends.dat，都在启动目录下。
 *   格式是给人看懂的纯文本，掉电最多丢最后几次写入 —— 演示够用。
 *
 * 为什么从纯文本升级成 JSON：
 *   纯文本靠"固定分隔符"切字段，昵称、签名、消息正文里一旦出现分隔符
 *   就会串味。JSON 有转义，字段再多也不会互相污染，加字段也不破坏旧端。
 *
 * 名单策略：全量推送（roster）。
 *   8 个人的名单一次几百字节，增量同步要处理丢包和乱序，完全不划算。
 *   全量覆盖天然幂等，客户端收到什么就是什么。
 *
 * 编译：make chat_server
 * 运行：./chat_server [端口]      默认 8888
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "cJSON.h"

#define DEFAULT_PORT  8888
#define MAX_CLIENTS   8
#define NAME_LEN      32
#define SIGN_LEN      48
#define LINE_LEN      4096
#define ACC_LEN       8192

#define ROOM_NAME_LEN 24
#define MAX_ROOMS     16
#define MAX_FRIENDS   64

/* 在线客户端表，被主线程和所有客户端线程共享 */
typedef struct {
    int  fd;
    int  used;
    char nick[NAME_LEN];
    char sign[SIGN_LEN];
    char color[16];
} client_t;

/*
 * 群：成员存"昵称"而不是 fd。
 *
 * 为什么必须换掉 fd：
 *   fd 是内核按连接分配的编号，进程一重启就作废。
 *   把 fd 写进文件，重启后读回来，那个数字可能指向一个完全无关的新连接 ——
 *   这不是"找不到人"，而是"找错了人"，比找不到更糟。
 *
 * 换成昵称之后顺便得到两个好处：
 *   1) 群列表报文不用再 fd->昵称 翻译一遍
 *   2) 人离线了还留在群里（这正是落盘想要的效果）
 */
typedef struct {
    int  used;
    char name[ROOM_NAME_LEN];
    char members[MAX_CLIENTS][NAME_LEN];   /* 存昵称，空串表示空位 */
} room_t;

/*
 * 好友关系：服务器只存"一对昵称"。
 *
 * 这里故意不做持久化（重启服务器好友关系就没了），
 * 因为客户端本来就在本地存了一份好友名单，
 * 服务器这层只负责"校验对方是否真实存在"和"通知对方"。
 * 真要上生产，这张表应该落库，并且用用户 ID 而不是昵称做主键 ——
 * 昵称是可以改的，用昵称做主键改名就断链了。
 */
typedef struct {
    int  used;
    char a[NAME_LEN];
    char b[NAME_LEN];
} friend_pair_t;

static client_t     g_clients[MAX_CLIENTS];
static room_t       g_rooms[MAX_ROOMS];
static friend_pair_t g_friends[MAX_FRIENDS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* 每个客户端线程的私有上下文 */
typedef struct {
    int  fd;
    char nick[NAME_LEN];
    char sign[SIGN_LEN];
    char color[16];
    char acc[ACC_LEN];      /* 累积未成行的数据，处理半包 */
    int  acc_len;
} conn_t;

/* ==================== JSON 收发小工具 ==================== */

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

/* 把对象序列化成一行发给某个 fd（调用方负责 cJSON_Delete） */
static void send_obj_to(int fd, cJSON *obj)
{
    char *txt;
    char line[LINE_LEN];

    if (obj == NULL || fd < 0)
        return;

    txt = cJSON_PrintUnformatted(obj);
    if (txt == NULL)
        return;

    snprintf(line, sizeof(line), "%s\n", txt);
    send(fd, line, strlen(line), 0);
    free(txt);
}

static void send_err(int fd, const char *text)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "err");
    cJSON_AddStringToObject(o, "text", text);
    send_obj_to(fd, o);
    cJSON_Delete(o);
}

/*
 * 带错误码的 err。
 *
 * 为什么要多一个 code 字段：客户端拿到 "群 xxx 不存在" 这句话，
 * 想做的处理是"把本地缓存里这个群删掉"，但它得先知道
 * 这句话是不是在说群 —— 靠中文文本做字符串匹配太脆了
 * （改一个字就失配）。给个稳定的机器码，客户端就不用猜。
 *
 * room 字段同理：文本里有人类可读的群名，但客户端需要一个
 * 精确的、不带前后缀的键去查缓存。
 */
static void send_err_code(int fd, const char *code, const char *room,
                          const char *text)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "err");
    cJSON_AddStringToObject(o, "text", text);
    cJSON_AddStringToObject(o, "code", code);

    if (room != NULL)
        cJSON_AddStringToObject(o, "room", room);

    send_obj_to(fd, o);
    cJSON_Delete(o);
}

/*
 * 广播一条已经序列化好的行。
 * 先把在线 fd 抄一份出来，解锁之后再 send ——
 * send 在缓冲区满时会阻塞，带着锁阻塞会把其他线程一起拖死。
 */
static void broadcast_line(const char *line)
{
    int fds[MAX_CLIENTS];
    int n = 0;

    if (line == NULL)
        return;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].used)
            fds[n++] = g_clients[i].fd;
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < n; i++)
        send(fds[i], line, strlen(line), 0);
}

static void broadcast_obj(cJSON *obj)
{
    char *txt;
    char line[LINE_LEN];

    if (obj == NULL)
        return;

    txt = cJSON_PrintUnformatted(obj);
    if (txt == NULL)
        return;

    snprintf(line, sizeof(line), "%s\n", txt);
    broadcast_line(line);
    free(txt);
}

static void broadcast_sys(const char *text)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "sys");
    cJSON_AddStringToObject(o, "text", text);
    broadcast_obj(o);
    cJSON_Delete(o);
}

/* ==================== 在线表操作 ==================== */

static int client_add(int fd, const char *nick, const char *sign, const char *color)
{
    int ok = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!g_clients[i].used) {
            g_clients[i].used = 1;
            g_clients[i].fd = fd;
            snprintf(g_clients[i].nick, NAME_LEN, "%s", nick);
            snprintf(g_clients[i].sign, SIGN_LEN, "%s", sign);
            snprintf(g_clients[i].color, sizeof(g_clients[i].color), "%s", color);
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    return ok;
}

static void client_remove(int fd)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].used && g_clients[i].fd == fd) {
            g_clients[i].used = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static void client_update(int fd, const char *nick, const char *sign, const char *color)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].used && g_clients[i].fd == fd) {
            if (nick != NULL)
                snprintf(g_clients[i].nick, NAME_LEN, "%s", nick);
            if (sign != NULL)
                snprintf(g_clients[i].sign, SIGN_LEN, "%s", sign);
            if (color != NULL)
                snprintf(g_clients[i].color, sizeof(g_clients[i].color), "%s", color);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/*
 * 昵称去重：两个人可以都叫"驾驶员"，但服务器里必须唯一，
 * 否则私聊找不到人。重名就往后面追加编号。
 *
 * exclude_fd：把自己排除在比较之外。
 * 接入时会先发一个临时名占位，改名时如果不排除自己，
 * 名字一旦撞上自己的临时名就会被改成"xx_2"。
 */
static void make_unique_nick(const char *base, int exclude_fd, char *out, int out_len)
{
    char tmp[NAME_LEN];
    int dup = 0;

    snprintf(tmp, sizeof(tmp), "%s", base);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].used && g_clients[i].fd != exclude_fd &&
            strcmp(g_clients[i].nick, tmp) == 0) {
            dup = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (!dup) {
        snprintf(out, out_len, "%s", tmp);
        return;
    }

    for (int k = 2; k < 100; k++) {
        snprintf(tmp, sizeof(tmp), "%s_%d", base, k);

        dup = 0;
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (g_clients[i].used && g_clients[i].fd != exclude_fd &&
                strcmp(g_clients[i].nick, tmp) == 0) {
                dup = 1;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);

        if (!dup) {
            snprintf(out, out_len, "%s", tmp);
            return;
        }
    }

    snprintf(out, out_len, "%s", base);
}

static int find_fd_by_nick(const char *nick)
{
    int fd = -1;

    if (nick == NULL)
        return -1;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].used && strcmp(g_clients[i].nick, nick) == 0) {
            fd = g_clients[i].fd;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    return fd;
}

/*
 * 目标解析：纯数字 -> "用户N"
 *   给"只打得出来 ASCII 的终端/软键盘"留个后门，
 *   正常情况下客户端会直接发真实昵称，走不到这里。
 */
static void resolve_name(const char *in, char *out, int out_len)
{
    int all_digit = (in[0] != '\0');

    for (const char *p = in; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            all_digit = 0;
            break;
        }
    }

    if (all_digit)
        snprintf(out, out_len, "用户%s", in);
    else
        snprintf(out, out_len, "%s", in);
}

/* ==================== 名单推送 ==================== */

/*
 * 造一份在线名单。调用方负责 cJSON_Delete。
 * 先在锁内把在线表拷成快照，解锁后再建 JSON ——
 * cJSON 的 malloc 不算快，占着锁做这件事会把别人的广播卡住。
 */
static cJSON *build_roster_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *arr;
    client_t snap[MAX_CLIENTS];
    int n = 0;

    if (o == NULL)
        return NULL;

    arr = cJSON_CreateArray();
    if (arr == NULL) {
        cJSON_Delete(o);
        return NULL;
    }

    cJSON_AddStringToObject(o, "t", "roster");
    cJSON_AddItemToObject(o, "users", arr);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i].used)
            snap[n++] = g_clients[i];
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < n; i++) {
        cJSON *u = cJSON_CreateObject();

        if (u == NULL)
            continue;

        cJSON_AddStringToObject(u, "n", snap[i].nick);
        cJSON_AddStringToObject(u, "s", snap[i].sign);
        cJSON_AddStringToObject(u, "c", snap[i].color);
        cJSON_AddTrueToObject(u, "on");
        cJSON_AddItemToArray(arr, u);
    }

    return o;
}

static void broadcast_roster(void)
{
    cJSON *o = build_roster_json();

    if (o == NULL)
        return;

    broadcast_obj(o);
    cJSON_Delete(o);
}

static void send_roster_to(int fd)
{
    cJSON *o = build_roster_json();

    if (o == NULL)
        return;

    send_obj_to(fd, o);
    cJSON_Delete(o);
}

/* ==================== 好友表 ==================== */

/* 好友表落盘文件。相对路径，跟着启动目录走 */
#define FRIENDS_FILE "friends.dat"

/* 定义在后面，friend_pair_add / remove / rename 都要用，先声明 */
static void friends_save(void);
static void reqs_rename(const char *old_nick, const char *new_nick);

static int friend_exists(const char *a, const char *b)
{
    int found = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_FRIENDS; i++) {
        if (!g_friends[i].used)
            continue;

        if ((strcmp(g_friends[i].a, a) == 0 && strcmp(g_friends[i].b, b) == 0) ||
            (strcmp(g_friends[i].a, b) == 0 && strcmp(g_friends[i].b, a) == 0)) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    return found;
}

/* 返回 1 = 加成功，0 = 已存在或表满 */
static int friend_pair_add(const char *a, const char *b)
{
    int ok = 0;

    pthread_mutex_lock(&g_lock);

    for (int i = 0; i < MAX_FRIENDS; i++) {
        if (!g_friends[i].used)
            continue;
        if ((strcmp(g_friends[i].a, a) == 0 && strcmp(g_friends[i].b, b) == 0) ||
            (strcmp(g_friends[i].a, b) == 0 && strcmp(g_friends[i].b, a) == 0)) {
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }

    for (int i = 0; i < MAX_FRIENDS; i++) {
        if (!g_friends[i].used) {
            g_friends[i].used = 1;
            snprintf(g_friends[i].a, NAME_LEN, "%s", a);
            snprintf(g_friends[i].b, NAME_LEN, "%s", b);
            ok = 1;
            break;
        }
    }

    pthread_mutex_unlock(&g_lock);

    /* 出锁才碰磁盘：持锁做文件 IO 会把所有客户端线程一起堵住 */
    if (ok)
        friends_save();

    return ok;
}

/* 返回 1 = 删成功，0 = 本来就没有 */
static int friend_pair_remove(const char *a, const char *b)
{
    int ok = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_FRIENDS; i++) {
        if (!g_friends[i].used)
            continue;

        if ((strcmp(g_friends[i].a, a) == 0 && strcmp(g_friends[i].b, b) == 0) ||
            (strcmp(g_friends[i].a, b) == 0 && strcmp(g_friends[i].b, a) == 0)) {
            g_friends[i].used = 0;
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (ok)
        friends_save();

    return ok;
}

/* 改名时把好友表里的旧昵称一起换掉，否则好友关系会静默断链 */
static void friends_rename(const char *old_nick, const char *new_nick)
{
    int changed = 0;

    if (old_nick == NULL || new_nick == NULL || strcmp(old_nick, new_nick) == 0)
        return;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_FRIENDS; i++) {
        if (!g_friends[i].used)
            continue;
        if (strcmp(g_friends[i].a, old_nick) == 0) {
            snprintf(g_friends[i].a, NAME_LEN, "%s", new_nick);
            changed = 1;
        }
        if (strcmp(g_friends[i].b, old_nick) == 0) {
            snprintf(g_friends[i].b, NAME_LEN, "%s", new_nick);
            changed = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (changed)
        friends_save();

    /* 请求表里的名字也得跟着换，否则对方点"同意"时找不到这条请求 */
    reqs_rename(old_nick, new_nick);
}

/*
 * 好友表落盘。一行一对：
 *   F|甲|乙
 *
 * 昵称里可能出现 |，这里不转义 —— 和群表一个态度：
 * 演示用中文昵称碰不到，真碰到了删文件重来即可。
 */
static void friends_save(void)
{
    friend_pair_t snap[MAX_FRIENDS];
    int n = 0;
    FILE *f;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_FRIENDS; i++) {
        if (g_friends[i].used)
            snap[n++] = g_friends[i];
    }
    pthread_mutex_unlock(&g_lock);

    f = fopen(FRIENDS_FILE, "w");
    if (f == NULL) {
        printf("[好友] 写不了 %s，好友关系只在内存里\n", FRIENDS_FILE);
        fflush(stdout);
        return;
    }

    for (int i = 0; i < n; i++)
        fprintf(f, "F|%s|%s\n", snap[i].a, snap[i].b);

    fclose(f);
}

/*
 * 启动时读回好友表。
 *
 * 一行里必须正好有两个 |：名字本身可能带 |，那这行就解析歪了，
 * 干脆整行跳过，不让一条坏数据污染整张表。
 */
static void friends_load(void)
{
    FILE *f = fopen(FRIENDS_FILE, "r");
    char line[LINE_LEN];
    int n = 0;

    if (f == NULL)
        return;                 /* 第一次跑没有这个文件，正常 */

    pthread_mutex_lock(&g_lock);
    while (fgets(line, sizeof(line), f) != NULL) {
        char *nl = strchr(line, '\n');
        char *p1;
        char *p2;

        if (nl != NULL)
            *nl = '\0';

        if (line[0] != 'F' || line[1] != '|')
            continue;

        p1 = line + 2;
        p2 = strchr(p1, '|');

        if (p2 == NULL || p1 == p2 || p2[1] == '\0')
            continue;

        *p2 = '\0';
        p2++;

        for (int i = 0; i < MAX_FRIENDS; i++) {
            if (g_friends[i].used)
                continue;

            g_friends[i].used = 1;
            snprintf(g_friends[i].a, NAME_LEN, "%s", p1);
            snprintf(g_friends[i].b, NAME_LEN, "%s", p2);
            n++;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    fclose(f);

    printf("[好友] 从 %s 恢复 %d 对\n", FRIENDS_FILE, n);
    fflush(stdout);
}

/* ==================== 好友请求（待对方同意） ==================== */

/*
 * 为什么要多一张"请求表"：
 *   以前 handle_friend 是"一点就成"，双方立刻互为好友。
 *   但真实社交里加好友要对方点头，所以中间必须有一个待同意状态。
 *
 * 这里存有向边 from->to（A 请求 B 就记 A|B）。
 * 双方都发过请求时，谁先点"加好友/同意"就合并成正式关系。
 *
 * 落盘格式一行一条：R|请求方|被请求方
 * 不落盘的话服务器一重启，所有没处理的请求全丢，用户会以为对方装没看见。
 */
#define MAX_REQS   64
#define REQS_FILE  "requests.dat"

typedef struct {
    int  used;
    char from[NAME_LEN];
    char to[NAME_LEN];
} friend_req_t;

static friend_req_t g_reqs[MAX_REQS];

/* 先声明，req_add / req_remove 都要用 */
static void reqs_save(void);

static int req_exists(const char *from, const char *to)
{
    int found = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REQS; i++) {
        if (!g_reqs[i].used)
            continue;
        if (strcmp(g_reqs[i].from, from) == 0 &&
            strcmp(g_reqs[i].to, to) == 0) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    return found;
}

/* 返回 1 = 记下了，0 = 已经请求过或表满 */
static int req_add(const char *from, const char *to)
{
    int ok = 0;

    pthread_mutex_lock(&g_lock);

    for (int i = 0; i < MAX_REQS; i++) {
        if (!g_reqs[i].used)
            continue;
        if (strcmp(g_reqs[i].from, from) == 0 &&
            strcmp(g_reqs[i].to, to) == 0) {
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
    }

    for (int i = 0; i < MAX_REQS; i++) {
        if (!g_reqs[i].used) {
            g_reqs[i].used = 1;
            snprintf(g_reqs[i].from, NAME_LEN, "%s", from);
            snprintf(g_reqs[i].to, NAME_LEN, "%s", to);
            ok = 1;
            break;
        }
    }

    pthread_mutex_unlock(&g_lock);

    if (ok)
        reqs_save();

    return ok;
}

/* 返回 1 = 删掉了一条 */
static int req_remove(const char *from, const char *to)
{
    int ok = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REQS; i++) {
        if (!g_reqs[i].used)
            continue;
        if (strcmp(g_reqs[i].from, from) == 0 &&
            strcmp(g_reqs[i].to, to) == 0) {
            g_reqs[i].used = 0;
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (ok)
        reqs_save();

    return ok;
}

/* 昵称改了，请求里的名字跟着换，否则"同意"按钮会对不上人 */
static void reqs_rename(const char *old_nick, const char *new_nick)
{
    int changed = 0;

    if (old_nick == NULL || new_nick == NULL || strcmp(old_nick, new_nick) == 0)
        return;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REQS; i++) {
        if (!g_reqs[i].used)
            continue;

        if (strcmp(g_reqs[i].from, old_nick) == 0) {
            snprintf(g_reqs[i].from, NAME_LEN, "%s", new_nick);
            changed = 1;
        }
        if (strcmp(g_reqs[i].to, old_nick) == 0) {
            snprintf(g_reqs[i].to, NAME_LEN, "%s", new_nick);
            changed = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (changed)
        reqs_save();
}

static void reqs_save(void)
{
    friend_req_t snap[MAX_REQS];
    int n = 0;
    FILE *f;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REQS; i++) {
        if (g_reqs[i].used)
            snap[n++] = g_reqs[i];
    }
    pthread_mutex_unlock(&g_lock);

    f = fopen(REQS_FILE, "w");
    if (f == NULL) {
        printf("[好友] 写不了 %s，待处理请求只在内存里\n", REQS_FILE);
        fflush(stdout);
        return;
    }

    for (int i = 0; i < n; i++)
        fprintf(f, "R|%s|%s\n", snap[i].from, snap[i].to);

    fclose(f);
}

static void reqs_load(void)
{
    FILE *f = fopen(REQS_FILE, "r");
    char line[LINE_LEN];
    int n = 0;

    if (f == NULL)
        return;

    pthread_mutex_lock(&g_lock);
    while (fgets(line, sizeof(line), f) != NULL) {
        char *nl = strchr(line, '\n');
        char *p1;
        char *p2;

        if (nl != NULL)
            *nl = '\0';

        if (line[0] != 'R' || line[1] != '|')
            continue;

        p1 = line + 2;
        p2 = strchr(p1, '|');

        if (p2 == NULL || p1 == p2 || p2[1] == '\0')
            continue;

        *p2 = '\0';
        p2++;

        for (int i = 0; i < MAX_REQS; i++) {
            if (g_reqs[i].used)
                continue;

            g_reqs[i].used = 1;
            snprintf(g_reqs[i].from, NAME_LEN, "%s", p1);
            snprintf(g_reqs[i].to, NAME_LEN, "%s", p2);
            n++;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    fclose(f);

    printf("[好友] 从 %s 恢复 %d 条待处理请求\n", REQS_FILE, n);
    fflush(stdout);
}

/* 给某个客户端推"发给我的待处理请求"列表 */
static void send_reqs_to(int fd, const char *nick)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *arr;
    char names[MAX_REQS][NAME_LEN];
    int n = 0;

    if (o == NULL)
        return;

    arr = cJSON_CreateArray();
    if (arr == NULL) {
        cJSON_Delete(o);
        return;
    }

    cJSON_AddStringToObject(o, "t", "freqs");
    cJSON_AddItemToObject(o, "list", arr);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REQS && n < MAX_REQS; i++) {
        if (!g_reqs[i].used || strcmp(g_reqs[i].to, nick) != 0)
            continue;
        snprintf(names[n], NAME_LEN, "%s", g_reqs[i].from);
        n++;
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < n; i++)
        cJSON_AddItemToArray(arr, cJSON_CreateString(names[i]));

    send_obj_to(fd, o);
    cJSON_Delete(o);
}

/* 通知某人：有人请求加你好友 */
static void notify_freq(int fd, const char *from)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "freq");
    cJSON_AddStringToObject(o, "who", from);
    send_obj_to(fd, o);
    cJSON_Delete(o);
}

/* 通知请求方：对方拒绝了你 */
static void notify_frej(int fd, const char *who)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "frej");
    cJSON_AddStringToObject(o, "who", who);
    send_obj_to(fd, o);
    cJSON_Delete(o);
}

/* 造"某人的好友列表"报文。调用方负责 cJSON_Delete */
static cJSON *build_friends_json(const char *nick)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *arr;
    char names[MAX_FRIENDS][NAME_LEN];
    int n = 0;

    if (o == NULL)
        return NULL;

    arr = cJSON_CreateArray();
    if (arr == NULL) {
        cJSON_Delete(o);
        return NULL;
    }

    cJSON_AddStringToObject(o, "t", "friends");
    cJSON_AddItemToObject(o, "list", arr);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_FRIENDS && n < MAX_FRIENDS; i++) {
        if (!g_friends[i].used)
            continue;

        if (strcmp(g_friends[i].a, nick) == 0)
            snprintf(names[n++], NAME_LEN, "%s", g_friends[i].b);
        else if (strcmp(g_friends[i].b, nick) == 0)
            snprintf(names[n++], NAME_LEN, "%s", g_friends[i].a);
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < n; i++)
        cJSON_AddItemToArray(arr, cJSON_CreateString(names[i]));

    return o;
}

static void send_friends_to(int fd, const char *nick)
{
    cJSON *o = build_friends_json(nick);

    if (o == NULL)
        return;

    send_obj_to(fd, o);
    cJSON_Delete(o);
}

/* ==================== 群表 ==================== */

/* 群表落盘文件。相对路径，跟着启动目录走 */
#define ROOMS_FILE "rooms.dat"

/* 定义在后面，但 room_create / room_join 要用，先声明 */
static void rooms_save(void);

static void rooms_init(void)
{
    for (int i = 0; i < MAX_ROOMS; i++) {
        g_rooms[i].used = 0;
        g_rooms[i].name[0] = '\0';
        for (int k = 0; k < MAX_CLIENTS; k++)
            g_rooms[i].members[k][0] = '\0';
    }
}

/* 群里有这个人吗。返回下标，没有返回 -1 */
static int room_member_idx(int idx, const char *nick)
{
    for (int k = 0; k < MAX_CLIENTS; k++) {
        if (g_rooms[idx].members[k][0] != '\0' &&
            strcmp(g_rooms[idx].members[k], nick) == 0)
            return k;
    }
    return -1;
}

static int room_find(const char *name)
{
    int idx = -1;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (g_rooms[i].used && strcmp(g_rooms[i].name, name) == 0) {
            idx = i;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    return idx;
}

/* 返回 1 = 创建成功，0 = 重名或已满 */
static int room_create(const char *name, const char *nick)
{
    int ok = 0;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (!g_rooms[i].used) {
            g_rooms[i].used = 1;
            snprintf(g_rooms[i].name, ROOM_NAME_LEN, "%s", name);
            for (int k = 0; k < MAX_CLIENTS; k++)
                g_rooms[i].members[k][0] = '\0';
            snprintf(g_rooms[i].members[0], NAME_LEN, "%s", nick);
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    /* 出锁之后才碰磁盘，别把其他线程堵在文件 IO 上 */
    if (ok)
        rooms_save();

    return ok;
}

/* 加入群（已在里面则什么都不做，也算成功） */
static int room_join(int idx, const char *nick)
{
    int ok = 0;
    int added = 0;

    if (idx < 0 || idx >= MAX_ROOMS)
        return 0;

    pthread_mutex_lock(&g_lock);
    if (room_member_idx(idx, nick) >= 0) {
        ok = 1;
    } else {
        for (int k = 0; k < MAX_CLIENTS; k++) {
            if (g_rooms[idx].members[k][0] == '\0') {
                snprintf(g_rooms[idx].members[k], NAME_LEN, "%s", nick);
                ok = 1;
                added = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    /*
     * 只有真的加进去了才写盘。
     * 已经在群里的人重复点"进群"不写 —— 否则一条群消息就可能触发一次文件重写，
     * 板子上的 flash 经不起这么折腾。
     */
    if (added)
        rooms_save();

    return ok;
}

/* ==================== 群表落盘 ==================== */

/* 返回 2 = 退成功且群被解散，1 = 退成功群还在，0 = 本来就不在群里 */
static int room_leave(int idx, const char *nick)
{
    int ok = 0;
    int left = 0;

    if (idx < 0 || idx >= MAX_ROOMS)
        return 0;

    pthread_mutex_lock(&g_lock);
    for (int k = 0; k < MAX_CLIENTS; k++) {
        if (g_rooms[idx].members[k][0] != '\0' &&
            strcmp(g_rooms[idx].members[k], nick) == 0) {
            g_rooms[idx].members[k][0] = '\0';
            ok = 1;
            break;
        }
    }

    /*
     * 人走光了就把群解散、把槽位还回去。
     *
     * 这一步不是"顺手做的好事"，是必须做：
     * 槽位只有 MAX_ROOMS 个，群不回收的话建满就再也建不了新群，
     * 而且群已经落盘了，连重启服务器都救不回来 —— 只能手动删 rooms.dat。
     */
    if (ok) {
        int remain = 0;

        for (int k = 0; k < MAX_CLIENTS; k++) {
            if (g_rooms[idx].members[k][0] != '\0')
                remain++;
        }

        if (remain == 0) {
            g_rooms[idx].used = 0;
            g_rooms[idx].name[0] = '\0';
            left = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (ok)
        rooms_save();

    return ok ? (left ? 2 : 1) : 0;
}

/*
 * 改名时同步群成员表。
 *
 * 成员现在按昵称存，改名不跟着改，群里就留下一个"查无此人"的幽灵；
 * 而且这个人下次进群会被当成新成员，群里凭空多一个人。
 */
static void rooms_rename_member(const char *old_nick, const char *new_nick)
{
    int changed = 0;

    if (old_nick == NULL || new_nick == NULL)
        return;
    if (old_nick[0] == '\0' || strcmp(old_nick, new_nick) == 0)
        return;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (!g_rooms[i].used)
            continue;

        for (int k = 0; k < MAX_CLIENTS; k++) {
            if (g_rooms[i].members[k][0] != '\0' &&
                strcmp(g_rooms[i].members[k], old_nick) == 0) {
                snprintf(g_rooms[i].members[k], NAME_LEN, "%s", new_nick);
                changed = 1;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (changed)
        rooms_save();
}

/*
 * 群表落盘。
 *
 * 格式和客户端那份 chat_groups.txt 完全一致，一种记录两行：
 *   G|群名
 *   M|昵称
 *
 * 为什么成员一人一行、不用逗号串在一行：
 *   昵称是用户手打的，完全可能带逗号。撞上分隔符就会凭空多出几个成员，
 *   而且错得非常隐蔽 —— 界面上看起来"就是多了几个人"。
 *
 * 落盘前先在锁里拷一份快照，出锁之后再碰磁盘：
 *   持锁做文件 IO 会把所有客户端线程一起堵在 fsync 上。
 */
static void rooms_save(void)
{
    room_t snap[MAX_ROOMS];
    int n = 0;
    FILE *f;

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (g_rooms[i].used)
            snap[n++] = g_rooms[i];
    }
    pthread_mutex_unlock(&g_lock);

    f = fopen(ROOMS_FILE, "w");
    if (f == NULL) {
        printf("[群] 写不了 %s，群表只在内存里\n", ROOMS_FILE);
        fflush(stdout);
        return;
    }

    for (int i = 0; i < n; i++) {
        fprintf(f, "G|%s\n", snap[i].name);

        for (int k = 0; k < MAX_CLIENTS; k++) {
            if (snap[i].members[k][0] != '\0')
                fprintf(f, "M|%s\n", snap[i].members[k]);
        }
    }

    fclose(f);
}

/*
 * 启动时把群表读回来。
 *
 * 解析不出来的行直接跳过，不让一行坏数据把整张表带崩。
 * 这是最省事的写法：不校验、不重试、不备份 —— 文件写坏了大不了群没了，
 * 反正内存里本来就什么都没有。
 */
static void rooms_load(void)
{
    FILE *f = fopen(ROOMS_FILE, "r");
    char line[LINE_LEN];
    int cur = -1;
    int n = 0;

    if (f == NULL)
        return;                 /* 第一次跑没有这个文件，正常 */

    pthread_mutex_lock(&g_lock);
    while (fgets(line, sizeof(line), f) != NULL) {
        char *nl = strchr(line, '\n');
        char *val;

        if (nl != NULL)
            *nl = '\0';

        if (line[0] == '\0' || line[1] != '|')
            continue;

        val = line + 2;
        if (val[0] == '\0')
            continue;

        if (line[0] == 'G') {
            cur = -1;

            for (int i = 0; i < MAX_ROOMS; i++) {
                if (g_rooms[i].used)
                    continue;

                g_rooms[i].used = 1;
                snprintf(g_rooms[i].name, ROOM_NAME_LEN, "%s", val);
                for (int k = 0; k < MAX_CLIENTS; k++)
                    g_rooms[i].members[k][0] = '\0';
                cur = i;
                n++;
                break;
            }
        } else if (line[0] == 'M' && cur >= 0) {
            for (int k = 0; k < MAX_CLIENTS; k++) {
                if (g_rooms[cur].members[k][0] != '\0')
                    continue;

                snprintf(g_rooms[cur].members[k], NAME_LEN, "%s", val);
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    fclose(f);

    printf("[群] 从 %s 恢复 %d 个群\n", ROOMS_FILE, n);
    fflush(stdout);
}

/* 往某个群的所有成员发一条已序列化的行 */
static void room_broadcast(int idx, const char *line)
{
    int fds[MAX_CLIENTS];
    int n = 0;

    if (idx < 0 || idx >= MAX_ROOMS || line == NULL)
        return;

    /*
     * 成员按昵称存，发之前要翻译成 fd。
     * 翻不出来（成员不在线）就跳过 —— 落盘之后离线成员是常态，
     * 不能因为人家没上线就当成错误。
     */
    pthread_mutex_lock(&g_lock);
    for (int k = 0; k < MAX_CLIENTS; k++) {
        const char *nick = g_rooms[idx].members[k];

        if (nick[0] == '\0')
            continue;

        for (int c = 0; c < MAX_CLIENTS; c++) {
            if (g_clients[c].used && strcmp(g_clients[c].nick, nick) == 0) {
                fds[n++] = g_clients[c].fd;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < n; i++)
        send(fds[i], line, strlen(line), 0);
}

static void room_broadcast_obj(int idx, cJSON *obj)
{
    char *txt;
    char line[LINE_LEN];

    if (obj == NULL)
        return;

    txt = cJSON_PrintUnformatted(obj);
    if (txt == NULL)
        return;

    snprintf(line, sizeof(line), "%s\n", txt);
    room_broadcast(idx, line);
    free(txt);
}

/*
 * 群列表报文：
 *   {"t":"groups","list":[{"n":"群名","c":3,"m":["甲","乙","丙"]}, ...]}
 *
 * 为什么要带成员名单而不是只发群名：
 *   客户端要在"群组"面板上显示"跑车群（3人）"，
 *   还得在进群前就知道里面都有谁。只发群名的话，
 *   客户端要么再发一次请求，要么就只能干显示一个光秃秃的名字。
 *
 * 这里先把名单快照到栈上再序列化，不在锁里碰 cJSON：
 *   cJSON 的内存分配（malloc）在持锁期间做，会把别的线程全堵住。
 *   "锁内拷数据、锁外做 IO" 是这类多线程服务端的通用写法。
 */
static cJSON *build_groups_json(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *arr;
    char names[MAX_ROOMS][ROOM_NAME_LEN];
    char nicks[MAX_ROOMS][MAX_CLIENTS][NAME_LEN];
    int  counts[MAX_ROOMS];
    int  n = 0;

    if (o == NULL)
        return NULL;

    arr = cJSON_CreateArray();
    if (arr == NULL) {
        cJSON_Delete(o);
        return NULL;
    }

    cJSON_AddStringToObject(o, "t", "groups");
    cJSON_AddItemToObject(o, "list", arr);

    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_ROOMS; i++) {
        if (!g_rooms[i].used)
            continue;

        snprintf(names[n], ROOM_NAME_LEN, "%s", g_rooms[i].name);
        counts[n] = 0;

        /*
         * 成员表里存的就是昵称，直接抄出来就行。
         * （以前存 fd 时要在这里做一次 fd->昵称 翻译，现在省掉了）
         */
        for (int k = 0; k < MAX_CLIENTS; k++) {
            if (g_rooms[i].members[k][0] == '\0')
                continue;

            snprintf(nicks[n][counts[n]], NAME_LEN, "%s",
                     g_rooms[i].members[k]);
            counts[n]++;
        }

        n++;
    }
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < n; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON *mem;

        if (item == NULL)
            continue;

        cJSON_AddStringToObject(item, "n", names[i]);
        cJSON_AddNumberToObject(item, "c", counts[i]);

        mem = cJSON_CreateArray();
        if (mem != NULL) {
            for (int k = 0; k < counts[i]; k++)
                cJSON_AddItemToArray(mem, cJSON_CreateString(nicks[i][k]));
            cJSON_AddItemToObject(item, "m", mem);
        }

        cJSON_AddItemToArray(arr, item);
    }

    return o;
}

static void send_groups_to(int fd)
{
    cJSON *o = build_groups_json();

    if (o == NULL)
        return;

    send_obj_to(fd, o);
    cJSON_Delete(o);
}

static void broadcast_groups(void)
{
    cJSON *o = build_groups_json();

    if (o == NULL)
        return;

    broadcast_obj(o);
    cJSON_Delete(o);
}

/* ==================== 消息处理 ==================== */

static void handle_hello(conn_t *c, cJSON *root)
{
    const char *nick = jstr(root, "nick");
    const char *sign = jstr(root, "sign");
    const char *color = jstr(root, "color");
    char unique[NAME_LEN];
    char info[LINE_LEN];

    /* 昵称空着就用接入时发的临时名 */
    make_unique_nick((nick != NULL && nick[0] != '\0') ? nick : c->nick,
                     c->fd, unique, sizeof(unique));

    snprintf(c->nick, NAME_LEN, "%s", unique);
    snprintf(c->sign, SIGN_LEN, "%s", (sign != NULL) ? sign : "");
    snprintf(c->color, sizeof(c->color), "%s",
             (color != NULL && color[0] != '\0') ? color : "#3A7BD5");

    client_update(c->fd, c->nick, c->sign, c->color);

    /* 告诉本人最终确定的昵称（可能被去重改过） */
    {
        cJSON *o = cJSON_CreateObject();
        if (o != NULL) {
            cJSON_AddStringToObject(o, "t", "nick");
            cJSON_AddStringToObject(o, "nick", c->nick);
            send_obj_to(c->fd, o);
            cJSON_Delete(o);
        }
    }

    snprintf(info, sizeof(info), "%s 加入聊天室", c->nick);
    broadcast_sys(info);

    /* 先给新人一份完整名单，再给所有人推新的 */
    broadcast_roster();

    /* 顺带把他自己的好友关系和群列表补上，客户端一上线就画得出来 */
    send_friends_to(c->fd, c->nick);
    send_groups_to(c->fd);

    /* 上次别人发来还没处理的好友请求，上线第一屏就要看得见 */
    send_reqs_to(c->fd, c->nick);

    printf("[server] %s 上线（%s）\n", c->nick, c->sign);
    fflush(stdout);
}

static void handle_set(conn_t *c, cJSON *root)
{
    const char *nick = jstr(root, "nick");
    const char *sign = jstr(root, "sign");
    const char *color = jstr(root, "color");
    char unique[NAME_LEN];
    char info[LINE_LEN];
    char old_nick[NAME_LEN];

    snprintf(old_nick, sizeof(old_nick), "%s", c->nick);

    if (nick != NULL && nick[0] != '\0') {
        make_unique_nick(nick, c->fd, unique, sizeof(unique));
        snprintf(c->nick, NAME_LEN, "%s", unique);
    }

    if (sign != NULL)
        snprintf(c->sign, SIGN_LEN, "%s", sign);

    if (color != NULL && color[0] != '\0')
        snprintf(c->color, sizeof(c->color), "%s", color);

    client_update(c->fd, c->nick, c->sign, c->color);

    /* 好友表用昵称做主键，改名必须同步改表，否则好友关系会悄悄断掉 */
    friends_rename(old_nick, c->nick);

    /* 群成员表也是按昵称存的，改名同样要跟过去，否则群里留下查无此人的幽灵 */
    rooms_rename_member(old_nick, c->nick);

    /*
     * 回执里必须带最终昵称：用户填的昵称可能因为重名被服务器改过，
     * 客户端只改本地文件不会知道，界面就会一直显示一个"服务器上不存在"的名字，
     * 结果自己发的消息头像对不上。
     */
    {
        cJSON *o = cJSON_CreateObject();
        if (o != NULL) {
            cJSON_AddStringToObject(o, "t", "nick");
            cJSON_AddStringToObject(o, "nick", c->nick);
            send_obj_to(c->fd, o);
            cJSON_Delete(o);
        }
    }

    if (strcmp(old_nick, c->nick) == 0)
        snprintf(info, sizeof(info), "%s 更新了资料", c->nick);
    else
        snprintf(info, sizeof(info), "%s 改名为 %s", old_nick, c->nick);

    broadcast_sys(info);
    broadcast_roster();

    printf("[server] %s -> %s，签名：%s\n", old_nick, c->nick, c->sign);
    fflush(stdout);
}

static void handle_msg(conn_t *c, cJSON *root)
{
    const char *text = jstr(root, "text");
    cJSON *o;

    if (text == NULL || text[0] == '\0')
        return;

    o = cJSON_CreateObject();
    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "msg");
    cJSON_AddStringToObject(o, "from", c->nick);
    cJSON_AddStringToObject(o, "text", text);

    broadcast_obj(o);
    cJSON_Delete(o);

    printf("[群聊] %s: %s\n", c->nick, text);
    fflush(stdout);
}

static void handle_pm(conn_t *c, cJSON *root)
{
    const char *to = jstr(root, "to");
    const char *text = jstr(root, "text");
    char resolved[NAME_LEN];
    int tfd;

    if (to == NULL || to[0] == '\0' || text == NULL || text[0] == '\0') {
        send_err(c->fd, "私聊格式不对：需要收信人和正文");
        return;
    }

    resolve_name(to, resolved, sizeof(resolved));
    tfd = find_fd_by_nick(resolved);

    if (tfd < 0) {
        char msg[LINE_LEN];
        snprintf(msg, sizeof(msg), "用户 %s 不在线", resolved);
        send_err(c->fd, msg);
        return;
    }

    /* 给收信人 */
    {
        cJSON *o = cJSON_CreateObject();
        if (o != NULL) {
            cJSON_AddStringToObject(o, "t", "pm");
            cJSON_AddStringToObject(o, "from", c->nick);
            cJSON_AddStringToObject(o, "to", resolved);
            cJSON_AddStringToObject(o, "text", text);
            cJSON_AddFalseToObject(o, "self");
            send_obj_to(tfd, o);
            cJSON_Delete(o);
        }
    }

    /* 给发信人回显，self=true 让客户端把它画成"我发的" */
    {
        cJSON *o = cJSON_CreateObject();
        if (o != NULL) {
            cJSON_AddStringToObject(o, "t", "pm");
            cJSON_AddStringToObject(o, "from", c->nick);
            cJSON_AddStringToObject(o, "to", resolved);
            cJSON_AddStringToObject(o, "text", text);
            cJSON_AddTrueToObject(o, "self");
            send_obj_to(c->fd, o);
            cJSON_Delete(o);
        }
    }

    printf("[私聊] %s -> %s: %s\n", c->nick, resolved, text);
    fflush(stdout);
}

/* ==================== 好友 / 群聊处理 ==================== */

static void notify_friend(int fd, const char *who, bool self)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "friend");
    cJSON_AddStringToObject(o, "who", who);
    if (self)
        cJSON_AddTrueToObject(o, "self");
    else
        cJSON_AddFalseToObject(o, "self");

    send_obj_to(fd, o);
    cJSON_Delete(o);
}

static void notify_unfriend(int fd, const char *who, bool self)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "unfriend");
    cJSON_AddStringToObject(o, "who", who);
    if (self)
        cJSON_AddTrueToObject(o, "self");
    else
        cJSON_AddFalseToObject(o, "self");

    send_obj_to(fd, o);
    cJSON_Delete(o);
}

static void handle_friend(conn_t *c, cJSON *root)
{
    const char *to = jstr(root, "to");
    char resolved[NAME_LEN];
    char msg[LINE_LEN];
    int tfd;

    if (to == NULL || to[0] == '\0') {
        send_err(c->fd, "加好友需要对方昵称");
        return;
    }

    resolve_name(to, resolved, sizeof(resolved));

    if (strcmp(resolved, c->nick) == 0) {
        send_err(c->fd, "不能加自己为好友");
        return;
    }

    /*
     * 本项目没有离线账号库，只能在在线表里找。
     * 找不到就明确告诉客户端"不在线"，比默默成功要诚实得多 ——
     * 默默成功会让客户端留一条永远对不上的假好友。
     */
    tfd = find_fd_by_nick(resolved);
    if (tfd < 0) {
        snprintf(msg, sizeof(msg), "用户 %s 不在线，只能添加在线用户", resolved);
        send_err(c->fd, msg);
        return;
    }

    if (friend_exists(c->nick, resolved)) {
        snprintf(msg, sizeof(msg), "%s 已经是你的好友了", resolved);
        send_err(c->fd, msg);
        return;
    }

    /*
     * 对方之前已经请求过我 —— 两边都点头了，直接建立关系。
     * 这是最自然的路径：A 请求 B，B 再点"加好友"就等于同意。
     */
    if (req_exists(resolved, c->nick)) {
        req_remove(resolved, c->nick);

        if (!friend_pair_add(c->nick, resolved)) {
            send_err(c->fd, "好友关系表已满");
            return;
        }

        notify_friend(c->fd, resolved, true);
        notify_friend(tfd, c->nick, false);

        /* 对方那边的待处理列表要跟着清掉，不然会一直挂着一条旧请求 */
        send_reqs_to(tfd, resolved);

        printf("[好友] %s 与 %s 互相添加成功\n", c->nick, resolved);
        fflush(stdout);
        return;
    }

    /* 重复请求不重复投递，否则对方那边会堆一屏一模一样的东西 */
    if (req_exists(c->nick, resolved)) {
        snprintf(msg, sizeof(msg), "已经向 %s 发过请求，等对方同意", resolved);
        send_err(c->fd, msg);
        return;
    }

    if (!req_add(c->nick, resolved)) {
        send_err(c->fd, "待处理的好友请求太多，稍后再试");
        return;
    }

    /* 现在只是"请求已送达"，好友关系要等对方点同意 */
    notify_freq(tfd, c->nick);

    snprintf(msg, sizeof(msg), "好友请求已发给 %s，等对方同意", resolved);
    send_err(c->fd, msg);

    printf("[好友] %s 请求添加 %s（待同意）\n", c->nick, resolved);
    fflush(stdout);
}

/* 同意某人的好友请求 */
static void handle_faccept(conn_t *c, cJSON *root)
{
    const char *who = jstr(root, "who");
    char resolved[NAME_LEN];
    char msg[LINE_LEN];
    int tfd;

    if (who == NULL || who[0] == '\0') {
        send_err(c->fd, "同意请求需要指明是谁");
        return;
    }

    resolve_name(who, resolved, sizeof(resolved));

    if (!req_exists(resolved, c->nick)) {
        snprintf(msg, sizeof(msg), "没有来自 %s 的好友请求", resolved);
        send_err(c->fd, msg);
        return;
    }

    req_remove(resolved, c->nick);

    if (!friend_pair_add(c->nick, resolved)) {
        send_err(c->fd, "好友关系表已满");
        return;
    }

    notify_friend(c->fd, resolved, true);

    tfd = find_fd_by_nick(resolved);
    if (tfd >= 0)
        notify_friend(tfd, c->nick, false);

    /* 列表少了一条，给本人重推一份 */
    send_reqs_to(c->fd, c->nick);

    printf("[好友] %s 同意了 %s 的请求\n", c->nick, resolved);
    fflush(stdout);
}

/* 拒绝某人的好友请求 */
static void handle_freject(conn_t *c, cJSON *root)
{
    const char *who = jstr(root, "who");
    char resolved[NAME_LEN];
    char msg[LINE_LEN];
    int tfd;

    if (who == NULL || who[0] == '\0') {
        send_err(c->fd, "拒绝请求需要指明是谁");
        return;
    }

    resolve_name(who, resolved, sizeof(resolved));

    if (!req_exists(resolved, c->nick)) {
        snprintf(msg, sizeof(msg), "没有来自 %s 的好友请求", resolved);
        send_err(c->fd, msg);
        return;
    }

    req_remove(resolved, c->nick);

    /* 请求方在线才告诉他被拒了；离线就算了，下次他再发一次就知道 */
    tfd = find_fd_by_nick(resolved);
    if (tfd >= 0)
        notify_frej(tfd, c->nick);

    send_reqs_to(c->fd, c->nick);

    printf("[好友] %s 拒绝了 %s 的请求\n", c->nick, resolved);
    fflush(stdout);
}

static void handle_unfriend(conn_t *c, cJSON *root)
{
    const char *to = jstr(root, "to");
    char resolved[NAME_LEN];
    char msg[LINE_LEN];
    int tfd;

    if (to == NULL || to[0] == '\0') {
        send_err(c->fd, "删好友需要对方昵称");
        return;
    }

    resolve_name(to, resolved, sizeof(resolved));

    if (!friend_pair_remove(c->nick, resolved)) {
        snprintf(msg, sizeof(msg), "%s 本来就不是你的好友", resolved);
        send_err(c->fd, msg);
        return;
    }

    notify_unfriend(c->fd, resolved, true);

    /* 对方在线才通知，离线就等他下次上线时按服务器名单校正 */
    tfd = find_fd_by_nick(resolved);
    if (tfd >= 0)
        notify_unfriend(tfd, c->nick, false);

    printf("[好友] %s 删除 %s\n", c->nick, resolved);
    fflush(stdout);
}

static void handle_friends(conn_t *c, cJSON *root)
{
    (void)root;
    send_friends_to(c->fd, c->nick);
}

/* 客户端主动拉一次待处理请求（断线重连后补账用） */
static void handle_freqs(conn_t *c, cJSON *root)
{
    (void)root;
    send_reqs_to(c->fd, c->nick);
}

/* 群名清洗：去掉首尾空格，空名直接拒 */
static int clean_room_name(const char *in, char *out, int out_len)
{
    int len;

    if (in == NULL)
        return 0;

    while (*in == ' ')
        in++;

    snprintf(out, out_len, "%s", in);

    len = (int)strlen(out);
    while (len > 0 && out[len - 1] == ' ')
        out[--len] = '\0';

    return (out[0] != '\0');
}

static void handle_gcreate(conn_t *c, cJSON *root)
{
    const char *room = jstr(root, "room");
    char name[ROOM_NAME_LEN];
    char info[LINE_LEN];
    int idx;

    if (!clean_room_name(room, name, sizeof(name))) {
        send_err(c->fd, "群名不能为空");
        return;
    }

    idx = room_find(name);

    if (idx >= 0) {
        /* 重名就当"加入已有群"，比报错更符合直觉 */
        if (!room_join(idx, c->nick)) {
            send_err(c->fd, "这个群人数已满");
            return;
        }

        snprintf(info, sizeof(info), "群 %s 已存在，已为你加入", name);
        broadcast_sys(info);
        /* broadcast_groups 会把新列表发给所有人（含自己），不必再单独发一份 */
        broadcast_groups();
        return;
    }

    if (!room_create(name, c->nick)) {
        send_err(c->fd, "群数量已满，建不了新群");
        return;
    }

    snprintf(info, sizeof(info), "%s 创建了群 %s", c->nick, name);
    broadcast_sys(info);
    broadcast_groups();

    printf("[群] %s 创建 %s\n", c->nick, name);
    fflush(stdout);
}

static void handle_gjoin(conn_t *c, cJSON *root)
{
    const char *room = jstr(root, "room");
    char name[ROOM_NAME_LEN];
    char info[LINE_LEN];
    int idx;

    if (!clean_room_name(room, name, sizeof(name))) {
        send_err(c->fd, "群名不能为空");
        return;
    }

    idx = room_find(name);
    if (idx < 0) {
        snprintf(info, sizeof(info), "群 %s 不存在", name);
        send_err_code(c->fd, "no_room", name, info);
        return;
    }

    if (!room_join(idx, c->nick)) {
        send_err(c->fd, "这个群人数已满");
        return;
    }

    snprintf(info, sizeof(info), "%s 加入了群 %s", c->nick, name);
    broadcast_sys(info);

    /* 成员变了，群列表得重发一遍，否则别人看到的还是旧人数 */
    broadcast_groups();

    printf("[群] %s 加入 %s\n", c->nick, name);
    fflush(stdout);
}

static void handle_gmsg(conn_t *c, cJSON *root)
{
    const char *room = jstr(root, "room");
    const char *text = jstr(root, "text");
    char name[ROOM_NAME_LEN];
    char info[LINE_LEN];
    cJSON *o;
    int idx;

    if (!clean_room_name(room, name, sizeof(name))) {
        send_err(c->fd, "缺少群名");
        return;
    }

    if (text == NULL || text[0] == '\0')
        return;

    idx = room_find(name);
    if (idx < 0) {
        snprintf(info, sizeof(info), "群 %s 不存在", name);
        send_err_code(c->fd, "no_room", name, info);
        return;
    }

    /* 没先 join 就发言（比如重连后直接发）：顺手把人加进去，不打断对话 */
    room_join(idx, c->nick);

    o = cJSON_CreateObject();
    if (o == NULL)
        return;

    cJSON_AddStringToObject(o, "t", "gmsg");
    cJSON_AddStringToObject(o, "room", name);
    cJSON_AddStringToObject(o, "from", c->nick);
    cJSON_AddStringToObject(o, "text", text);

    room_broadcast_obj(idx, o);
    cJSON_Delete(o);

    printf("[群聊 %s] %s: %s\n", name, c->nick, text);
    fflush(stdout);
}

static void handle_groups(conn_t *c, cJSON *root)
{
    (void)root;
    send_groups_to(c->fd);
}

static void handle_gleave(conn_t *c, cJSON *root)
{
    const char *room = jstr(root, "room");
    char name[ROOM_NAME_LEN];
    char info[LINE_LEN];
    int idx;
    int r;

    if (!clean_room_name(room, name, sizeof(name))) {
        send_err(c->fd, "缺少群名");
        return;
    }

    idx = room_find(name);
    if (idx < 0) {
        /* 群已经没了，对客户端来说和"退成功了"没区别，让它把本地缓存收敛掉 */
        snprintf(info, sizeof(info), "群 %s 已不存在", name);
        send_err_code(c->fd, "no_room", name, info);
        return;
    }

    r = room_leave(idx, c->nick);

    if (r == 0) {
        snprintf(info, sizeof(info), "你本来就不在群 %s 里", name);
        send_err(c->fd, info);
        return;
    }

    if (r == 2)
        snprintf(info, sizeof(info), "%s 退出了群 %s，群已解散", c->nick, name);
    else
        snprintf(info, sizeof(info), "%s 退出了群 %s", c->nick, name);

    /*
     * 提示走大厅广播，和建群/进群保持一致：
     * 退群的人自己也能收到这一条，不用再单独给他发回执。
     */
    broadcast_sys(info);
    broadcast_groups();

    printf("[群] %s 退出 %s%s\n", c->nick, name, r == 2 ? "（群解散）" : "");
    fflush(stdout);
}

/* 把一行 JSON 按 "t" 字段分发 */
static void handle_line(conn_t *c, const char *line)
{
    cJSON *root;
    const char *t;

    root = cJSON_Parse(line);
    if (root == NULL) {
        send_err(c->fd, "报文不是合法 JSON");
        return;
    }

    t = jstr(root, "t");

    if (t == NULL) {
        send_err(c->fd, "报文缺少 t 字段");
    } else if (strcmp(t, "hello") == 0) {
        handle_hello(c, root);
    } else if (strcmp(t, "set") == 0) {
        handle_set(c, root);
    } else if (strcmp(t, "msg") == 0) {
        handle_msg(c, root);
    } else if (strcmp(t, "pm") == 0) {
        handle_pm(c, root);
    } else if (strcmp(t, "friend") == 0) {
        handle_friend(c, root);
    } else if (strcmp(t, "unfriend") == 0) {
        handle_unfriend(c, root);
    } else if (strcmp(t, "faccept") == 0) {
        handle_faccept(c, root);
    } else if (strcmp(t, "freject") == 0) {
        handle_freject(c, root);
    } else if (strcmp(t, "freqs") == 0) {
        handle_freqs(c, root);
    } else if (strcmp(t, "friends") == 0) {
        handle_friends(c, root);
    } else if (strcmp(t, "gcreate") == 0) {
        handle_gcreate(c, root);
    } else if (strcmp(t, "gjoin") == 0) {
        handle_gjoin(c, root);
    } else if (strcmp(t, "gmsg") == 0) {
        handle_gmsg(c, root);
    } else if (strcmp(t, "gleave") == 0) {
        handle_gleave(c, root);
    } else if (strcmp(t, "groups") == 0) {
        handle_groups(c, root);
    } else {
        send_err(c->fd, "不认识的报文类型");
    }

    cJSON_Delete(root);
}

/* ==================== 客户端线程 ==================== */

static void *client_thread(void *arg)
{
    conn_t *c = (conn_t *)arg;
    char info[LINE_LEN];

    while (1) {
        int n = recv(c->fd, c->acc + c->acc_len, ACC_LEN - c->acc_len - 1, 0);
        if (n <= 0)
            break;

        c->acc_len += n;
        c->acc[c->acc_len] = '\0';

        /* 按 '\n' 切分：一次可能收到多条，也可能只收到半条 */
        char *start = c->acc;
        char *nl;
        while ((nl = strchr(start, '\n')) != NULL) {
            int len = (int)(nl - start);

            if (len > 0) {
                char line[LINE_LEN];
                int cp = (len < LINE_LEN) ? len : LINE_LEN - 1;

                /* 先复制出来再解析：直接改 acc 缓冲区会把未处理的数据搞乱 */
                memcpy(line, start, cp);
                line[cp] = '\0';

                handle_line(c, line);
            }
            start = nl + 1;
        }

        /* 没成行的半条挪回缓冲区开头 */
        int rest = c->acc_len - (int)(start - c->acc);
        memmove(c->acc, start, rest);
        c->acc_len = rest;
    }

    snprintf(info, sizeof(info), "%s 离开聊天室", c->nick);
    client_remove(c->fd);

    /*
     * 这里故意不把人从群里摘掉。
     *
     * 成员表现在按昵称存、还要落盘，"离线"不等于"退群" ——
     * 一断线就把人踢出群的话，rooms.dat 里最后永远存不下任何成员，
     * 落盘就等于白做。谁在线由 roster 报文单独表示，和群成员是两件事。
     */
    broadcast_sys(info);
    broadcast_roster();

    broadcast_groups();

    printf("[server] %s 下线\n", c->nick);
    fflush(stdout);

    close(c->fd);
    free(c);
    return NULL;
}

/* ==================== main ==================== */

int main(int argc, char **argv)
{
    int port = (argc > 1) ? atoi(argv[1]) : DEFAULT_PORT;
    int listen_fd;
    struct sockaddr_in addr;
    int opt = 1;
    int user_no = 0;

    /* 群表先清空，再把上次落盘的群读回来（没有文件就是空表，正常） */
    rooms_init();
    rooms_load();
    friends_load();
    reqs_load();

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return -1;
    }

    /* 重启服务器时端口能立刻复用，不然会报 Address already in use */
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(listen_fd);
        return -1;
    }

    if (listen(listen_fd, 8) < 0) {
        perror("listen");
        close(listen_fd);
        return -1;
    }

    printf("聊天服务器已启动，监听端口 %d，最多 %d 人\n", port, MAX_CLIENTS);

    while (1) {
        int fd = accept(listen_fd, NULL, NULL);
        if (fd < 0) {
            perror("accept");
            continue;
        }

        conn_t *c = (conn_t *)calloc(1, sizeof(conn_t));
        char tmp[NAME_LEN];

        if (c == NULL) {
            close(fd);
            continue;
        }

        c->fd = fd;

        /*
         * 临时名也要去重：真实用户可能把自己改名成"用户3"，
         * 直接拿"用户3"当临时名就会撞车，私聊时分不清谁是谁。
         */
        snprintf(tmp, sizeof(tmp), "用户%d", ++user_no);
        make_unique_nick(tmp, fd, c->nick, NAME_LEN);
        c->sign[0] = '\0';
        snprintf(c->color, sizeof(c->color), "#3A7BD5");

        if (!client_add(fd, c->nick, c->sign, c->color)) {
            send_err(fd, "服务器已满，请稍后再试");
            close(fd);
            free(c);
            continue;
        }

        /* 新人先拿一份当前名单，界面立刻就能画出联系人 */
        send_roster_to(fd);

        /*
         * 这里只广播名单，不播"xxx 接入"。
         * 客户端连上后第一件事就是发 hello，真正的上线播报由
         * handle_hello 负责 —— 否则每个人上线都会播两遍。
         */
        broadcast_roster();

        printf("[server] %s 接入（等待 hello）\n", c->nick);
        fflush(stdout);

        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, c) != 0) {
            client_remove(fd);
            close(fd);
            free(c);
            continue;
        }
        pthread_detach(tid);
    }

    return 0;
}