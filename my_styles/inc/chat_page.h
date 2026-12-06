/*
 * 聊天页面（LVGL 8.2）
 *
 * 只负责"画"和"显示"，不碰任何 socket。
 * 网络来的消息由 chat_client 在主线程（lv_timer 回调里）调这里塞进来。
 */

#ifndef CHAT_PAGE_H
#define CHAT_PAGE_H

#include <stdbool.h>
#include "lvgl/lvgl.h"

/* 群名长度上限 / 客户端最多显示的群数量（和服务端保持一致） */
#define CHAT_ROOM_NAME_LEN 24
#define CHAT_ROOM_MAX      16

/*
 * 消息属于哪个会话。聊天记录落盘和回放都要靠它区分：
 * 群聊的目标是群名，私聊的目标是对方昵称。
 *
 * CHAT_KIND_LOBBY 只为兼容旧的历史记录文件而保留：
 * 公共大厅已取消，这类记录不再显示（详见 chat_history.c 的 replay_match）。
 */
typedef enum {
    CHAT_KIND_LOBBY   = 0,
    CHAT_KIND_ROOM    = 1,
    CHAT_KIND_PRIVATE = 2,
} chat_kind_t;

/* 构建聊天页。parent 传 car_ui_get_page(CAR_PAGE_CHAT) 即可 */
void chat_page_build(lv_obj_t *parent);

/* 系统提示（"***" 风格，居中灰字，不套气泡） */
void chat_page_add_message(const char *text);

/* 群聊消息：from 是发送者昵称，自己发的会显示成"我"并换颜色 */
void chat_page_add_group_msg(const char *from, const char *text);

/* 某个群里的消息：room 是群名，from 是发送者昵称 */
void chat_page_add_room_msg(const char *room, const char *from,
                            const char *text);

/* 私聊消息：mine=true 表示这条是我发出去的 */
void chat_page_add_private_msg(const char *from, const char *to,
                               const char *text, bool mine);

/*
 * 历史回放专用：只画，不判断归属、不记盘。
 *
 * 为什么不能用上面那三个 add_* 函数回放？
 * 它们靠 chat_client_my_nick() 判断"是不是我发的"，而程序刚启动、
 * 还没连服务器时昵称是空的，结果自己发的消息全被画成别人的。
 * 所以回放必须走这个入口，mine 由记录里带出来，不猜。
 */
void chat_page_add_replay_msg(chat_kind_t kind, const char *target,
                              const char *from, const char *text,
                              bool mine, const char *time);

/* 更新顶部连接状态文字（如"在线"/"离线"） */
void chat_page_set_status(const char *text);

/*
 * 设置私聊对象。传 NULL 或空串表示回到群聊。
 * 设置后顶部标题变成"私聊 昵称"，发送按钮自动走私聊。
 */
void chat_page_set_target(const char *nick);

/* 当前私聊对象，群聊状态返回 NULL */
const char *chat_page_get_target(void);

/*
 * 按当前会话（某群 / 某私聊对象）重建消息列表：
 * 清空控件，再让 chat_history 把属于这个会话的记录画回来。
 *
 * 切换会话时必须调用，否则上一个会话的消息会留在屏幕上。
 */
void chat_page_reload_view(void);

/*
 * 群列表变了，重画"群组"面板。
 *
 * 数据源是 chat_group_cache，这里只负责画。
 * 之所以不在 chat_page 里存一份群数组：群列表有本地缓存的需求，
 * 缓存模块已经拿着数据了，再存一份就会出现"两处状态不一致"的老毛病。
 * 面板没打开时调用什么都不会发生，下次打开会按缓存重画。
 */
void chat_page_refresh_groups(void);

/*
 * 切换当前所在群聊。传 NULL/空串 = 退出当前群会话，界面回到空状态。
 * 进入群聊后标题变成"群：xxx"，发送按钮改发到该群。
 */
void chat_page_set_room(const char *name);

/* 当前所在群名，不在群里时返回 NULL */
const char *chat_page_get_room(void);

/*
 * 把消息列表滚到最底部（最新一条）。
 *
 * 为什么要单独暴露这个：历史回放发生在启动阶段，那时页面还没真正显示过，
 * 列表内容高度算不准，滚到底等于滚到 0 —— 用户切到聊天页看到的是一屏旧消息。
 * 所以需要在"页面真正显示"之后再补滚一次。
 */
void chat_page_scroll_to_bottom(void);

#endif /* CHAT_PAGE_H */