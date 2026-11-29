/*
 * 联系人页面（独立整页，不是抽屉）
 *
 * 为什么单独占一页而不是从聊天页滑出抽屉？
 *   车机 UI 的主结构是"横滑分页"，抽屉要额外处理手势冲突
 *   （横滑切页 vs 横滑拉抽屉），还挡聊天内容。多给一页最省事，
 *   也让"联系人"变成和主页/聊天/游戏/AI 平级的一级功能。
 *
 * 页面内容：
 *   顶部：我的资料卡（头像 / 昵称 / 签名 / 编辑按钮）
 *   下方：在线用户 + 离线好友两个分组
 *   每行：头像 / 昵称 / 签名 / [私聊] / [加好友|删好友]
 */

#ifndef CONTACTS_PAGE_H
#define CONTACTS_PAGE_H

#include "lvgl/lvgl.h"

/* 构建页面。parent 传 car_ui_get_page(CAR_PAGE_CONTACTS) */
void contacts_page_build(lv_obj_t *parent);

/*
 * 重画内容。服务器推来新名单、或本地好友/资料变动后调用。
 * 只在 LVGL 主线程调用。
 */
void contacts_page_refresh(void);

/*
 * 在"添加好友"输入框下面显示一行结果提示（如"已发送好友请求"/"未连接服务器"）。
 * 传空串或 NULL 即清空。只在 LVGL 主线程调用。
 */
void contacts_page_set_hint(const char *text);

#endif /* CONTACTS_PAGE_H */