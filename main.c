/* 先包含驱动配置：USE_SDL / USE_FBDEV 这些开关都定义在里面。
 * 不包含的话下面的 #if USE_SDL 在 fbdev 模式下会触发 -Wundef 警告。 */
#include "lv_drv_conf.h"

#include "lvgl/lvgl.h"
#include "lvgl/demos/lv_demos.h"
#if USE_SDL
#include "lv_drivers/sdl/sdl.h"
#else
#include "lv_drivers/display/fbdev.h"
#include "lv_drivers/indev/evdev.h"
#endif
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sys/time.h>
#include "ui.h" 

//#include "test_bg_style_1.h"
// #include "test_ani_style_1.h"
#include "my_styles/inc/test_image.h"
#include "my_styles/inc/car_ui.h"
#include "my_styles/inc/chat_client.h"
#include "my_styles/inc/chat_user.h"
#include "my_styles/inc/chat_history.h"
#include "my_styles/inc/chat_group_cache.h"
#include "my_styles/inc/board_notify.h"
#include "my_styles/inc/ai_chat.h"
#include "my_styles/inc/media_page.h"

/* 1024 * 600 像素，LV_COLOR_DEPTH 是 32 位 => 每像素 4 字节 => 约 2.4MB
 * 原来写 8 * 1024 * 1024 是"像素个数"，实际占 32MB BSS，白占 13 倍内存 */
#define DISP_BUF_SIZE (1024 * 600)

int main(int argc, char **argv)
{
    /*
     * 忽略 SIGPIPE。
     *
     * 影音页往 mplayer 的 stdin 管道发 quit / volume 时，如果播放器刚好自己退了，
     * 管道对端已关闭，write() 会触发 SIGPIPE，默认动作是直接结束整个进程 ——
     * 表现就是"播放器退出那一刻整个车机界面黑屏消失"。
     * 聊天、AI 那几个模块往已断开的 socket 写也一样会中招，统一在这里兜住。
     */
    signal(SIGPIPE, SIG_IGN);

    /*LittlevGL init*/
    lv_init();

    /*Linux frame buffer device init*/
#if USE_SDL
    /* SDL：在桌面里开一个 1024x600 的窗口，鼠标键盘直接可用，不需要 root */
    sdl_init();
#else
    fbdev_init();
#endif

    /*A small buffer for LittlevGL to draw the screen's content*/
    static lv_color_t buf[DISP_BUF_SIZE];

    /*Initialize a descriptor for the buffer*/
    static lv_disp_draw_buf_t disp_buf;
    lv_disp_draw_buf_init(&disp_buf, buf, NULL, DISP_BUF_SIZE);

    /*Initialize and register a display driver*/
    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.draw_buf   = &disp_buf;
#if USE_SDL
    disp_drv.flush_cb   = sdl_display_flush;
#else
    disp_drv.flush_cb   = fbdev_flush;
#endif
    disp_drv.hor_res    = 1024;
    disp_drv.ver_res    = 600;
    lv_disp_drv_register(&disp_drv);

#if USE_SDL
    static lv_indev_drv_t indev_drv_1;
    lv_indev_drv_init(&indev_drv_1);
    indev_drv_1.type    = LV_INDEV_TYPE_POINTER;
    indev_drv_1.read_cb = sdl_mouse_read;
    lv_indev_drv_register(&indev_drv_1);
#else
    evdev_init();
    static lv_indev_drv_t indev_drv_1;
    lv_indev_drv_init(&indev_drv_1); /*Basic initialization*/
    indev_drv_1.type = LV_INDEV_TYPE_POINTER;

    /*This function will be called periodically (by the library) to get the mouse position and state*/
    indev_drv_1.read_cb = evdev_read;
    lv_indev_t *mouse_indev = lv_indev_drv_register(&indev_drv_1);


    /*
     * 鼠标指针做成半透明圆点，不用箭头图片：
     * 箭头是桌面交互的隐喻，车机上更像是"手指点上去"，圆点更贴。
     *
     * 放在 layer_sys（系统层）而不是普通屏幕上，
     * 这样下拉通知栏、工具箱这些浮层盖上来时，指针依然在最上面。
     */
    lv_obj_t *cursor_obj = lv_obj_create(lv_layer_sys());
    lv_obj_set_size(cursor_obj, 18, 18);
    lv_obj_set_style_radius(cursor_obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(cursor_obj, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(cursor_obj, LV_OPA_40, 0);      /* 半透明白，不遮挡底下的内容 */
    lv_obj_set_style_border_width(cursor_obj, 2, 0);
    lv_obj_set_style_border_color(cursor_obj, lv_color_hex(0x2B2B2B), 0);
    lv_obj_set_style_border_opa(cursor_obj, LV_OPA_30, 0);
    lv_obj_set_style_pad_all(cursor_obj, 0, 0);
    lv_obj_clear_flag(cursor_obj, LV_OBJ_FLAG_SCROLLABLE);

    /*
     * lv_indev 每次把指针坐标写到圆点的左上角，圆心就会偏半个直径。
     * 用 translate 往回挪 9px，让圆心正好落在真实指针位置。
     */
    lv_obj_set_style_translate_x(cursor_obj, -9, 0);
    lv_obj_set_style_translate_y(cursor_obj, -9, 0);

    lv_indev_set_cursor(mouse_indev, cursor_obj);
#endif  /* USE_SDL */

    // test_ani_style_1();
    /*Create a Demo*/
    //lv_demo_widgets();
    // ui_init();
    // test_image_1();
    // test_font();

    /*
     * 先把本地资料和好友名单读进来，再建界面。
     * 顺序反过来的话，联系人页第一次画的是代码里的默认值（"驾驶员"），
     * 下一秒加载完再重画一次，用户会看到昵称闪一下 —— 这种"闪一下"
     * 在实机上特别显眼，但排查时很容易被当成 LVGL 刷新问题。
     */
    chat_user_load();
    friends_load();
    chat_history_load();
    group_cache_load();

    /*
     * 板载 LED / 蜂鸣器。放这里是因为它要开文件句柄、起线程，
     * 越早越稳；找不到外设也只是打印一句，PC 上跑 SDL 完全不受影响。
     */
    board_notify_init();

    /*
     * AI 聊天的后台线程。必须放在 car_ui_init() 之前：
     * AI 页建界面时要读一次配置（把当前接口地址显示在开场提示里），
     * 配置是这里读环境变量填进去的，起晚了页面上就是一串空地址。
     * 所有参数走环境变量，不改代码就能换目标：
     *   AI_HOST / AI_PORT / AI_PATH / AI_MODEL / AI_KEY / AI_SYSTEM /
     *   AI_TIMEOUT_MS / AI_ROUNDS / AI_DUMP
     */
    ai_chat_init();

    car_ui_init();

    /*
     * 回放本地聊天记录。必须在 car_ui_init() 之后：
     * 聊天页的列表控件是在里面建的，列表不存在就没地方画。
     * 又必须放在 chat_client_start() 之前：否则网络消息会插到历史前面，
     * 时间线就乱了 —— 历史永远是"更早的"，得先铺进去。
     */
    chat_history_replay();

    /*
     * 连聊天服务器。必须放在 car_ui_init() 之后：
     * 因为它的 UI 刷新定时器要往聊天页的列表里加气泡，页面得先存在。
     * 用法：./demo [服务器IP] [端口]
     */
    {
        const char *ip   = (argc > 1) ? argv[1] : "127.0.0.1";
        int port         = (argc > 2) ? atoi(argv[2]) : 8888;

        /*
         * 先把目标地址打出来再连。
         *
         * 不带参数跑 ./demo 时目标默认是 127.0.0.1:8888 —— 板子的回环地址上
         * 什么都没有，永远连不上。而重连线程是故意不刷屏的，界面上只会安静地
         * 显示"离线"，用户根本猜不到是自己 IP 没传对。
         * 这一行能让"忘了传参数"当场暴露，省掉一轮瞎猜。
         */
        printf("[main] 聊天服务器 = %s:%d", ip, port);
        if (argc <= 1)
            printf("（默认回环地址，板上请传实际 IP：./demo 192.168.31.20 8888）");
        printf("\n");

        if (chat_client_start(ip, port) != 0)
            printf("[main] 连接 %s:%d 失败，界面照常可用，后台会自动重试\n",
                   ip, port);
    }

    /*Handle LitlevGL tasks (tickless mode)*/
    while(1) {
        /*
         * 影音页的收尾工作：回收 mplayer 子进程、视频期间监听点屏退出、
         * 播完请求整屏重画。全部非阻塞，先跑它再进 LVGL。
         */
        media_pump();

        /*
         * 视频在放的时候，mplayer 的 fbdev2 输出和 LVGL 的 fbdev 驱动
         * 写的是同一块 /dev/fb0，两边一起刷必然撕裂。
         * 所以这段时间跳过 lv_timer_handler()，让 mplayer 独占屏幕，
         * 播完（media_pump 里已经标脏整屏）再恢复。
         */
        if (!media_video_takeover())
            lv_timer_handler();

        usleep(5000);
    }

    return 0;
}

/*Set in lv_conf.h as `LV_TICK_CUSTOM_SYS_TIME_EXPR`*/
uint32_t custom_tick_get(void)
{
    static uint64_t start_ms = 0;
    if(start_ms == 0) {
        struct timeval tv_start;
        gettimeofday(&tv_start, NULL);
        start_ms = (tv_start.tv_sec * 1000000 + tv_start.tv_usec) / 1000;
    }

    struct timeval tv_now;
    gettimeofday(&tv_now, NULL);
    uint64_t now_ms;
    now_ms = (tv_now.tv_sec * 1000000 + tv_now.tv_usec) / 1000;

    uint32_t time_ms = now_ms - start_ms;
    return time_ms;
}