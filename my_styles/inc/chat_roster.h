/*
 * 在线名单（roster）
 *
 * 服务器每次有人进出、改资料，就推一份完整的名单下来，
 * 客户端整份替换，不做增量。为什么？
 *   8 个人的名单全量推送也就几百字节，增量同步要处理
 *   "漏了一条怎么办""乱序怎么办"，完全不划算。
 *   全量覆盖天然幂等：收到什么就是什么，永远跟服务器一致。
 *
 * 线程安全：只在 LVGL 主线程调用（在 chat_client 的定时器里）。
 */

#ifndef CHAT_ROSTER_H
#define CHAT_ROSTER_H

#include <stdbool.h>
#include <stdint.h>
#include "chat_user.h"

#define ROSTER_MAX 8

typedef struct {
    char     nick[USER_NICK_LEN];
    char     sign[USER_SIGN_LEN];
    uint32_t color;
    bool     online;
} roster_user_t;

/* 用一份 JSON 名单整份替换现有内容。返回实际解析到的人数 */
int roster_apply_json(const char *json_text);

void roster_clear(void);

int roster_count(void);
const roster_user_t *roster_at(int i);
const roster_user_t *roster_find(const char *nick);
bool roster_is_online(const char *nick);

#endif /* CHAT_ROSTER_H */