/*
 * 弹球的 UDP 联网层
 *
 * 为什么弹球用 UDP，井字棋用 TCP —— 判断标准就一条：
 *   这条数据"过期之后还有没有用"。
 *
 *   棋：落子是一条离散事件，丢了就少一步，乱了棋盘就对不上，整局作废。
 *       重传、保序都是必须的，所以用 TCP。
 *
 *   弹球：板子 20Hz 往 PC 推球和球拍的位置，PC 20Hz 往板子推球拍的目标位置。
 *       丢一帧，下一帧 50ms 后就把旧值盖掉了 —— 位置是"最新值覆盖型"数据，
 *       不是"增量累积型"。这时候用 TCP 反而是害处：
 *       重传会把已经过期的位置重新塞过来，还带着队头阻塞，延迟越拖越大。
 *       就像打游戏报坐标，喊晚了一句没人要你重喊，喊新的就行。
 *
 * 顺带的好处：UDP 是无连接的，板子不用维护连接状态，
 * 谁发 POS 过来就听谁的，PC 掉线了板子自己降级回单机，不需要任何清理逻辑。
 */

#ifndef PINBALL_NET_H
#define PINBALL_NET_H

#include <stdbool.h>

#include "pinball.h"

#define PB_NET_PORT     9008

typedef struct
{
    bool running;       /* 套接字是否起来了 */
    bool has_peer;      /* 最近 5 秒内有没有 PC 发过包 */
    char peer[48];      /* 对端 IP:端口 */
    char name[24];      /* 对端上报的名字 */
    bool remote_ctrl;   /* 当前是否处于远程遥控 */
    int  tx;            /* 已发状态包数 */
    int  rx;            /* 已收包数 */
} pb_net_info_t;

/* 起服务：绑定端口 + 起网络线程。失败返回 false，界面自己降级成单机 */
bool pb_net_start(unsigned short port);

void pb_net_stop(void);

/* 主线程每帧调一次，把最新状态交给网络线程（内部只做一次结构体拷贝） */
void pb_net_push_state(const pb_state_t *s);

/* 有远程遥控时取出球拍目标位置（逻辑坐标），返回 true */
bool pb_net_remote_paddle(double *px);

/* 取一份网络信息快照，给界面显示 */
void pb_net_info(pb_net_info_t *out);

#endif /* PINBALL_NET_H */