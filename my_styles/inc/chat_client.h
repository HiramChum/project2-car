/*
 * 聊天室网络层（TCP 客户端，跑在 LVGL 工程里）
 *
 * 线程模型（和终端版一模一样，只是把 UI 那端换成了 LVGL）：
 *   接收线程   socket -> chat_queue_push(g_in)      （绝不碰 UI）
 *   发送线程   chat_queue_pop(g_out) -> send        （绝不碰 UI）
 *   LVGL 定时器 chat_queue_pop(g_in) -> 解析 JSON -> 派发给页面  （主线程，可以碰 UI）
 *
 * 发送方向为什么也要排队？
 *   send() 在 socket 缓冲区满时会阻塞。如果在按钮回调里直接 send，
 *   网络一卡，整个 UI 就跟着卡死。所以按钮只往 g_out 里塞，让发送线程去阻塞。
 *
 * 协议：一行一个 JSON，用 '\n' 结尾。
 *   上行 hello / set / msg / pm / friend / unfriend / gcreate / gjoin / gmsg
 *   下行 sys / msg / pm / roster / err / nick / friend / unfriend / friends
 *        / groups / gmsg
 * 用 JSON 而不是自定义分隔符，是因为签名、消息内容里随时可能出现分隔符，
 * 一旦撞上解析就崩；JSON 有转义，天然免疫。
 */

#ifndef CHAT_CLIENT_H
#define CHAT_CLIENT_H

#include <stdbool.h>

/*
 * 连接服务器并启动收发线程 + 注册 UI 刷新定时器。
 * 必须在 car_ui_init() 之后调用（因为定时器回调要往页面里写东西）。
 * 连接成功后会立刻把本地资料（昵称/签名/头像色）作为 hello 上报给服务器。
 * 返回 0 = 成功，-1 = 失败
 */
int chat_client_start(const char *ip, int port);

/*
 * 发一条消息。只在 LVGL 主线程调用（按钮 / 软键盘回调里）。
 * 内容以 '@' 开头时按 "私聊" 处理（@昵称 空格 内容），否则走群聊。
 *
 * 返回值 = 有没有真的排进发送队列。
 * 没连上服务器时返回 false，调用方据此给用户一个"发送失败"的提示 ——
 * 以前这里是 void，离线点发送什么都不会发生，用户完全不知道消息丢了。
 */
bool chat_client_send(const char *text);

/* 私聊：直接指定收信人，不需要在文本里写 '@昵称'。返回值同上 */
bool chat_client_send_private(const char *to, const char *text);

/* 把本地资料改动同步给服务器（改昵称/签名/头像后调）。离线时只更新本地 */
void chat_client_push_profile(void);

/* 加/删好友：服务器确认后会推 friend / unfriend，本地名单在那时才改 */
bool chat_client_friend_add(const char *nick);
bool chat_client_friend_remove(const char *nick);

/*
 * 好友请求要对方点头，不再是一点就成：
 *   friend_add 只是"发请求"，对方同意后服务器才推 friend 建立关系。
 *   accept / reject 是"我收到请求后"的两个动作。
 */
bool chat_client_friend_accept(const char *nick);
bool chat_client_friend_reject(const char *nick);

/* 待我处理的好友请求：条数 / 第 idx 条的请求人昵称（越界返回 NULL） */
int  chat_client_req_count(void);
const char *chat_client_req_at(int idx);

/* 处理完一条后从本地队列里删掉（服务器随后推的 freqs 会再校正一次） */
void chat_client_req_drop(const char *nick);

/* 群聊：建群 / 加群 / 退群 / 往某个群发消息 / 请求群列表 */
bool chat_client_group_create(const char *name);
bool chat_client_group_join(const char *name);
bool chat_client_group_leave(const char *name);
bool chat_client_group_send(const char *room, const char *text);
bool chat_client_group_list(void);

void chat_client_stop(void);

/* 当前连接是否还活着（供顶栏状态显示用） */
bool chat_client_is_online(void);

/* 我的昵称（连接后由服务器确认，未连接时返回本地资料里的昵称） */
const char *chat_client_my_nick(void);

#endif /* CHAT_CLIENT_H */