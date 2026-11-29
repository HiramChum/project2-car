/*
 * 群缓存实现
 *
 * 文件格式：一个群一段，群头一行 G，成员各占一行 M
 *
 *   G|工作群
 *   M|驾驶员
 *   M|小明
 *   G|测试群
 *   M|驾驶员
 *
 * 为什么成员不用"逗号分隔写在一行"？
 *   昵称是用户手打的，里面完全可能有逗号。分隔符一旦撞上昵称，
 *   整行就解析歪了，而且歪得很隐蔽（会多出几个"人"）。
 *   一人一行就没有这个问题 —— 每行只有"是不是转义字符"这一件事要管。
 *
 * 为什么 confirmed 不落盘？
 *   落盘的副本天然就是"未经服务器确认"的。读回来一律当成未确认，
 *   等服务器推列表时再转正。写进文件反而是多余的状态。
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "chat_group_cache.h"

static chat_group_t s_groups[GROUP_MAX];
static int          s_count;

/* 行缓冲：群名 + 昵称都是短字符串，留 256 绰绰有余 */
#define LINE_MAX 256

/* ==================== 字段转义 ==================== */

static void escape_field(const char *in, char *out, int out_len)
{
    int j = 0;

    if (in == NULL)
        in = "";

    for (; *in != '\0' && j < out_len - 2; in++) {
        if (*in == '\\' || *in == '|') {
            out[j++] = '\\';
            out[j++] = (*in == '|') ? 'p' : '\\';
        } else if (*in == '\n' || *in == '\r') {
            out[j++] = ' ';
        } else {
            out[j++] = *in;
        }
    }

    out[j] = '\0';
}

static void unescape_field(const char *in, char *out, int out_len)
{
    int j = 0;

    while (*in != '\0' && j < out_len - 1) {
        if (*in == '\\' && in[1] != '\0') {
            in++;
            out[j++] = (*in == 'p') ? '|' : *in;
            in++;
        } else {
            out[j++] = *in++;
        }
    }

    out[j] = '\0';
}

/* ==================== 内存操作 ==================== */

int group_cache_count(void)
{
    return s_count;
}

const chat_group_t *group_cache_at(int i)
{
    if (i < 0 || i >= s_count)
        return NULL;
    return &s_groups[i];
}

const chat_group_t *group_cache_find(const char *name)
{
    if (name == NULL || name[0] == '\0')
        return NULL;

    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_groups[i].name, name) == 0)
            return &s_groups[i];
    }
    return NULL;
}

/* 往群结构里塞成员，最多 GROUP_MEMBER_MAX 个 */
static void set_members(chat_group_t *g, const char *const *members, int cnt)
{
    g->member_cnt = 0;

    if (members == NULL || cnt <= 0)
        return;

    for (int i = 0; i < cnt && g->member_cnt < GROUP_MEMBER_MAX; i++) {
        if (members[i] == NULL || members[i][0] == '\0')
            continue;
        snprintf(g->members[g->member_cnt], GROUP_NICK_LEN, "%s", members[i]);
        g->member_cnt++;
    }
}

int group_cache_remove(const char *name)
{
    int i;

    if (name == NULL)
        return 0;

    for (i = 0; i < s_count; i++) {
        if (strcmp(s_groups[i].name, name) == 0) {
            /* 后面的整体往前挪，把洞填掉 */
            for (int j = i; j < s_count - 1; j++)
                s_groups[j] = s_groups[j + 1];
            s_count--;
            group_cache_save();
            return 1;
        }
    }
    return 0;
}

void group_cache_confirm(const char *name)
{
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_groups[i].name, name) == 0) {
            if (!s_groups[i].confirmed) {
                s_groups[i].confirmed = true;
                group_cache_save();
            }
            return;
        }
    }
}

int group_cache_purge_unconfirmed(void)
{
    int kept = 0;
    int removed = 0;

    /*
     * 用"写指针 + 读指针"原地压实，不要边遍历边 erase：
     * 边删边挪下标最容易漏掉紧挨着的下一个元素 ——
     * 那种 bug 表现为"删了一半"，很难在演示时看出来。
     */
    for (int i = 0; i < s_count; i++) {
        if (!s_groups[i].confirmed) {
            removed++;
            continue;
        }

        if (kept != i)
            s_groups[kept] = s_groups[i];
        kept++;
    }

    if (removed > 0) {
        memset(s_groups + kept, 0, sizeof(chat_group_t) * (size_t)(s_count - kept));
        s_count = kept;
        group_cache_save();
    }

    return removed;
}

void group_cache_upsert(const char *name, const char *const *members,
                        int member_cnt, bool confirmed)
{
    chat_group_t *g;

    if (name == NULL || name[0] == '\0')
        return;

    g = (chat_group_t *)group_cache_find(name);

    if (g == NULL) {
        if (s_count >= GROUP_MAX)
            return;
        g = &s_groups[s_count++];
        memset(g, 0, sizeof(*g));
        snprintf(g->name, GROUP_NAME_LEN, "%s", name);
    }

    set_members(g, members, member_cnt);
    g->confirmed = confirmed;

    group_cache_save();
}

/*
 * 服务器推来的列表是"权威"的，但它可能比本地缓存少 ——
 * 服务器重启后内存清零，推过来就是空的。
 *
 * 所以策略是：
 *   1) 服务器提到的群，一律转正并刷新成员
 *   2) 服务器没提到的本地"未确认"群，保留（可能是服务器丢数据了）
 *   3) 服务器没提到的本地"已确认"群，说明这次真的没了，丢掉
 *
 * 第 3 条是关键：如果只增不减，用户删掉的群会一直挂在界面上。
 * 第 2 条是另一个关键：否则服务器一重启，本地缓存就白存了。
 */
void group_cache_replace(const chat_group_t *list, int count)
{
    chat_group_t old[GROUP_MAX];
    int old_count = s_count;
    int i;

    if (count < 0)
        count = 0;

    /* 先把旧表整体备份，下面要清空重建 */
    if (old_count > 0)
        memcpy(old, s_groups, sizeof(chat_group_t) * (size_t)old_count);

    memset(s_groups, 0, sizeof(s_groups));
    s_count = 0;

    /* 1) 服务器提到的，全部转正 */
    for (i = 0; i < count && i < GROUP_MAX; i++) {
        if (list == NULL || list[i].name[0] == '\0')
            continue;

        s_groups[s_count] = list[i];
        s_groups[s_count].confirmed = true;
        s_count++;
    }

    /* 2) 服务器没提到的本地未确认群，保留下来 */
    for (i = 0; i < old_count; i++) {
        if (old[i].confirmed)
            continue;               /* 已确认但这次没出现 → 服务器真的删了 */
        if (group_cache_find(old[i].name) != NULL)
            continue;               /* 服务器已经提到过它了 */
        if (s_count >= GROUP_MAX)
            break;

        s_groups[s_count++] = old[i];
    }

    group_cache_save();
}

void group_cache_clear(void)
{
    s_count = 0;
    memset(s_groups, 0, sizeof(s_groups));
    remove(GROUP_CACHE_FILE);
}

/* ==================== 落盘 ==================== */

void group_cache_save(void)
{
    FILE *f = fopen(GROUP_CACHE_FILE, "w");
    char esc[GROUP_NAME_LEN * 2];

    if (f == NULL) {
        printf("[group] 写不了 %s，群列表只在内存里\n", GROUP_CACHE_FILE);
        return;
    }

    for (int i = 0; i < s_count; i++) {
        escape_field(s_groups[i].name, esc, (int)sizeof(esc));
        fprintf(f, "G|%s\n", esc);

        for (int k = 0; k < s_groups[i].member_cnt; k++) {
            escape_field(s_groups[i].members[k], esc, (int)sizeof(esc));
            fprintf(f, "M|%s\n", esc);
        }
    }

    fclose(f);
}

int group_cache_load(void)
{
    FILE *f = fopen(GROUP_CACHE_FILE, "r");
    char line[LINE_MAX];
    chat_group_t *cur = NULL;
    int loaded = 0;

    s_count = 0;
    memset(s_groups, 0, sizeof(s_groups));

    if (f == NULL)
        return -1;      /* 第一次跑没这个文件，正常 */

    while (fgets(line, (int)sizeof(line), f) != NULL) {
        size_t n = strlen(line);

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';

        if (n < 2 || line[1] != '|')
            continue;

        if (line[0] == 'G') {
            if (s_count >= GROUP_MAX) {
                cur = NULL;
                continue;
            }

            cur = &s_groups[s_count++];
            memset(cur, 0, sizeof(*cur));
            unescape_field(line + 2, cur->name, GROUP_NAME_LEN);
            cur->confirmed = false;     /* 从文件读回来的一律算未确认 */

            if (cur->name[0] == '\0') {
                s_count--;              /* 空群名是坏行，丢掉 */
                cur = NULL;
                continue;
            }

            loaded++;
        } else if (line[0] == 'M' && cur != NULL) {
            if (cur->member_cnt < GROUP_MEMBER_MAX) {
                unescape_field(line + 2,
                               cur->members[cur->member_cnt], GROUP_NICK_LEN);
                if (cur->members[cur->member_cnt][0] != '\0')
                    cur->member_cnt++;
            }
        }
    }

    fclose(f);

    printf("[group] 从缓存载入 %d 个群\n", loaded);

    return 0;
}