/*
 * 本地用户数据：我的资料 + 好友名单
 *
 * 这两样都是"属于本机、重启不能丢"的数据，所以存文件，不存服务器。
 *   chat_profile.txt   我的昵称/签名/头像色
 *   chat_friends.txt   好友名单，一行一个昵称
 *
 * 文件名是相对的，落在 demo 自己所在的目录 —— main.c 启动时会把 cwd
 * 固定到可执行文件目录（pin_cwd_to_exe_dir），所以从哪儿敲 ./demo 都一样。
 *
 * 线程安全：只有 LVGL 主线程会调这里，不加锁。
 */

#ifndef CHAT_USER_H
#define CHAT_USER_H

#include <stdbool.h>
#include <stdint.h>

#define USER_NICK_LEN  24
#define USER_SIGN_LEN  40
#define FRIENDS_MAX    16

typedef struct {
    char     nick[USER_NICK_LEN];
    char     sign[USER_SIGN_LEN];
    uint32_t color;             /* 头像底色，0xRRGGBB */
} chat_profile_t;

/* ---- 我的资料 ---- */

const chat_profile_t *chat_user_get(void);

/* 传入 NULL 表示该项保持不变；空字符串表示清空（昵称为空会被忽略） */
void chat_user_set(const char *nick, const char *sign, uint32_t color);

int chat_user_save(void);
int chat_user_load(void);

/* ---- 好友名单 ---- */

int         friends_count(void);
const char *friends_at(int i);
bool        friends_contains(const char *nick);

/* 返回 1 = 添加成功，0 = 已存在或已满 */
int friends_add(const char *nick);

/* 返回 1 = 删除成功，0 = 本来就不在 */
int friends_remove(const char *nick);

int friends_save(void);
int friends_load(void);

#endif /* CHAT_USER_H */