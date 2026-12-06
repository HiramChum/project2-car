#ifndef CAR_UI_H
#define CAR_UI_H

#include "lvgl/lvgl.h"

/* 六个功能页面 */
typedef enum
{
    CAR_PAGE_HOME = 0,      /* 主页（天气 + 车辆信息） */
    CAR_PAGE_CHAT,          /* 聊天室   */
    CAR_PAGE_CONTACTS,      /* 联系人（我的资料 + 在线/好友名单） */
    CAR_PAGE_GAME,          /* 联网游戏（井字棋 TCP / 弹球 UDP） */
    CAR_PAGE_AI,            /* AI 聊天  */
    CAR_PAGE_MEDIA,         /* 影音（mplayer 音视频 + 看图） */
    CAR_PAGE_COUNT
} car_page_t;

/* 创建整个车机界面（状态栏 + 内容区 + 底部标签栏） */
void car_ui_init(void);

/* 切换到指定页面 */
void car_ui_switch(car_page_t page);

/* 供各功能页拿到自己的父容器 */
lv_obj_t *car_ui_get_page(car_page_t page);

/* 当前停在哪一页（页面横滑时由滚动回调更新） */
car_page_t car_ui_current(void);

/* 板载音量旋钮的当前百分比（0~100），影音页用它同步 mplayer 音量 */
int car_ui_volume_get(void);

/* 性能监视器（FPS/CPU + 内存 frag 面板）开关，默认开启，长按状态栏也可切换 */
void car_ui_monitor_set(bool on);
bool car_ui_monitor_get(void);
void car_ui_monitor_toggle(void);

/* 工具箱抽屉（右上角齿轮打开） */
void car_ui_toolbox_show(bool show);
void car_ui_toolbox_toggle(void);

/* 通知栏（从顶部下拉，上滑或点遮罩收起） */
void car_ui_notif_show(bool show);

#endif /* CAR_UI_H */