/*
 * 聊天室网络层实现（TCP 客户端）
 *
 * 三条线程/执行体各管一摊，谁也不越界：
 *   recv 线程   只做 socket -> g_in 队列
 *   send 线程   只做 g_out 队列 -> socket
 *   LVGL 定时器 只做 g_in 队列 -> 解析 JSON -> 调 UI 函数
 *
 * 为什么 UI 必须在定时器里做？
 *   LVGL 8.2 没有任何内部锁，两个线程同时动一个 obj 就是随机崩溃。
 *   所以网络线程一律不碰 lv_xxx，只往队列塞字符串；主线程定时器
 *   每 30ms 取一批出来处理，天然串行，绝对安全。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include "chat_client.h"
#include "chat_queue.h"
#include "chat_page.h"
#include "chat_user.h"
#include "chat_roster.h"
#include "board_notify.h"
#include "chat_group_cache.h"
#include "chat_ui_common.h"
#include "contacts_page.h"
#include "cJSON.h"

#include "lvgl/lvgl.h"

#define ACC_LEN 4096    /* 粘包累积缓冲：必须不小于 CHAT_MSG_LEN，能装下一条最长的 roster */

static int          s_sock = -1;
static volatile int s_run = 0;
static volatile bool s_online = false;

static chat_queue_t g_in;
static chat_queue_t g_out;

static pthread_t    s_th_recv;
static pthread_t    s_th_send;
static pthread_t    s_th_reconn;
static lv_timer_t  *s_timer = NULL;

static char s_my_nick[USER_NICK_LEN];

/*
 * 待我处理的好友请求（别人请求加我）。
 *
 * 服务器一上线就整份推（freqs），之后每来一条新的推一条（freq）。
 * 两份报文都只是"把这份队列刷新一下"，联系人页照着队列画，
 * 不在本地另存一份 —— 两个地方各存一份必然对不上。
 */
#define REQ_MAX 16
static char s_reqs[REQ_MAX][USER_NICK_LEN];
static int  s_req_cnt;

/*
 * 断线重连用的状态。
 *
 * 服务器跑在 PC 上，随手重启一下、网线松一下 socket 就断了。
 * 没有重连的话界面会永久停在"离线"，只能重启整个程序 ——
 * 而"把服务器重启一次"恰恰是演示时最常做的动作。
 * 更常见的情况是先开板子、后开服务器，connect() 当场就失败，
 * 那种情况下没有重连就等于永远连不上。
 *
 * 所以连接参数留在这里，断线后由重连线程拿着它们重新拨号。
 */
static char         s_ip[64];
static int          s_port = 0;
static volatile int s_live = 0;         /* 还活着的 recv/send 线程个数 */
static volatile int s_reconn_live = 0;  /* 重连线程是否在跑，stop 时等它 */

#define RETRY_MS 3000                   /* 重连间隔：3 秒拨一次 */
#define CONNECT_TIMEOUT_MS 3000         /* 单次拨号最多等 3 秒，超时就放弃这一轮 */

/* ==================== JSON 小工具 ==================== */

static const char *json_str(cJSON *obj, const char *key)
{
    cJSON *it;

    if (obj == NULL)
        return NULL;

    it = cJSON_GetObjectItem(obj, key);
    if (it == NULL || it->type != cJSON_String)
        return NULL;

    return it->valuestring;
}

/*
 * 把一个 cJSON 对象序列化成一行（末尾补 '\n'）丢进发送队列。
 * 序列化失败（内存不够）时对象照样要 Delete，否则泄漏。
 *
 * 返回 false 有两种情况：没连上服务器、或者队列满。
 * 两种情况对调用方来说是同一件事 —— 这条消息没发出去。
 * 离线判断必须放在这里统一做：每个上行函数各判一次迟早会漏，
 * 漏掉的那个就是"离线点了没反应"的 bug 来源。
 */
static bool send_obj(cJSON *obj)
{
    char *txt;
    char line[CHAT_MSG_LEN];
    bool ok = false;

    if (obj == NULL)
        return false;

    if (!s_online || s_sock < 0) {
        cJSON_Delete(obj);
        return false;
    }

    txt = cJSON_PrintUnformatted(obj);
    if (txt != NULL) {
        snprintf(line, sizeof(line), "%s\n", txt);
        ok = chat_queue_push(&g_out, line);
        free(txt);
    }

    cJSON_Delete(obj);
    return ok;
}

/* ==================== 上行报文 ==================== */

/* 连上服务器第一件事：自报家门 */
static void send_hello(void)
{
    const chat_profile_t *me = chat_user_get();
    cJSON *o = cJSON_CreateObject();
    char color[16];

    if (o == NULL)
        return;

    chat_color_to_str(me->color, color, sizeof(color));

    cJSON_AddStringToObject(o, "t", "hello");
    cJSON_AddStringToObject(o, "nick", me->nick);
    cJSON_AddStringToObject(o, "sign", me->sign);
    cJSON_AddStringToObject(o, "color", color);

    send_obj(o);
}

/* 改了昵称/签名/头像后，把新资料推给服务器 */
void chat_client_push_profile(void)
{
    const chat_profile_t *me = chat_user_get();
    cJSON *o = cJSON_CreateObject();
    char color[16];

    if (o == NULL)
        return;

    chat_color_to_str(me->color, color, sizeof(color));

    cJSON_AddStringToObject(o, "t", "set");
    cJSON_AddStringToObject(o, "nick", me->nick);
    cJSON_AddStringToObject(o, "sign", me->sign);
    cJSON_AddStringToObject(o, "color", color);

    send_obj(o);

    /* 本地昵称立即生效，不用等服务器回包 */
    snprintf(s_my_nick, sizeof(s_my_nick), "%s", me->nick);
}

/* ==================== 收发线程 ==================== */

/*
 * 粘包/分包处理：
 *   TCP 是字节流，"一条消息"这个边界只存在于协议里，不存在于 TCP 里。
 *   所以收到什么先往 acc 里累积，再按 '\n' 切成一条条。
 *   半截数据留在 acc 里等下次补齐，绝不能直接丢。
 */
static void *recv_thread(void *arg)
{
    static char acc[ACC_LEN];
    static char line[CHAT_MSG_LEN];
    int acc_len = 0;

    (void)arg;

    while (s_run) {
        char buf[512];
        ssize_t n = recv(s_sock, buf, sizeof(buf), 0);

        if (n <= 0) {
            if (n == 0)
                printf("[chat] 服务器断开连接\n");
            else if (errno != EINTR)
                printf("[chat] recv 失败: %s\n", strerror(errno));
            break;
        }

        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                if (acc_len > 0) {
                    acc[acc_len] = '\0';
                    snprintf(line, sizeof(line), "%s", acc);
                    chat_queue_push(&g_in, line);
                    acc_len = 0;
                }
                continue;
            }

            if (acc_len < ACC_LEN - 1)
                acc[acc_len++] = buf[i];
            else
                acc_len = 0;        /* 超长行直接丢，避免脏数据越滚越大 */
        }
    }

    /*
     * 这里不再 chat_queue_close(&g_in)。
     * 队列要跨重连复用：关掉之后下一次重连收到的消息会全部被消费者当成
     * "已结束"跳过，表现就是"重连成功了但一条消息都收不到"。
     * 队列的生命周期统一交给 chat_client_start / stop 管。
     */
    s_online = false;

    if (s_run)
        chat_queue_push(&g_in, "{\"t\":\"sys\",\"text\":\"连接断开，正在重连…\"}");

    s_live--;
    return NULL;
}

static void *send_thread(void *arg)
{
    chat_msg_t m;

    (void)arg;

    /*
     * 退出条件从"发送队列取完"改成"掉线或被叫停"。
     *
     * 老条件有个致命问题：掉线时如果正好没人发消息（g_out 一直是空的），
     * 这个线程就永远挂着不退出，重连线程等不到它退出，也就永远不重连。
     * 现在改成跟着 s_online 走，掉线 5ms 内必定退出。
     */
    while (s_run && s_online) {
        if (!chat_queue_pop(&g_out, &m)) {
            usleep(5000);       /* 队列空，小睡 5ms 再问一次，别空转烧 CPU */
            continue;
        }

        if (s_sock < 0)
            continue;

        if (send(s_sock, m.text, strlen(m.text), 0) < 0) {
            /*
             * send 失败 = 链路已经断了。这里不能只打一行日志就 break，
             * 因为 UI 还在显示"在线"，用户接着发消息，全都石沉大海。
             * 所以要：置离线 + 往收队列塞一条错误，让主线程把
             * "发送失败：网络已断开" 显示成系统消息。
             */
            printf("[chat] send 失败: %s\n", strerror(errno));
            s_online = false;

            /*
             * 顺手 shutdown 一下，把还阻塞在 recv() 里的接收线程踢醒。
             * 不发这一下的话：发送先失败、但对方没发 FIN（半开连接），
             * recv 会一直阻塞着不返回，接收线程永远不退出，
             * 重连线程就会一直以为"线程还没退干净"，永远不重连。
             */
            shutdown(s_sock, SHUT_RDWR);

            chat_queue_push(&g_in,
                            "{\"t\":\"err\",\"text\":\"发送失败：网络已断开\"}");
            break;
        }
    }

    s_live--;
    return NULL;
}

/*
 * 带超时的 connect。
 *
 * 为什么要绕这么一圈：connect() 默认是阻塞的，目标地址不可达时它不会立刻
 * 返回失败，而是按内核的 SYN 重传节奏一路等下去 —— Linux 默认 tcp_syn_retries=6，
 * 间隔 1/2/4/8/16/32/64 秒，合计约 127 秒。
 *
 * 这对本项目是硬伤：板子换个网段（家里 192.168.31.x、教室 192.168.1.x）时，
 * 服务器 IP 就变成一个"路由可达、但没人应答"的地址，connect() 会硬卡两分钟。
 * 而重连线程的节奏是"睡 3 秒拨一次"，一次拨号卡 127 秒，整个重连机制等于
 * 停摆两分钟 —— 用户会以为"重连根本没生效"，其实是一直卡在 connect 里。
 *
 * 标准三步：
 *   1) socket 设非阻塞，connect 立刻返回 EINPROGRESS
 *   2) select 等"可写"，等超时就是没连上
 *   3) 用 SO_ERROR 取真正的结果 —— select 说可写也可能是失败
 * 连上之后再把 socket 设回阻塞，后面的 recv/send 仍按阻塞模式跑。
 */
static int connect_with_timeout(int fd, const struct sockaddr_in *addr)
{
    struct timeval tv;
    fd_set         wfds;
    int            flags;
    int            err = 0;
    socklen_t      err_len = sizeof(err);
    int            r;

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        return -1;

    r = connect(fd, (const struct sockaddr *)addr, sizeof(*addr));
    if (r < 0 && errno != EINPROGRESS)
        return -1;

    if (r < 0) {
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        tv.tv_sec  = CONNECT_TIMEOUT_MS / 1000;
        tv.tv_usec = (CONNECT_TIMEOUT_MS % 1000) * 1000;

        r = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (r == 0) {
            errno = ETIMEDOUT;      /* 超时，当作这一轮拨号失败 */
            return -1;
        }
        if (r < 0)
            return -1;
    }

    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) < 0)
        return -1;
    if (err != 0) {
        errno = err;
        return -1;                  /* 可写了，但连接其实是失败的 */
    }

    /* 连上了，恢复阻塞模式给 recv/send 用 */
    if (fcntl(fd, F_SETFL, flags) < 0)
        return -1;

    return 0;
}

/*
 * 拨一次号：建 socket、连上、把收发线程拉起来。
 * 成功返回 0，失败返回 -1（由调用方决定要不要再试）。
 *
 * 单独抽出来是因为"首次连接"和"断线重连"要干的事完全一样，
 * 各写一遍迟早会漏掉其中一处（比如重连时忘了发 hello，
 * 服务器就不知道你是谁，推过来的消息全是别人的）。
 */
static int connect_once(void)
{
    struct sockaddr_in addr;
    int on = 1;
    int fd;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("[chat] socket 创建失败: %s\n", strerror(errno));
        return -1;
    }

    /* 关掉 Nagle：聊天消息都很短，攒包只会让延迟变难看 */
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

    /*
     * 内核心跳（keepalive）：这是 WiFi 场景必须的兜底。
     *
     * WiFi 静默掉线（AP 重启、走出覆盖范围、路由器挂了）时，不会有任何
     * FIN/RST 通知到本机 socket，recv() 会一直阻塞着，s_online 永远是 true，
     * 重连线程看到"在线"就 continue —— 界面显示在线，收发全废。
     * 这类"假在线"在无人值守设备上最致命：设备安静地死了，没人发现。
     *
     * 参数取 30/10/3：空闲 30 秒开始探测，每 10 秒一次，连续 3 次没响应
     * 就判链路死亡 —— 60 秒内就能发现假在线，recv() 返回错误，重连被触发。
     */
    {
        int ka    = 1;
        int idle  = 30;
        int intvl = 10;
        int cnt   = 3;

        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &ka, sizeof(ka));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,  &idle,  sizeof(idle));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,   &cnt,   sizeof(cnt));
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)s_port);
    addr.sin_addr.s_addr = inet_addr(s_ip);

    if (connect_with_timeout(fd, &addr) < 0) {
        close(fd);
        return -1;
    }

    s_sock = fd;
    s_online = true;

    snprintf(s_my_nick, sizeof(s_my_nick), "%s", chat_user_get()->nick);

    /* 先塞 hello 再起线程：队列是线程安全的，顺序无所谓，但这样更直观 */
    send_hello();

    /*
     * s_live++ 必须放在 pthread_create 之前：
     * 线程有可能一瞬间就跑完退出，先创建后加的话它先减、这边后加，
     * 计数就永远回不到零，重连线程会以为"线程还没退干净"，一直空等。
     */
    s_live++;
    if (pthread_create(&s_th_recv, NULL, recv_thread, NULL) != 0) {
        s_live--;
        s_online = false;
        close(fd);
        s_sock = -1;
        return -1;
    }
    pthread_detach(s_th_recv);      /* 线程自己退出就回收，不用谁来 join */

    s_live++;
    if (pthread_create(&s_th_send, NULL, send_thread, NULL) != 0) {
        s_live--;
        printf("[chat] 发送线程创建失败\n");

        /*
         * 回滚必须和上面 recv 分支一样彻底，只 return -1 会留下"假在线"：
         *   s_online 还是 true -> 界面一直显示在线，重连线程看到在线就 continue，
         *                         永远不重连；
         *   发送线程又不存在   -> g_out 里堆的消息没人消费，用户发的全石沉大海。
         *
         * shutdown 用来把已经起来的 recv 线程从阻塞的 recv() 里踢醒，
         * 它退出后 s_live 归零，重连线程才敢关掉这个 fd 重新拨号。
         * s_sock 故意不清零：交给重连线程去 close，避免两个地方都关。
         */
        s_online = false;
        shutdown(fd, SHUT_RDWR);
        return -1;
    }
    pthread_detach(s_th_send);

    return 0;
}

/*
 * 常驻重连线程。
 *
 * 为什么不在 LVGL 定时器里重连？
 *   connect() 在服务器没开的时候会卡到超时（默认几十秒）。
 *   放在主线程定时器里就是整个界面卡死，而重连天然是个阻塞操作，
 *   只能扔进独立线程。
 *
 * 为什么动手之前要等 s_live 归零？
 *   旧 socket 断掉的那一刻，recv/send 可能还握着它。
 *   不等它们退干净就建新连接，会出现"旧 send 线程往新 socket 写"，
 *   消息串到别人会话里 —— 这种 bug 只在特定时序下出现，几乎没法复现。
 */
static void *reconnect_thread(void *arg)
{
    int guard;

    (void)arg;

    while (s_run) {
        usleep(RETRY_MS * 1000);

        if (!s_run)
            break;

        if (s_online)
            continue;

        /* 等旧线程退干净，最多等 3 秒；等不到就下一轮再说，不硬来 */
        guard = 0;
        while (s_live > 0 && guard < 30) {
            usleep(100 * 1000);
            guard++;
        }

        if (s_live > 0)
            continue;

        /*
         * 旧 fd 在这里才敢关：s_live 归零说明已经没有线程在用它了。
         * 不关的话每次重连漏一个 fd，跑一晚上就会撞到 EMFILE，
         * 那时连 socket() 都建不出来，表现是"再也连不上"。
         */
        if (s_sock >= 0) {
            close(s_sock);
            s_sock = -1;
        }

        if (connect_once() != 0)
            continue;       /* 服务器还没起来，安静地等下一轮，不刷屏 */

        chat_queue_push(&g_in, "{\"t\":\"sys\",\"text\":\"已重新连接服务器\"}");
    }

    s_reconn_live = 0;
    return NULL;
}

/* ==================== 下行报文派发（主线程） ==================== */

static void dispatch(const char *line)
{
    cJSON *root;
    const char *t;

    if (line == NULL || line[0] == '\0')
        return;

    root = cJSON_Parse(line);

    /* 解析不了：多半是服务器发来的纯文本提示，直接当系统消息显示 */
    if (root == NULL) {
        chat_page_add_message(line);
        return;
    }

    t = json_str(root, "t");

    if (t == NULL) {
        /* 没有类型字段，忽略 */
    } else if (strcmp(t, "msg") == 0) {
        /*
         * 公共大厅已取消：客户端不再发这类报文，收到也不再显示。
         *
         * 服务端那套广播逻辑还留着（老客户端可能仍在用），
         * 但我们这边直接丢掉 —— 显示出来等于把"没有接收者的聊天"
         * 又塞回界面，等于白改。
         */
    } else if (strcmp(t, "pm") == 0) {
        cJSON *self = cJSON_GetObjectItem(root, "self");
        bool mine = (self != NULL && self->type == cJSON_True);

        chat_page_add_private_msg(json_str(root, "from"), json_str(root, "to"),
                                  json_str(root, "text"), mine);

        /* 私聊同理：自己发出去的那份不响 */
        if (!mine)
            board_notify_message();
    } else if (strcmp(t, "roster") == 0) {
        /* 整份名单覆盖，顺带刷新联系人页 */
        roster_apply_json(line);
        contacts_page_refresh();
    } else if (strcmp(t, "sys") == 0 || strcmp(t, "err") == 0) {
        const char *txt = json_str(root, "text");

        chat_page_add_message(txt);

        /*
         * 群不存在 = 本地缓存里那条已经失效了（多半是服务器重启把群丢了）。
         * 光提示用户没用，下次打开面板那个死群还挂在那儿，
         * 所以顺手把它从缓存删掉，让界面自己收敛。
         */
        if (strcmp(t, "err") == 0) {
            const char *code = json_str(root, "code");

            /* code 可能不存在，直接 strcmp(NULL, ...) 会崩，先判空 */
            if (code != NULL && strcmp(code, "no_room") == 0) {
                const char *room = json_str(root, "room");

                if (room != NULL) {
                    if (group_cache_remove(room))
                        chat_page_refresh_groups();

                    /*
                     * 如果人正站在这个已经消失的群里，得把他踢回大厅。
                     * 不然他会对着一个不存在的群一直打字，
                     * 每条消息都弹一次"群不存在"，体验很差。
                     */
                    {
                        const char *cur = chat_page_get_room();

                        if (cur != NULL && strcmp(cur, room) == 0)
                            chat_page_set_room(NULL);
                    }
                }
            }
        }

        /*
         * 加好友/建群的失败提示在服务器侧回的是 err，
         * 但用户此刻人可能停在联系人页，聊天页的系统消息他根本看不见。
         * 所以顺带把同一句话写到联系人页的提示行。
         */
        contacts_page_set_hint(txt);
    } else if (strcmp(t, "nick") == 0) {
        /*
         * 服务器可能因为重名把昵称改掉（驾驶员 -> 驾驶员_2）。
         * 只更新内存里的 s_my_nick 是不够的：联系人页的"我的资料卡"
         * 读的是 chat_user 里的本地资料，两边不一致的话，
         * 自己看自己是"驾驶员"，别人看到的是"驾驶员_2"，头像都对不上。
         * 所以这里连同本地文件一起改掉。
         */
        const char *n = json_str(root, "nick");

        if (n != NULL && n[0] != '\0' && strcmp(n, chat_user_get()->nick) != 0) {
            snprintf(s_my_nick, sizeof(s_my_nick), "%s", n);
            chat_user_set(n, NULL, 0);
            chat_user_save();
            contacts_page_refresh();
        } else if (n != NULL) {
            snprintf(s_my_nick, sizeof(s_my_nick), "%s", n);
        }
    } else if (strcmp(t, "freqs") == 0 || strcmp(t, "freq") == 0) {
        /*
         * 好友请求队列。
         *
         *   freqs —— 整份列表（刚上线时服务器补推的）
         *   freq  —— 实时来的单条（"某某请求加你为好友"）
         *
         * 两种都只做一件事：把 s_reqs 更新成服务器现在的样子，
         * 再让联系人页重画。页面不自己维护这份数据。
         */
        cJSON *arr = cJSON_GetObjectItem(root, "list");

        if (arr != NULL && arr->type == cJSON_Array) {
            int cnt = cJSON_GetArraySize(arr);

            s_req_cnt = 0;
            for (int i = 0; i < cnt && s_req_cnt < REQ_MAX; i++) {
                cJSON *it = cJSON_GetArrayItem(arr, i);

                if (it != NULL && it->type == cJSON_String &&
                    it->valuestring != NULL && it->valuestring[0] != '\0') {
                    snprintf(s_reqs[s_req_cnt], USER_NICK_LEN, "%s",
                             it->valuestring);
                    s_req_cnt++;
                }
            }
        } else {
            const char *who = json_str(root, "who");

            if (who != NULL && who[0] != '\0') {
                int dup = 0;
                char tip[96];

                for (int i = 0; i < s_req_cnt; i++) {
                    if (strcmp(s_reqs[i], who) == 0) {
                        dup = 1;
                        break;
                    }
                }

                if (!dup && s_req_cnt < REQ_MAX) {
                    snprintf(s_reqs[s_req_cnt], USER_NICK_LEN, "%s", who);
                    s_req_cnt++;
                }

                /*
                 * 用户此刻多半不在联系人页，光刷新列表他看不见，
                 * 所以再往聊天页丢一条系统提示，保证有"物理提示"。
                 */
                snprintf(tip, sizeof(tip), "%s 请求加你为好友，去联系人页处理",
                         who);
                chat_page_add_message(tip);
            }
        }

        contacts_page_refresh();
    } else if (strcmp(t, "frej") == 0) {
        /* 对方拒绝了你的请求：给个提示，别让人一直等 */
        const char *who = json_str(root, "who");
        char tip[96];

        if (who != NULL && who[0] != '\0') {
            snprintf(tip, sizeof(tip), "%s 拒绝了你的好友请求", who);
            chat_page_add_message(tip);
            contacts_page_set_hint("对方拒绝了好友请求");
        }
    } else if (strcmp(t, "friend") == 0 || strcmp(t, "unfriend") == 0) {
        /*
         * 好友关系由服务器确认后才落本地：
         * 客户端"点了就加"的话，对方离线、昵称打错这些情况
         * 都会在本地留下一条永远对不上的假好友。
         */
        const char *who = json_str(root, "who");
        cJSON *self = cJSON_GetObjectItem(root, "self");
        bool is_self = (self != NULL && self->type == cJSON_True);

        if (who != NULL && who[0] != '\0') {
            char tip[96];

            if (t[0] == 'f') {
                friends_add(who);
                friends_save();
                snprintf(tip, sizeof(tip), "%s%s",
                         is_self ? "已添加好友：" : "对方已添加你为好友：", who);
                contacts_page_set_hint(is_self ? "已添加好友" : "对方已加你为好友");
            } else {
                friends_remove(who);
                friends_save();
                snprintf(tip, sizeof(tip), "%s%s",
                         is_self ? "已删除好友：" : "对方已把你删除：", who);
                contacts_page_set_hint(is_self ? "已删除好友" : "对方已把你删除");
            }

            chat_page_add_message(tip);
            contacts_page_refresh();
        }
    } else if (strcmp(t, "friends") == 0) {
        /*
         * 上线时服务器把"和我的好友关系"整份推下来。
         * 以服务器为准合并进本地：本地多出来的（比如对方早已删了我）
         * 无法在这里判断，所以只做添加，不做删除 —— 宁可多一条也不要误删。
         */
        cJSON *arr = cJSON_GetObjectItem(root, "list");

        if (arr != NULL && arr->type == cJSON_Array) {
            int changed = 0;
            int cnt = cJSON_GetArraySize(arr);

            for (int i = 0; i < cnt; i++) {
                cJSON *it = cJSON_GetArrayItem(arr, i);

                if (it != NULL && it->type == cJSON_String &&
                    it->valuestring != NULL && it->valuestring[0] != '\0') {
                    if (friends_add(it->valuestring))
                        changed = 1;
                }
            }

            if (changed) {
                friends_save();
                contacts_page_refresh();
            }
        }
    } else if (strcmp(t, "groups") == 0) {
        /*
         * 服务器推来的群列表，每项是 {n: 群名, c: 人数, m: [成员昵称...]}。
         *
         * 这里不再直接画界面，而是先灌进 group_cache：
         *   群列表要能掉电保存，缓存模块才是数据的主人，
         *   chat_page 只是照着缓存画。两处各存一份必然对不上。
         */
        cJSON *arr = cJSON_GetObjectItem(root, "list");
        chat_group_t groups[GROUP_MAX];
        int n = 0;

        memset(groups, 0, sizeof(groups));

        if (arr != NULL && arr->type == cJSON_Array) {
            int cnt = cJSON_GetArraySize(arr);

            for (int i = 0; i < cnt && n < GROUP_MAX; i++) {
                cJSON *it = cJSON_GetArrayItem(arr, i);
                const char *nm = NULL;

                if (it == NULL)
                    continue;

                /* 老服务器只发字符串，新服务器发对象，两种都认 */
                if (it->type == cJSON_String) {
                    nm = it->valuestring;
                } else {
                    nm = json_str(it, "n");

                    cJSON *mem = cJSON_GetObjectItem(it, "m");
                    if (mem != NULL && mem->type == cJSON_Array) {
                        int mc = cJSON_GetArraySize(mem);

                        for (int k = 0; k < mc && k < GROUP_MEMBER_MAX; k++) {
                            cJSON *mi = cJSON_GetArrayItem(mem, k);

                            if (mi != NULL && mi->type == cJSON_String &&
                                mi->valuestring != NULL) {
                                snprintf(groups[n].members[groups[n].member_cnt],
                                         GROUP_NICK_LEN, "%s", mi->valuestring);
                                groups[n].member_cnt++;
                            }
                        }
                    }
                }

                if (nm == NULL || nm[0] == '\0')
                    continue;

                snprintf(groups[n].name, GROUP_NAME_LEN, "%s", nm);
                groups[n].confirmed = true;
                n++;
            }
        }

        group_cache_replace(groups, n);

        /*
         * 群列表刚到，说明服务器在线、群表此刻是权威的。
         * 本地那些"未确认"的群（上次跑留下的）如果这次没被服务器提到，
         * 就是过期墓碑 —— 直接清掉，免得面板上挂一堆灰字。
         */
        group_cache_purge_unconfirmed();

        chat_page_refresh_groups();

        /*
         * 联系人页也有"群聊"分组，群表一变（建群/进群/退群）它也得重画，
         * 否则用户退完群回到联系人页，按钮还写着"进群"。
         */
        contacts_page_refresh();
    } else if (strcmp(t, "gmsg") == 0) {
        const char *from = json_str(root, "from");

        chat_page_add_room_msg(json_str(root, "room"), from,
                               json_str(root, "text"));

        /*
         * 群消息同样是广播回自己一份，自己发的别提示。
         * 另外注意：人在别的群里收到消息也会闪 —— 这是故意的，
         * 车机上"有消息了"本来就该有物理提示，不管你在看哪个页。
         */
        if (from != NULL && strcmp(from, s_my_nick) != 0)
            board_notify_message();
    }

    cJSON_Delete(root);
}

static void ui_timer_cb(lv_timer_t *t)
{
    chat_msg_t m;
    int n = 0;

    (void)t;

    /* 一次最多处理 8 条，防止消息洪水把一帧渲染拖到卡顿 */
    while (n < 8 && chat_queue_pop(&g_in, &m)) {
        dispatch(m.text);
        n++;
    }

    /*
     * 离线时不能只写"离线"两个字。
     *
     * 板子上不带参数跑 ./demo 时，目标默认是 127.0.0.1:8888 —— 回环地址上
     * 什么都没有，永远连不上。而重连线程是故意不刷屏的，所以用户屏幕上
     * 只有一个"离线"，完全猜不到是自己 IP 没传对。把正在连的地址写进
     * 状态栏，"离线 重试 192.168.31.20:8888" 一眼就能看出问题在哪。
     *
     * 分隔符用空格而不是 "·"：这个 "·" 是 U+00B7，子集字库里没有收录，
     * 画出来会是个方框，比不写还难看。
     */
    if (s_online) {
        chat_page_set_status("在线");
    } else {
        char st[72];

        snprintf(st, sizeof(st), "离线 重试 %s:%d", s_ip, s_port);
        chat_page_set_status(st);
    }
}

/* ==================== 对外接口 ==================== */

bool chat_client_is_online(void)
{
    return s_online;
}

const char *chat_client_my_nick(void)
{
    if (s_my_nick[0] != '\0')
        return s_my_nick;
    return chat_user_get()->nick;
}

bool chat_client_send(const char *text)
{
    cJSON *o;

    if (text == NULL || text[0] == '\0')
        return false;

    /*
     * 兼容 "@昵称 正文" 这个老习惯：
     * 软键盘打不出中文昵称时，从联系人页点一下也能发，
     * 两个入口最终走的是同一条 pm 报文。
     */
    if (text[0] == '@') {
        const char *sp = strchr(text, ' ');

        if (sp != NULL && sp > text + 1) {
            char to[USER_NICK_LEN];
            int len = (int)(sp - text - 1);

            if (len < USER_NICK_LEN) {
                memcpy(to, text + 1, len);
                to[len] = '\0';
                return chat_client_send_private(to, sp + 1);
            }
        }
    }

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "msg");
    cJSON_AddStringToObject(o, "text", text);
    return send_obj(o);
}

bool chat_client_send_private(const char *to, const char *text)
{
    cJSON *o;

    if (to == NULL || to[0] == '\0' || text == NULL || text[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "pm");
    cJSON_AddStringToObject(o, "to", to);
    cJSON_AddStringToObject(o, "text", text);
    return send_obj(o);
}

bool chat_client_friend_add(const char *nick)
{
    cJSON *o;

    if (nick == NULL || nick[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "friend");
    cJSON_AddStringToObject(o, "to", nick);
    return send_obj(o);
}

/*
 * 同意 / 拒绝别人的好友请求。
 *
 * 同意之后服务器会给双方各推一条 friend 报文，本地好友名单在那一刻才更新；
 * 这里只负责把"我点了同意"发出去。
 */
bool chat_client_friend_accept(const char *nick)
{
    cJSON *o;

    if (nick == NULL || nick[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "faccept");
    cJSON_AddStringToObject(o, "who", nick);
    return send_obj(o);
}

bool chat_client_friend_reject(const char *nick)
{
    cJSON *o;

    if (nick == NULL || nick[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "freject");
    cJSON_AddStringToObject(o, "who", nick);
    return send_obj(o);
}

/* 待处理请求条数 / 第 idx 条的请求人昵称（联系人页据此画"同意/拒绝"） */
int chat_client_req_count(void)
{
    return s_req_cnt;
}

const char *chat_client_req_at(int idx)
{
    if (idx < 0 || idx >= s_req_cnt)
        return NULL;

    return s_reqs[idx];
}

/*
 * 本地把一条请求从队列里删掉。
 *
 * 点完"同意/拒绝"立刻删，界面马上有反应；
 * 服务器随后推来的 freqs 会再校正一遍，两边最终一致。
 */
void chat_client_req_drop(const char *nick)
{
    int i;

    if (nick == NULL || nick[0] == '\0')
        return;

    for (i = 0; i < s_req_cnt; i++) {
        if (strcmp(s_reqs[i], nick) != 0)
            continue;

        for (int k = i; k + 1 < s_req_cnt; k++)
            snprintf(s_reqs[k], USER_NICK_LEN, "%s", s_reqs[k + 1]);

        s_req_cnt--;
        return;
    }
}

bool chat_client_friend_remove(const char *nick)
{
    cJSON *o;

    if (nick == NULL || nick[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "unfriend");
    cJSON_AddStringToObject(o, "to", nick);
    return send_obj(o);
}

bool chat_client_group_create(const char *name)
{
    cJSON *o;

    if (name == NULL || name[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "gcreate");
    cJSON_AddStringToObject(o, "room", name);
    return send_obj(o);
}

bool chat_client_group_join(const char *name)
{
    cJSON *o;

    if (name == NULL || name[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "gjoin");
    cJSON_AddStringToObject(o, "room", name);
    return send_obj(o);
}

bool chat_client_group_leave(const char *name)
{
    cJSON *o;

    if (name == NULL || name[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "gleave");
    cJSON_AddStringToObject(o, "room", name);
    return send_obj(o);
}

bool chat_client_group_send(const char *room, const char *text)
{
    cJSON *o;

    if (room == NULL || room[0] == '\0' || text == NULL || text[0] == '\0')
        return false;

    o = cJSON_CreateObject();
    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "gmsg");
    cJSON_AddStringToObject(o, "room", room);
    cJSON_AddStringToObject(o, "text", text);
    return send_obj(o);
}

bool chat_client_group_list(void)
{
    cJSON *o = cJSON_CreateObject();

    if (o == NULL)
        return false;

    cJSON_AddStringToObject(o, "t", "groups");
    return send_obj(o);
}

int chat_client_start(const char *ip, int port)
{
    if (ip == NULL || port <= 0)
        return -1;

    if (s_run)
        return 0;       /* 已经启动过，别重复建线程和定时器 */

    snprintf(s_ip, sizeof(s_ip), "%s", ip);
    s_port = port;

    chat_queue_init(&g_in);
    chat_queue_init(&g_out);

    s_run = 1;

    /*
     * 定时器先建。连不上服务器时界面也得正常显示"离线"，
     * 而且重连成功后要靠它把积在队列里的消息刷出来。
     */
    s_timer = lv_timer_create(ui_timer_cb, 30, NULL);

    if (connect_once() != 0) {
        printf("[chat] 连接 %s:%d 失败，%d 秒后自动重试\n",
               s_ip, s_port, RETRY_MS / 1000);
    } else {
        printf("[chat] 已连接 %s:%d\n", s_ip, s_port);
    }

    /*
     * 重连线程无条件启动 —— 第一次没连上就靠它去补。
     * 这样"先开板子、后开服务器"的顺序也能自己连上，
     * 不需要为了换个启动顺序去重启程序。
     */
    s_reconn_live = 1;
    if (pthread_create(&s_th_reconn, NULL, reconnect_thread, NULL) != 0) {
        s_reconn_live = 0;
        printf("[chat] 重连线程创建失败\n");
    } else {
        pthread_detach(s_th_reconn);
    }

    return s_online ? 0 : -1;
}

void chat_client_stop(void)
{
    int guard = 0;

    if (!s_run)
        return;

    s_run = 0;

    /*
     * shutdown 先把阻塞在 recv 的线程踢醒。
     * close 要留到线程退干净之后再做 —— 线程还在用这个 fd 的时候关掉，
     * fd 可能马上被别的 open 复用，那之后线程的读写就落到别人文件上了。
     */
    if (s_sock >= 0)
        shutdown(s_sock, SHUT_RDWR);

    while (s_live > 0 && guard < 100) {
        usleep(10 * 1000);
        guard++;
    }

    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }

    s_online = false;

    /* 重连线程自己最多睡 RETRY_MS，等它醒来看到 s_run=0 就会退 */
    guard = 0;
    while (s_reconn_live && guard < 400) {
        usleep(10 * 1000);
        guard++;
    }

    if (s_timer != NULL) {
        lv_timer_del(s_timer);
        s_timer = NULL;
    }

    chat_queue_destroy(&g_in);
    chat_queue_destroy(&g_out);
}