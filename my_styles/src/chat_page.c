/*
 * 聊天页面（LVGL 8.2）
 *
 * 布局：竖向三段
 *   顶部状态行（标题 + 私聊对象 + 在线状态）
 *   中间消息列表（每条一行：头像 + 气泡，自己发的靠右）
 *   底部输入区（输入框 + 发送按钮，点输入框弹软键盘）
 *
 * 线程安全：本文件所有函数都只能在 LVGL 主线程调用。
 * 网络线程只把原始 JSON 塞进队列，由 chat_client 的定时器在主线程解析后调这里。
 */

#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

#include "chat_page.h"
#include "chat_client.h"
#include "chat_user.h"
#include "chat_roster.h"
#include "chat_ui_common.h"
#include "chat_history.h"
#include "chat_group_cache.h"
#include "chat_queue.h"
#include "pinyin_ime.h"

LV_FONT_DECLARE(SourceHanSansCN_Light_14);

/* ===== 车机配色（与 car_ui.c 保持一致） ===== */
#define COLOR_CARD      lv_color_hex(0xFFFFFF)
#define COLOR_LINE      lv_color_hex(0xE3DED8)
#define COLOR_TEXT      lv_color_hex(0x2B2B2B)
#define COLOR_TEXT_DIM  lv_color_hex(0x8A8580)
#define COLOR_ACCENT    lv_color_hex(0xC08A3E)
#define COLOR_BUBBLE    lv_color_hex(0xF6EEDF)   /* 别人发的群聊：淡琥珀 */
#define COLOR_BUBBLE_ME lv_color_hex(0xE8F0E4)   /* 我发的：淡绿 */
#define COLOR_BUBBLE_PM lv_color_hex(0xE4EDF4)   /* 收到的私聊：淡蓝 */

#define KB_HEIGHT       200      /* 拼音键盘区高度（不含候选条） */
#define AVATAR_SIZE     32

static lv_font_t  s_font_cn;
static lv_style_t st_cn;
static lv_style_t st_bubble;
static lv_style_t st_name;

static lv_obj_t *g_root;        /* 页面根容器，键盘弹出时靠缩短它让位 */
static int       g_page_h;      /* 键盘收起时 root 该有的高度 */
static lv_obj_t *g_list;        /* 消息列表 */
static lv_obj_t *g_ta;          /* 输入框 */
static pinyin_ime_t *g_kb;      /* 拼音输入法面板（候选条 + 键盘） */
static lv_obj_t *g_status;      /* 顶部状态文字 */
static lv_obj_t *g_title;       /* 顶部标题，私聊时会变 */
static lv_obj_t *g_exit_btn;    /* "退出会话"按钮，只在私聊/群里时出现 */
static lv_obj_t *g_leave_btn;   /* "退群"按钮，只在群聊时出现 */
static lv_obj_t *g_room_btn;    /* "群组"按钮，打开群聊面板 */

static lv_obj_t *g_gp;          /* 群聊面板（浮层，默认不建） */
static lv_obj_t *g_gp_card;     /* 面板里的卡片 */
static lv_obj_t *g_gp_list;     /* 可进入的群列表 */
static lv_obj_t *g_gp_ta;       /* 新建群名输入框 */

static char g_target[USER_NICK_LEN];   /* 私聊对象，空串 = 不在私聊 */
static char g_room[CHAT_ROOM_NAME_LEN];/* 当前所在群，空串 = 不在群里 */

/* 空窗口时那句引导语的对象指针，一有消息进来就删掉 */
static lv_obj_t *g_empty_hint;

/*
 * 软键盘现在服务于谁：输入框 g_ta，还是群聊面板里的 g_gp_ta。
 * 输入法只有一个实例，键盘上的"完成"到底该收哪个输入框的焦点，
 * 只能靠这个归属指针判断 —— 这也是单输入法多输入框的常规做法。
 */
static lv_obj_t *g_kb_owner;

/*
 * 键盘当前是不是弹着的。
 *
 * 为什么需要这个状态：点"完成"收键盘后，输入框的焦点已经没了，
 * 但 indev 的 last_pressed 还指着同一个输入框，再点它不会重新发
 * FOCUSED（见 lv_indev.c 的 indev_click_focus，同一个对象直接 return）。
 * 所以点输入框时要靠这个标志判断"要不要手动补一次 FOCUSED"。
 */
static bool g_kb_visible;

/* ==================== 输入 / 发送 ==================== */

static void gp_do_create(void);

static void send_current_text(void)
{
    const char *txt;
    bool ok;

    if (g_ta == NULL)
        return;

    txt = lv_textarea_get_text(g_ta);
    if (txt == NULL || txt[0] == '\0')
        return;

    /*
     * 只有两个发送去向，优先级：所在群 > 私聊对象。
     *
     * 公共大厅已经取消：一条消息必须有明确的接收者，否则"发给所有人"
     * 只会变成刷屏。没选会话时直接提示去选，而不是偷偷发到一个大厅里。
     *
     * 返回值必须检查：离线时消息根本发不出去，
     * 这里要给用户一句明确的"发送失败"，并且把文字留在输入框里，
     * 不然用户会以为发出去了，或者得重新打一遍。
     */
    if (g_room[0] != '\0')
        ok = chat_client_group_send(g_room, txt);
    else if (g_target[0] != '\0')
        ok = chat_client_send_private(g_target, txt);
    else {
        chat_page_add_message("先选一个联系人或群，再发消息");
        return;
    }

    if (!ok) {
        chat_page_add_message("发送失败：未连接服务器");
        return;
    }

    lv_textarea_set_text(g_ta, "");
}

/*
 * 键盘弹出/收起时，把页面根容器的高度改一改。
 *
 * 为什么改高度而不是挪坐标？
 *   root 是 LV_FLEX_FLOW_COLUMN 竖排布局，高度一变，flex 引擎会自动
 *   重新分配空间：列表 flex_grow=1 会自动缩小，底部输入区自动被顶到
 *   键盘上方。手算坐标在分辨率变化时就废了，让 flex 算才是正解。
 */
static void kb_show(bool show)
{
    if (g_kb == NULL || g_root == NULL)
        return;

    if (show) {
        /*
         * 不能简单地写 "高度减 KB_HEIGHT"：
         * 输入法面板是挂在系统层上的，它盖住的是"屏幕底部"那一块，
         * 而聊天页只占"顶栏之下、标签栏之上"，
         * 页面底边本来就比屏幕底边高了 TAB_BAR_H。
         * 直接减键盘高度会让输入区多让出标签栏那一段，
         * 表现就是输入框悬在键盘上方留一条空档。
         *
         * 正确算法：算出输入法顶边在屏幕上的绝对 y，再看页面根容器
         * 的绝对 y，两者之差就是页面真正还剩多少可见高度。
         */
        lv_area_t a;
        int kb_top;
        int need;

        lv_obj_get_coords(g_root, &a);
        kb_top = lv_disp_get_ver_res(NULL) - pinyin_ime_total_height(g_kb);
        need   = kb_top - a.y1;

        /* 屏幕太矮/键盘太高时别算出负数，退回按固定高度让位 */
        if (need < 120 || need > g_page_h)
            need = g_page_h - pinyin_ime_total_height(g_kb);

        pinyin_ime_show(g_kb, true);
        lv_obj_set_height(g_root, need);
    } else {
        pinyin_ime_show(g_kb, false);
        lv_obj_set_height(g_root, g_page_h);
    }

    lv_obj_update_layout(g_root);

    /* 布局变了，把列表重新贴到底部，免得看到半截旧内容 */
    if (g_list != NULL)
        lv_obj_scroll_to_y(g_list, LV_COORD_MAX, LV_ANIM_OFF);

    g_kb_visible = show;
}

/* 弹键盘并把它绑到 owner 这个输入框（焦点回调与重新点开共用） */
static void kb_open(lv_obj_t *owner)
{
    if (owner == NULL || g_kb == NULL)
        return;

    g_kb_owner = owner;
    pinyin_ime_set_textarea(g_kb, owner);
    kb_show(true);
}

/*
 * 输入法面板上按"完成"时回调。
 *
 * 按 iOS 的规则来：键面文字和按键动作必须一致。
 *   键面写"发送" -> 按下就发出去（iOS 聊天 App 的 returnKeyType = .send）
 *   键面写"完成" -> 按下只 resign（收键盘），不提交任何东西
 * 本工程键盘上这个键是"完成"，所以这里只收键盘：
 *   发消息点输入框旁边的"发送"，建群点面板里的"建群"。
 * 一个动作只有一个入口，不会出现"点完成到底发没发"的歧义。
 *
 * 收键盘时顺手给输入框发一个 DEFOCUSED，等同于 iOS 的 resign
 * first responder：光标停止闪烁，输入框看起来就是"退出编辑"。
 */
static void ime_ready_cb(void *user)
{
    (void)user;

    if (g_kb_owner != NULL)
        lv_event_send(g_kb_owner, LV_EVENT_DEFOCUSED, NULL);

    kb_show(false);
}

static void ta_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_FOCUSED) {
        kb_open(g_ta);
    } else if (code == LV_EVENT_CLICKED) {
        /*
         * 点"完成"收键盘后焦点已经没了，但 indev 的 last_pressed 还指着
         * 这个输入框，再点它不会重新发 FOCUSED。这里补一条：键盘不在
         * 就手动把 FOCUSED 走一遍，等价于"重新进入编辑"。
         */
        if (!g_kb_visible)
            lv_event_send(g_ta, LV_EVENT_FOCUSED, NULL);
    } else if (code == LV_EVENT_DEFOCUSED) {
        /* 焦点跑到群聊面板的输入框时别收键盘，那边还要用 */
        if (g_kb_owner == g_ta || g_kb_owner == NULL)
            kb_show(false);
    }
}

static void send_btn_cb(lv_event_t *e)
{
    (void)e;
    send_current_text();
}

static void exit_private_cb(lv_event_t *e)
{
    (void)e;

    /* 退出会话要同时退出私聊和群聊，两个状态各清一个 */
    chat_page_set_target(NULL);
    chat_page_set_room(NULL);
}

/*
 * 退群。和"退出会话"是两件事：
 *   退出会话只是把界面切回去，人还在群里；
 *   退群是真的离开这个群，服务器会把他从成员表里摘掉并落盘。
 *   所以这两个按钮必须分开，不能共用一个回调。
 */
static void leave_room_cb(lv_event_t *e)
{
    char room[CHAT_ROOM_NAME_LEN];
    char buf[64];

    (void)e;

    if (g_room[0] == '\0')
        return;

    /* 先把群名抄下来：下面 set_room(NULL) 会把 g_room 清空 */
    snprintf(room, sizeof(room), "%s", g_room);

    if (!chat_client_group_leave(room)) {
        chat_page_add_message("退群失败：未连接服务器");
        return;
    }

    /*
     * 本地缓存也删掉。
     *
     * 服务器马上会推一份新的群列表过来，理论上也会覆盖掉；
     * 但这里先删是为了"点了就有反应"——不等网络往返，界面立刻干净。
     * 万一服务器那边失败了，下一次群列表推送会把它加回来，不会丢。
     */
    group_cache_remove(room);

    chat_page_set_room(NULL);

    snprintf(buf, sizeof(buf), "已退出群聊 %s", room);
    chat_page_add_message(buf);
    chat_page_refresh_groups();
}

/* ==================== 群聊面板 ==================== */

/*
 * 面板挂在 lv_layer_top() 上，而不是聊天页里。
 * 原因：聊天页是竖向 flex，面板塞进去会参与布局，
 * 展开/收起时把消息列表挤得乱跳；挂顶层就是纯粹覆盖，互不干扰。
 */

static void gp_close(void);

static void gp_pick_cb(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target(e);
    const char *room = (const char *)lv_obj_get_user_data(btn);

    /* 面板里只剩真实的群，没有群名的按钮不该存在 */
    if (room == NULL) {
        gp_close();
        return;
    }

    /* 先让服务器把你加进群，再切过去；离线就别切，切了也发不出去 */
    if (!chat_client_group_join(room)) {
        chat_page_add_message("加入失败：未连接服务器");
        return;
    }

    chat_page_set_room(room);
    chat_page_add_message("已进入群聊");
    gp_close();
}

/* 新建群：面板里点"建群"，或者键盘上直接按"完成"都走这里 */
static void gp_do_create(void)
{
    char name[CHAT_ROOM_NAME_LEN];
    const char *txt;

    if (g_gp_ta == NULL)
        return;

    txt = lv_textarea_get_text(g_gp_ta);
    if (txt == NULL || txt[0] == '\0')
        return;

    snprintf(name, sizeof(name), "%s", txt);

    if (!chat_client_group_create(name)) {
        chat_page_add_message("建群失败：未连接服务器");
        return;
    }

    lv_textarea_set_text(g_gp_ta, "");
    chat_page_set_room(name);
    chat_page_add_message("已创建并进入群聊");

    if (g_kb_owner == g_gp_ta) {
        kb_show(false);
        g_kb_owner = g_ta;
        pinyin_ime_set_textarea(g_kb, g_ta);
    }

    gp_close();
}

static void gp_create_btn_cb(lv_event_t *e)
{
    (void)e;
    gp_do_create();
}

static void gp_ta_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_FOCUSED) {
        kb_open(g_gp_ta);
    } else if (code == LV_EVENT_CLICKED) {
        /* 同 ta_event_cb：键盘被"完成"收掉后再点输入框，要手动补 FOCUSED */
        if (!g_kb_visible)
            lv_event_send(g_gp_ta, LV_EVENT_FOCUSED, NULL);
    }
}

static void gp_bg_cb(lv_event_t *e)
{
    (void)e;
    gp_close();
}

/*
 * 建一个"可点进去的群"按钮。
 * stale=true 表示这条来自本地缓存、服务器还没确认，
 * 就画成灰字并在名字后面标"缓存"——用户得知道它可能已经失效了。
 */
static void gp_add_room_btn(const char *name, int member_cnt, bool stale)
{
    lv_obj_t *btn;
    lv_obj_t *lbl;
    char text[64];

    btn = lv_btn_create(g_gp_list);
    lv_obj_set_size(btn, LV_PCT(100), 34);
    lv_obj_set_style_bg_color(btn, COLOR_CARD, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, COLOR_LINE, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    /*
     * user_data 存的是缓存里那条记录的 name 地址。
     * 缓存是静态数组，地址稳定，回调里取出来直接能用；
     * 比"回调里按按钮文字反查"可靠得多（文字里还拼了人数）。
     */
    lv_obj_set_user_data(btn, (void *)name);
    lv_obj_add_event_cb(btn, gp_pick_cb, LV_EVENT_CLICKED, NULL);

    /* 群名后面挂人数：光看名字完全不知道这群里有没有人 */
    if (stale)
        snprintf(text, sizeof(text), "%s（%d人·缓存）", name, member_cnt);
    else if (member_cnt > 0)
        snprintf(text, sizeof(text), "%s（%d人）", name, member_cnt);
    else
        snprintf(text, sizeof(text), "%s", name);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, stale ? COLOR_TEXT_DIM : COLOR_TEXT, 0);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
}

/* 重建"可进入的群"列表，数据来自群缓存（大厅已取消，不再有那一条） */
static void gp_refresh(void)
{
    lv_obj_t *lbl;
    int cnt;
    int i;

    if (g_gp_list == NULL)
        return;

    lv_obj_clean(g_gp_list);

    cnt = group_cache_count();

    for (i = 0; i < cnt; i++) {
        const chat_group_t *g = group_cache_at(i);

        if (g == NULL)
            continue;

        gp_add_room_btn(g->name, g->member_cnt, !g->confirmed);
    }

    if (cnt == 0) {
        lbl = lv_label_create(g_gp_list);
        lv_obj_add_style(lbl, &st_cn, 0);
        lv_obj_set_style_text_color(lbl, COLOR_TEXT_DIM, 0);
        lv_label_set_text(lbl, "还没有群，下面新建一个");
    }
}

static void gp_build(void)
{
    lv_obj_t *bg;
    lv_obj_t *row;
    lv_obj_t *lbl;
    lv_obj_t *btn;
    lv_obj_t *btn_lbl;

    if (g_gp != NULL)
        return;

    bg = lv_obj_create(lv_layer_top());
    g_gp = bg;
    lv_obj_set_size(bg, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(bg, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(bg, LV_OPA_40, 0);
    lv_obj_set_style_border_width(bg, 0, 0);
    lv_obj_set_style_pad_all(bg, 0, 0);
    lv_obj_clear_flag(bg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(bg, gp_bg_cb, LV_EVENT_CLICKED, NULL);

    g_gp_card = lv_obj_create(bg);
    lv_obj_set_size(g_gp_card, 720, LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(g_gp_card, 240, 0);
    lv_obj_align(g_gp_card, LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_set_style_bg_color(g_gp_card, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_gp_card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_gp_card, 18, 0);
    lv_obj_set_style_border_width(g_gp_card, 1, 0);
    lv_obj_set_style_border_color(g_gp_card, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(g_gp_card, 14, 0);
    lv_obj_set_style_pad_row(g_gp_card, 8, 0);
    lv_obj_set_flex_flow(g_gp_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_gp_card, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(g_gp_card, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_gp_card, LV_SCROLLBAR_MODE_AUTO);

    lbl = lv_label_create(g_gp_card);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT, 0);
    lv_label_set_text(lbl, "群聊：点一个进入");

    g_gp_list = lv_obj_create(g_gp_card);
    lv_obj_set_width(g_gp_list, LV_PCT(100));
    lv_obj_set_height(g_gp_list, 120);
    lv_obj_set_style_bg_opa(g_gp_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_gp_list, 0, 0);
    lv_obj_set_style_pad_all(g_gp_list, 0, 0);
    lv_obj_set_style_pad_row(g_gp_list, 6, 0);
    lv_obj_set_flex_flow(g_gp_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_gp_list, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(g_gp_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_gp_list, LV_SCROLLBAR_MODE_AUTO);

    row = lv_obj_create(g_gp_card);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, 40);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    g_gp_ta = lv_textarea_create(row);
    lv_obj_set_height(g_gp_ta, 38);
    lv_obj_set_flex_grow(g_gp_ta, 1);
    lv_textarea_set_one_line(g_gp_ta, true);
    lv_textarea_set_placeholder_text(g_gp_ta, "新群名，如：工作群");
    lv_obj_add_style(g_gp_ta, &st_cn, 0);
    lv_obj_set_style_bg_color(g_gp_ta, COLOR_CARD, 0);
    lv_obj_set_style_radius(g_gp_ta, 10, 0);
    lv_obj_set_style_border_width(g_gp_ta, 1, 0);
    lv_obj_set_style_border_color(g_gp_ta, COLOR_LINE, 0);
    lv_obj_add_event_cb(g_gp_ta, gp_ta_cb, LV_EVENT_FOCUSED, NULL);

    btn = lv_btn_create(row);
    lv_obj_set_size(btn, 88, 38);
    lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(btn, 10, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, gp_create_btn_cb, LV_EVENT_CLICKED, NULL);

    btn_lbl = lv_label_create(btn);
    lv_obj_add_style(btn_lbl, &st_cn, 0);
    lv_obj_set_style_text_color(btn_lbl, lv_color_white(), 0);
    lv_label_set_text(btn_lbl, "建群");
    lv_obj_center(btn_lbl);

    lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);
}

static void gp_open(void)
{
    gp_build();

    if (g_gp == NULL)
        return;

    gp_refresh();
    lv_obj_clear_flag(g_gp, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(g_gp);

    /* 打开时顺手刷一下群列表，别的客户端可能刚建了群 */
    chat_client_group_list();
}

static void gp_close(void)
{
    if (g_gp == NULL)
        return;

    lv_obj_add_flag(g_gp, LV_OBJ_FLAG_HIDDEN);

    /* 键盘如果是被面板的输入框占着的，跟着一起收，并把归属还给聊天输入框 */
    if (g_kb_owner == g_gp_ta) {
        kb_show(false);
        g_kb_owner = g_ta;
        pinyin_ime_set_textarea(g_kb, g_ta);
    }
}

static void room_btn_cb(lv_event_t *e)
{
    (void)e;
    gp_open();
}

/* ==================== 消息渲染 ==================== */

/*
 * 空窗口的引导语只该在"真的没内容"时出现。
 * 一有消息进来就删掉它，否则它会一直挂在列表顶上，看着像一条假消息。
 *
 * 注意 g_empty_hint 可能已经被 lv_obj_clean 连带删掉了（换会话时清屏），
 * 所以那边清完必须把它置 NULL，否则这里就是对已释放对象的二次删除。
 */
static void clear_empty_hint(void)
{
    if (g_empty_hint == NULL)
        return;

    lv_obj_del(g_empty_hint);
    g_empty_hint = NULL;
}

/* 系统提示：居中灰字，不套气泡。返回控件指针，方便调用方记住它 */
static lv_obj_t *add_system_line(const char *text)
{
    lv_obj_t *lbl;

    clear_empty_hint();

    if (g_list == NULL || text == NULL)
        return NULL;

    lbl = lv_label_create(g_list);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT_DIM, 0);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(lbl, text);
    return lbl;
}

/*
 * 一条聊天消息：整行容器里放 [头像][气泡]。
 * mine=true 时容器右对齐，并且把头像放到气泡右边 —— 这就是微信那套布局。
 * 用"整行容器 + flex 对齐"而不是给气泡单独设坐标，是因为列表宽度
 * 会随分辨率变化，靠 flex 算才不用改代码。
 *
 * tm 是 "HH:MM"，可为 NULL（那就只显示名字）。
 * 加了时间之后历史记录才有意义 —— 不然隔天再看，一堆气泡分不清先后。
 */
static void add_chat_line(const char *from, const char *text, lv_color_t bg,
                          bool mine, const char *tm)
{
    lv_obj_t *row;
    lv_obj_t *bubble;
    lv_obj_t *name_lbl;
    lv_obj_t *lbl;
    int max_w;
    char name[64];

    /* 标点转换缓冲放 static，避开 -Wstack-usage=2048；只在主线程用 */
    static char s_conv[CHAT_MSG_LEN];

    clear_empty_hint();

    if (g_list == NULL || text == NULL)
        return;

    /* 字库子集不含全角标点，显示前降级成半角，否则对方发来的"，"会不画 */
    chat_punct_halfwidth(text, s_conv, sizeof(s_conv));
    text = s_conv;

    if (tm != NULL && tm[0] != '\0')
        snprintf(name, sizeof(name), "%s  %s", from, tm);
    else
        snprintf(name, sizeof(name), "%s", from);

    max_w = (int)(lv_obj_get_width(g_list) * 0.72) - AVATAR_SIZE - 12;
    if (max_w < 80)
        max_w = 80;

    row = lv_obj_create(g_list);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row,
                          mine ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    /* 右对齐时头像在气泡右边，所以先建气泡再建头像 */
    if (!mine) {
        const roster_user_t *u = roster_find(from);
        chat_avatar_create(row, AVATAR_SIZE, from, (u != NULL) ? u->color : 0x3A7BD5);
    }

    bubble = lv_obj_create(row);
    lv_obj_add_style(bubble, &st_bubble, 0);
    lv_obj_set_style_bg_color(bubble, bg, 0);
    lv_obj_set_width(bubble, LV_SIZE_CONTENT);
    lv_obj_set_height(bubble, LV_SIZE_CONTENT);
    lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(bubble, 4, 0);

    name_lbl = lv_label_create(bubble);
    lv_obj_add_style(name_lbl, &st_name, 0);
    lv_obj_set_style_text_color(name_lbl, COLOR_TEXT_DIM, 0);
    lv_label_set_text(name_lbl, name);

    lbl = lv_label_create(bubble);
    lv_obj_add_style(lbl, &st_cn, 0);
    lv_obj_set_style_text_color(lbl, COLOR_TEXT, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_width(lbl, max_w, 0);
    lv_label_set_text(lbl, text);

    if (mine) {
        const chat_profile_t *me = chat_user_get();
        chat_avatar_create(row, AVATAR_SIZE, me->nick, me->color);
    }

    /* 先把布局算出来，再滚到底；否则滚的是旧内容高度 */
    lv_obj_update_layout(g_list);
    lv_obj_scroll_to_y(g_list, LV_COORD_MAX, LV_ANIM_OFF);
}

/* ==================== 对外接口 ==================== */

/* 当前时间 "HH:MM"。失败时给空串，界面就只显示名字 */
static void now_hm(char *out, int out_len)
{
    time_t t = time(NULL);
    struct tm *lt = localtime(&t);

    if (lt == NULL) {
        out[0] = '\0';
        return;
    }

    strftime(out, (size_t)out_len, "%H:%M", lt);
}

/*
 * 这条消息属于当前正在看的会话吗？
 *
 * 三种会话各自独立成窗，靠的就是这个判断：不属于当前窗口的消息只入库、
 * 不上屏。以前所有消息都往同一个列表里塞，群聊的话会跑到私聊窗口里，
 * 用户以为发错人了。
 */
static bool in_current_view(chat_kind_t kind, const char *target)
{
    switch (kind) {
    case CHAT_KIND_ROOM:
        return (target != NULL && g_room[0] != '\0' &&
                strcmp(g_room, target) == 0);

    case CHAT_KIND_PRIVATE:
        return (target != NULL && g_target[0] != '\0' &&
                strcmp(g_target, target) == 0);

    case CHAT_KIND_LOBBY:
    default:
        /*
         * 公共大厅已取消：没有会话时窗口只显示"去选一个联系人"的引导，
         * 不该把历史上那些没有接收者的公共消息翻出来。
         */
        return false;
    }
}

/*
 * 换会话后重建消息列表：清空控件，再把属于当前会话的历史画回来。
 *
 * 过滤规则交给 chat_history 那边实现（它手里有每条记录的 kind/target），
 * 这里只负责"清屏 + 重放"。两边各写一份过滤判断，早晚会写岔。
 */
void chat_page_reload_view(void)
{
    bool has_session;

    if (g_list == NULL)
        return;

    /*
     * lv_obj_clean 会把列表里的子控件全删掉，包括那句引导语，
     * 所以指针必须先置空，否则后面 clear_empty_hint 会二次释放。
     */
    lv_obj_clean(g_list);
    g_empty_hint = NULL;

    chat_history_replay();

    /*
     * 没有任何会话时列表是空的。空着一个大框会让人以为界面坏了，
     * 所以补一句引导语，告诉用户去哪开始聊。
     *
     * 顺序很重要：先重放历史，再判断要不要提示 —— 反过来就成了
     * "历史已经画出来了，下面还多贴一条引导"，看着像两条消息打架。
     */
    has_session = (g_room[0] != '\0' || g_target[0] != '\0');

    if (!has_session)
        g_empty_hint = add_system_line("从联系人页选一个好友或群，开始聊天");
}

void chat_page_add_message(const char *text)
{
    char buf[300];

    if (text == NULL || text[0] == '\0')
        return;

    if (strncmp(text, "***", 3) == 0)
        snprintf(buf, sizeof(buf), "%s", text);
    else
        snprintf(buf, sizeof(buf), "*** %s ***", text);

    /* 系统提示不入库：重启后重放"xxx 加入聊天室"只会误导人 */
    add_system_line(buf);
}

void chat_page_add_group_msg(const char *from, const char *text)
{
    char tm[8];
    bool mine;

    if (from == NULL)
        from = "?";

    mine = (strcmp(from, chat_client_my_nick()) == 0);

    /* 先记账：不在当前会话里就不上屏，但历史一定要留下 */
    chat_history_record(CHAT_KIND_LOBBY, NULL, from, text, mine);

    if (!in_current_view(CHAT_KIND_LOBBY, NULL))
        return;

    now_hm(tm, sizeof(tm));
    add_chat_line(mine ? "我" : from, text,
                  mine ? COLOR_BUBBLE_ME : COLOR_BUBBLE, mine, tm);
}

void chat_page_add_private_msg(const char *from, const char *to,
                               const char *text, bool mine)
{
    char label[64];
    char tm[8];
    const char *peer;

    if (from == NULL)
        from = "?";

    now_hm(tm, sizeof(tm));

    /* 私聊的"目标"统一记成对方昵称，不管是我发的还是收到的 */
    peer = mine ? ((to != NULL) ? to : "?") : from;
    chat_history_record(CHAT_KIND_PRIVATE, peer, from, text, mine);

    if (!in_current_view(CHAT_KIND_PRIVATE, peer))
        return;

    if (mine) {
        snprintf(label, sizeof(label), "我 -> %s", peer);
        add_chat_line(label, text, COLOR_BUBBLE_ME, true, tm);
    } else {
        snprintf(label, sizeof(label), "[私聊] %s", from);
        add_chat_line(label, text, COLOR_BUBBLE_PM, false, tm);
    }
}

void chat_page_add_room_msg(const char *room, const char *from,
                            const char *text)
{
    char label[64];
    char tm[8];
    bool mine;

    if (from == NULL)
        from = "?";
    if (room == NULL)
        room = "?";

    mine = (strcmp(from, chat_client_my_nick()) == 0);

    /* 先入库，再看要不要上屏：别的群的消息不该出现在当前群窗口里 */
    chat_history_record(CHAT_KIND_ROOM, room, from, text, mine);

    if (!in_current_view(CHAT_KIND_ROOM, room))
        return;

    /*
     * 群名照样写在气泡抬头里：
     * 万一同一个群名有重名、或者历史回放时来源被抹掉，
     * 抬头里的群名就是最后一道可读性保障。
     */
    snprintf(label, sizeof(label), "[%s] %s", room, mine ? "我" : from);

    now_hm(tm, sizeof(tm));
    add_chat_line(label, text, mine ? COLOR_BUBBLE_ME : COLOR_BUBBLE, mine, tm);
}

/*
 * 历史回放：只画，不判断归属、不记盘。
 * 三种会话的抬头和配色必须和上面三个 add_* 完全一致，
 * 否则重启前后同一条消息会长得不一样，用户会以为数据错了。
 */
void chat_page_add_replay_msg(chat_kind_t kind, const char *target,
                              const char *from, const char *text,
                              bool mine, const char *time)
{
    char label[64];

    if (from == NULL)
        from = "?";
    if (target == NULL)
        target = "";

    switch (kind) {
    case CHAT_KIND_ROOM:
        snprintf(label, sizeof(label), "[%s] %s", target, mine ? "我" : from);
        add_chat_line(label, text, mine ? COLOR_BUBBLE_ME : COLOR_BUBBLE,
                      mine, time);
        break;

    case CHAT_KIND_PRIVATE:
        if (mine)
            snprintf(label, sizeof(label), "我 -> %s", target);
        else
            snprintf(label, sizeof(label), "[私聊] %s", from);
        add_chat_line(label, text,
                      mine ? COLOR_BUBBLE_ME : COLOR_BUBBLE_PM, mine, time);
        break;

    case CHAT_KIND_LOBBY:
    default:
        /* 大厅已取消：这类消息没有接收者，也不该再有入口产生它 */
        break;
    }
}

void chat_page_set_status(const char *text)
{
    if (g_status != NULL && text != NULL)
        lv_label_set_text(g_status, text);
}

const char *chat_page_get_target(void)
{
    return (g_target[0] != '\0') ? g_target : NULL;
}

const char *chat_page_get_room(void)
{
    return (g_room[0] != '\0') ? g_room : NULL;
}

void chat_page_scroll_to_bottom(void)
{
    if (g_list == NULL)
        return;

    /*
     * 必须先强制算一遍布局。
     * 刚添加的容器如果还没算过，lv_obj_get_content_height() 拿到的是旧值，
     * 滚到 LV_COORD_MAX 会被 clamp 到那个旧高度 —— 表现就是"滚了一点但没到底"。
     */
    lv_obj_update_layout(g_list);
    lv_obj_scroll_to_y(g_list, LV_COORD_MAX, LV_ANIM_OFF);
}

/*
 * 标题和"退出会话"按钮的显示状态由 target / room 两个状态共同决定，
 * 所以抽成一个函数，任何一处状态变化都只调它，避免两处各写一份
 * 判断逻辑、早晚写岔。
 */
static void update_title(void)
{
    char buf[64];
    bool active = (g_target[0] != '\0' || g_room[0] != '\0');

    if (g_title != NULL) {
        if (g_target[0] != '\0')
            snprintf(buf, sizeof(buf), "私聊 %s", g_target);
        else if (g_room[0] != '\0')
            snprintf(buf, sizeof(buf), "群：%s", g_room);
        else
            snprintf(buf, sizeof(buf), "聊天室");

        lv_label_set_text(g_title, buf);
    }

    if (g_exit_btn != NULL) {
        if (active)
            lv_obj_clear_flag(g_exit_btn, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(g_exit_btn, LV_OBJ_FLAG_HIDDEN);
    }

    /*
     * "退群"只在群里出现：私聊对象是个人，没有"退"这个概念，
     * 没进群的时候也没有"退"的对象，显示出来只会让人误点。
     */
    if (g_leave_btn != NULL) {
        if (g_room[0] != '\0')
            lv_obj_clear_flag(g_leave_btn, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_add_flag(g_leave_btn, LV_OBJ_FLAG_HIDDEN);
    }
}

void chat_page_set_target(const char *nick)
{
    if (nick == NULL || nick[0] == '\0') {
        g_target[0] = '\0';
    } else {
        snprintf(g_target, sizeof(g_target), "%s", nick);

        /*
         * 切到私聊就等于离开群会话视图。
         *
         * 这和 set_room 里"进群清私聊"是同一件事的两面：发送时按
         * "群 > 私聊"挑去向，两个变量同时有值就会出现
         * "标题写着私聊、话却发进群里"。
         *
         * 只清视图，不调 chat_client_group_leave —— 人还在群里，
         * 只是不在群里说话了。点个私聊就被退群是不能接受的语义。
         */
        g_room[0] = '\0';
    }

    update_title();

    /* 会话换了，列表也要换：别人的消息不能留在当前窗口里 */
    chat_page_reload_view();
}

void chat_page_set_room(const char *name)
{
    char buf[64];

    if (name == NULL || name[0] == '\0') {
        g_room[0] = '\0';
        update_title();
        chat_page_reload_view();
        return;
    }

    if (strcmp(g_room, name) == 0)
        return;     /* 已经在里面了，别刷屏 */

    snprintf(g_room, sizeof(g_room), "%s", name);

    /* 进群就意味着不再是私聊状态，否则发送优先级会打架 */
    g_target[0] = '\0';
    update_title();

    chat_page_reload_view();

    snprintf(buf, sizeof(buf), "已进入群聊 %s", g_room);
    chat_page_add_message(buf);
}

void chat_page_refresh_groups(void)
{
    /*
     * 面板没建过就什么都不用刷：gp_build 时会按缓存重画一遍。
     * 这是懒建浮层的通用做法 —— 不打开就不占对象。
     */
    if (g_gp != NULL)
        gp_refresh();
}

/* ==================== 构建界面 ==================== */

void chat_page_build(lv_obj_t *parent)
{
    int w;
    int h;
    lv_obj_t *root;
    lv_obj_t *top;
    lv_obj_t *bottom;
    lv_obj_t *btn;
    lv_obj_t *btn_lbl;

    if (parent == NULL)
        return;

    w = lv_obj_get_width(parent);
    h = lv_obj_get_height(parent);
    if (w <= 0)
        w = lv_disp_get_hor_res(NULL);
    if (h <= 0)
        h = lv_disp_get_ver_res(NULL);

    /* 样式：中文字体带 fallback，气泡是圆角浅色块 */
    s_font_cn = SourceHanSansCN_Light_14;
    s_font_cn.fallback = &lv_font_montserrat_14;

    lv_style_init(&st_cn);
    lv_style_set_text_font(&st_cn, &s_font_cn);

    lv_style_init(&st_name);
    lv_style_set_text_font(&st_name, &s_font_cn);

    lv_style_init(&st_bubble);
    lv_style_set_bg_color(&st_bubble, COLOR_BUBBLE);
    lv_style_set_bg_opa(&st_bubble, LV_OPA_COVER);
    lv_style_set_radius(&st_bubble, 14);
    lv_style_set_border_width(&st_bubble, 0);
    lv_style_set_pad_all(&st_bubble, 10);

    /* 根容器：竖排 顶部 / 列表 / 输入区 */
    root = lv_obj_create(parent);
    lv_obj_set_size(root, w, h);
    g_root = root;
    g_page_h = h;
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 16, 0);
    lv_obj_set_style_pad_row(root, 12, 0);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(root, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    /* ---- 顶部状态行 ---- */
    top = lv_obj_create(root);
    lv_obj_set_width(top, LV_PCT(100));
    lv_obj_set_height(top, 32);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_clear_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(top, 10, 0);

    g_title = lv_label_create(top);
    lv_obj_add_style(g_title, &st_cn, 0);
    lv_obj_set_style_text_color(g_title, COLOR_TEXT, 0);
    lv_label_set_text(g_title, "聊天室");

    /* "退出会话"按钮：私聊或群聊状态下出现，点一下两个状态一起退出 */
    g_exit_btn = lv_btn_create(top);
    lv_obj_set_size(g_exit_btn, 56, 26);
    lv_obj_set_style_bg_color(g_exit_btn, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_exit_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_exit_btn, 10, 0);
    lv_obj_set_style_border_width(g_exit_btn, 1, 0);
    lv_obj_set_style_border_color(g_exit_btn, COLOR_LINE, 0);
    lv_obj_set_style_shadow_width(g_exit_btn, 0, 0);
    lv_obj_add_event_cb(g_exit_btn, exit_private_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(g_exit_btn, LV_OBJ_FLAG_HIDDEN);

    btn_lbl = lv_label_create(g_exit_btn);
    lv_obj_add_style(btn_lbl, &st_cn, 0);
    lv_obj_set_style_text_color(btn_lbl, COLOR_ACCENT, 0);
    lv_label_set_text(btn_lbl, "退出");
    lv_obj_center(btn_lbl);

    /* "退群"按钮：只在群聊时出现，点一下真的离开这个群 */
    g_leave_btn = lv_btn_create(top);
    lv_obj_set_size(g_leave_btn, 56, 26);
    lv_obj_set_style_bg_color(g_leave_btn, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_leave_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_leave_btn, 10, 0);
    lv_obj_set_style_border_width(g_leave_btn, 1, 0);
    lv_obj_set_style_border_color(g_leave_btn, COLOR_LINE, 0);
    lv_obj_set_style_shadow_width(g_leave_btn, 0, 0);
    lv_obj_add_event_cb(g_leave_btn, leave_room_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(g_leave_btn, LV_OBJ_FLAG_HIDDEN);

    btn_lbl = lv_label_create(g_leave_btn);
    lv_obj_add_style(btn_lbl, &st_cn, 0);
    lv_obj_set_style_text_color(btn_lbl, COLOR_ACCENT, 0);
    lv_label_set_text(btn_lbl, "退群");
    lv_obj_center(btn_lbl);

    /* "群组"按钮：常驻，点开群聊面板（选群 / 建群） */
    g_room_btn = lv_btn_create(top);
    lv_obj_set_size(g_room_btn, 64, 26);
    lv_obj_set_style_bg_color(g_room_btn, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_room_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_room_btn, 10, 0);
    lv_obj_set_style_border_width(g_room_btn, 1, 0);
    lv_obj_set_style_border_color(g_room_btn, COLOR_LINE, 0);
    lv_obj_set_style_shadow_width(g_room_btn, 0, 0);
    lv_obj_add_event_cb(g_room_btn, room_btn_cb, LV_EVENT_CLICKED, NULL);

    btn_lbl = lv_label_create(g_room_btn);
    lv_obj_add_style(btn_lbl, &st_cn, 0);
    lv_obj_set_style_text_color(btn_lbl, COLOR_TEXT, 0);
    lv_label_set_text(btn_lbl, "群组");
    lv_obj_center(btn_lbl);

    g_status = lv_label_create(top);
    lv_obj_add_style(g_status, &st_cn, 0);
    lv_obj_set_style_text_color(g_status, COLOR_TEXT_DIM, 0);
    lv_label_set_text(g_status, "未连接");
    lv_obj_set_flex_grow(g_status, 1);
    lv_obj_set_style_text_align(g_status, LV_TEXT_ALIGN_RIGHT, 0);

    /* ---- 中间消息列表（吃掉剩余高度，内部可竖向滚动） ---- */
    g_list = lv_obj_create(root);
    lv_obj_set_width(g_list, LV_PCT(100));
    lv_obj_set_flex_grow(g_list, 1);
    lv_obj_set_style_bg_color(g_list, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(g_list, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_list, 18, 0);
    lv_obj_set_style_border_width(g_list, 1, 0);
    lv_obj_set_style_border_color(g_list, COLOR_LINE, 0);
    lv_obj_set_style_pad_all(g_list, 12, 0);
    lv_obj_set_style_pad_row(g_list, 10, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_AUTO);

    /* ---- 底部输入区 ---- */
    bottom = lv_obj_create(root);
    lv_obj_set_width(bottom, LV_PCT(100));
    lv_obj_set_height(bottom, 52);
    lv_obj_set_style_bg_opa(bottom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bottom, 0, 0);
    lv_obj_set_style_pad_all(bottom, 0, 0);
    lv_obj_set_style_pad_column(bottom, 10, 0);
    lv_obj_clear_flag(bottom, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bottom, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bottom, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    g_ta = lv_textarea_create(bottom);
    lv_obj_set_height(g_ta, 44);
    lv_obj_set_flex_grow(g_ta, 1);
    lv_textarea_set_one_line(g_ta, true);
    lv_textarea_set_placeholder_text(g_ta, "说点什么...");
    lv_obj_add_style(g_ta, &st_cn, 0);
    lv_obj_set_style_bg_color(g_ta, COLOR_CARD, 0);
    lv_obj_set_style_radius(g_ta, 12, 0);
    lv_obj_set_style_border_width(g_ta, 1, 0);
    lv_obj_set_style_border_color(g_ta, COLOR_LINE, 0);
    lv_obj_add_event_cb(g_ta, ta_event_cb, LV_EVENT_ALL, NULL);

    btn = lv_btn_create(bottom);
    lv_obj_set_size(btn, 88, 44);
    lv_obj_set_style_bg_color(btn, COLOR_ACCENT, 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_add_event_cb(btn, send_btn_cb, LV_EVENT_CLICKED, NULL);

    btn_lbl = lv_label_create(btn);
    lv_obj_add_style(btn_lbl, &st_cn, 0);
    lv_obj_set_style_text_color(btn_lbl, lv_color_white(), 0);
    lv_label_set_text(btn_lbl, "发送");
    lv_obj_center(btn_lbl);

    /* ---- 拼音输入法：挂系统层，浮在所有东西上面，默认隐藏 ---- */
    g_kb_owner = g_ta;
    g_kb = pinyin_ime_create(lv_layer_sys(), w, KB_HEIGHT);
    pinyin_ime_set_textarea(g_kb, g_ta);
    pinyin_ime_set_ready_cb(g_kb, ime_ready_cb, NULL);
    pinyin_ime_show(g_kb, false);
}