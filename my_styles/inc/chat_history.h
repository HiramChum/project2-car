/*
 * 本地聊天记录（掉电不丢的那一份）
 *
 * 只存"人说的话"：群聊、私聊两种（大厅已取消）。
 * 系统提示（"xxx 加入聊天室"这类）不入库 —— 它们是瞬时状态，
 * 重启后重放出来只会让人以为有人刚上线，纯属误导。
 *
 * 为什么是本地而不是服务器：
 *   服务器存历史要先回答"谁有权看哪个群的历史"，那是权限模型；
 *   本地存只解决"我自己的聊天别丢"，不动协议，风险最低。
 */

#ifndef CHAT_HISTORY_H
#define CHAT_HISTORY_H

#include <stdbool.h>
#include "chat_page.h"

/* 内存里保留多少条。板子上 flash 读得慢，太多会拖慢启动 */
#define CHAT_HISTORY_MAX      200

/* 单条正文上限 */
#define CHAT_HISTORY_TEXT_LEN 320

/* 落盘文件。和 chat_profile.txt 一样落在 demo 所在目录（main.c 已固定 cwd） */
#define CHAT_HISTORY_FILE     "chat_history.txt"

/* 读盘。启动时在 chat_history_replay() 之前调用一次 */
int chat_history_load(void);

/* 把内存里的记录重画到聊天页。必须在 chat_page_build() 之后调 */
void chat_history_replay(void);

/*
 * 记一条消息。由 chat_page 的 add_* 函数在"真正显示"之后调用，
 * 历史回放不会走这里，否则每重启一次记录就翻一倍。
 */
void chat_history_record(chat_kind_t kind, const char *target,
                         const char *from, const char *text, bool mine);

/* 清空内存和文件（设置页做"清除聊天记录"时用） */
void chat_history_clear(void);

#endif /* CHAT_HISTORY_H */