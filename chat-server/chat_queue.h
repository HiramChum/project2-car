/*
 * 跨线程消息队列（收/发两个方向都用它）
 *
 * 线程安全的环形缓冲：一个线程 push，另一个线程 pop，
 * 中间靠一把互斥锁保护，两个线程永远不会同时动同一块内存。
 */

#ifndef CHAT_QUEUE_H
#define CHAT_QUEUE_H

#include <string.h>
#include <pthread.h>

/*
 * 4096 而不是 256：协议已经是"一行一个 JSON"了，
 * 一条 roster（在线名单）要塞 8 个人的昵称/签名/颜色，
 * 中文一个字占 3 字节，8 人最坏能到 2.3KB。
 * 256 会把它截断成半截 JSON，解析失败 —— 这种截断 bug最难查，
 * 所以直接给足余量。队列是静态内存，32 × 4096 = 128KB，不心疼。
 */
#define CHAT_MSG_LEN   4096
#define CHAT_QUEUE_MAX 32

typedef struct {
    char text[CHAT_MSG_LEN];
} chat_msg_t;

typedef struct {
    chat_msg_t buf[CHAT_QUEUE_MAX];
    int head;
    int tail;
    int count;
    int closed;             /* 1 = 生产者已结束，消费者把剩下的取完就能退出 */
    pthread_mutex_t lock;
} chat_queue_t;

static inline void chat_queue_init(chat_queue_t *q)
{
    memset(q, 0, sizeof(*q));
    pthread_mutex_init(&q->lock, NULL);
}

static inline void chat_queue_destroy(chat_queue_t *q)
{
    pthread_mutex_destroy(&q->lock);
}

/* 返回 1 = 入队成功，0 = 队列满（本条丢弃） */
static inline int chat_queue_push(chat_queue_t *q, const char *s)
{
    int ok = 0;

    pthread_mutex_lock(&q->lock);
    if (q->count < CHAT_QUEUE_MAX) {
        /* 先算出实际要拷多少字节，超长就截断到 CHAT_MSG_LEN - 1。
         * 不用 strncpy：它在"刚好等于长度"时行为容易让人误会，
         * GCC 也会报 -Wstringop-truncation 警告。memcpy + 手动补 '\0' 最直白。 */
        size_t n = strlen(s);
        if (n > CHAT_MSG_LEN - 1)
            n = CHAT_MSG_LEN - 1;

        memcpy(q->buf[q->tail].text, s, n);
        q->buf[q->tail].text[n] = '\0';

        q->tail = (q->tail + 1) % CHAT_QUEUE_MAX;
        q->count++;
        ok = 1;
    }
    pthread_mutex_unlock(&q->lock);

    return ok;
}

/* 返回 1 = 取到一条，0 = 队列空 */
static inline int chat_queue_pop(chat_queue_t *q, chat_msg_t *out)
{
    int ok = 0;

    pthread_mutex_lock(&q->lock);
    if (q->count > 0) {
        *out = q->buf[q->head];
        q->head = (q->head + 1) % CHAT_QUEUE_MAX;
        q->count--;
        ok = 1;
    }
    pthread_mutex_unlock(&q->lock);

    return ok;
}

static inline void chat_queue_close(chat_queue_t *q)
{
    pthread_mutex_lock(&q->lock);
    q->closed = 1;
    pthread_mutex_unlock(&q->lock);
}

/* 返回 1 = 生产者已结束且队列已空 */
static inline int chat_queue_drained(chat_queue_t *q)
{
    int done;

    pthread_mutex_lock(&q->lock);
    done = q->closed && (q->count == 0);
    pthread_mutex_unlock(&q->lock);

    return done;
}

#endif