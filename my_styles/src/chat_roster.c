#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chat_roster.h"
#include "chat_ui_common.h"
#include "cJSON.h"

static roster_user_t s_users[ROSTER_MAX];
static int           s_count = 0;

void roster_clear(void)
{
    memset(s_users, 0, sizeof(s_users));
    s_count = 0;
}

static const char *obj_str(cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItem(obj, key);

    if (it == NULL || it->type != cJSON_String)
        return NULL;
    return it->valuestring;
}

/*
 * 从服务器下发的整份名单里取字段。
 * 键名用了单字母（n/s/c/on），因为一条名单要整条塞进队列消息里，
 * 8 个人的全名字段能省下不少空间（队列上限见 chat_queue.h 的 CHAT_MSG_LEN）。
 */
int roster_apply_json(const char *json_text)
{
    cJSON *root;
    cJSON *users;
    int n = 0;

    if (json_text == NULL)
        return 0;

    root = cJSON_Parse(json_text);
    if (root == NULL)
        return 0;

    users = cJSON_GetObjectItem(root, "users");
    if (users == NULL || users->type != cJSON_Array) {
        cJSON_Delete(root);
        return 0;
    }

    roster_clear();

    for (int i = 0; i < cJSON_GetArraySize(users) && n < ROSTER_MAX; i++) {
        cJSON *item = cJSON_GetArrayItem(users, i);
        const char *nick;
        const char *sign;
        const char *color;
        cJSON *on;

        if (item == NULL || item->type != cJSON_Object)
            continue;

        nick = obj_str(item, "n");
        if (nick == NULL || nick[0] == '\0')
            continue;

        snprintf(s_users[n].nick, USER_NICK_LEN, "%s", nick);

        sign = obj_str(item, "s");
        if (sign != NULL)
            snprintf(s_users[n].sign, USER_SIGN_LEN, "%s", sign);
        else
            s_users[n].sign[0] = '\0';

        color = obj_str(item, "c");
        s_users[n].color = chat_color_parse(color, 0x3A7BD5);

        on = cJSON_GetObjectItem(item, "on");
        s_users[n].online = (on != NULL && on->type == cJSON_True);

        n++;
    }

    s_count = n;
    cJSON_Delete(root);
    return n;
}

int roster_count(void)
{
    return s_count;
}

const roster_user_t *roster_at(int i)
{
    if (i < 0 || i >= s_count)
        return NULL;
    return &s_users[i];
}

const roster_user_t *roster_find(const char *nick)
{
    if (nick == NULL)
        return NULL;

    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_users[i].nick, nick) == 0)
            return &s_users[i];
    }
    return NULL;
}

bool roster_is_online(const char *nick)
{
    const roster_user_t *u = roster_find(nick);
    return (u != NULL) ? u->online : false;
}