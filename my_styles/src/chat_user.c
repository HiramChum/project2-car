/*
 * 本地用户数据的实现（我的资料 + 好友名单）
 *
 * 存储格式刻意选了最土的行文本：
 *   nick=驾驶员
 *   sign=摸鱼中
 *   color=0x3A7BD5
 *
 * 为什么不用 JSON 存？因为这两个文件只有自己读写、没有跨进程约定，
 * 行文本用 sscanf 一读就完事，出问题肉眼能看懂，比引一堆解析代码划算。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chat_user.h"

#define PROFILE_FILE  "chat_profile.txt"
#define FRIENDS_FILE  "chat_friends.txt"

/*
 * 板子的默认昵称。
 * 文件里没有 nick 记录时（首次启动 / 文件被清掉）就用这个值，
 * 想给板子换个固定身份，改这一行重编即可；
 * 界面上改昵称仍然会写回 chat_profile.txt，下次启动以文件为准。
 */
#define BOARD_NICK    "me"

static chat_profile_t s_me = {
    BOARD_NICK,
    "摸鱼中",
    0x3A7BD5
};

static char s_friends[FRIENDS_MAX][USER_NICK_LEN];
static int  s_friends_cnt = 0;

/* ==================== 我的资料 ==================== */

const chat_profile_t *chat_user_get(void)
{
    return &s_me;
}

void chat_user_set(const char *nick, const char *sign, uint32_t color)
{
    if (nick != NULL && nick[0] != '\0')
        snprintf(s_me.nick, USER_NICK_LEN, "%s", nick);

    if (sign != NULL)
        snprintf(s_me.sign, USER_SIGN_LEN, "%s", sign);

    if (color != 0)
        s_me.color = color;
}

int chat_user_save(void)
{
    FILE *f = fopen(PROFILE_FILE, "w");

    if (f == NULL) {
        printf("[user] 写不了 %s，资料只在内存里生效\n", PROFILE_FILE);
        return -1;
    }

    fprintf(f, "nick=%s\n", s_me.nick);
    fprintf(f, "sign=%s\n", s_me.sign);
    fprintf(f, "color=0x%06X\n", (unsigned int)s_me.color);
    fclose(f);

    return 0;
}

int chat_user_load(void)
{
    FILE *f = fopen(PROFILE_FILE, "r");
    char line[128];

    if (f == NULL)
        return -1;              /* 第一次跑没有这个文件，很正常 */

    while (fgets(line, sizeof(line), f) != NULL) {
        size_t n = strlen(line);

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';

        if (strncmp(line, "nick=", 5) == 0)
            snprintf(s_me.nick, USER_NICK_LEN, "%s", line + 5);
        else if (strncmp(line, "sign=", 5) == 0)
            snprintf(s_me.sign, USER_SIGN_LEN, "%s", line + 5);
        else if (strncmp(line, "color=", 6) == 0)
            s_me.color = (uint32_t)strtoul(line + 6, NULL, 16);
    }

    fclose(f);
    return 0;
}

/* ==================== 好友名单 ==================== */

int friends_count(void)
{
    return s_friends_cnt;
}

const char *friends_at(int i)
{
    if (i < 0 || i >= s_friends_cnt)
        return NULL;
    return s_friends[i];
}

bool friends_contains(const char *nick)
{
    if (nick == NULL)
        return false;

    for (int i = 0; i < s_friends_cnt; i++) {
        if (strcmp(s_friends[i], nick) == 0)
            return true;
    }
    return false;
}

int friends_add(const char *nick)
{
    if (nick == NULL || nick[0] == '\0')
        return 0;
    if (friends_contains(nick))
        return 0;
    if (s_friends_cnt >= FRIENDS_MAX)
        return 0;

    snprintf(s_friends[s_friends_cnt], USER_NICK_LEN, "%s", nick);
    s_friends_cnt++;
    friends_save();
    return 1;
}

int friends_remove(const char *nick)
{
    if (nick == NULL)
        return 0;

    for (int i = 0; i < s_friends_cnt; i++) {
        if (strcmp(s_friends[i], nick) == 0) {
            /* 后面的整体往前挪一格，把洞填掉 */
            for (int j = i; j < s_friends_cnt - 1; j++)
                memcpy(s_friends[j], s_friends[j + 1], USER_NICK_LEN);
            s_friends_cnt--;
            friends_save();
            return 1;
        }
    }
    return 0;
}

int friends_save(void)
{
    FILE *f = fopen(FRIENDS_FILE, "w");

    if (f == NULL) {
        printf("[user] 写不了 %s，好友只在内存里生效\n", FRIENDS_FILE);
        return -1;
    }

    for (int i = 0; i < s_friends_cnt; i++)
        fprintf(f, "%s\n", s_friends[i]);
    fclose(f);

    return 0;
}

int friends_load(void)
{
    FILE *f = fopen(FRIENDS_FILE, "r");
    char line[USER_NICK_LEN];

    if (f == NULL)
        return -1;

    s_friends_cnt = 0;

    while (fgets(line, sizeof(line), f) != NULL && s_friends_cnt < FRIENDS_MAX) {
        size_t n = strlen(line);

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';

        if (n == 0)
            continue;

        snprintf(s_friends[s_friends_cnt], USER_NICK_LEN, "%s", line);
        s_friends_cnt++;
    }

    fclose(f);
    return 0;
}