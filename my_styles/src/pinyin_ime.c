/*
 * 极简拼音输入法面板实现（LVGL 8.2）
 *
 * 整体结构（自上而下三段）：
 *
 *   ┌──────────────────────────────────────────┐
 *   │ [拼音]  你 妮 尼 泥 拟                     │  候选条 44px，可横向滚动
 *   ├──────────────────────────────────────────┤
 *   │ q w e r t y u i o p                      │
 *   │  a s d f g h j k l                       │  按钮矩阵：只有字母/符号三行
 *   │   z x c v b n m 删                       │
 *   ├──────────────────────────────────────────┤
 *   │ [ 符 ]          [ 空格 ]         [完成]    │  底部功能键：三个独立按钮
 *   └──────────────────────────────────────────┘
 *
 * 为什么底部功能键不放进按钮矩阵：
 *   btnmatrix 靠"按钮编号"区分按键，编号是 map 里按行累加出来的，
 *   一旦行宽（每行几个键）和宽度比例有任何偏差，"符/空格/完成"就会拿到
 *   别的键的编号 —— 表现出来就是点空格变成完成、点符没反应这类错位。
 *   功能键只有三个、又各有独立样式（完成键要高亮），直接用三个 lv_btn
 *   承载，事件由各自的回调处理，彻底不依赖编号，问题面直接消失。
 *
 * 两页键盘：字母页打拼音，符号页（点"符"切换）直接插半角标点。
 * 标点走直接插入而不是进拼音缓冲，因为标点没有拼音，塞进缓冲没有意义。
 * 用半角不用全角，是因为本工程字库子集没收录全角标点那几个码位。
 *
 * 两种输入模式：中文（拼音上屏）/ 英文（字母直接进输入框）。
 * 底部"中/英"键切换，键面上显示的是"当前模式"：
 *   显示"中" = 现在在拼音模式，点一下变英文；显示"英" = 反过来。
 * 英文模式不需要候选，字母一律直接写 textarea，也不产生拼音缓冲 ——
 * 这样"打 abc 出 abc"，中间不会出现一个看不见的拼音串。
 *
 * 交互约定（和常见拼音输入法一致）：
 *   打字母   -> 中文模式只往拼音缓冲里加，不写输入框；英文模式直接写输入框
 *   点候选   -> 该候选整串写入输入框，缓冲清空
 *   空格     -> 缓冲非空时上屏"第一个候选"；缓冲为空时输入一个空格
 *   删       -> 缓冲非空删缓冲末尾字母；缓冲为空则删输入框一个字
 *   中/英    -> 切换输入模式（切走时清掉残留的拼音缓冲）
 *   完成     -> 先把未上屏的拼音提交掉，再回调给调用方（由它决定收键盘还是别的）
 */

#include "pinyin_ime.h"
#include "pinyin_dict.h"

#include <stdbool.h>
#include <string.h>

LV_FONT_DECLARE(SourceHanSansCN_Light_14);

#define BAR_H        44      /* 候选条高度 */
#define BOTTOM_H     54      /* 底部功能键行高度（符 / 空格 / 完成） */
#define PY_BUF_LEN   16      /* 拼音缓冲上限，最长拼音 "zhuang" 才 6 个字母 */
#define MAX_CAND     12      /* 候选条最多显示多少个 */

/*
 * 候选条的尺寸全部用绝对像素，一个百分比都不留。
 *
 * 原来 bar 用 LV_PCT(100)、cand_row 用 flex_grow，是一条
 * "父容器百分比 -> flex 剩余空间 -> 子项内容宽度" 的三层回溯链。
 * LVGL 8.2 这条链要跑好几趟布局才收敛，中间任意一趟读到的是 0，
 * 候选按钮就会挤成一堆。这里把每一层都算成常数，链直接断掉：
 *
 *   cand_row 宽 = 面板宽 - 左右内边距 - 拼音区宽 - 中间间距
 *
 * 面板宽是创建时传进来的 w，是个已知常数，所以下面这个表达式
 * 在创建那一刻就有确定的值，跟布局跑没跑完完全无关。
 */
#define BAR_PAD_H    8                          /* 候选条左右内边距 */
#define PY_LBL_W     56                         /* 左侧拼音区固定宽度 */
#define BAR_GAP      8                          /* 拼音区与候选区之间的间距 */
#define CAND_GAP     8                          /* 候选按钮之间的间距 */
#define CAND_BTN_H   34                         /* 候选按钮高度 */
#define CAND_ROW_H   (BAR_H - 6)                /* 候选区高度 */
#define CAND_MIN_W   56                         /* 候选按钮最小宽度（单字统一这个宽度） */

/*
 * 候选条布局调试开关。打开后每次刷新候选都会往 stdout 打一份真实坐标，
 * 用来确认"屏幕上看到的"和"代码算出来的"是否一致。定位完问题改成 0。
 */
#define IME_DEBUG    0
#if IME_DEBUG
#include <stdio.h>
#endif

#define C_BG         lv_color_hex(0xF2EEE7)
#define C_KEY        lv_color_hex(0xFFFFFF)
#define C_TEXT       lv_color_hex(0x2B2B2B)
#define C_DIM        lv_color_hex(0x8A8580)
#define C_ACCENT     lv_color_hex(0xC08A3E)

#define MAP_MAX      40      /* 一张按键表最多多少项（含 "\n" 和结尾 ""） */

struct pinyin_ime {
    lv_obj_t *cont;      /* 整个面板容器（候选条 + 键盘 + 功能键行） */
    lv_obj_t *py_lbl;    /* 左侧固定区，显示当前拼音串 */
    lv_obj_t *cand_row;  /* 右侧候选区，横向滚动 */
    lv_obj_t *kb;        /* 按钮矩阵键盘（只有字母/符号三行） */
    lv_obj_t *bottom;    /* 底部功能键行容器 */
    lv_obj_t *btn_mode;  /* 中 / 英 输入模式切换键 */
    lv_obj_t *btn_page;  /* 符 / ABC 换页键 */
    lv_obj_t *btn_space; /* 空格键 */
    lv_obj_t *btn_ok;    /* 完成键 */
    lv_obj_t *ta;        /* 目标输入框 */
    char      buf[PY_BUF_LEN];
    int       kb_h;
    int       page;      /* 0 = 字母页，1 = 符号页 */
    int       mode;      /* 0 = 中文（拼音），1 = 英文（直接上屏） */
    void    (*ready_cb)(void *user);
    void     *ready_user;

    /*
     * 每个实例自己一份按键表：btnmatrix 只保存指针，不复制字符串，
     * 所以不能共用一张 static 表，否则多实例会互相干扰。
     */
    const char *map_abc[MAP_MAX];
    const char *map_sym[MAP_MAX];
    char        ok_text[12];
};

/*
 * 键盘布局模板：10 / 9 / 8 个键。
 * "\n" 是换行标记（btnmatrix 会跳过它，不占按钮编号），末尾 "" 是结束标记。
 * 注意最后一行后面不能再跟 "\n"，否则 row_cnt 会多算一行，
 * 三行按键只铺满整个高度的 3/4。
 */
static const char *const k_abc_tpl[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
    "z", "x", "c", "v", "b", "n", "m", "删", ""
};

/*
 * 符号页只能用半角标点。
 * 原因：本工程的 SourceHanSansCN_Light_14 是 lv_font_conv 生成的字库子集，
 * cmap 只覆盖 32~126（ASCII）和 0x3400 以上的汉字区，
 * 全角标点所在的 U+3000 / U+FF00 / U+2000 三个区都没收。
 * 写 "，" 进去只会画出空白键位，所以这里统一用半角。
 *
 * 行数跟字母页保持一致（10 / 9 / 8），纯粹是为了视觉整齐：
 * 换页时键盘不会跳高度，手指不用重新找位置。
 */
static const char *const k_sym_tpl[] = {
    ",", ".", "?", "!", ";", ":", "'", "\"", "(", ")", "\n",
    "-", "/", "_", "@", "#", "%", "&", "*", "+", "\n",
    "=", "<", ">", "[", "]", "{", "}", "删", ""
};

/* 按键一律按"键面文字"分发，不再用编号：编号是 btnmatrix 内部
 * 按每行按钮数累加出来的，只要按键表有一个字写错位置，全部错位 */

static lv_style_t s_st_key;
static lv_style_t s_st_cand;
static bool       s_style_ready = false;

static void refresh_cands(pinyin_ime_t *ime);
static void cand_click_cb(lv_event_t *e);

/*
 * 把候选区里每个子对象的真实坐标打出来。
 *
 * 为什么要这个：屏幕上看到"挤成一团"有两种完全不同的原因 ——
 * 一是按钮真的叠在一起（x 间距小于按钮宽度），
 * 二是按钮没叠、但白底白框看不见边界。
 * 只看照片分不出是哪一种，只有坐标能分出来。
 */
static void cand_dump(pinyin_ime_t *ime)
{
#if IME_DEBUG
    int cnt;
    int i;

    if (ime->cand_row == NULL)
        return;

    /* 刚创建的子对象坐标还没算过，先强制走一遍布局再读，否则读到的全是 0 */
    lv_obj_update_layout(ime->cand_row);

    cnt = (int)lv_obj_get_child_cnt(ime->cand_row);
    printf("[IME] buf='%s' row_w=%d cnt=%d\n", ime->buf,
           (int)lv_obj_get_width(ime->cand_row), cnt);

    for (i = 0; i < cnt; i++) {
        lv_obj_t *c = lv_obj_get_child(ime->cand_row, i);
        lv_obj_t *l = lv_obj_get_child(c, 0);
        printf("[IME]   #%02d x=%4d w=%3d txt='%s'\n", i,
               (int)lv_obj_get_x(c), (int)lv_obj_get_width(c),
               l ? lv_label_get_text(l) : "?");
    }
    fflush(stdout);
#else
    (void)ime;
#endif
}

static void style_init(void)
{
    if (s_style_ready)
        return;

    lv_style_init(&s_st_key);
    lv_style_set_text_font(&s_st_key, &SourceHanSansCN_Light_14);
    lv_style_set_text_color(&s_st_key, C_TEXT);

    lv_style_init(&s_st_cand);
    lv_style_set_text_font(&s_st_cand, &SourceHanSansCN_Light_14);
    lv_style_set_text_color(&s_st_cand, C_TEXT);

    s_style_ready = true;
}

/* ==================== 上屏 ==================== */

static void commit(pinyin_ime_t *ime, const char *hz)
{
    if (ime->ta == NULL || hz == NULL || hz[0] == '\0')
        return;

    lv_textarea_add_text(ime->ta, hz);

    ime->buf[0] = '\0';
    refresh_cands(ime);
}

/* 取候选条最左边那个候选的文本，空格键上屏用 */
static const char *first_cand_text(pinyin_ime_t *ime)
{
    lv_obj_t *btn;
    lv_obj_t *lbl;

    if (ime->cand_row == NULL)
        return NULL;

    btn = lv_obj_get_child(ime->cand_row, 0);
    if (btn == NULL)
        return NULL;

    lbl = lv_obj_get_child(btn, 0);
    if (lbl == NULL)
        return NULL;

    return lv_label_get_text(lbl);
}

/* ==================== 候选条刷新 ==================== */

static lv_obj_t *cand_btn_create(pinyin_ime_t *ime, const char *hz,
                                 lv_coord_t *out_w)
{
    lv_obj_t *btn;
    lv_obj_t *lbl;
    lv_point_t txt_sz;
    lv_coord_t w;

    /*
     * 候选按钮宽度：单字一律 CAND_MIN_W，词组才按文字加宽。
     *
     * 这里有个必须讲清楚的取舍。原来的做法是"完全按文字宽度"，
     * 但那样每个候选的宽度都不一样，"一"和"赢"宽度就差一截，
     * 一排看过去框子大小参差，视觉上就像"有的字挤在一起、有的
     * 词单独一个框"。现在单字统一成同一个宽度，一排候选就是等宽
     * 的格子，边界清清楚楚。
     *
     * 词组（两个字以上）本来就该宽一点，加宽后它自己形成一个
     * 明显的块，这是合理的，不是错乱。
     *
     * 宽度仍然用 lv_txt_get_size 自己量，不依赖父容器，
     * 原因见下：content 宽度会跟着父容器的 0 宽度一起塌掉。
     */
    lv_txt_get_size(&txt_sz, hz, &SourceHanSansCN_Light_14, 0, 0,
                    LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    w = txt_sz.x + 24;              /* 左右各 12px 内边距 */
    if (w < CAND_MIN_W) {
        w = CAND_MIN_W;             /* 单字统一宽度，字体缺字也不会塌 */
    }

    btn = lv_btn_create(ime->cand_row);
    lv_obj_set_size(btn, w, CAND_BTN_H);
    lv_obj_set_style_min_width(btn, 0, 0);
    lv_obj_set_style_min_height(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    /*
     * 必须有一圈描边。候选条底色 C_BG 是浅米色（0xF2EEE7），
     * 按钮底色是纯白，两者亮度几乎一样 —— 没有描边时白框等于隐形，
     * 一排候选看上去就是"一整条连着的白带子"，分不出边界。
     */
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(0xD8D2C8), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_hor(btn, 12, 0);
    lv_obj_set_style_pad_ver(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    /*
     * 关键：别让候选按钮抢走焦点。
     * LVGL 里所有对象默认带 CLICK_FOCUSABLE，点它会给 textarea 发
     * DEFOCUSED，调用方一收 DEFOCUSED 就把键盘收起来了 ——
     * 表现就是"点一下候选，键盘没了"。输入法面板内部一律不许抢焦点。
     */
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_CLICK_FOCUSABLE);

    lbl = lv_label_create(btn);
    lv_obj_add_style(lbl, &s_st_cand, 0);
    /* 按钮宽度已经定好了，禁止 label 换行去撑开它，超出就裁掉 */
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
    lv_label_set_text(lbl, hz);
    lv_obj_center(lbl);

    if (out_w != NULL)
        *out_w = w;

    /* 汉字从按钮自己的 label 里取，user_data 传 ime，不用额外分配内存 */
    return btn;
}

/*
 * 往候选区追加一个候选，x 是"下一个候选该从哪个横坐标开始"，
 * 由调用方传进来、函数里往前推进。
 *
 * 为什么手动排 x 而不用 flex：flex 要等父容器宽度确定才算得对，
 * 而 cand_row 的宽度虽然是常数（见文件头部宏定义），但子项位置
 * 仍然要跑一趟布局。手动 set_pos 是"创建即定位"，没有中间态，
 * 不会出现一帧挤在一起、下一帧才散开的情况。
 */
static void add_cand(pinyin_ime_t *ime, const char *hz, lv_coord_t *x)
{
    lv_coord_t w = 0;
    lv_obj_t *b = cand_btn_create(ime, hz, &w);

    lv_obj_add_event_cb(b, cand_click_cb, LV_EVENT_CLICKED, ime);
    lv_obj_set_pos(b, *x, (CAND_ROW_H - CAND_BTN_H) / 2);

    *x += w + CAND_GAP;
}

static void cand_click_cb(lv_event_t *e)
{
    pinyin_ime_t *ime = (pinyin_ime_t *)lv_event_get_user_data(e);
    lv_obj_t *btn = lv_event_get_current_target(e);
    lv_obj_t *lbl = lv_obj_get_child(btn, 0);

    if (ime == NULL || lbl == NULL)
        return;

    commit(ime, lv_label_get_text(lbl));
}

static void refresh_cands(pinyin_ime_t *ime)
{
    const char *exact;
    const char *words[8];
    char        prefix[64];
    lv_coord_t  x;
    int         nw;
    int         n;
    int         i;

    if (ime->cand_row == NULL)
        return;

    lv_obj_clean(ime->cand_row);
    /* 上一批候选可能被滑到右边，清空后要把滚动位置归零，
     * 否则新一批候选的左边几个会被卷到可视区外面 */
    lv_obj_scroll_to_x(ime->cand_row, 0, LV_ANIM_OFF);

    /*
     * 英文模式：字母直接进输入框，没有"待上屏的拼音"，
     * 所以候选区一定是空的。左侧写"英文"只是给用户一个状态提示。
     */
    if (ime->mode == 1) {
        lv_label_set_text(ime->py_lbl, "英文");
        cand_dump(ime);
        return;
    }

    if (ime->buf[0] == '\0') {
        lv_label_set_text(ime->py_lbl, "拼音");
        cand_dump(ime);
        return;
    }

    lv_label_set_text(ime->py_lbl, ime->buf);

    /*
     * 候选顺序：精确命中 > 词组预测 > 单字前缀。
     *
     * 精确命中优先，因为用户已经把拼音打全了（"nihao"），
     * 这时候"你好"必须排第一，空格键才能一按就上屏。
     * 词组预测次之，解决"还没打完就已经知道要哪个词"的场景。
     * 最后才是逐字前缀，用来挑单个汉字。
     *
     * x 是所有候选共用的横坐标游标，每加一个就往前推
     * "按钮宽 + 间距"。三种候选混排时也不会互相压位置。
     */
    x = 0;

    exact = pinyin_lookup(ime->buf);
    if (exact != NULL) {
        add_cand(ime, exact, &x);

        /* 多字串再逐字补一份，方便用户只要其中一个字 */
        if (strlen(exact) > 3) {
            for (i = 0; exact[i] != '\0'; i += 3) {
                char one[4];
                memcpy(one, exact + i, 3);
                one[3] = '\0';
                add_cand(ime, one, &x);
            }
        }
        cand_dump(ime);
        return;
    }

    /*
     * 词组预测：拼音前缀能对上的词组，比如打 "nih" 就出"你好"。
     *
     * 只在拼音长度 >= 2 时做。只打一个字母时用户还没表达出"我要词"
     * 的意图（y 可以是"要/也/一"，也可以是"音乐/游戏/银行"），
     * 这时候先塞 8 个词组会把最该看的单字挤到后面去。
     * 两个字母开始有明确的音节倾向，再出词才不吵。
     */
    if (strlen(ime->buf) >= 2) {
        nw = pinyin_word_prefix(ime->buf, words, 8);
        for (i = 0; i < nw; i++)
            add_cand(ime, words[i], &x);
    }

    /* 单字前缀：把以当前输入开头的拼音的首字都列出来 */
    n = pinyin_prefix_collect(ime->buf, prefix, sizeof(prefix), MAX_CAND);
    if (n <= 0) {
        cand_dump(ime);
        return;
    }

    for (i = 0; i < n; i++) {
        char one[4];
        memcpy(one, prefix + i * 3, 3);
        one[3] = '\0';
        add_cand(ime, one, &x);
    }

    cand_dump(ime);
}

/* ==================== 键盘事件 ==================== */

/* 换页只是换一张按键表，功能键不在表里，所以这里不需要重算任何宽度 */
static void apply_map(pinyin_ime_t *ime)
{
    if (ime->kb == NULL)
        return;

    lv_btnmatrix_set_map(ime->kb, ime->page ? ime->map_sym : ime->map_abc);
}

/*
 * 字母/符号键：用"按键文字"判断动作，不用编号。
 * 编号是 btnmatrix 内部按 map 行宽累加出来的，行宽一动就错位；
 * 文字是键面上真实印的东西，永远不会和用户看到的不一致。
 */
static void kb_event_cb(lv_event_t *e)
{
    pinyin_ime_t *ime = (pinyin_ime_t *)lv_event_get_user_data(e);
    lv_obj_t *kb = lv_event_get_current_target(e);
    uint32_t *param = (uint32_t *)lv_event_get_param(e);
    const char *txt;

    if (ime == NULL || param == NULL)
        return;

    txt = lv_btnmatrix_get_btn_text(kb, (uint16_t)(*param));
    if (txt == NULL)
        return;

    /* 退格：有拼音先删拼音，没拼音才删输入框 */
    if (strcmp(txt, "删") == 0) {
        if (ime->buf[0] != '\0') {
            int len = (int)strlen(ime->buf);
            ime->buf[len - 1] = '\0';
            refresh_cands(ime);
        } else if (ime->ta != NULL) {
            lv_textarea_del_char(ime->ta);
        }
        return;
    }

    /* 符号页：标点没有拼音，直接写进输入框 */
    if (ime->page == 1) {
        if (ime->ta != NULL)
            lv_textarea_add_text(ime->ta, txt);
        return;
    }

    if (txt[0] >= 'a' && txt[0] <= 'z' && txt[1] == '\0') {
        /*
         * 英文模式：不进缓冲，直接写输入框。
         * 中文模式才走"先进缓冲、选候选再上屏"那套。
         */
        if (ime->mode == 1) {
            if (ime->ta != NULL)
                lv_textarea_add_text(ime->ta, txt);
            return;
        }

        /* 字母：只进缓冲，不动输入框 */
        int len = (int)strlen(ime->buf);
        if (len + 1 < PY_BUF_LEN) {
            ime->buf[len] = txt[0];
            ime->buf[len + 1] = '\0';
            refresh_cands(ime);
        }
    }
}

/* 中 / 英：切输入模式。键面显示的是"当前模式" */
static void mode_btn_cb(lv_event_t *e)
{
    pinyin_ime_t *ime = (pinyin_ime_t *)lv_event_get_user_data(e);

    if (ime == NULL)
        return;

    ime->mode = (ime->mode == 0) ? 1 : 0;

    /*
     * 切模式时清掉拼音缓冲：留着的话，用户在英文模式里敲完字母再切回中文，
     * 缓冲区里那串"看不见的字母"会突然冒出候选，行为很怪。
     */
    ime->buf[0] = '\0';
    refresh_cands(ime);
    lv_label_set_text(lv_obj_get_child(ime->btn_mode, 0), ime->mode ? "英" : "中");
}

/* 符 / ABC：字母页与符号页互切 */
static void page_btn_cb(lv_event_t *e)
{
    pinyin_ime_t *ime = (pinyin_ime_t *)lv_event_get_user_data(e);

    if (ime == NULL)
        return;

    ime->page = (ime->page == 0) ? 1 : 0;
    apply_map(ime);
    lv_label_set_text(lv_obj_get_child(ime->btn_page, 0), ime->page ? "ABC" : "符");
}

/* 空格：缓冲里有拼音就上屏第一个候选，否则插一个空格 */
static void space_btn_cb(lv_event_t *e)
{
    pinyin_ime_t *ime = (pinyin_ime_t *)lv_event_get_user_data(e);
    const char *c;

    if (ime == NULL)
        return;

    c = first_cand_text(ime);
    if (c != NULL && c[0] != '\0')
        commit(ime, c);
    else if (ime->ta != NULL)
        lv_textarea_add_text(ime->ta, " ");
}

/* 完成键：先上屏还没上屏的拼音，再把"该做什么"交给调用方 */
static void ok_btn_cb(lv_event_t *e)
{
    pinyin_ime_t *ime = (pinyin_ime_t *)lv_event_get_user_data(e);
    const char *c;

    if (ime == NULL)
        return;

    /*
     * iOS 的"完成"在 resign 之前，会把还没上屏的输入提交掉（marked text
     * 被 commit 而不是丢掉）。这里照同一规则：拼音缓冲非空就先上屏第一个
     * 候选，用户打的拼音不会白打。
     */
    c = first_cand_text(ime);
    if (c != NULL && c[0] != '\0') {
        commit(ime, c);   /* commit 内部会清缓冲并刷新候选 */
    } else {
        ime->buf[0] = '\0';
        refresh_cands(ime);
    }

    if (ime->ready_cb != NULL)
        ime->ready_cb(ime->ready_user);
}

/* ==================== 对外接口 ==================== */

/*
 * 面板里所有对象都不许抢焦点，否则点一下就给 textarea 发 DEFOCUSED，
 * 调用方会把整个键盘收起来。这里统一处理。
 */
static void no_focus(lv_obj_t *obj)
{
    if (obj != NULL)
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICK_FOCUSABLE);
}

/*
 * 底部功能键的统一样式。
 * w_pct : 宽度占父容器的百分比，传 0 表示用 flex_grow 吃掉剩余空间
 * grow  : 是否用 flex_grow 撑开（空格键用）
 */
static lv_obj_t *bottom_btn_create(pinyin_ime_t *ime, const char *text, int w_pct,
                                   lv_color_t bg, lv_color_t fg, bool grow)
{
    lv_obj_t *btn = lv_btn_create(ime->bottom);
    lv_obj_t *lbl;

    no_focus(btn);
    lv_obj_set_height(btn, BOTTOM_H - 8);
    if (grow)
        lv_obj_set_flex_grow(btn, 1);
    else
        lv_obj_set_width(btn, LV_PCT(w_pct));

    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_bg_color(btn, C_ACCENT, LV_STATE_PRESSED);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

    lbl = lv_label_create(btn);
    no_focus(lbl);
    lv_obj_add_style(lbl, &s_st_key, 0);
    lv_obj_set_style_text_color(lbl, fg, 0);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);

    return btn;
}

pinyin_ime_t *pinyin_ime_create(lv_obj_t *parent, int w, int kb_h)
{
    pinyin_ime_t *ime;
    lv_obj_t *bar;
    lv_obj_t *kb;
    size_t i;

    style_init();

    /*
     * 宽度兜底：调用方如果传了 0（比如它自己的父容器当时还没布局），
     * 整个面板就会变成 0 宽 —— 候选按钮和键盘按键会全部叠在同一个
     * 点上，看起来就是"所有字连成一个框"。这里直接按屏幕宽度兜底，
     * 从源头杜绝这种可能。
     */
    if (w <= 0)
        w = lv_disp_get_hor_res(NULL);
    if (kb_h <= BOTTOM_H)
        kb_h = BOTTOM_H + 240;

    ime = (pinyin_ime_t *)lv_mem_alloc(sizeof(pinyin_ime_t));
    if (ime == NULL)
        return NULL;
    lv_memset_00(ime, sizeof(pinyin_ime_t));
    ime->kb_h = kb_h;
    ime->page = 0;

    /*
     * 按键表整份复制到实例里（包含 "\n" 和结尾 ""）。
     * 必须复制全部条目：漏掉结尾的 "" 会让 btnmatrix 读到 NULL 之后
     * 的垃圾，最后一行就只剩半截。
     *
     * 右下角功能键默认文字是"完成"：它只是"收起键盘、确认输入"，
     * 具体发不发消息由调用方回调决定。聊天页输入框旁边本来就有一个
     * 独立的"发送"按钮，键盘上也写"发送"会让人以为是两个不同的发送。
     */
    lv_memcpy(ime->ok_text, "完成", 7);

    for (i = 0; i < sizeof(k_abc_tpl) / sizeof(k_abc_tpl[0]); i++)
        ime->map_abc[i] = k_abc_tpl[i];
    for (i = 0; i < sizeof(k_sym_tpl) / sizeof(k_sym_tpl[0]); i++)
        ime->map_sym[i] = k_sym_tpl[i];

    /* ---- 面板容器：竖向 flex，候选条在上，键盘在下 ---- */
    ime->cont = lv_obj_create(parent);
    no_focus(ime->cont);
    lv_obj_set_size(ime->cont, w, BAR_H + kb_h);
    lv_obj_align(ime->cont, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(ime->cont, C_BG, 0);
    lv_obj_set_style_bg_opa(ime->cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ime->cont, 0, 0);
    lv_obj_set_style_radius(ime->cont, 0, 0);
    lv_obj_set_style_pad_all(ime->cont, 0, 0);
    lv_obj_set_style_pad_row(ime->cont, 0, 0);
    lv_obj_clear_flag(ime->cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(ime->cont, LV_FLEX_FLOW_COLUMN);

    /* ---- 候选条：左侧固定显示拼音，右侧横向滚动候选 ---- */
    bar = lv_obj_create(ime->cont);
    no_focus(bar);
    /*
     * 用绝对像素 w，不用 LV_PCT(100)。
     * 百分比要等父容器 cont 布局完才解析得出宽度，而 cont 自己是
     * flex COLUMN 容器 —— 这一等，bar 的宽度在创建当帧就是 0，
     * 挂在它下面的候选区、候选按钮跟着全算成 0。
     * w 是 create 传进来的参数，是常数，用它能一步到位。
     */
    lv_obj_set_width(bar, w);
    lv_obj_set_height(bar, BAR_H);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_hor(bar, BAR_PAD_H, 0);
    lv_obj_set_style_pad_column(bar, BAR_GAP, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    ime->py_lbl = lv_label_create(bar);
    no_focus(ime->py_lbl);
    lv_obj_add_style(ime->py_lbl, &s_st_key, 0);
    lv_obj_set_style_text_color(ime->py_lbl, C_DIM, 0);
    lv_obj_set_width(ime->py_lbl, PY_LBL_W);
    /* 拼音长度固定 56px，超长就裁掉而不是折行 —— 折行会把 44px 的条撑破 */
    lv_label_set_long_mode(ime->py_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(ime->py_lbl, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(ime->py_lbl, "拼音");

    /*
     * 候选区宽度直接算成常数，不用 flex_grow 去"抢剩下的空间"。
     *
     * 面板宽 w 是创建时传进来的已知值，所以这个减法在创建那一刻
     * 就有结果，不需要等 bar 布局完。这是整个候选条不再"挤成一堆"
     * 的关键一步：宽度链在这里断掉，下面每个按钮的 x 坐标都基于
     * 一个确定的容器宽度累加。
     */
    ime->cand_row = lv_obj_create(bar);
    no_focus(ime->cand_row);
    lv_obj_set_size(ime->cand_row,
                    w - BAR_PAD_H * 2 - PY_LBL_W - BAR_GAP, CAND_ROW_H);
    lv_obj_set_style_bg_opa(ime->cand_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ime->cand_row, 0, 0);
    lv_obj_set_style_radius(ime->cand_row, 0, 0);
    lv_obj_set_style_pad_all(ime->cand_row, 0, 0);
    lv_obj_set_scroll_dir(ime->cand_row, LV_DIR_HOR);
    lv_obj_set_scrollbar_mode(ime->cand_row, LV_SCROLLBAR_MODE_OFF);
    /*
     * 这里故意不设 flex_flow：
     * 候选按钮的位置由 add_cand 里 lv_obj_set_pos 手工算好，
     * 一旦开了 flex，布局就会把手算的坐标覆盖掉。
     */

    /* ---- 键盘：按钮矩阵，只放字母/符号三行，底部 54px 留给功能键 ---- */
    kb = lv_btnmatrix_create(ime->cont);
    no_focus(kb);
    /* 用绝对像素宽，不用 LV_PCT(100)：set_map 依赖 content_width，
     * 百分比宽度要等父容器布局完才解析得出来，第一帧算出来是 0 */
    lv_obj_set_width(kb, w);
    lv_obj_set_height(kb, kb_h - BOTTOM_H);
    lv_obj_set_style_bg_opa(kb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_radius(kb, 0, 0);
    lv_obj_set_style_pad_all(kb, 4, 0);
    lv_obj_set_style_pad_row(kb, 4, 0);
    lv_obj_set_style_pad_column(kb, 4, 0);

    lv_obj_set_style_bg_color(kb, C_KEY, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_text_font(kb, &SourceHanSansCN_Light_14, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, C_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(kb, C_ACCENT, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, lv_color_white(),
                                LV_PART_ITEMS | LV_STATE_PRESSED);

    lv_obj_add_event_cb(kb, kb_event_cb, LV_EVENT_VALUE_CHANGED, ime);
    ime->kb = kb;

    /* ---- 底部功能键行：三个独立按钮，不走按钮编号 ---- */
    ime->bottom = lv_obj_create(ime->cont);
    no_focus(ime->bottom);
    lv_obj_set_width(ime->bottom, w);
    lv_obj_set_height(ime->bottom, BOTTOM_H);
    lv_obj_set_style_bg_opa(ime->bottom, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ime->bottom, 0, 0);
    lv_obj_set_style_radius(ime->bottom, 0, 0);
    lv_obj_set_style_pad_all(ime->bottom, 4, 0);
    lv_obj_set_style_pad_column(ime->bottom, 4, 0);
    lv_obj_clear_flag(ime->bottom, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(ime->bottom, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ime->bottom, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ime->btn_mode = bottom_btn_create(ime, "中", 16, C_KEY, C_TEXT, false);
    lv_obj_add_event_cb(ime->btn_mode, mode_btn_cb, LV_EVENT_CLICKED, ime);

    ime->btn_page = bottom_btn_create(ime, "符", 16, C_KEY, C_TEXT, false);
    lv_obj_add_event_cb(ime->btn_page, page_btn_cb, LV_EVENT_CLICKED, ime);

    ime->btn_space = bottom_btn_create(ime, "空格", 0, C_KEY, C_TEXT, true);
    lv_obj_add_event_cb(ime->btn_space, space_btn_cb, LV_EVENT_CLICKED, ime);

    ime->btn_ok = bottom_btn_create(ime, ime->ok_text, 22, C_ACCENT,
                                    lv_color_white(), false);
    lv_obj_add_event_cb(ime->btn_ok, ok_btn_cb, LV_EVENT_CLICKED, ime);

    /*
     * 必须先把布局跑一遍，再下发按键表。
     *
     * lv_btnmatrix_set_map 是拿 content_width / content_height 现算每个键的
     * 矩形坐标，存进 button_areas；之后判断"手指点的是哪个键"也是拿这张表
     * 去比对。如果布局没跑过，对象宽度还是 0，算出来的矩形全是 0 宽，
     * 结果就是点了任何键都判定为"没点到" —— btnmatrix 会沿用上一次的
     * 选中编号，事件回调收到的编号跟手按的键对不上，
     * 表现就是"点空格变成发送""点发送没反应"这类错位。
     */
    lv_obj_update_layout(ime->cont);
    apply_map(ime);

#if IME_DEBUG
    printf("[IME] create: req_w=%d cont_w=%d bar_w=%d row_w=%d\n",
           (int)w,
           (int)lv_obj_get_width(ime->cont),
           (int)lv_obj_get_width(lv_obj_get_parent(ime->cand_row)),
           (int)lv_obj_get_width(ime->cand_row));
    fflush(stdout);
#endif

    lv_obj_add_flag(ime->cont, LV_OBJ_FLAG_HIDDEN);
    return ime;
}

void pinyin_ime_set_textarea(pinyin_ime_t *ime, lv_obj_t *ta)
{
    if (ime == NULL)
        return;

    ime->ta = ta;
    ime->buf[0] = '\0';
    refresh_cands(ime);
}

void pinyin_ime_show(pinyin_ime_t *ime, bool show)
{
    if (ime == NULL || ime->cont == NULL)
        return;

    if (show) {
        ime->buf[0] = '\0';
        /* 每次弹出都回到字母页：上次停在符号页的话，用户下次一上来就懵 */
        if (ime->page != 0) {
            ime->page = 0;
            apply_map(ime);
            lv_label_set_text(lv_obj_get_child(ime->btn_page, 0), "符");
        }
        /* 输入模式同理：默认回到中文拼音，上次切成英文的别带过来 */
        if (ime->mode != 0) {
            ime->mode = 0;
            lv_label_set_text(lv_obj_get_child(ime->btn_mode, 0), "中");
        }
        refresh_cands(ime);
        /* 键盘可能在上次显示之后被 resize 过，重算一次按钮区域 */
        lv_obj_update_layout(ime->cont);
        apply_map(ime);
        lv_obj_clear_flag(ime->cont, LV_OBJ_FLAG_HIDDEN);
    } else {
        ime->buf[0] = '\0';
        lv_obj_add_flag(ime->cont, LV_OBJ_FLAG_HIDDEN);
    }
}

bool pinyin_ime_is_shown(pinyin_ime_t *ime)
{
    if (ime == NULL || ime->cont == NULL)
        return false;
    return !lv_obj_has_flag(ime->cont, LV_OBJ_FLAG_HIDDEN);
}

int pinyin_ime_total_height(pinyin_ime_t *ime)
{
    if (ime == NULL)
        return 0;
    return BAR_H + ime->kb_h;
}

void pinyin_ime_set_ready_cb(pinyin_ime_t *ime, void (*cb)(void *user), void *user)
{
    if (ime == NULL)
        return;
    ime->ready_cb = cb;
    ime->ready_user = user;
}

void pinyin_ime_set_ok_text(pinyin_ime_t *ime, const char *text)
{
    size_t n;

    if (ime == NULL || text == NULL || ime->btn_ok == NULL)
        return;

    n = strlen(text);
    if (n >= sizeof(ime->ok_text))
        n = sizeof(ime->ok_text) - 1;

    memcpy(ime->ok_text, text, n);
    ime->ok_text[n] = '\0';

    /* 右下角是独立按钮，改文字直接改标签就行，不用重下按键表 */
    lv_label_set_text(lv_obj_get_child(ime->btn_ok, 0), ime->ok_text);
}