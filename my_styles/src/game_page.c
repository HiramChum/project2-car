/*
 * 游戏页实现（LVGL 8.2）—— 井字棋
 *
 * 三个部分：
 *   左卡片：3x3 棋盘，点格子落子
 *   右卡片：模式切换（单人 AI / 联机对战）、状态、比分、网络信息
 *   网络层：板子当 TCP 服务端，PC 用 tools/ttt_client.ps1 连上来对下
 *
 * 线程模型跟聊天室一致：
 *   网络线程只碰 socket，收到指令塞进队列；
 *   LVGL 定时器每 100ms 取一次队列，取到才改界面。
 *   主线程从头到尾没有一次阻塞调用。
 *
 * 为什么棋类用 TCP 而不是 UDP：
 *   一步棋丢了或者顺序乱了，棋盘就跟真实对局对不上，整局作废。
 *   棋类是离散事件，必须可靠、必须有序 —— 这正是 TCP 的职责。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>

#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>

#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>

#include "game_page.h"
#include "ttt.h"
#include "game_ui_common.h"
#include "pinball_page.h"

/* ===== 车机配色（与 car_ui.c 一致） ===== */
#define COLOR_BG        GAME_COLOR_BG
#define COLOR_CARD      GAME_COLOR_CARD
#define COLOR_LINE      GAME_COLOR_LINE
#define COLOR_TEXT      GAME_COLOR_TEXT
#define COLOR_TEXT_DIM  GAME_COLOR_TEXT_DIM
#define COLOR_ACCENT    GAME_COLOR_ACCENT
#define COLOR_CELL      GAME_COLOR_CELL
#define COLOR_CELL_WIN  GAME_COLOR_CELL_HL
#define COLOR_MARK_X    GAME_COLOR_MARK_X
#define COLOR_MARK_O    GAME_COLOR_MARK_O
#define COLOR_OK        GAME_COLOR_OK
#define COLOR_WARN      GAME_COLOR_WARN

/* ===== 布局尺寸 ===== */
#define BOARD_CELL      120
#define BOARD_GAP       10
#define BOARD_SIDE      (3 * BOARD_CELL + 2 * BOARD_GAP)

#define BOARD_CARD_W    520
#define BOARD_CARD_H    424
#define INFO_CARD_W     440
#define INFO_CARD_H     424
#define CARD_PAD        GAME_CARD_PAD

#define GAME_NET_PORT   9010
#define GAME_NET_TRIES  10       /* 9010 起连试 10 个端口，被占就自动顺延 */
#define AI_DELAY_MS     420      /* AI 落子前停顿一下，太快了像瞬间开挂 */

/* 模式 */
#define MODE_AI         0
#define MODE_NET        1

/* 网络事件 */
#define GEV_CONNECT     1
#define GEV_DISCONNECT  2
#define GEV_MOVE        3
#define GEV_HELLO       4
#define GEV_RESET       5

#define GEV_QUEUE       32

typedef struct
{
    int  type;
    int  arg;
    char name[32];
} gev_t;

/* ===== 全局状态 ===== */
static lv_obj_t *g_cells[TTT_CELLS];
static lv_obj_t *g_mark[TTT_CELLS];
static lv_obj_t *g_status;
static lv_obj_t *g_score;
static lv_obj_t *g_btn_mode[2];
static lv_obj_t *g_lbl_mode[2];
static lv_obj_t *g_net_state;
static lv_obj_t *g_net_addr;
static lv_obj_t *g_net_proto;
static lv_obj_t *g_net_tip;
static lv_obj_t *g_layer_ttt;      /* 井字棋整层容器 */
static lv_obj_t *g_layer_pb;       /* 弹球整层容器 */
static lv_obj_t *g_sw_btn[2];      /* 顶部切换按钮 */
static lv_obj_t *g_sw_lbl[2];

static ttt_board_t g_board;
static int  g_mode = MODE_AI;
static bool g_counted;              /* 本局是否已记分，防止重复统计 */
static int  g_wins, g_draws, g_losses;
static lv_timer_t *g_ai_timer;

static char g_ip[32] = "127.0.0.1";
static bool g_peer_online;
static char g_peer_name[32] = "";

/* 网络线程与主线程之间的队列 */
static gev_t s_q[GEV_QUEUE];
static int s_q_head, s_q_count;
static pthread_mutex_t s_q_lock = PTHREAD_MUTEX_INITIALIZER;

/* socket 句柄：网络线程写，主线程发数据时读，两边都持锁 */
static int s_listen_fd = -1;
static int s_client_fd = -1;
static pthread_mutex_t s_fd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t s_net_tid;
static bool s_net_running;
static int s_net_port = GAME_NET_PORT;   /* 实际绑上的端口，被占时会自动顺延 */

/* 取本机可用的局域网 IPv4，用于在界面上告诉用户该连哪个地址。
 * 游戏只走有线网，网卡开着且有非回环地址就用它；没有就报 127.0.0.1。
 * bind 用的是 INADDR_ANY，其实哪张网卡都能连进来，界面上只显示一个。 */
static void local_ip(char *out, int len)
{
    struct ifaddrs *ifa = NULL;
    struct ifaddrs *p;

    if (out == NULL || len <= 0)
        return;

    out[0] = '\0';

    if (getifaddrs(&ifa) != 0)
    {
        snprintf(out, (size_t)len, "127.0.0.1");
        return;
    }

    for (p = ifa; p != NULL; p = p->ifa_next)
    {
        struct sockaddr_in *sin;

        if (p->ifa_addr == NULL || p->ifa_addr->sa_family != AF_INET)
            continue;

        if ((p->ifa_flags & IFF_UP) == 0)
            continue;

        if ((p->ifa_flags & IFF_LOOPBACK) != 0)
            continue;

        sin = (struct sockaddr_in *)(void *)p->ifa_addr;

        inet_ntop(AF_INET, &sin->sin_addr, out, (size_t)len);
        break;
    }

    freeifaddrs(ifa);

    if (out[0] == '\0')
        snprintf(out, (size_t)len, "127.0.0.1");
}

/* ==================== 界面刷新 ==================== */

static void board_refresh(void)
{
    int line[3];
    bool has_win;
    ttt_result_t r;
    int i;
    char buf[96];


    has_win = ttt_win_line(&g_board, line);
    r = ttt_result(&g_board);

    for (i = 0; i < TTT_CELLS; i++)
    {
        unsigned char c = g_board.cell[i];
        const char *mark = "";
        bool hl;

        if (c == TTT_X)
            mark = "X";
        else if (c == TTT_O)
            mark = "O";

        lv_label_set_text(g_mark[i], mark);

        lv_obj_set_style_text_color(g_mark[i],
                                    c == TTT_X ? COLOR_MARK_X : COLOR_MARK_O, 0);

        hl = has_win && (i == line[0] || i == line[1] || i == line[2]);
        lv_obj_set_style_bg_color(g_cells[i], hl ? COLOR_CELL_WIN : COLOR_CELL, 0);
        lv_obj_set_style_border_color(g_cells[i], hl ? COLOR_ACCENT : COLOR_LINE, 0);
    }

    /* ---- 状态文字 ---- */
    if (r == TTT_X_WIN)
    {
        lv_label_set_text(g_status, "你赢了");
        lv_obj_set_style_text_color(g_status, COLOR_OK, 0);
    }
    else if (r == TTT_O_WIN)
    {
        if (g_mode == MODE_AI)
        {
            lv_label_set_text(g_status, "AI 赢了");
            lv_obj_set_style_text_color(g_status, COLOR_WARN, 0);
        }
        else
        {
            lv_label_set_text(g_status, "对手赢了");
            lv_obj_set_style_text_color(g_status, COLOR_WARN, 0);
        }
    }
    else if (r == TTT_DRAW)
    {
        lv_label_set_text(g_status, "平局");
        lv_obj_set_style_text_color(g_status, COLOR_ACCENT, 0);
    }
    else if (g_board.turn == TTT_X)
    {
        lv_label_set_text(g_status, "轮到你落子");
        lv_obj_set_style_text_color(g_status, COLOR_TEXT, 0);
    }
    else if (g_mode == MODE_AI)
    {
        lv_label_set_text(g_status, "AI 思考中");
        lv_obj_set_style_text_color(g_status, COLOR_TEXT_DIM, 0);
    }
    else
    {
        lv_label_set_text(g_status, g_peer_online ? "等待对手落子" : "等待 PC 连接");
        lv_obj_set_style_text_color(g_status, COLOR_TEXT_DIM, 0);
    }

    /* ---- 比分 ---- */
    snprintf(buf, sizeof(buf), "胜 %d   平 %d   负 %d", g_wins, g_draws, g_losses);
    lv_label_set_text(g_score, buf);

    /* ---- 网络信息 ---- */
    if (g_mode != MODE_NET)
    {
        lv_label_set_text(g_net_state, "当前为单人模式");
        lv_obj_set_style_text_color(g_net_state, COLOR_TEXT_DIM, 0);
    }
    else if (g_peer_online)
    {
        snprintf(buf, sizeof(buf), "对手已连接 (%s)", g_peer_name);
        lv_label_set_text(g_net_state, buf);
        lv_obj_set_style_text_color(g_net_state, COLOR_OK, 0);
    }
    else
    {
        lv_label_set_text(g_net_state, "等待 PC 连接");
        lv_obj_set_style_text_color(g_net_state, COLOR_ACCENT, 0);
    }

    snprintf(buf, sizeof(buf), "本机 %s : %d", g_ip, s_net_port);
    lv_label_set_text(g_net_addr, buf);

    if (g_net_proto != NULL)
    {
        snprintf(buf, sizeof(buf), "协议 TCP %d  MOVE 0~8 / RESET", s_net_port);
        lv_label_set_text(g_net_proto, buf);
    }
}

static void mode_refresh(void)
{
    int i;

    for (i = 0; i < 2; i++)
    {
        bool active = (g_mode == i);

        lv_obj_set_style_bg_color(g_btn_mode[i], active ? COLOR_CELL_WIN : COLOR_BG, 0);
        lv_obj_set_style_border_color(g_btn_mode[i], active ? COLOR_ACCENT : COLOR_LINE, 0);
        lv_obj_set_style_text_color(g_lbl_mode[i], active ? COLOR_ACCENT : COLOR_TEXT_DIM, 0);
    }
}

/* ==================== 网络发送 ==================== */

static void net_send_line(const char *s)
{
    int fd;
    char tmp[96];
    int n;

    pthread_mutex_lock(&s_fd_lock);
    fd = s_client_fd;

    if (fd >= 0)
    {
        n = snprintf(tmp, sizeof(tmp), "%s\n", s);

        /*
         * 客户端 socket 是非阻塞的。万一缓冲区满，send 立刻返回 EAGAIN，
         * 这条状态就丢掉 —— 可以接受：棋盘状态在每一步之后都会重发，
         * 下一条自然把最新局面带过去。宁可丢一条状态，也不让界面卡住。
         */
        if (n > 0)
            send(fd, tmp, (size_t)n, 0);
    }

    pthread_mutex_unlock(&s_fd_lock);
}

static void net_send_state(void)
{
    char cells[TTT_CELLS + 1];
    char line[64];
    int i;

    for (i = 0; i < TTT_CELLS; i++)
    {
        unsigned char c = g_board.cell[i];

        if (c == TTT_X)
            cells[i] = 'X';
        else if (c == TTT_O)
            cells[i] = 'O';
        else
            cells[i] = '.';
    }

    cells[TTT_CELLS] = '\0';

    snprintf(line, sizeof(line), "STATE %s %d %d",
             cells, (int)g_board.turn, (int)ttt_result(&g_board));

    net_send_line(line);
}

/* ==================== 队列 ==================== */

static void q_push(int type, int arg, const char *name)
{
    pthread_mutex_lock(&s_q_lock);

    if (s_q_count < GEV_QUEUE)
    {
        gev_t *e = &s_q[(s_q_head + s_q_count) % GEV_QUEUE];

        e->type = type;
        e->arg = arg;

        if (name != NULL)
            snprintf(e->name, sizeof(e->name), "%s", name);
        else
            e->name[0] = '\0';

        s_q_count++;
    }

    pthread_mutex_unlock(&s_q_lock);
}

static bool q_pop(gev_t *out)
{
    bool got = false;

    pthread_mutex_lock(&s_q_lock);

    if (s_q_count > 0)
    {
        *out = s_q[s_q_head];
        s_q_head = (s_q_head + 1) % GEV_QUEUE;
        s_q_count--;
        got = true;
    }

    pthread_mutex_unlock(&s_q_lock);

    return got;
}

/* ==================== 网络线程 ==================== */

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);

    if (fl >= 0)
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/*
 * 协议：一行一条指令，'\n' 结尾。纯文本而不是 JSON，
 * 是因为这里只有三种指令，用 nc 都能手工调试：
 *   PC -> 板子：MOVE 0~8 / RESET / HELLO 名字
 *   板子 -> PC：HELLO RK3568 X / STATE 九个字符 轮到谁 结果
 */
static void handle_line(char *line)
{
    size_t n;

    if (line == NULL)
        return;

    n = strlen(line);

    while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == ' '))
        line[--n] = '\0';

    if (n == 0)
        return;

    if (strncmp(line, "MOVE ", 5) == 0)
    {
        q_push(GEV_MOVE, atoi(line + 5), NULL);
    }
    else if (strcmp(line, "RESET") == 0)
    {
        q_push(GEV_RESET, 0, NULL);
    }
    else if (strncmp(line, "HELLO ", 6) == 0)
    {
        q_push(GEV_HELLO, 0, line + 6);
    }
}

static void *net_thread(void *arg)
{
    char buf[512];
    int blen = 0;

    (void)arg;

    while (1)
    {
        fd_set rfds;
        struct timeval tv;
        int maxfd;
        int cfd;
        int r;

        pthread_mutex_lock(&s_fd_lock);
        cfd = s_client_fd;
        pthread_mutex_unlock(&s_fd_lock);

        FD_ZERO(&rfds);
        FD_SET(s_listen_fd, &rfds);
        maxfd = s_listen_fd;

        if (cfd >= 0)
        {
            FD_SET(cfd, &rfds);

            if (cfd > maxfd)
                maxfd = cfd;
        }

        tv.tv_sec = 0;
        tv.tv_usec = 200000;    /* 200ms 一轮，线程能及时退出 */

        r = select(maxfd + 1, &rfds, NULL, NULL, &tv);

        if (r < 0)
        {
            if (errno == EINTR)
                continue;

            break;
        }

        if (r == 0)
            continue;

        /* 有 PC 连进来了 */
        if (FD_ISSET(s_listen_fd, &rfds))
        {
            int nfd = accept(s_listen_fd, NULL, NULL);

            if (nfd >= 0)
            {
                set_nonblock(nfd);

                pthread_mutex_lock(&s_fd_lock);

                if (s_client_fd >= 0)
                    close(s_client_fd);

                s_client_fd = nfd;

                pthread_mutex_unlock(&s_fd_lock);

                blen = 0;
                net_send_line("HELLO RK3568 X");
                q_push(GEV_CONNECT, 0, "PC");
            }
        }

        /* 客户端发来数据 */
        if (cfd >= 0 && FD_ISSET(cfd, &rfds))
        {
            int n;
            char *line;

            /* 异常长的行直接丢弃，防止缓冲被写穿 */
            if (blen >= (int)sizeof(buf) - 1)
                blen = 0;

            n = (int)recv(cfd, buf + blen, sizeof(buf) - 1 - (size_t)blen, 0);

            if (n <= 0)
            {
                pthread_mutex_lock(&s_fd_lock);

                if (s_client_fd == cfd)
                {
                    close(s_client_fd);
                    s_client_fd = -1;
                }

                pthread_mutex_unlock(&s_fd_lock);

                blen = 0;
                q_push(GEV_DISCONNECT, 0, NULL);
            }
            else
            {
                buf[blen + n] = '\0';
                line = buf;

                while (1)
                {
                    char *nl = strchr(line, '\n');

                    if (nl == NULL)
                        break;

                    *nl = '\0';
                    handle_line(line);
                    line = nl + 1;
                }

                blen = (int)strlen(line);

                if (blen > 0)
                    memmove(buf, line, (size_t)blen);
            }
        }
    }

    return NULL;
}

static void net_start(void)
{
    int fd = -1;
    int one = 1;
    int port;
    struct sockaddr_in addr;

    if (s_net_running)
        return;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    /* 端口可能被别的进程占着（wpa_supplicant 就抢过 9009），
     * 所以从 GAME_NET_PORT 开始挨个试，第一个能绑上的就用它，
     * 被占也不用改代码重编，界面上会显示实际端口。 */
    for (port = GAME_NET_PORT; port < GAME_NET_PORT + GAME_NET_TRIES; port++)
    {
        fd = socket(AF_INET, SOCK_STREAM, 0);

        if (fd < 0)
        {
            printf("[game] socket 创建失败，联机模式不可用\n");
            return;
        }

        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, (int)sizeof(one));

        addr.sin_port = htons((unsigned short)port);

        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0)
            break;

        printf("[game] 端口 %d 绑定失败（%s），换下一个\n", port, strerror(errno));
        close(fd);
        fd = -1;
    }

    if (fd < 0)
    {
        printf("[game] %d~%d 全部被占用，联机模式不可用\n",
               GAME_NET_PORT, GAME_NET_PORT + GAME_NET_TRIES - 1);
        return;
    }

    if (listen(fd, 2) < 0)
    {
        printf("[game] listen 失败：%s\n", strerror(errno));
        close(fd);
        return;
    }

    s_listen_fd = fd;
    s_net_port = port;

    if (pthread_create(&s_net_tid, NULL, net_thread, NULL) != 0)
    {
        printf("[game] 网络线程创建失败\n");
        close(fd);
        s_listen_fd = -1;
        return;
    }

    s_net_running = true;
    printf("[game] 井字棋 TCP 服务已启动：%s:%d\n", g_ip, s_net_port);
    board_refresh();
}

/* ==================== 对局流程 ==================== */

static void after_move(void);

static void ai_think_cb(lv_timer_t *t)
{
    int mv;

    g_ai_timer = NULL;
    lv_timer_del(t);

    if (g_mode != MODE_AI)
        return;

    if (ttt_result(&g_board) != TTT_ONGOING)
        return;

    if (g_board.turn != TTT_O)
        return;

    mv = ttt_ai_move(&g_board, TTT_O);

    if (mv < 0)
        return;

    ttt_place(&g_board, mv);
    after_move();
}

static void after_move(void)
{
    ttt_result_t r = ttt_result(&g_board);

    if (r != TTT_ONGOING && !g_counted)
    {
        g_counted = true;

        if (r == TTT_X_WIN)
            g_wins++;
        else if (r == TTT_O_WIN)
            g_losses++;
        else
            g_draws++;
    }

    board_refresh();
    net_send_state();

    if (r == TTT_ONGOING && g_mode == MODE_AI &&
        g_board.turn == TTT_O && g_ai_timer == NULL)
    {
        g_ai_timer = lv_timer_create(ai_think_cb, AI_DELAY_MS, NULL);
    }
}

static void new_game(void)
{
    if (g_ai_timer != NULL)
    {
        lv_timer_del(g_ai_timer);
        g_ai_timer = NULL;
    }

    ttt_reset(&g_board, TTT_X);
    g_counted = false;

    board_refresh();
    net_send_state();
}

static void cell_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);

    /* 板子上的玩家永远执 X，AI 和 PC 都执 O */
    if (ttt_result(&g_board) != TTT_ONGOING)
        return;

    if (g_board.turn != TTT_X)
        return;

    if (!ttt_place(&g_board, idx))
        return;

    after_move();
}

static void restart_cb(lv_event_t *e)
{
    (void)e;
    new_game();
}

static void mode_set(int m)
{
    if (m != MODE_AI && m != MODE_NET)
        return;

    if (m == g_mode)
        return;

    g_mode = m;

    mode_refresh();
    new_game();
}

static void mode_cb(lv_event_t *e)
{
    int m = (int)(intptr_t)lv_event_get_user_data(e);

    mode_set(m);
}

/* ==================== 主线程轮询网络事件 ==================== */

static void net_poll_cb(lv_timer_t *t)
{
    gev_t ev;

    (void)t;

    while (q_pop(&ev))
    {
        switch (ev.type)
        {
        case GEV_CONNECT:
            g_peer_online = true;
            snprintf(g_peer_name, sizeof(g_peer_name), "%s",
                     ev.name[0] != '\0' ? ev.name : "PC");

            /* 联机模式下有人连进来就开新局，避免接着一盘半截的棋 */
            if (g_mode == MODE_NET)
            {
                new_game();
            }
            else
            {
                board_refresh();
                net_send_state();
            }
            break;

        case GEV_DISCONNECT:
            g_peer_online = false;
            board_refresh();
            break;

        case GEV_MOVE:
            if (g_mode == MODE_NET &&
                ttt_result(&g_board) == TTT_ONGOING &&
                g_board.turn == TTT_O &&
                ev.arg >= 0 && ev.arg < TTT_CELLS &&
                g_board.cell[ev.arg] == TTT_NONE)
            {
                ttt_place(&g_board, ev.arg);
                after_move();
            }
            break;

        case GEV_RESET:
            new_game();
            break;

        case GEV_HELLO:
            snprintf(g_peer_name, sizeof(g_peer_name), "%s", ev.name);
            board_refresh();
            net_send_state();
            break;

        default:
            break;
        }
    }
}

/* ==================== 界面构建 ==================== */

static void build_board(lv_obj_t *card)
{
    int inner_w = BOARD_CARD_W - CARD_PAD * 2;
    int inner_h = BOARD_CARD_H - CARD_PAD * 2;
    int ox = (inner_w - BOARD_SIDE) / 2;
    int oy = (inner_h - BOARD_SIDE) / 2;
    int r, c;

    for (r = 0; r < 3; r++)
    {
        for (c = 0; c < 3; c++)
        {
            int idx = r * 3 + c;
            lv_obj_t *cell = lv_obj_create(card);
            lv_obj_t *mark;

            lv_obj_set_pos(cell, ox + c * (BOARD_CELL + BOARD_GAP),
                           oy + r * (BOARD_CELL + BOARD_GAP));
            lv_obj_set_size(cell, BOARD_CELL, BOARD_CELL);
            lv_obj_set_style_radius(cell, 14, 0);
            lv_obj_set_style_bg_color(cell, COLOR_CELL, 0);
            lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(cell, 1, 0);
            lv_obj_set_style_border_color(cell, COLOR_LINE, 0);
            lv_obj_set_style_pad_all(cell, 0, 0);
            lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(cell, cell_cb, LV_EVENT_CLICKED,
                                (void *)(intptr_t)idx);

            mark = lv_label_create(cell);
            lv_obj_set_style_text_font(mark, &lv_font_montserrat_42, 0);
            lv_obj_set_style_text_color(mark, COLOR_MARK_X, 0);
            lv_label_set_text(mark, "");
            lv_obj_center(mark);

            g_cells[idx] = cell;
            g_mark[idx] = mark;
        }
    }
}

static void build_info(lv_obj_t *card)
{
    lv_obj_t *panel;
    lv_obj_t *title;

    title = game_label(card, "井字棋", COLOR_TEXT);
    lv_obj_set_pos(title, 0, 0);

    g_btn_mode[0] = game_button(card, 0, 28, 130, 40, "单人 AI", &g_lbl_mode[0]);
    g_btn_mode[1] = game_button(card, 140, 28, 130, 40, "联机对战", &g_lbl_mode[1]);
    lv_obj_add_event_cb(g_btn_mode[0], mode_cb, LV_EVENT_CLICKED, (void *)(intptr_t)MODE_AI);
    lv_obj_add_event_cb(g_btn_mode[1], mode_cb, LV_EVENT_CLICKED, (void *)(intptr_t)MODE_NET);

    g_status = game_label(card, "", COLOR_TEXT);
    lv_obj_set_pos(g_status, 0, 78);
    lv_obj_set_width(g_status, INFO_CARD_W - CARD_PAD * 2);
    lv_label_set_long_mode(g_status, LV_LABEL_LONG_WRAP);

    g_score = game_label(card, "", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_score, 0, 106);

    game_hline(card, 0, 142, INFO_CARD_W - CARD_PAD * 2);

    panel = game_panel(card, 0, 154, INFO_CARD_W - CARD_PAD * 2, 150);

    g_net_state = game_label(panel, "", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_net_state, 0, 0);
    lv_obj_set_width(g_net_state, INFO_CARD_W - CARD_PAD * 2 - 24);
    lv_label_set_long_mode(g_net_state, LV_LABEL_LONG_WRAP);

    g_net_addr = game_label(panel, "", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_net_addr, 0, 28);

    g_net_proto = game_label(panel, "协议 TCP 9010  MOVE 0~8 / RESET", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_net_proto, 0, 56);

    g_net_tip = game_label(panel, "PC 端运行 tools\\ttt_client.ps1", COLOR_TEXT_DIM);
    lv_obj_set_pos(g_net_tip, 0, 84);

    {
        lv_obj_t *btn = game_button(card, 0, 318, 160, 44, "重新开始", NULL);
        lv_obj_add_event_cb(btn, restart_cb, LV_EVENT_CLICKED, NULL);
    }

    {
        lv_obj_t *hint = game_label(card, "单人模式 AI 用 Minimax 搜索，永不输棋", COLOR_TEXT_DIM);
        lv_obj_set_pos(hint, 0, 368);
        lv_obj_set_width(hint, INFO_CARD_W - CARD_PAD * 2);
        lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    }
}

/* ==================== 游戏切换（井字棋 / 弹球） ==================== */

/*
 * 两个游戏共用一个"游戏"标签页，顶部一条小切换按钮切过去。
 *
 * 每个游戏各放一个和整页同尺寸的透明容器，坐标都是 0,0。
 * 这样内部卡片继续用原来的绝对坐标，切换只是把另一层隐藏掉，
 * 布局数字一个都不用动 —— 这是最不容易改出 bug 的接法。
 */
static lv_obj_t *game_layer(lv_obj_t *parent)
{
    lv_obj_t *p = lv_obj_create(parent);

    lv_obj_set_pos(p, 0, 0);
    lv_obj_set_size(p, lv_obj_get_width(parent), lv_obj_get_height(parent));
    lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_pad_all(p, 0, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    return p;
}

static void game_show(int idx)
{
    int i;

    for (i = 0; i < 2; i++)
    {
        bool on = (i == idx);

        lv_obj_set_style_bg_color(g_sw_btn[i], on ? COLOR_CELL_WIN : COLOR_BG, 0);
        lv_obj_set_style_border_color(g_sw_btn[i], on ? COLOR_ACCENT : COLOR_LINE, 0);
        lv_obj_set_style_text_color(g_sw_lbl[i], on ? COLOR_ACCENT : COLOR_TEXT_DIM, 0);
    }

    if (idx == 0)
    {
        lv_obj_clear_flag(g_layer_ttt, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(g_layer_pb, LV_OBJ_FLAG_HIDDEN);
    }
    else
    {
        lv_obj_add_flag(g_layer_ttt, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g_layer_pb, LV_OBJ_FLAG_HIDDEN);
    }
}

static void sw_cb(lv_event_t *e)
{
    game_show((int)(intptr_t)lv_event_get_user_data(e));
}

void game_page_build(lv_obj_t *parent)
{
    lv_obj_t *board_card;
    lv_obj_t *info_card;
    lv_obj_t *bar;
    int page_w;
    int bar_w = 268;

    if (parent == NULL)
        return;

    game_ui_init();

    local_ip(g_ip, (int)sizeof(g_ip));

    g_layer_ttt = game_layer(parent);
    board_card = game_card(g_layer_ttt, 24, 24, BOARD_CARD_W, BOARD_CARD_H);
    build_board(board_card);

    info_card = game_card(g_layer_ttt, 560, 24, INFO_CARD_W, INFO_CARD_H);
    build_info(info_card);

    g_layer_pb = game_layer(parent);
    pinball_page_build(g_layer_pb);

    /* 切换条最后建，压在两层上面才点得到 */
    page_w = lv_obj_get_width(parent);

    bar = lv_obj_create(parent);
    lv_obj_set_pos(bar, (page_w - bar_w) / 2, 0);
    lv_obj_set_size(bar, bar_w, 22);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    g_sw_btn[0] = game_button(bar, 0, 0, 130, 22, "井字棋", &g_sw_lbl[0]);
    g_sw_btn[1] = game_button(bar, 138, 0, 130, 22, "弹球", &g_sw_lbl[1]);

    lv_obj_add_event_cb(g_sw_btn[0], sw_cb, LV_EVENT_CLICKED, (void *)(intptr_t)0);
    lv_obj_add_event_cb(g_sw_btn[1], sw_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);

    game_show(0);

    ttt_reset(&g_board, TTT_X);
    g_counted = false;

    mode_refresh();
    board_refresh();

    net_start();
    lv_timer_create(net_poll_cb, 100, NULL);
}