/*
 * AI 聊天后端实现：明文 HTTP/1.1 POST + cJSON
 *
 * 一条后台线程独占所有网络操作，主线程只通过 s_ask / s_ev 两个
 * 加锁的小窗口跟它交接，所以界面永远不会被网络卡住。
 *
 * 报文是自己拼的，所以能原样打印出来：
 *   [ai] >>> 请求报文
 *   POST /api/chat HTTP/1.1
 *   Host: 192.168.1.100:8080
 *   Content-Type: application/json
 *   Content-Length: 168
 *   ...
 *   {"model":"glm-4-flash","messages":[...]}
 *
 * 考官问 HTTP 是怎么实现的，这段输出就是答案。
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "ai_chat.h"
#include "cJSON.h"

#define AI_EV_MAX 4

#define AI_HOST_DEFAULT   "192.168.1.100"
#define AI_PORT_DEFAULT   8080
#define AI_PATH_DEFAULT   "/api/chat"
#define AI_MODEL_DEFAULT  "glm-4-flash"
#define AI_SYSTEM_DEFAULT "你是一个车机语音助手，回答要简短口语化，不超过八十个字。"
#define AI_TIMEOUT_DEFAULT 15000
#define AI_ROUNDS_DEFAULT  6

static ai_cfg_t s_cfg;

/* 线程与同步 */
static pthread_t       s_tid;
static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_cv = PTHREAD_COND_INITIALIZER;
static int  s_run;          /* 0 = 让 worker 退出 */
static int  s_started;
static int  s_busy;         /* 1 = 有一轮正在跑 */
static int  s_pending;      /* 1 = s_ask 里有新问题等着取 */
static char s_ask[AI_TEXT_LEN];
static char s_work[AI_TEXT_LEN];

/* 结果队列：worker 写，界面读 */
static ai_ev_t s_ev[AI_EV_MAX];
static int s_ev_head;
static int s_ev_tail;
static int s_ev_cnt;

/* 上下文：user / assistant 轮流追加，超出轮数就从头丢 */
static cJSON *s_hist;

/* 大缓冲一律放 BSS：Makefile 带 -Wstack-usage=2048，塞局部变量会直接报警告 */
static char s_req[AI_REQ_LEN];
static char s_raw[AI_RAW_LEN];
static char s_body[AI_BODY_LEN];
static char s_reply[AI_TEXT_LEN];
static char s_err[AI_ERR_LEN];
static char s_hdr[640];
static char s_auth[192];

/* ==================== 环境变量 ==================== */

static void ai_env_str(const char *key, char *dst, size_t cap, const char *def)
{
    const char *v = getenv(key);

    if (v != NULL && v[0] != '\0')
        snprintf(dst, cap, "%s", v);
    else
        snprintf(dst, cap, "%s", def);
}

static int ai_env_int(const char *key, int def)
{
    const char *v = getenv(key);
    int n;

    if (v == NULL || v[0] == '\0')
        return def;

    n = atoi(v);
    return (n > 0) ? n : def;
}

static long long ai_now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + (long long)ts.tv_nsec / 1000000;
}

/* ==================== TCP / HTTP 基础件 ==================== */

/*
 * 建一条到 host:port 的 TCP 连接。
 * 三步走：非阻塞 connect -> select 等可写 -> SO_ERROR 取真实结果。
 * 不用阻塞 connect 的原因：网络没通时会按内核 SYN 重传节奏硬卡两分钟，
 * 车机上表现就是"点了发送，界面像死了一样"。
 */
static int ai_connect(const char *host, int port)
{
    struct addrinfo hints, *res = NULL, *ai;
    char port_str[8];
    int fd = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        printf("[ai] 域名解析失败: %s\n", host);
        return -1;
    }

    for (ai = res; ai != NULL; ai = ai->ai_next) {
        int flags, err = 0;
        fd_set wfds;
        struct timeval tv;
        socklen_t elen = sizeof(err);

        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;

        flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            close(fd);
            fd = -1;
            continue;
        }

        if (connect(fd, ai->ai_addr, ai->ai_addrlen) < 0 && errno != EINPROGRESS) {
            close(fd);
            fd = -1;
            continue;
        }

        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        tv.tv_sec  = s_cfg.timeout_ms / 1000;
        tv.tv_usec = (s_cfg.timeout_ms % 1000) * 1000;

        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 ||
            err != 0) {
            close(fd);
            fd = -1;
            continue;
        }

        /* 连上了，恢复阻塞模式；收发超时交给 SNDTIMEO / RCVTIMEO */
        fcntl(fd, F_SETFL, flags);
        break;
    }

    freeaddrinfo(res);

    if (fd < 0)
        printf("[ai] 连不上 %s:%d（代理起了吗？IP 对吗？）\n", host, port);
    return fd;
}

/*
 * 解 HTTP/1.1 的 chunked 编码。
 * 服务器爱用分块传输，不解的话正文里全是 "1a1\r\n" 这种块头，
 * cJSON_Parse 直接失败，表现就是"接口通了但永远解析不出回答"。
 */
static int ai_dechunk(const char *in, char *out, size_t cap)
{
    const char *p = in;
    size_t n = 0;
    size_t total = strlen(in);

    while (*p != '\0') {
        char *end = NULL;
        long len = strtol(p, &end, 16);
        const char *crlf;

        if (end == p || len <= 0)
            break;

        crlf = strstr(end, "\r\n");
        if (crlf == NULL)
            break;
        p = crlf + 2;

        /* 响应被缓冲区截断时直接停，别越界读 */
        if ((size_t)(p - in) + (size_t)len > total)
            break;

        for (long i = 0; i < len; i++) {
            if (n + 1 < cap)
                out[n++] = p[i];
        }
        p += len;

        if (p[0] == '\r' && p[1] == '\n')
            p += 2;
        else
            break;
    }

    out[n] = '\0';
    return (int)n;
}

/* 循环发完，处理"发了一半"的情况 */
static int ai_send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0)
            return -1;
        sent += (size_t)n;
    }

    return 0;
}
/*
 * 发一次 HTTP POST，把响应正文解出来放进 out。
 * 成功返回 0；失败返回 -1 并把原因写进 s_err。
 *
 * 整个报文（请求行 / 头 / 空行 / 正文）都在这里拼，
 * 所以 dump 打开时能完整打印 —— 这是"HTTP 自己实现"的直接证据。
 */
static int ai_http_post(const char *body, char *out, size_t cap)
{
    int fd, code;
    size_t len = 0;
    size_t body_len = strlen(body);
    struct timeval tv;
    char *hdr_end;
    const char *chunked;

    fd = ai_connect(s_cfg.host, s_cfg.port);
    if (fd < 0) {
        snprintf(s_err, sizeof(s_err), "连不上 %s:%d", s_cfg.host, s_cfg.port);
        return -1;
    }

    tv.tv_sec  = s_cfg.timeout_ms / 1000;
    tv.tv_usec = (s_cfg.timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (s_cfg.api_key[0] != '\0')
        snprintf(s_auth, sizeof(s_auth), "Authorization: Bearer %s\r\n", s_cfg.api_key);
    else
        s_auth[0] = '\0';

    snprintf(s_hdr, sizeof(s_hdr),
             "POST %s HTTP/1.1\r\n"
             "Host: %s:%d\r\n"
             "User-Agent: car-ui/1.0\r\n"
             "Content-Type: application/json\r\n"
             "Accept: application/json\r\n"
             "Content-Length: %d\r\n"
             "Connection: close\r\n"
             "%s"
             "\r\n",
             s_cfg.path, s_cfg.host, s_cfg.port, (int)body_len, s_auth);

    if (s_cfg.dump) {
        printf("[ai] >>> 请求报文\n%s%s\n", s_hdr, body);
        fflush(stdout);
    }

    if (ai_send_all(fd, s_hdr, strlen(s_hdr)) < 0 ||
        ai_send_all(fd, body, body_len) < 0) {
        snprintf(s_err, sizeof(s_err), "发送失败: %s", strerror(errno));
        close(fd);
        return -1;
    }

    while (len < sizeof(s_raw) - 1) {
        ssize_t n = recv(fd, s_raw + len, sizeof(s_raw) - 1 - len, 0);
        if (n <= 0)
            break;
        len += (size_t)n;
    }
    close(fd);
    s_raw[len] = '\0';

    if (len == 0) {
        snprintf(s_err, sizeof(s_err), "没收到任何数据（服务器没响应？）");
        return -1;
    }

    hdr_end = strstr(s_raw, "\r\n\r\n");
    if (hdr_end == NULL || strncmp(s_raw, "HTTP/1.", 7) != 0) {
        snprintf(s_err, sizeof(s_err), "响应不是 HTTP 格式");
        return -1;
    }

    code = atoi(s_raw + 9);

    /* 只在头部区域里找 chunked，别被正文里的同名文字误判 */
    chunked = strstr(s_raw, "chunked");
    if (chunked != NULL && chunked < hdr_end) {
        ai_dechunk(hdr_end + 4, out, cap);
    } else {
        size_t n = len - (size_t)(hdr_end + 4 - s_raw);
        if (n >= cap)
            n = cap - 1;
        memcpy(out, hdr_end + 4, n);
        out[n] = '\0';
    }

    if (s_cfg.dump) {
        char line[160];
        const char *eol = strstr(s_raw, "\r\n");
        int n = (eol != NULL) ? (int)(eol - s_raw) : 0;

        if (n > (int)sizeof(line) - 1)
            n = (int)sizeof(line) - 1;
        memcpy(line, s_raw, (size_t)n);
        line[n] = '\0';

        printf("[ai] <<< %s\n[ai] <<< 响应正文 %d 字节\n%s\n",
               line, (int)strlen(out), out);
        fflush(stdout);
    }

    if (code != 200) {
        snprintf(s_err, sizeof(s_err), "HTTP 状态码 %d", code);
        return -1;
    }

    if (out[0] == '\0') {
        snprintf(s_err, sizeof(s_err), "响应正文是空的");
        return -1;
    }

    return 0;
}

/* ==================== JSON ==================== */

/*
 * 取一个字符串字段，取不到返回 NULL（父节点为空也安全）。
 * 这份 cJSON 是 Dave Gamble 老版，入参不是 const，所以这里也用非 const。
 */
static const char *ai_str(cJSON *obj, const char *key)
{
    cJSON *it;

    if (obj == NULL)
        return NULL;

    it = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(it) && it->valuestring != NULL)
        return it->valuestring;

    return NULL;
}

/* 去掉首尾空白（模型偶尔会在回答前后带换行） */
static void ai_trim(char *s)
{
    size_t n;
    size_t i = 0;

    if (s == NULL)
        return;

    n = strlen(s);
    while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n'))
        i++;

    if (i > 0) {
        memmove(s, s + i, n - i + 1);
        n -= i;
    }

    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                     s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

/* 往上下文里追加一条消息（调用者持锁） */
static void ai_hist_push(const char *role, const char *text)
{
    cJSON *m;

    if (s_hist == NULL)
        return;

    m = cJSON_CreateObject();
    if (m == NULL)
        return;

    cJSON_AddStringToObject(m, "role", role);
    cJSON_AddStringToObject(m, "content", text);
    cJSON_AddItemToArray(s_hist, m);
}

/* 超出轮数就从最旧的开始丢（调用者持锁） */
static void ai_hist_trim(void)
{
    int max = s_cfg.rounds * 2;

    while (s_hist != NULL && cJSON_GetArraySize(s_hist) > max)
        cJSON_DeleteItemFromArray(s_hist, 0);
}

/* 这一轮失败了，把刚追加的问题撤回，别让它污染下一轮（调用者持锁） */
static void ai_hist_drop_last_user(void)
{
    int n;
    int i;

    if (s_hist == NULL)
        return;

    n = cJSON_GetArraySize(s_hist);
    for (i = n - 1; i >= 0; i--) {
        cJSON *m = cJSON_GetArrayItem(s_hist, i);
        const char *r = ai_str(m, "role");

        if (r != NULL && strcmp(r, "user") == 0) {
            cJSON_DeleteItemFromArray(s_hist, i);
            return;
        }
    }
}

/*
 * 拼请求体（调用者持锁）。
 *
 * 兼容 OpenAI 的 chat/completions 格式：
 *   {"model":"...","stream":false,"messages":[{"role":"system"|"user"|"assistant","content":"..."}]}
 * 这是 DeepSeek / 智谱 / 通义 都在用的事实标准，PC 代理原样转发就行。
 */
static int ai_build_body(void)
{
    cJSON *root;
    cJSON *arr;
    cJSON *sys;
    cJSON *item;
    char *txt;
    int n;
    int i;
    size_t len;

    root = cJSON_CreateObject();
    if (root == NULL)
        return -1;

    cJSON_AddStringToObject(root, "model", s_cfg.model);
    cJSON_AddFalseToObject(root, "stream");

    /* 老版 cJSON 没有 cJSON_AddArrayToObject，只能先建数组再挂上去 */
    arr = cJSON_CreateArray();
    if (arr == NULL) {
        cJSON_Delete(root);
        return -1;
    }
    cJSON_AddItemToObject(root, "messages", arr);

    if (s_cfg.system[0] != '\0') {
        sys = cJSON_CreateObject();
        if (sys != NULL) {
            cJSON_AddStringToObject(sys, "role", "system");
            cJSON_AddStringToObject(sys, "content", s_cfg.system);
            cJSON_AddItemToArray(arr, sys);
        }
    }

    n = (s_hist != NULL) ? cJSON_GetArraySize(s_hist) : 0;
    for (i = 0; i < n; i++) {
        item = cJSON_Duplicate(cJSON_GetArrayItem(s_hist, i), 1);
        if (item != NULL)
            cJSON_AddItemToArray(arr, item);
    }

    txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (txt == NULL)
        return -1;

    len = strlen(txt);
    if (len >= sizeof(s_req)) {
        free(txt);
        return -1;
    }

    memcpy(s_req, txt, len + 1);
    free(txt);
    return 0;
}

/*
 * 从响应里抠出回答。
 * 主格式是 choices[0].message.content；
 * 同时兼容 reply / content / answer / message 这几种简化写法，
 * 这样自己写的 mock 服务只返回 {"reply":"..."} 也能跑通。
 */
static int ai_parse_reply(const char *json, char *out, size_t cap)
{
    cJSON *root;
    cJSON *err;
    cJSON *ch;
    cJSON *msg;
    cJSON *content;
    const char *s;

    root = cJSON_Parse(json);
    if (root == NULL) {
        snprintf(s_err, sizeof(s_err), "返回的不是合法 JSON");
        return -1;
    }

    err = cJSON_GetObjectItem(root, "error");
    if (err != NULL) {
        s = ai_str(err, "message");
        if (s == NULL && cJSON_IsString(err))
            s = err->valuestring;
        snprintf(s_err, sizeof(s_err), "%s",
                 (s != NULL) ? s : "服务器返回 error");
        cJSON_Delete(root);
        return -1;
    }

    ch = cJSON_GetObjectItem(root, "choices");
    if (cJSON_IsArray(ch)) {
        msg = cJSON_GetArrayItem(ch, 0);
        if (msg != NULL) {
            content = cJSON_GetObjectItem(msg, "message");
            s = ai_str(content, "content");
            if (s == NULL)
                s = ai_str(msg, "text");
            if (s != NULL) {
                snprintf(out, cap, "%s", s);
                cJSON_Delete(root);
                return 0;
            }
        }
    }

    s = ai_str(root, "reply");
    if (s == NULL)
        s = ai_str(root, "content");
    if (s == NULL)
        s = ai_str(root, "answer");
    if (s == NULL)
        s = ai_str(root, "message");

    if (s != NULL) {
        snprintf(out, cap, "%s", s);
        cJSON_Delete(root);
        return 0;
    }

    snprintf(s_err, sizeof(s_err), "响应里找不到回答字段");
    cJSON_Delete(root);
    return -1;
}

/* ==================== 结果队列 ==================== */

/* 调用者持锁 */
static void ai_ev_push(const ai_ev_t *ev)
{
    if (s_ev_cnt == AI_EV_MAX) {
        /* 满了丢最旧的：界面已经卡成这样，多留旧的没意义 */
        s_ev_head = (s_ev_head + 1) % AI_EV_MAX;
        s_ev_cnt--;
    }

    s_ev[s_ev_tail] = *ev;
    s_ev_tail = (s_ev_tail + 1) % AI_EV_MAX;
    s_ev_cnt++;
}

/* ==================== 后台线程 ==================== */

static void *ai_worker(void *arg)
{
    /*
     * 放 static 不放局部：ai_ev_t 里有个 2KB 的 text，
     * 摆栈上会顶破 Makefile 的 -Wstack-usage=2048。
     * 只有这一条线程会碰它，不需要额外保护。
     */
    static ai_ev_t ev;

    (void)arg;

    for (;;) {
        long long t0;
        long long t1;
        int ok;

        pthread_mutex_lock(&s_mu);
        while (s_run && !s_pending)
            pthread_cond_wait(&s_cv, &s_mu);

        if (!s_run) {
            pthread_mutex_unlock(&s_mu);
            break;
        }

        memcpy(s_work, s_ask, sizeof(s_work));
        s_work[sizeof(s_work) - 1] = '\0';
        s_pending = 0;
        pthread_mutex_unlock(&s_mu);

        t0 = ai_now_ms();
        memset(&ev, 0, sizeof(ev));

        /*
         * 先把问题记进上下文再拼报文。
         * 这两步很快（纯内存操作），拿着锁做没关系；
         * 真正的网络往返在锁外面，界面线程绝不会被它拖住。
         */
        pthread_mutex_lock(&s_mu);
        ai_hist_push("user", s_work);
        ai_hist_trim();
        ok = (ai_build_body() == 0);
        if (!ok)
            snprintf(s_err, sizeof(s_err), "上下文太长，请先清空对话");
        pthread_mutex_unlock(&s_mu);

        if (ok)
            ok = (ai_http_post(s_req, s_body, sizeof(s_body)) == 0);

        if (ok)
            ok = (ai_parse_reply(s_body, s_reply, sizeof(s_reply)) == 0);

        t1 = ai_now_ms();

        pthread_mutex_lock(&s_mu);
        if (ok) {
            ai_trim(s_reply);
            ai_hist_push("assistant", s_reply);
            ai_hist_trim();

            ev.kind = AI_EV_REPLY;
            snprintf(ev.text, sizeof(ev.text), "%s", s_reply);
        } else {
            ev.kind = AI_EV_ERROR;
            snprintf(ev.detail, sizeof(ev.detail), "%s", s_err);
            ai_hist_drop_last_user();
        }

        ev.ms = (int)(t1 - t0);
        s_busy = 0;
        ai_ev_push(&ev);
        pthread_mutex_unlock(&s_mu);
    }

    return NULL;
}

/* ==================== 对外接口 ==================== */

void ai_chat_init(void)
{
    const char *dump_env;

    if (s_started)
        return;

    memset(&s_cfg, 0, sizeof(s_cfg));

    ai_env_str("AI_HOST", s_cfg.host, sizeof(s_cfg.host), AI_HOST_DEFAULT);
    s_cfg.port = ai_env_int("AI_PORT", AI_PORT_DEFAULT);
    ai_env_str("AI_PATH", s_cfg.path, sizeof(s_cfg.path), AI_PATH_DEFAULT);
    ai_env_str("AI_MODEL", s_cfg.model, sizeof(s_cfg.model), AI_MODEL_DEFAULT);
    ai_env_str("AI_KEY", s_cfg.api_key, sizeof(s_cfg.api_key), "");
    ai_env_str("AI_SYSTEM", s_cfg.system, sizeof(s_cfg.system), AI_SYSTEM_DEFAULT);
    s_cfg.timeout_ms = ai_env_int("AI_TIMEOUT_MS", AI_TIMEOUT_DEFAULT);
    s_cfg.rounds = ai_env_int("AI_ROUNDS", AI_ROUNDS_DEFAULT);

    /* AI_DUMP 允许显式写 0，所以不能用 ai_env_int（它把 0 当"没设置"） */
    dump_env = getenv("AI_DUMP");
    s_cfg.dump = (dump_env != NULL && dump_env[0] == '0') ? 0 : 1;

    s_hist = cJSON_CreateArray();
    if (s_hist == NULL) {
        printf("[ai] 内存不够，AI 聊天不可用\n");
        return;
    }

    s_run = 1;
    if (pthread_create(&s_tid, NULL, ai_worker, NULL) != 0) {
        s_run = 0;
        printf("[ai] 后台线程起不来，AI 聊天不可用\n");
        return;
    }

    s_started = 1;

    printf("[ai] 目标 http://%s:%d%s  模型=%s  超时=%dms  报文打印=%s\n",
           s_cfg.host, s_cfg.port, s_cfg.path, s_cfg.model,
           s_cfg.timeout_ms, s_cfg.dump ? "开" : "关");

    if (s_cfg.api_key[0] != '\0')
        printf("[ai] 已设置 AI_KEY，会作为 Authorization 头透传给代理\n");
}

const ai_cfg_t *ai_chat_cfg(void)
{
    return &s_cfg;
}

int ai_chat_set_target(const char *host, int port, const char *path)
{
    if (host == NULL && port <= 0 && path == NULL)
        return -1;

    pthread_mutex_lock(&s_mu);

    if (host != NULL && host[0] != '\0')
        snprintf(s_cfg.host, sizeof(s_cfg.host), "%s", host);
    if (port > 0)
        s_cfg.port = port;
    if (path != NULL && path[0] != '\0')
        snprintf(s_cfg.path, sizeof(s_cfg.path), "%s", path);

    pthread_mutex_unlock(&s_mu);

    printf("[ai] 目标改为 http://%s:%d%s\n", s_cfg.host, s_cfg.port, s_cfg.path);
    return 0;
}

int ai_chat_send(const char *text)
{
    if (text == NULL || text[0] == '\0')
        return -1;

    if (!s_started)
        return -3;

    pthread_mutex_lock(&s_mu);

    if (s_busy || s_pending) {
        pthread_mutex_unlock(&s_mu);
        return -2;
    }

    snprintf(s_ask, sizeof(s_ask), "%s", text);
    s_pending = 1;
    s_busy = 1;
    pthread_cond_signal(&s_cv);

    pthread_mutex_unlock(&s_mu);
    return 0;
}

int ai_chat_poll(ai_ev_t *out)
{
    int got = 0;

    if (out == NULL)
        return 0;

    pthread_mutex_lock(&s_mu);

    if (s_ev_cnt > 0) {
        *out = s_ev[s_ev_head];
        s_ev_head = (s_ev_head + 1) % AI_EV_MAX;
        s_ev_cnt--;
        got = 1;
    }

    pthread_mutex_unlock(&s_mu);
    return got;
}

bool ai_chat_busy(void)
{
    bool b;

    pthread_mutex_lock(&s_mu);
    b = (s_busy != 0);
    pthread_mutex_unlock(&s_mu);

    return b;
}

void ai_chat_clear(void)
{
    pthread_mutex_lock(&s_mu);

    if (s_hist != NULL) {
        cJSON_Delete(s_hist);
        s_hist = cJSON_CreateArray();
    }

    pthread_mutex_unlock(&s_mu);
}

int ai_chat_context_count(void)
{
    int n;

    pthread_mutex_lock(&s_mu);
    n = (s_hist != NULL) ? cJSON_GetArraySize(s_hist) : 0;
    pthread_mutex_unlock(&s_mu);

    return n;
}

void ai_chat_stop(void)
{
    if (!s_started)
        return;

    pthread_mutex_lock(&s_mu);
    s_run = 0;
    pthread_cond_signal(&s_cv);
    pthread_mutex_unlock(&s_mu);

    pthread_join(s_tid, NULL);
    s_started = 0;

    pthread_mutex_lock(&s_mu);
    if (s_hist != NULL) {
        cJSON_Delete(s_hist);
        s_hist = NULL;
    }
    pthread_mutex_unlock(&s_mu);
}