/*
 * AI 聊天后端（HTTP POST + cJSON）
 *
 * 为什么单独拆一个模块，不直接写在 ai_page.c 里：
 *   界面归界面，网络归网络。HTTP 请求是阻塞的，一次往返可能好几秒，
 *   放在 LVGL 主线程里界面就直接卡死了。所以这里自带一条后台线程，
 *   主线程只负责投递问题和取回答案，中间不碰 socket。
 *
 * 传输方式：裸 socket 走明文 HTTP/1.1（和 car_ui.c 里的天气请求同一套打法）。
 *   请求行 / 请求头 / Content-Length / 分块解码全部自己拼、自己解，
 *   所以报文能完整打印出来 —— 这正是 http + cjson 这个考点的自证材料。
 *
 * 明文 HTTP 说不了 HTTPS，而大模型接口都是 HTTPS，
 * 所以在 PC 上跑一个代理（收明文、转 HTTPS），板子只管说它听得懂的话。
 *
 * 全部配置走环境变量，不改代码就能换服务器：
 *
 *   AI_HOST=192.168.1.100      代理地址（默认 192.168.1.100）
 *   AI_PORT=8080               代理端口（默认 8080）
 *   AI_PATH=/api/chat          接口路径（默认 /api/chat）
 *   AI_MODEL=glm-4-flash       模型名，原样写进请求体（默认 glm-4-flash）
 *   AI_KEY=sk-xxx              可选，作为 Authorization 头透传给代理
 *   AI_SYSTEM=...              系统提示词（默认车载助手人设）
 *   AI_TIMEOUT_MS=15000        单次请求超时（默认 15 秒）
 *   AI_ROUNDS=6                记住最近几轮对话（默认 6 轮 = 12 条）
 *   AI_DUMP=0                  关掉报文打印（默认开，考试时留着）
 *
 * 例：
 *   AI_HOST=192.168.1.100 AI_PORT=8080 ./demo 192.168.1.100 8888
 */

#ifndef AI_CHAT_H
#define AI_CHAT_H

#include <stdbool.h>

#define AI_TEXT_LEN   2048      /* 单条消息上限（中文 UTF-8 一个字节算一个） */
#define AI_ERR_LEN    128       /* 错误描述上限 */
#define AI_REQ_LEN    8192      /* 完整请求报文缓冲（含头部 + 正文） */
#define AI_RAW_LEN    16384     /* 原始响应缓冲（未解分块之前） */
#define AI_BODY_LEN   8192      /* 解完分块的响应正文缓冲 */

typedef struct {
    char host[64];
    int  port;
    char path[64];
    char model[64];
    char api_key[128];
    char system[256];
    int  timeout_ms;
    int  rounds;
    int  dump;                  /* 1 = 把请求/响应报文打到串口 */
} ai_cfg_t;

/* worker 回传给界面的结果类型 */
typedef enum {
    AI_EV_REPLY = 0,            /* 拿到回答 */
    AI_EV_ERROR = 1,            /* 这一轮失败，detail 里是原因 */
} ai_ev_kind_t;

typedef struct {
    ai_ev_kind_t kind;
    char text[AI_TEXT_LEN];     /* 回答正文（AI_EV_REPLY 时有值） */
    char detail[AI_ERR_LEN];    /* 失败原因（AI_EV_ERROR 时有值） */
    int  ms;                    /* 这一轮耗时，毫秒 */
} ai_ev_t;

/* 读环境变量、建上下文、起后台线程。开机调一次 */
void ai_chat_init(void);

/* 当前生效的配置，界面拿它显示正在连哪台机器 */
const ai_cfg_t *ai_chat_cfg(void);

/* 运行期改目标（界面上换服务器用），传 NULL 表示该项不改 */
int ai_chat_set_target(const char *host, int port, const char *path);

/*
 * 投递一个问题。立刻返回，不等网络。
 *   0  = 已受理
 *   -1 = 参数非法
 *   -2 = 上一条还在回答，这条没受理（界面应提示稍等）
 *   -3 = 后台线程没起来
 */
int ai_chat_send(const char *text);

/*
 * 取回一条结果，只能由 LVGL 主线程调。
 * 返回 1 = 取到，0 = 暂时没有。
 */
int ai_chat_poll(ai_ev_t *out);

/* 是否正在等回答（界面据此显示思考中、禁掉发送） */
bool ai_chat_busy(void);

/* 清空上下文（界面上清空对话按钮用），不影响正在进行的那一轮 */
void ai_chat_clear(void);

/* 当前上下文里有多少条消息（user + assistant） */
int ai_chat_context_count(void);

/* 停线程、释放上下文。正常退出时调一次 */
void ai_chat_stop(void);

#endif /* AI_CHAT_H */