/*
 * 群列表 + 群成员的本地缓存
 *
 * 为什么需要它：
 *   服务器把群表放在内存里（g_rooms[]），进程一重启群就全没了。
 *   客户端如果只认服务器，那重启后界面上就"一个群都没有"，
 *   用户会以为自己的群丢了。
 *
 * 所以这里存一份本地副本，分两种状态：
 *   confirmed = true   服务器刚刚推过来确认过，是准的
 *   confirmed = false  从本地文件读回来的，服务器还没确认，可能已经失效
 *
 * 界面上对"未确认"的群做灰化标记，用户点进去如果服务器说"群不存在"，
 * 客户端会把这个群从缓存里删掉 —— 自己长回来的假数据不能一直留着。
 */

#ifndef CHAT_GROUP_CACHE_H
#define CHAT_GROUP_CACHE_H

#include <stdbool.h>

/* 和服务端保持一致 */
#define GROUP_NAME_LEN    24
#define GROUP_MAX         16
#define GROUP_MEMBER_MAX  16
#define GROUP_NICK_LEN    24

/* 落在 demo 所在目录（main.c 启动时已把 cwd 固定到可执行文件目录） */
#define GROUP_CACHE_FILE  "chat_groups.txt"

typedef struct {
    char name[GROUP_NAME_LEN];
    int  member_cnt;
    char members[GROUP_MEMBER_MAX][GROUP_NICK_LEN];
    bool confirmed;
} chat_group_t;

/* 读盘。启动时调一次，读完就能直接画面板 */
int  group_cache_load(void);

/* 落盘。内部在每次改动后自动调用，一般不用手动调 */
void group_cache_save(void);

int  group_cache_count(void);
const chat_group_t *group_cache_at(int i);
const chat_group_t *group_cache_find(const char *name);

/* 清空内存和文件 */
void group_cache_clear(void);

/*
 * 用服务器推来的完整列表整体替换。
 * 注意：只替换 confirmed 的部分，本地那些"未确认"的保留 ——
 * 否则服务器一重启推个空列表，本地缓存就白存了。
 */
void group_cache_replace(const chat_group_t *list, int count);

/* 服务器确认某群存在（本地缓存里那条转正） */
void group_cache_confirm(const char *name);

/*
 * 丢掉所有"未确认"的群。
 *
 * 调用时机：刚收到服务器推来的群列表之后。
 * 那一刻服务器在线、群表是权威的 —— 它没提到的本地群就是过期墓碑，
 * 留着只会在面板上显示成一堆灰字"（缓存）"，用户点进去还得一个个弹"群不存在"。
 *
 * 不调用的后果：服务器每次重启都是空群表，本地旧群会永远灰着。
 */
int  group_cache_purge_unconfirmed(void);

/* 服务器说某群不存在，从缓存删掉。返回 1 = 确实删了一条 */
int  group_cache_remove(const char *name);

/* 本地先记一笔（自己建群成功、服务器还没推列表时用） */
void group_cache_upsert(const char *name, const char *const *members,
                        int member_cnt, bool confirmed);

#endif /* CHAT_GROUP_CACHE_H */