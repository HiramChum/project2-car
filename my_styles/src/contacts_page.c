/*
 * 联系人页面实现
 *
 * 数据来源分三层，别搞混：
 *   chat_user   —— 我自己（本地持久化）
 *   chat_roster —— 服务器推来的在线名单（内存，连上才有）
 *   friends     —— 我手动加的好友（本地持久化，离线也在）
 *
 * 页面把它们拼成两组：
 *   在线（来自 roster）
 *   离线好友（friends 里不在 roster 的那些）
 * 所以"好友离线"也能看到，这是 friends 单独存在的意义。
 */

#include <stdio.h>
#include <string.h>

#include "contacts_page.h"
#include "chat_user.h"
#include "chat_roster.h"
#include "chat_ui_common.h"
#include "chat_client.h"
#include "chat_page.h"
#include "chat_group_cache.h"
#include "car_ui.h"
#include "pinyin_ime.h"

LV_FONT_DECLARE(SourceHanSansCN_Light_14);

#define COLOR_CARD      lv_color_hex(0xFFFFFF)
#define COLOR_LINE      lv_color_hex(0xE3DED8)
#define COLOR_TEXT      lv_color_hex(0x2B2B2B)
#define COLOR_TEXT_DIM  lv_color_hex(0x8A8580)
#define COLOR_ACCENT    lv_color_hex(0xC08A3E)
#define COLOR_OK        lv_color_hex(0x5FA05F)

#define ROW_H           56
#define DIALOG_KB_H     200      /* 拼音键盘区高度（不含候选条） */

static const uint32_t k_colors[] = {
    0x3A7BD5, 0xC08A3E, 0x5FA05F, 0xB5576E, 0x7A6BB5, 0x4E8A9B
};
#define COLOR_N    (int)(sizeof(k_colors) / sizeof(k_colors[0]))

static lv_font_t  s_font;
static lv_style_t st_cn;
static lv_style_t st_card;

static lv_obj_t *g_me_card;     /* 我的资料卡容器（内容会被反复重建） */
static lv_obj_t *g_list;        /* 分组列表容器 */

/* ---- 编辑资料弹窗 ---- */
static lv_obj_t *g_dlg;
static lv_obj_t *g_dlg_card;
static lv_obj_t *g_dlg_nick;
static lv_obj_t *g_dlg_sign;
static pinyin_ime_t *g_dlg_kb;
static bool      g_dlg_kb_visible;   /* 键盘是否弹着，决定点输入框要不要手动补 FOCUSED */
static lv_obj_t *g_dlg_swatch[COLOR_N];
static uint32_t  g_dlg_color;

/* ---- 添加好友行 ---- */
static lv_obj_t *g_add_ta;      /* 输入对方昵称 */
static lv_obj_t *g_add_hint;    /* 行下方的一行结果提示 */
static pinyin_ime_t *g_add_kb;  /* 专供这一行的输入法（挂系统层） */

/* ---- 群名输入行（建群 / 加入已有群） ---- */
static lv_obj_t *g_room_ta;
static pinyin_ime_t *g_room_kb;

/* 前向声明：me_card_build 要用，但定义在弹窗那一节 */
static void edit_btn_cb(lv_event_t *e);

/* ==================== 小工具 ==================== */

static lv_obj_t *cn_label(lv_obj_t *parent, const char *txt, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_add_style(l, &st_cn, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, txt);
    return l;
}

static lv_obj_t *plain_box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

/* ==================== 行内按钮回调 ==================== */

static void pm_btn_cb(lv_event_t *e)
{
    const char *nick = (const char *)lv_event_get_user_data(e);

    if (nick == NULL)
        return;

    /*
     * 按钮灰了只是"看起来不能点"，真正拦人的是这里。
     * 没加好友就私聊等于绕过了加好友这道社交门槛，必须拦掉。
     */
    if (!friends_contains(nick)) {
        contacts_page_set_hint("先加好友才能私聊");
        return;
    }

    if (!chat_client_is_online()) {
        contacts_page_set_hint("未连接服务器，暂时私聊不了");
        return;
    }

    /*
     * 好友但不在线：仍然让他进聊天页 —— 历史记录都在本地，
     * 看得到，也能先把话打出来。只是提醒一句"对方收不到"，
     * 不然用户会以为发出去了，等半天没回音。
     */
    {
        const roster_user_t *u = roster_find(nick);

        if (u == NULL || !u->online)
            contacts_page_set_hint("对方不在线，消息可能收不到");
    }

    /* 设好私聊对象再跳聊天页，用户进去直接就能发 */
    chat_page_set_target(nick);
    car_ui_switch(CAR_PAGE_CHAT);
}

static void friend_btn_cb(lv_event_t *e)
{
    const char *nick = (const char *)lv_event_get_user_data(e);

    if (nick == NULL)
        return;

    /*
     * 在线时以服务器为准：这里只发请求，本地名单等服务器回
     * friend / unfriend 再改。这样做的好处是"对方根本不存在"
     * 这种错误能在服务端拦下来，不会在本地留一条假好友。
     */
    if (chat_client_is_online()) {
        if (friends_contains(nick))
            chat_client_friend_remove(nick);
        else
            chat_client_friend_add(nick);
        return;
    }

    /* 离线：退化成纯本地名单，至少联系人页还能用 */
    if (friends_contains(nick))
        friends_remove(nick);
    else
        friends_add(nick);

    /*
     * 必须落盘。之前这里只改内存，重启程序好友就全没了 ——
     * 用户看到的就是"加了没保存"。
     */
    friends_save();
    contacts_page_refresh();
}

/* ==================== 好友请求行 ==================== */

static void req_accept_cb(lv_event_t *e)
{
    const char *nick = (const char *)lv_event_get_user_data(e);

    if (nick == NULL)
        return;

    if (!chat_client_is_online()) {
        contacts_page_set_hint("未连接服务器，处理不了请求");
        return;
    }

    if (!chat_client_friend_accept(nick)) {
        contacts_page_set_hint("发送失败：未连接服务器");
        return;
    }

    /*
     * 本地先删、界面先动，用户点了立刻有反应；
     * 服务器随后推的 freqs 会再校正一遍，最终两边一致。
     */
    chat_client_req_drop(nick);
    contacts_page_set_hint("已同意，双方成为好友");
    contacts_page_refresh();
}

static void req_reject_cb(lv_event_t *e)
{
    const char *nick = (const char *)lv_event_get_user_data(e);

    if (nick == NULL)
        return;

    if (!chat_client_is_online()) {
        contacts_page_set_hint("未连接服务器，处理不了请求");
        return;
    }

    if (!chat_client_friend_reject(nick)) {
        contacts_page_set_hint("发送失败：未连接服务器");
        return;
    }

    chat_client_req_drop(nick);
    contacts_page_set_hint("已拒绝这条请求");
    contacts_page_refresh();
}

/* 一条待处理的好友请求：谁请求的 + 拒绝 / 同意 */
static void req_row_build(lv_obj_t *parent, const char *nick)
{
    lv_obj_t *row;
    lv_obj_t *info;
    lv_obj_t *btn;
    lv_obj_t *lbl;

    row = lv_obj_create(parent);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, ROW_H);
    lv_obj_set_style_bg_color(row, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 14, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, COLOR_ACCENT, 0);
    lv_obj_set_style_pad_all(row, 10, 0);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    chat_avatar_create(row, 36, nick, 0xC08A3E);

    info = plain_box(row);
    lv_obj_set_height(info, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(info, 1);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info, 2, 0);

    cn_label(info, nick, COLOR_TEXT);
    cn_label(info, "请求加你为好友", COLOR_TEXT_DIM);

    btn = lv_btn_create(row);
    lv_obj_set_size(btn, 54, 30);
    lv_obj_set_style_bg_color(btn, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, COLOR_LINE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, req_reject_cb, LV_EVENT_CLICKED, (void *)nick);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT_DIM, 0);
    lv_label_set_text(lbl, "拒绝");
    lv_obj_center(lbl);

    btn = lv_btn_create(row);
    lv_obj_set_size(btn, 54, 30);
    lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, req_accept_cb, LV_EVENT_CLICKED, (void *)nick);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, "同意");
    lv_obj_center(lbl);
}

/* ==================== 群聊行 ==================== */

/* 我在不在这个群里：服务器推的成员名单里有没有我的昵称 */
static bool group_has_me(const chat_group_t *g)
{
    const char *me = chat_client_my_nick();

    if (g == NULL || me == NULL || me[0] == '\0')
        return false;

    for (int i = 0; i < g->member_cnt; i++) {
        if (strcmp(g->members[i], me) == 0)
            return true;
    }

    return false;
}

static void group_enter_cb(lv_event_t *e)
{
    const char *name = (const char *)lv_event_get_user_data(e);

    if (name == NULL)
        return;

    if (!chat_client_is_online()) {
        contacts_page_set_hint("未连接服务器，进不了群");
        return;
    }

    /* 进群 = 切到"群会话"，私聊上下文会被 chat_page 自己清掉 */
    chat_page_set_room(name);
    car_ui_switch(CAR_PAGE_CHAT);
}

static void group_join_cb(lv_event_t *e)
{
    const char *name = (const char *)lv_event_get_user_data(e);

    if (name == NULL)
        return;

    if (!chat_client_is_online()) {
        contacts_page_set_hint("未连接服务器，加不了群");
        return;
    }

    if (!chat_client_group_join(name)) {
        contacts_page_set_hint("发送失败：未连接服务器");
        return;
    }

    contacts_page_set_hint("已请求加入，等服务器确认");
}

static void group_leave_cb(lv_event_t *e)
{
    const char *name = (const char *)lv_event_get_user_data(e);
    const char *cur;

    if (name == NULL)
        return;

    if (!chat_client_is_online()) {
        contacts_page_set_hint("未连接服务器，退不了群");
        return;
    }

    if (!chat_client_group_leave(name)) {
        contacts_page_set_hint("发送失败：未连接服务器");
        return;
    }

    /*
     * 人正站在这个群里打字，退群后必须把界面切回空状态 ——
     * 不然他会对着一个已经不属于自己的群一直发消息，每条都被服务器拒绝。
     */
    cur = chat_page_get_room();
    if (cur != NULL && strcmp(cur, name) == 0)
        chat_page_set_room(NULL);

    contacts_page_set_hint("已退群");
}

/* 一个群：群名 + 人数/成员 + 加入 或 进群/退群 */
static void group_row_build(lv_obj_t *parent, const chat_group_t *g)
{
    lv_obj_t *row;
    lv_obj_t *info;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    char buf[120];
    int pos;
    bool joined;

    if (g == NULL)
        return;

    joined = group_has_me(g);

    row = lv_obj_create(parent);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, ROW_H);
    lv_obj_set_style_bg_color(row, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 14, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(row, 10, 0);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    chat_avatar_create(row, 36, g->name, 0x7A6BB5);

    info = plain_box(row);
    lv_obj_set_height(info, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(info, 1);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info, 2, 0);

    cn_label(info, g->name, COLOR_TEXT);

    /*
     * 副标题写"3 人 · 甲/乙/丙"。
     * 只写人数的话，用户进群前不知道里面都有谁；
     * 成员名单服务器本来就推了，顺手画出来不花额外流量。
     */
    pos = snprintf(buf, sizeof(buf), "%d 人", g->member_cnt);
    for (int i = 0; i < g->member_cnt && pos < (int)sizeof(buf) - 8; i++)
        pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "%s%s",
                        (i == 0) ? " · " : "/", g->members[i]);

    cn_label(info, buf, COLOR_TEXT_DIM);

    if (joined) {
        btn = lv_btn_create(row);
        lv_obj_set_size(btn, 50, 30);
        lv_obj_set_style_bg_color(btn, COLOR_CARD, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, COLOR_LINE, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, group_leave_cb, LV_EVENT_CLICKED, (void *)g->name);

        lbl = lv_label_create(btn);
        lv_obj_add_style(lbl, &st_cn, 0);
        lv_obj_set_style_text_color(lbl, COLOR_TEXT_DIM, 0);
        lv_label_set_text(lbl, "退群");
        lv_obj_center(lbl);

        btn = lv_btn_create(row);
        lv_obj_set_size(btn, 50, 30);
        lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, group_enter_cb, LV_EVENT_CLICKED, (void *)g->name);

        lbl = lv_label_create(btn);
        lv_obj_add_style(lbl, &st_cn, 0);
        lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        lv_label_set_text(lbl, "进群");
        lv_obj_center(lbl);
    } else {
        btn = lv_btn_create(row);
        lv_obj_set_size(btn, 50, 30);
        lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, group_join_cb, LV_EVENT_CLICKED, (void *)g->name);

        lbl = lv_label_create(btn);
        lv_obj_add_style(lbl, &st_cn, 0);
        lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
        lv_label_set_text(lbl, "加入");
        lv_obj_center(lbl);
    }
}

/* ==================== 建群 ==================== */

static void group_do(void)
{
    char name[GROUP_NAME_LEN];
    const char *txt;
    int len;

    if (g_room_ta == NULL)
        return;

    txt = lv_textarea_get_text(g_room_ta);
    if (txt == NULL || txt[0] == '\0')
        return;

    while (*txt == ' ')
        txt++;

    snprintf(name, sizeof(name), "%s", txt);

    len = (int)strlen(name);
    while (len > 0 && name[len - 1] == ' ')
        name[--len] = '\0';

    if (name[0] == '\0')
        return;

    if (!chat_client_is_online()) {
        contacts_page_set_hint("未连接服务器，建不了群");
        return;
    }

    /*
     * 建群和加群共用这一个入口：服务器遇到重名会当成"加入已有群"，
     * 所以用户输一个已存在的群名，效果就是加群，不用记两套操作。
     */
    if (!chat_client_group_create(name)) {
        contacts_page_set_hint("发送失败：未连接服务器");
        return;
    }

    contacts_page_set_hint("已发送，重名则自动加入该群");
    lv_textarea_set_text(g_room_ta, "");
}

static void room_ta_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_FOCUSED)
        return;

    pinyin_ime_set_textarea(g_room_kb, g_room_ta);
    pinyin_ime_show(g_room_kb, true);
}

static void room_kb_ready_cb(void *user)
{
    (void)user;

    pinyin_ime_show(g_room_kb, false);

    /* 不清焦点的话，再点同一个输入框不会重新触发 FOCUSED，键盘弹不出来 */
    if (g_room_ta != NULL)
        lv_obj_clear_state(g_room_ta, LV_STATE_FOCUSED);

    group_do();
}

static void group_btn_cb(lv_event_t *e)
{
    (void)e;
    group_do();
}

/* ==================== 添加好友 ==================== */

void contacts_page_set_hint(const char *text)
{
    if (g_add_hint == NULL)
        return;

    lv_label_set_text(g_add_hint,
                      (text != NULL && text[0] != '\0') ? text : "");
}

static void add_friend_do(void)
{
    char nick[USER_NICK_LEN];
    const char *txt;
    int len;

    if (g_add_ta == NULL)
        return;

    txt = lv_textarea_get_text(g_add_ta);
    if (txt == NULL || txt[0] == '\0')
        return;

    /*
     * 去掉首尾空格。用户从别的窗口复制昵称时很容易带个尾巴空格，
     * 带着空格去匹配服务器名单永远匹配不上，看起来就像"加好友没反应"。
     */
    while (*txt == ' ')
        txt++;

    snprintf(nick, sizeof(nick), "%s", txt);

    len = (int)strlen(nick);
    while (len > 0 && nick[len - 1] == ' ')
        nick[--len] = '\0';

    if (nick[0] == '\0')
        return;

    if (strcmp(nick, chat_user_get()->nick) == 0) {
        contacts_page_set_hint("不能加自己为好友");
        return;
    }

    if (friends_contains(nick)) {
        contacts_page_set_hint("已经是好友了");
        return;
    }

    if (chat_client_is_online()) {
        /*
         * 在线：只发请求，等服务器回 friend 再落本地。
         * 服务器会校验"这个人到底存不存在"，错误提示也由它回 err。
         */
        if (!chat_client_friend_add(nick)) {
            contacts_page_set_hint("发送失败：未连接服务器");
            return;
        }

        contacts_page_set_hint("已发送好友请求，等服务器确认");
        lv_textarea_set_text(g_add_ta, "");
        return;
    }

    /* 离线：退化成纯本地名单，至少下次打开还在 */
    if (friends_add(nick)) {
        friends_save();
        contacts_page_set_hint("已保存到本地好友（当前离线）");
        lv_textarea_set_text(g_add_ta, "");
        contacts_page_refresh();
    } else {
        contacts_page_set_hint("好友列表已满");
    }
}

static void add_ta_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_FOCUSED)
        return;

    pinyin_ime_set_textarea(g_add_kb, g_add_ta);
    pinyin_ime_show(g_add_kb, true);
}

/* 键盘上的"添加"键：先收键盘，再执行添加 */
static void add_kb_ready_cb(void *user)
{
    (void)user;

    pinyin_ime_show(g_add_kb, false);

    /* 不清焦点的话，再点同一个输入框不会重新触发 FOCUSED，键盘就弹不出来了 */
    if (g_add_ta != NULL)
        lv_obj_clear_state(g_add_ta, LV_STATE_FOCUSED);

    add_friend_do();
}

static void add_btn_cb(lv_event_t *e)
{
    (void)e;
    add_friend_do();
}

/* ==================== 列表构建 ==================== */

static void section_build(lv_obj_t *parent, const char *title)
{
    lv_obj_t *l = cn_label(parent, title, COLOR_TEXT_DIM);
    lv_obj_set_style_pad_top(l, 6, 0);
    lv_obj_set_style_pad_bottom(l, 2, 0);
}

/*
 * 一行联系人。[in_friend_list] 决定"好友按钮"的语义：
 *   在好友列表里 —— 这里是通讯录，按钮是"删好友"；
 *   在在线列表里 —— 这里是发现陌生人的地方，陌生人显示"加好友"，
 *                  已经是好友的显示"已添加"且不可点（免得误删）。
 */
static void row_build(lv_obj_t *parent, const char *nick, const char *sign,
                      uint32_t color, bool online, bool is_me,
                      bool in_friend_list)
{
    lv_obj_t *row;
    lv_obj_t *info;
    lv_obj_t *dot;
    lv_obj_t *btn;
    lv_obj_t *lbl;

    row = lv_obj_create(parent);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, ROW_H);
    lv_obj_set_style_bg_color(row, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 14, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(row, 10, 0);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    chat_avatar_create(row, 36, nick, color);

    info = plain_box(row);
    lv_obj_set_height(info, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(info, 1);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info, 2, 0);

    /* 昵称后面跟一个小圆点，绿色=在线，灰色=离线 */
    {
        lv_obj_t *name_row = plain_box(info);
        lv_obj_set_width(name_row, LV_PCT(100));
        lv_obj_set_height(name_row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(name_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(name_row, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(name_row, 6, 0);

        cn_label(name_row, nick, online ? COLOR_TEXT : COLOR_TEXT_DIM);

        dot = lv_obj_create(name_row);
        lv_obj_set_size(dot, 8, 8);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, online ? COLOR_OK : COLOR_LINE, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_set_style_pad_all(dot, 0, 0);
        lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
    }

    cn_label(info, (sign != NULL && sign[0] != '\0') ? sign : "这个人很懒",
             COLOR_TEXT_DIM);

    if (is_me) {
        cn_label(row, "我", COLOR_ACCENT);
        return;
    }

    /*
     * 私聊按钮永远都在，但只有好友才是实心可点的。
     *
     * 灰掉而不是干脆不显示：按钮消失会让行宽忽宽忽窄，
     * 而且用户不知道"这里本来能私聊，只是我还没加好友"。
     * 离线的好友也算可点 —— 进去还能翻历史记录，只是发不出去。
     */
    {
        bool can_pm = friends_contains(nick);

        btn = lv_btn_create(row);
        lv_obj_set_size(btn, 60, 30);
        lv_obj_set_style_bg_color(btn, can_pm ? COLOR_ACCENT : COLOR_LINE, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_add_event_cb(btn, pm_btn_cb, LV_EVENT_CLICKED, (void *)nick);

        lbl = lv_label_create(btn);
        lv_obj_add_style(lbl, &st_cn, 0);
        lv_obj_set_style_text_color(lbl,
                                    can_pm ? lv_color_white() : COLOR_TEXT_DIM,
                                    0);
        lv_label_set_text(lbl, "私聊");
        lv_obj_center(lbl);
    }

    {
        bool is_friend = friends_contains(nick);
        const char *txt;
        lv_color_t fg;

        btn = lv_btn_create(row);
        lv_obj_set_size(btn, 60, 30);
        lv_obj_set_style_bg_color(btn, COLOR_CARD, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, COLOR_LINE, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);

        if (in_friend_list) {
            /* 通讯录里：这是全界面唯一能删好友的地方 */
            txt = "删好友";
            fg = COLOR_TEXT_DIM;
            lv_obj_add_event_cb(btn, friend_btn_cb, LV_EVENT_CLICKED,
                                (void *)nick);
        } else if (is_friend) {
            /* 已经加过了：这里不给删，否则在"发现陌生人"的列表里误点就丢好友 */
            txt = "已添加";
            fg = COLOR_TEXT_DIM;
        } else {
            txt = "加好友";
            fg = COLOR_ACCENT;
            lv_obj_add_event_cb(btn, friend_btn_cb, LV_EVENT_CLICKED,
                                (void *)nick);
        }

        lbl = lv_label_create(btn);
        lv_obj_add_style(lbl, &st_cn, 0);
        lv_obj_set_style_text_color(lbl, fg, 0);
        lv_label_set_text(lbl, txt);
        lv_obj_center(lbl);
    }
}

/* ==================== 我的资料卡 ==================== */

static void me_card_build(void)
{
    const chat_profile_t *me = chat_user_get();
    lv_obj_t *info;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    char buf[80];

    if (g_me_card == NULL)
        return;

    lv_obj_clean(g_me_card);

    lv_obj_set_flex_flow(g_me_card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(g_me_card, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(g_me_card, 12, 0);

    chat_avatar_create(g_me_card, 48, me->nick, me->color);

    info = plain_box(g_me_card);
    lv_obj_set_height(info, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(info, 1);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info, 3, 0);

    cn_label(info, me->nick, COLOR_TEXT);
    cn_label(info, me->sign, COLOR_TEXT_DIM);

    snprintf(buf, sizeof(buf), "在线 %d 人 · 好友 %d 人",
             roster_count(), friends_count());
    cn_label(info, buf, COLOR_TEXT_DIM);

    btn = lv_btn_create(g_me_card);
    lv_obj_set_size(btn, 64, 32);
    lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, edit_btn_cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, "编辑");
    lv_obj_center(lbl);
}

/* ==================== 编辑资料弹窗 ==================== */

static void dlg_close(void);

static void dlg_kb_show(bool show)
{
    int kb_top;
    int max_h;

    if (g_dlg_kb == NULL || g_dlg_card == NULL)
        return;

    pinyin_ime_show(g_dlg_kb, show);

    /*
     * 卡片高度不再写死，改成"内容有多高就多高，最多到 max_height"。
     *
     * 以前写死 250 是致命错误：卡片内容（两个标题 + 两个输入框 +
     * 三个小标题 + 色块行 + 按钮行）实际要 300 多像素，
     * 而卡片又关掉了滚动，超出的部分直接被裁掉 ——
     * 表现就是"保存"按钮根本看不见、也点不到，
     * 用户改完昵称点不了保存，自然就成了"改 ID 存不下来"。
     *
     * 现在：高度 = LV_SIZE_CONTENT，上限 = 屏幕可用高度（键盘弹起时
     * 上限缩到键盘上沿），超出上限的部分靠滚动翻出来。
     */
    if (show) {
        kb_top = lv_disp_get_ver_res(NULL) - pinyin_ime_total_height(g_dlg_kb);
        max_h  = kb_top - 36 - 12;
        if (max_h < 120)
            max_h = 120;
    } else {
        max_h = lv_disp_get_ver_res(NULL) - 36 - 24;
    }

    lv_obj_set_style_max_height(g_dlg_card, max_h, 0);

    g_dlg_kb_visible = show;
}

static void dlg_ta_cb(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_FOCUSED) {
        pinyin_ime_set_textarea(g_dlg_kb, ta);
        dlg_kb_show(true);

        /* 键盘一弹，卡片被压扁，把正在编辑的这个输入框滚进可视区 */
        lv_obj_update_layout(g_dlg_card);
        lv_obj_scroll_to_view(ta, LV_ANIM_OFF);
    } else if (code == LV_EVENT_CLICKED) {
        /*
         * 按"完成"收键盘后焦点被清掉了，但 indev 的 last_pressed 还指着
         * 这个输入框，再点它不会重新发 FOCUSED。这里补一条，保证"点输入框
         * 一定能把键盘叫回来"，和 iOS 上点输入框的行为一致。
         */
        if (!g_dlg_kb_visible)
            lv_event_send(ta, LV_EVENT_FOCUSED, NULL);
    }
}

/*
 * 键盘上按"完成"：收起键盘，同时把输入框的焦点清掉。
 * 不清焦点的话，输入框还停在 FOCUSED 状态，再点它不会重新触发
 * FOCUSED 事件，键盘就再也弹不出来了。
 */
static void dlg_ime_ready_cb(void *user)
{
    (void)user;

    dlg_kb_show(false);

    if (g_dlg_nick != NULL)
        lv_obj_clear_state(g_dlg_nick, LV_STATE_FOCUSED);
    if (g_dlg_sign != NULL)
        lv_obj_clear_state(g_dlg_sign, LV_STATE_FOCUSED);
}

static void dlg_color_cb(lv_event_t *e)
{
    uint32_t c = (uint32_t)(lv_uintptr_t)lv_event_get_user_data(e);

    g_dlg_color = c;

    /* 选中的色块加粗描边，其余恢复 0 */
    for (int i = 0; i < COLOR_N; i++) {
        if (g_dlg_swatch[i] == NULL)
            continue;
        lv_obj_set_style_border_width(g_dlg_swatch[i],
                                      (k_colors[i] == c) ? 3 : 0, 0);
    }
}

static void dlg_save_cb(lv_event_t *e)
{
    const char *nick;
    const char *sign;

    (void)e;

    nick = (g_dlg_nick != NULL) ? lv_textarea_get_text(g_dlg_nick) : NULL;
    sign = (g_dlg_sign != NULL) ? lv_textarea_get_text(g_dlg_sign) : NULL;

    if (nick == NULL || nick[0] == '\0') {
        /* 昵称不能空，空的话干脆不保存 */
        return;
    }

    chat_user_set(nick, sign, g_dlg_color);
    chat_user_save();

    /* 立刻推给服务器，别人看到的就是新昵称 */
    chat_client_push_profile();

    dlg_close();
    contacts_page_refresh();
}

static void dlg_cancel_cb(lv_event_t *e)
{
    (void)e;
    dlg_close();
}

static void dlg_build(void)
{
    int sw = lv_disp_get_hor_res(NULL);
    int sh = lv_disp_get_ver_res(NULL);
    lv_obj_t *card;
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_obj_t *row;

    g_dlg = lv_obj_create(lv_layer_top());
    lv_obj_set_size(g_dlg, sw, sh);
    lv_obj_set_pos(g_dlg, 0, 0);
    lv_obj_set_style_bg_color(g_dlg, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(g_dlg, LV_OPA_50, 0);
    lv_obj_set_style_border_width(g_dlg, 0, 0);
    lv_obj_set_style_pad_all(g_dlg, 0, 0);
    lv_obj_clear_flag(g_dlg, LV_OBJ_FLAG_SCROLLABLE);

    card = lv_obj_create(g_dlg);
    g_dlg_card = card;
    lv_obj_add_style(card, &st_card, 0);
    lv_obj_set_size(card, sw - 80, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(card, sh - 36 - 24, 0);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(card, 8, 0);
    lv_obj_set_style_pad_all(card, 14, 0);
    /* 键盘弹起后卡片会被压扁，内容得能滚出来，否则底部的"保存"点不到 */
    lv_obj_set_scroll_dir(card, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_AUTO);

    cn_label(card, "编辑资料", COLOR_TEXT);

    /* ---- 昵称 ---- */
    cn_label(card, "昵称", COLOR_TEXT_DIM);

    g_dlg_nick = lv_textarea_create(card);
    lv_obj_set_width(g_dlg_nick, LV_PCT(100));
    lv_obj_set_height(g_dlg_nick, 40);
    lv_textarea_set_one_line(g_dlg_nick, true);
    lv_textarea_set_max_length(g_dlg_nick, USER_NICK_LEN - 1);
    lv_obj_add_style(g_dlg_nick, &st_cn, 0);
    lv_obj_set_style_bg_color(g_dlg_nick, COLOR_CARD, 0);
    lv_obj_set_style_border_width(g_dlg_nick, 1, 0);
    lv_obj_set_style_border_color(g_dlg_nick, COLOR_LINE, 0);
    lv_obj_add_event_cb(g_dlg_nick, dlg_ta_cb, LV_EVENT_ALL, NULL);

    /* ---- 签名 ---- */
    cn_label(card, "签名", COLOR_TEXT_DIM);

    g_dlg_sign = lv_textarea_create(card);
    lv_obj_set_width(g_dlg_sign, LV_PCT(100));
    lv_obj_set_height(g_dlg_sign, 40);
    lv_textarea_set_one_line(g_dlg_sign, true);
    lv_textarea_set_max_length(g_dlg_sign, USER_SIGN_LEN - 1);
    lv_obj_add_style(g_dlg_sign, &st_cn, 0);
    lv_obj_set_style_bg_color(g_dlg_sign, COLOR_CARD, 0);
    lv_obj_set_style_border_width(g_dlg_sign, 1, 0);
    lv_obj_set_style_border_color(g_dlg_sign, COLOR_LINE, 0);
    lv_obj_add_event_cb(g_dlg_sign, dlg_ta_cb, LV_EVENT_ALL, NULL);

    /* ---- 头像底色 ---- */
    cn_label(card, "头像底色", COLOR_TEXT_DIM);

    row = plain_box(card);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 36);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row, 10, 0);

    for (int i = 0; i < COLOR_N; i++) {
        lv_obj_t *sw_obj = lv_obj_create(row);

        lv_obj_set_size(sw_obj, 28, 28);
        lv_obj_set_style_radius(sw_obj, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(sw_obj, lv_color_hex(k_colors[i]), 0);
        lv_obj_set_style_bg_opa(sw_obj, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(sw_obj, 0, 0);
        lv_obj_set_style_border_color(sw_obj, COLOR_TEXT, 0);
        lv_obj_set_style_pad_all(sw_obj, 0, 0);
        lv_obj_clear_flag(sw_obj, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(sw_obj, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(sw_obj, dlg_color_cb, LV_EVENT_CLICKED,
                            (void *)(lv_uintptr_t)k_colors[i]);

        g_dlg_swatch[i] = sw_obj;
    }

    /* ---- 底部按钮 ---- */
    row = plain_box(card);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 36);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 10, 0);

    btn = lv_btn_create(row);
    lv_obj_set_size(btn, 80, 34);
    lv_obj_set_style_bg_color(btn, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, COLOR_LINE, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, dlg_cancel_cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT_DIM, 0);
    lv_label_set_text(lbl, "取消");
    lv_obj_center(lbl);

    btn = lv_btn_create(row);
    lv_obj_set_size(btn, 80, 34);
    lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, dlg_save_cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, "保存");
    lv_obj_center(lbl);

    /* ---- 拼音输入法：挂弹窗内部，底部对齐，默认隐藏 ---- */
    g_dlg_kb = pinyin_ime_create(g_dlg, sw, DIALOG_KB_H);
    pinyin_ime_set_ok_text(g_dlg_kb, "完成");
    pinyin_ime_set_ready_cb(g_dlg_kb, dlg_ime_ready_cb, NULL);
    pinyin_ime_show(g_dlg_kb, false);

    /* 点空白遮罩 = 取消，符合弹窗的一般直觉 */
    lv_obj_add_event_cb(g_dlg, dlg_cancel_cb, LV_EVENT_CLICKED, NULL);
}

static void dlg_open(void)
{
    const chat_profile_t *me = chat_user_get();

    if (g_dlg == NULL)
        dlg_build();

    lv_obj_clear_flag(g_dlg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_dlg);

    lv_textarea_set_text(g_dlg_nick, me->nick);
    lv_textarea_set_text(g_dlg_sign, me->sign);

    /* 上次关窗时输入框可能还留着焦点，不清掉的话再点它不会触发 FOCUSED */
    lv_obj_clear_state(g_dlg_nick, LV_STATE_FOCUSED);
    lv_obj_clear_state(g_dlg_sign, LV_STATE_FOCUSED);

    g_dlg_color = me->color;
    for (int i = 0; i < COLOR_N; i++) {
        if (g_dlg_swatch[i] == NULL)
            continue;
        lv_obj_set_style_border_width(g_dlg_swatch[i],
                                      (k_colors[i] == g_dlg_color) ? 3 : 0, 0);
    }

    dlg_kb_show(false);

    /* 上次可能滚到过中间，重新打开时回到卡片顶部 */
    lv_obj_update_layout(g_dlg_card);
    lv_obj_scroll_to_y(g_dlg_card, 0, LV_ANIM_OFF);
}

static void dlg_close(void)
{
    if (g_dlg == NULL)
        return;

    dlg_kb_show(false);
    lv_obj_add_flag(g_dlg, LV_OBJ_FLAG_HIDDEN);
}

static void edit_btn_cb(lv_event_t *e)
{
    (void)e;
    dlg_open();
}

/* ==================== 对外接口 ==================== */

void contacts_page_refresh(void)
{
    int online_cnt = 0;
    char buf[48];

    if (g_list == NULL)
        return;

    lv_obj_clean(g_list);

    /* ---- 好友请求：有待处理才显示，放最上面才有存在感 ---- */
    if (chat_client_req_count() > 0) {
        snprintf(buf, sizeof(buf), "好友请求 · %d", chat_client_req_count());
        section_build(g_list, buf);

        for (int i = 0; i < chat_client_req_count(); i++) {
            const char *nick = chat_client_req_at(i);

            if (nick != NULL)
                req_row_build(g_list, nick);
        }
    }

    /* ---- 在线分组 ---- */
    snprintf(buf, sizeof(buf), "在线 · %d", roster_count());
    section_build(g_list, buf);

    for (int i = 0; i < roster_count(); i++) {
        const roster_user_t *u = roster_at(i);

        if (u == NULL || !u->online)
            continue;

        row_build(g_list, u->nick, u->sign, u->color, true,
                  strcmp(u->nick, chat_user_get()->nick) == 0, false);
        online_cnt++;
    }

    if (online_cnt == 0)
        section_build(g_list, "  暂无人在线（连上服务器后会自动出现）");

    /*
     * ---- 好友分组：我的通讯录 ----
     *
     * 好友名单是本地落盘的，和在线状态完全解耦：对方下线、关机、几天后再来，
     * 这个人依然在这个列表里，私聊记录也还在本地 —— 这就是"下线也能找到他"。
     *
     * 所以在线的好友这里也会再出现一次（和上面的在线列表重复），这是故意的：
     * 上面的列表用来"发现陌生人并加好友"，这个列表是我的通讯录，
     * 不因对方下线而变短。绿点/灰点告诉你他现在在不在。
     */
    snprintf(buf, sizeof(buf), "好友 · %d", friends_count());
    section_build(g_list, buf);

    {
        int shown = 0;

        for (int i = 0; i < friends_count(); i++) {
            const char *nick = friends_at(i);
            const roster_user_t *u;
            bool online;

            if (nick == NULL)
                continue;

            u = roster_find(nick);
            online = (u != NULL && u->online);

            row_build(g_list, nick, (u != NULL) ? u->sign : "",
                      (u != NULL) ? u->color : 0x8A8580, online, false, true);
            shown++;
        }

        if (shown == 0)
            section_build(g_list, "  还没有好友（在上面的在线列表里点加好友）");
    }

    /*
     * ---- 群聊分组 ----
     * 数据来自 group_cache：服务器推过就转正，没推过的是上次留下的缓存。
     * 我在群里的显示"进群/退群"，不在的显示"加入" —— 判断依据是
     * 服务器推来的成员名单里有没有我的昵称。
     */
    snprintf(buf, sizeof(buf), "群聊 · %d", group_cache_count());
    section_build(g_list, buf);

    for (int i = 0; i < group_cache_count(); i++) {
        const chat_group_t *g = group_cache_at(i);

        if (g != NULL)
            group_row_build(g_list, g);
    }

    if (group_cache_count() == 0)
        section_build(g_list, "  还没有群（上面输入群名就能建一个）");

    me_card_build();
}

void contacts_page_build(lv_obj_t *parent)
{
    int w;
    int h;
    lv_obj_t *root;
    lv_obj_t *title;
    lv_obj_t *row;
    lv_obj_t *btn;
    lv_obj_t *lbl;

    if (parent == NULL)
        return;

    w = lv_obj_get_width(parent);
    h = lv_obj_get_height(parent);
    if (w <= 0)
        w = lv_disp_get_hor_res(NULL);
    if (h <= 0)
        h = lv_disp_get_ver_res(NULL);

    s_font = SourceHanSansCN_Light_14;
    s_font.fallback = &lv_font_montserrat_14;

    lv_style_init(&st_cn);
    lv_style_set_text_font(&st_cn, &s_font);

    lv_style_init(&st_card);
    lv_style_set_bg_color(&st_card, COLOR_CARD);
    lv_style_set_bg_opa(&st_card, LV_OPA_COVER);
    lv_style_set_radius(&st_card, 18);
    lv_style_set_border_width(&st_card, 1);
    lv_style_set_border_color(&st_card, COLOR_LINE);
    lv_style_set_pad_all(&st_card, 16);

    root = lv_obj_create(parent);
    lv_obj_set_size(root, w, h);
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 16, 0);
    lv_obj_set_style_pad_row(root, 10, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(root, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    title = cn_label(root, "联系人", COLOR_TEXT);
    lv_obj_set_style_text_font(title, &s_font, 0);

    /* 我的资料卡 */
    g_me_card = lv_obj_create(root);
    lv_obj_add_style(g_me_card, &st_card, 0);
    lv_obj_set_width(g_me_card, LV_PCT(100));
    lv_obj_set_height(g_me_card, 84);
    lv_obj_set_style_pad_all(g_me_card, 14, 0);
    lv_obj_clear_flag(g_me_card, LV_OBJ_FLAG_SCROLLABLE);

    /* 添加好友行：输入昵称 + 添加按钮 */
    row = plain_box(root);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 44);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 8, 0);

    g_add_ta = lv_textarea_create(row);
    lv_obj_set_height(g_add_ta, 40);
    lv_obj_set_flex_grow(g_add_ta, 1);
    lv_textarea_set_one_line(g_add_ta, true);
    lv_textarea_set_max_length(g_add_ta, USER_NICK_LEN - 1);
    lv_textarea_set_placeholder_text(g_add_ta, "输入对方昵称，加为好友");
    lv_obj_add_style(g_add_ta, &st_cn, 0);
    lv_obj_set_style_bg_color(g_add_ta, COLOR_CARD, 0);
    lv_obj_set_style_radius(g_add_ta, 12, 0);
    lv_obj_set_style_border_width(g_add_ta, 1, 0);
    lv_obj_set_style_border_color(g_add_ta, COLOR_LINE, 0);
    lv_obj_add_event_cb(g_add_ta, add_ta_cb, LV_EVENT_ALL, NULL);

    btn = lv_btn_create(row);
    lv_obj_set_size(btn, 88, 40);
    lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, add_btn_cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, "加好友");
    lv_obj_center(lbl);

    /* 结果提示：高度固定，避免出现/消失时列表跟着上下跳 */
    g_add_hint = cn_label(root, "", COLOR_TEXT_DIM);
    lv_obj_set_width(g_add_hint, LV_PCT(100));
    lv_obj_set_style_text_align(g_add_hint, LV_TEXT_ALIGN_LEFT, 0);

    /* 群名输入行：输群名 + 建群（群名已存在时服务器自动当加入处理） */
    row = plain_box(root);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 44);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 8, 0);

    g_room_ta = lv_textarea_create(row);
    lv_obj_set_height(g_room_ta, 40);
    lv_obj_set_flex_grow(g_room_ta, 1);
    lv_textarea_set_one_line(g_room_ta, true);
    lv_textarea_set_max_length(g_room_ta, GROUP_NAME_LEN - 1);
    lv_textarea_set_placeholder_text(g_room_ta, "输入群名，建群或加入");
    lv_obj_add_style(g_room_ta, &st_cn, 0);
    lv_obj_set_style_bg_color(g_room_ta, COLOR_CARD, 0);
    lv_obj_set_style_radius(g_room_ta, 12, 0);
    lv_obj_set_style_border_width(g_room_ta, 1, 0);
    lv_obj_set_style_border_color(g_room_ta, COLOR_LINE, 0);
    lv_obj_add_event_cb(g_room_ta, room_ta_cb, LV_EVENT_ALL, NULL);

    btn = lv_btn_create(row);
    lv_obj_set_size(btn, 88, 40);
    lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, group_btn_cb, LV_EVENT_CLICKED, NULL);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_label_set_text(lbl, "建群");
    lv_obj_center(lbl);

    /* 列表 */
    g_list = lv_obj_create(root);
    lv_obj_set_width(g_list, LV_PCT(100));
    lv_obj_set_flex_grow(g_list, 1);
    lv_obj_set_style_bg_opa(g_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_list, 0, 0);
    lv_obj_set_style_pad_all(g_list, 0, 0);
    lv_obj_set_style_pad_row(g_list, 6, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_AUTO);

    /* 添加好友行的输入法：挂系统层（浮在最上面），默认隐藏 */
    g_add_kb = pinyin_ime_create(lv_layer_sys(), w, DIALOG_KB_H);
    pinyin_ime_set_ok_text(g_add_kb, "添加");
    pinyin_ime_set_ready_cb(g_add_kb, add_kb_ready_cb, NULL);
    pinyin_ime_show(g_add_kb, false);

    /* 群名输入行同样配一个输入法：两个输入框共用一个键盘会抢归属指针 */
    g_room_kb = pinyin_ime_create(lv_layer_sys(), w, DIALOG_KB_H);
    pinyin_ime_set_ok_text(g_room_kb, "建群");
    pinyin_ime_set_ready_cb(g_room_kb, room_kb_ready_cb, NULL);
    pinyin_ime_show(g_room_kb, false);

    /* 资料卡和列表都建好了，先画一遍（此时可能还没连上服务器） */
    contacts_page_refresh();
}