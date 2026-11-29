#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <time.h>

#include <unistd.h>
#include <pthread.h>

#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "pinball_net.h"

#define PEER_TIMEOUT_SEC    5
#define REMOTE_TIMEOUT_SEC  1

static int             s_fd = -1;
static pthread_t       s_tid;
static bool            s_thread;
static volatile bool   s_quit;
static bool            s_running;

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

/* 主线程 → 网络线程：状态快照 */
static pb_state_t      s_snap;
static bool            s_snap_valid;
static unsigned int    s_seq;

/* 网络线程 → 主线程：远程球拍目标位置 */
static bool            s_remote;
static double          s_remote_px;
static time_t          s_remote_time;

static struct sockaddr_in s_peer;
static bool            s_peer_valid;
static time_t          s_peer_time;
static char            s_peer_str[48];
static char            s_peer_name[24];

static int             s_tx;
static int             s_rx;

/* ==================== 收包处理 ==================== */

static void remember_peer(const struct sockaddr_in *from)
{
    char ip[INET_ADDRSTRLEN];

    inet_ntop(AF_INET, &from->sin_addr, ip, sizeof(ip));

    snprintf(s_peer_str, sizeof(s_peer_str), "%s:%u",
             ip, (unsigned)ntohs(from->sin_port));

    s_peer = *from;
    s_peer_valid = true;
    s_peer_time = time(NULL);
}

static void handle_packet(char *buf, const struct sockaddr_in *from)
{
    /* 去掉尾部换行，PC 端用文本协议，可能带 \r\n */
    {
        size_t n = strlen(buf);

        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        {
            n--;
            buf[n] = '\0';
        }
    }

    s_rx++;

    remember_peer(from);

    if (strncmp(buf, "JOIN", 4) == 0)
    {
        const char *p = buf + 4;

        while (*p == ' ')
            p++;

        if (*p != '\0')
        {
            snprintf(s_peer_name, sizeof(s_peer_name), "%s", p);
        }
        else
        {
            snprintf(s_peer_name, sizeof(s_peer_name), "%s", "PC");
        }

        /* 立刻回一个确认，PC 端用来测通 */
        sendto(s_fd, "OK pinball", 10, 0,
               (const struct sockaddr *)from, sizeof(*from));
        s_tx++;
        return;
    }

    if (strncmp(buf, "POS", 3) == 0)
    {
        const char *p = buf + 3;
        double v;

        while (*p == ' ')
            p++;

        if (*p == '\0')
            return;

        v = atof(p);

        if (v < 0.0)
            v = 0.0;
        if (v > PB_W)
            v = PB_W;

        s_remote = true;
        s_remote_px = v;
        s_remote_time = time(NULL);
        return;
    }

    if (strncmp(buf, "PING", 4) == 0)
    {
        sendto(s_fd, "PONG", 4, 0,
               (const struct sockaddr *)from, sizeof(*from));
        s_tx++;
        return;
    }

    if (strncmp(buf, "BYE", 3) == 0)
    {
        s_peer_valid = false;
        s_remote = false;
        return;
    }
}

static void drain_rx(void)
{
    for (;;)
    {
        char buf[256];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        ssize_t n;

        memset(&from, 0, sizeof(from));

        n = recvfrom(s_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT,
                     (struct sockaddr *)&from, &flen);

        if (n <= 0)
            break;

        buf[n] = '\0';

        pthread_mutex_lock(&s_lock);
        handle_packet(buf, &from);
        pthread_mutex_unlock(&s_lock);
    }
}

/* ==================== 发包处理 ==================== */

static double now_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);

    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static void send_state(void)
{
    char buf[192];
    pb_state_t st;
    unsigned int seq;

    pthread_mutex_lock(&s_lock);

    if (!s_peer_valid || !s_snap_valid ||
        time(NULL) - s_peer_time > PEER_TIMEOUT_SEC)
    {
        pthread_mutex_unlock(&s_lock);
        return;
    }

    st = s_snap;
    seq = ++s_seq;

    /*
     * 序列号不是给板子自己用的，是给 PC 用的：
     * PC 收到 STATE 一看 seq 跳号，就知道中间丢了几个包。
     * 这正是 UDP 该有的样子 —— 丢了就知道，但不必补。
     */
    snprintf(buf, sizeof(buf),
             "STATE %u %.1f %.1f %.1f %d %d %d %d",
             seq, st.bx, st.by, st.px, st.score, st.lives, st.level,
             st.live ? 1 : 0);

    if (sendto(s_fd, buf, strlen(buf), 0,
               (const struct sockaddr *)&s_peer, sizeof(s_peer)) > 0)
    {
        s_tx++;
    }

    pthread_mutex_unlock(&s_lock);
}
static void expire_peer(void)
{
    pthread_mutex_lock(&s_lock);

    if (s_peer_valid && time(NULL) - s_peer_time > PEER_TIMEOUT_SEC)
    {
        s_peer_valid = false;
        s_remote = false;
    }

    if (s_remote && time(NULL) - s_remote_time > REMOTE_TIMEOUT_SEC)
        s_remote = false;

    pthread_mutex_unlock(&s_lock);
}

static void *net_thread(void *arg)
{
    double last_send = 0.0;

    (void)arg;

    while (!s_quit)
    {
        fd_set rfds;
        struct timeval tv;
        int r;

        FD_ZERO(&rfds);
        FD_SET(s_fd, &rfds);

        tv.tv_sec = 0;
        tv.tv_usec = 20000;     /* 20ms 一轮，跟状态推送频率对齐 */

        r = select(s_fd + 1, &rfds, NULL, NULL, &tv);

        if (r > 0 && FD_ISSET(s_fd, &rfds))
            drain_rx();

        /*
         * 收包循环跑 20ms 一轮，比状态推送快，是为了让遥控指令尽量不排队。
         * 状态包自己按 20Hz（50ms）往外推 —— 控制延迟和状态刷新率是两件事，
         * 不能为了省几个包把控制延迟一起拖上去。
         */
        {
            double now = now_ms();

            if (now - last_send >= 50.0)
            {
                last_send = now;
                send_state();
            }
        }

        expire_peer();
    }

    return NULL;
}

/* ==================== 对外接口 ==================== */

bool pb_net_start(unsigned short port)
{
    struct sockaddr_in addr;
    int reuse = 1;

    if (s_running)
        return true;

    s_fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (s_fd < 0)
    {
        printf("[pbnet] socket 创建失败: %s\n", strerror(errno));
        return false;
    }

    setsockopt(s_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    memset(&addr, 0, sizeof(addr));

    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(s_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        printf("[pbnet] 绑定 %u 失败: %s\n", (unsigned)port, strerror(errno));
        close(s_fd);
        s_fd = -1;
        return false;
    }

    s_quit = false;
    s_snap_valid = false;
    s_peer_valid = false;
    s_remote = false;
    s_tx = 0;
    s_rx = 0;
    s_seq = 0;

    if (pthread_create(&s_tid, NULL, net_thread, NULL) != 0)
    {
        printf("[pbnet] 线程创建失败\n");
        close(s_fd);
        s_fd = -1;
        return false;
    }

    s_thread = true;
    s_running = true;

    printf("[pbnet] UDP 服务已启动，端口 %u\n", (unsigned)port);

    return true;
}

void pb_net_stop(void)
{
    if (!s_running)
        return;

    s_quit = true;

    if (s_thread)
        pthread_join(s_tid, NULL);

    if (s_fd >= 0)
    {
        close(s_fd);
        s_fd = -1;
    }

    s_thread = false;
    s_running = false;
}

void pb_net_push_state(const pb_state_t *s)
{
    if (s == NULL || !s_running)
        return;

    pthread_mutex_lock(&s_lock);
    s_snap = *s;
    s_snap_valid = true;
    pthread_mutex_unlock(&s_lock);
}

bool pb_net_remote_paddle(double *px)
{
    bool ok;

    if (px == NULL)
        return false;

    pthread_mutex_lock(&s_lock);

    ok = s_remote;

    if (ok)
        *px = s_remote_px;

    pthread_mutex_unlock(&s_lock);

    return ok;
}

void pb_net_info(pb_net_info_t *out)
{
    if (out == NULL)
        return;

    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&s_lock);

    out->running = s_running;
    out->has_peer = s_peer_valid;
    out->remote_ctrl = s_remote;
    out->tx = s_tx;
    out->rx = s_rx;

    snprintf(out->peer, sizeof(out->peer), "%s", s_peer_str);
    snprintf(out->name, sizeof(out->name), "%s", s_peer_name);

    pthread_mutex_unlock(&s_lock);
}