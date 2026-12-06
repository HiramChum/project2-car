#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "mpu6050.h"

#define SAMPLE_PERIOD_US   20000   /* 50Hz */
#define ZERO_SAMPLES       50      /* 静止 1 秒取零点 */
#define GRAVITY            9.80665
#define FULL_SCALE_G       0.70    /* sin(45°)≈0.707，当作满量程 */
#define DEFAULT_SCALE      0.000598

#define BUF_RECORD_BYTES   16      /* x/y/z 各 2 字节 + 2 字节对齐 + 8 字节时间戳 */
#define BUF_LENGTH         64
#define EMA_TAU_S          0.16    /* 显示用一阶低通时间常数，秒 */
#define SP_ZUPT_SECONDS    2.0     /* 真车模式：连续静止这么久就归零 */
#define SP_DEMO_ALPHA_UP_TAU    0.10   /* 起速时间常数，秒；越小越冲 */
#define SP_DEMO_ALPHA_DOWN_TAU  0.025  /* 回落时间常数，秒；越小归零越快 */
#define SP_DEMO_ENV_TAU    2.0     /* 包络保持时间常数，秒；只负责压住往复抖动，归零交给停稳分支 */
#define SP_DEMO_STOP_SECONDS 0.10  /* 连续静止这么久就认定手停稳了，进入快速归零 */
#define SP_DEMO_STOP_TAU   0.012   /* 快速归零时间常数，秒，比回落系数还猛 */
#define SP_DEMO_STOP_KMH   0.6     /* 快速归零掉到这个以下直接钉 0 */
#define SP_OUT_TAU_S       0.07    /* 输出平滑时间常数，秒 */

/*
 * ===== 车速 =====
 *
 * 两套算法，默认走演示模式：
 *
 * 【演示】平放桌上手摇，板子原地来回晃、真实位移约等于 0，
 * 积分法在这种场景下只会缓慢爬升、松手也不肯归零。所以演示模式不积分，
 * 直接把"晃得有多猛"（三轴加速度扣掉直流后的合向量）映射成车速：
 * 死区扣掉轻碰、tanh 软饱和压住抬手翻板、包络挡住往复抖动，手停 0.1 秒归零。
 *
 * 【真车】export MPU_SPEED_MODE=real 回到积分法：
 * 真车上没有 CAN/OBD 线可读，只能让加速度计自己算：
 * 把"沿车头方向"的加速度对时间积分，就得到速度。
 *
 * 积分天生会漂 —— 噪声、零偏、装配角度都会积成一条斜线，所以下面四道闸门
 * 都是为了把它拽住：
 *   1. 慢速直流跟踪：重力在车头轴上的固定投影 + 残余零偏，慢慢当"零点"扣掉
 *   2. 死区：比噪声还小的抖动不许进积分器
 *   3. 静止判定 ZUPT（Zero Velocity Update，零速修正）：连续静止就强制归零
 *   4. 慢漏：剩下那点漂移按比例泄掉
 *
 * 这是"能看"的估算，不是计量级测速。要准还是得接 OBD / GNSS（卫星定位）。
 */
#define SP_AXIS_DEFAULT    0        /* 0 = X 轴，1 = Y 轴，2 = Z 轴 */
#define SP_DEADBAND_G      0.020    /* 0.02g ≈ 0.2m/s²，比这小的当没动 */
#define SP_DC_TAU_S        20.0     /* 直流跟踪时间常数，秒 */
#define SP_ZUPT_FRAMES     100      /* 连续 2 秒（50Hz）没动就归零 */
#define SP_LEAK_PER_S      0.06     /* 每秒泄掉 6% 的残余速度 */
/*
 * 演示模式的幅值→车速映射：软饱和（tanh），不是线性放大。
 *
 * 线性放大有个毛病：平放桌上"抬抬手"其实是在转板子，
 * 重力在三个轴上的投影重新分配，合向量偏差能到 1g 以上，
 * 按线性 80km/h/g 一算就是七八十，表针直接顶满。
 *
 * 换成 tanh 之后小幅度仍然近似线性（轻摇就有反应），
 * 大幅度自己压扁，抬手、翻板都封在 SP_DEMO_KMH_SOFT_MAX 附近。
 *   mag 0.3g → 13km/h   0.6g → 27km/h   1.0g → 36km/h   封顶 42km/h
 */
#define SP_DEMO_KMH_SOFT_MAX   42.0   /* 软饱和后的车速上限，km/h */
#define SP_DEMO_MAG_SCALE_G    0.65   /* 饱和尺度，g；越小越早压扁，越大越接近线性 */
#define SP_DEMO_DEAD_G       0.090  /* 0.09g 以下算静止，轻碰一下不起速 */
#define SP_DEMO_HOLD_FRAMES  2      /* 连续 2 帧（40ms）都有动作才承认在动 */
#define SP_DEMO_DC_TAU_S     4.0    /* 三轴直流跟踪时间常数，秒 */
#define SP_DEMO_ALPHA_UP     0.18   /* 起速平滑，越大越冲 */
#define SP_DEMO_ALPHA_DOWN   0.55   /* 回落平滑，越大归零越快 */
#define SP_DEMO_ENV_RELEASE  0.28   /* 包络回落系数，越大越跟瞬时值 */
#define SP_DEMO_ENV_FLOOR    0.05   /* 包络低于这个(m/s)算彻底停了 */
#define SP_DEMO_ZERO_KMH     2.0    /* 低于这个直接钉 0，不留尾巴 */
#define SP_MAX_KMH         220.0
#define SP_OUT_ALPHA       0.25     /* 显示用的输出平滑系数 */

static char   s_dir[256];
static double s_scale = DEFAULT_SCALE;
static double s_grav  = GRAVITY; /* 静止时总加速度大小，把原始读数归一化成"g" */
static bool   s_ready;          /* 设备已找到 */
static bool   s_calibrated;     /* 自动零点已完成 */
static int    s_users;          /* 引用计数：主页车速和弹球可能同时要用 */
static bool   s_debug;          /* MPU_DEBUG=1 时每秒打一行原始读数 */
static int    s_axis;           /* 自动选轴结果：0 = X，1 = Y */
static bool   s_axis_lock;      /* MPU_TILT_AXIS 指定过就不再自动切 */
static int    s_sp_axis = -1;   /* 车速用哪根轴，-1 = 还没定 */
static double s_sp_mps;         /* 积分出来的速度，m/s */
static double s_sp_out;         /* 平滑后的速度，m/s */
static double s_sp_dc;          /* 车头轴上的直流分量（重力投影 + 零偏） */
static bool   s_sp_dc_init;
static int    s_sp_mode;        /* 0 = 演示（运动强度映射），1 = 真车（单轴积分） */
static double s_dc_x, s_dc_y, s_dc_z;  /* 三轴直流分量，演示模式用 */
static bool   s_dc_init;
static int    s_sp_hold;        /* 演示模式：连续检测到动作的帧数 */
static double s_sp_env;         /* 演示模式的运动包络，m/s */
static int    s_sp_still;       /* 连续静止帧数 */
static double s_speed_kmh;      /* 对外发布的车速，km/h */

static int s_off_x;
static int s_off_y;
static int s_off_z;

static mpu_accel_t     s_latest;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       s_tid;
static bool            s_thread;
static volatile bool   s_quit;
static int             s_buf_fd = -1;   /* /dev/iio:deviceN，-1 表示退回 sysfs 轮询 */
static char            s_devnode[64];
static int64_t         s_ts_prev;       /* 上一条样本的时间戳，算真实 dt 用 */
static double          s_sp_still_s;    /* 真车模式连续静止时长，秒 */

/* ==================== sysfs 小工具 ==================== */

static int read_int_file(const char *path, int *out)
{
    FILE *f;
    int v;
    int r;

    f = fopen(path, "r");

    if (f == NULL)
        return -1;

    r = fscanf(f, "%d", &v);
    fclose(f);

    if (r != 1)
        return -1;

    *out = v;
    return 0;
}

static int read_double_file(const char *path, double *out)
{
    FILE *f;
    double v;
    int r;

    f = fopen(path, "r");

    if (f == NULL)
        return -1;

    r = fscanf(f, "%lf", &v);
    fclose(f);

    if (r != 1)
        return -1;

    *out = v;
    return 0;
}

/*
 * 找 IIO 设备目录。
 *
 * 不同内核版本、不同板子，设备号可能是 iio:device0/1/2，
 * 所以不写死，逐个试一遍，谁有 in_accel_x_raw 就用谁。
 * 也允许用环境变量 MPU_IIO_PATH 直接指定，调试时方便。
 */
static bool find_device(char *out, int len)
{
    const char *env = getenv("MPU_IIO_PATH");
    int i;

    if (env != NULL && env[0] != '\0')
    {
        char probe[320];

        snprintf(probe, sizeof(probe), "%s/in_accel_x_raw", env);

        if (access(probe, R_OK) == 0)
        {
            snprintf(out, (size_t)len, "%s", env);
            return true;
        }
    }

    for (i = 0; i < 10; i++)
    {
        char probe[320];
        char dir[256];

        snprintf(dir, sizeof(dir), "/sys/bus/iio/devices/iio:device%d", i);
        snprintf(probe, sizeof(probe), "%s/in_accel_x_raw", dir);

        if (access(probe, R_OK) == 0)
        {
            snprintf(out, (size_t)len, "%s", dir);
            return true;
        }
    }

    return false;
}

/*
 * 往 sysfs 属性里写一个字符串。
 *
 * 这里必须用裸 write，不能用 stdio：fputs 成功时返回的是写入的字符数，
 * 写 "1" 就返回 1，拿"返回值非 0 即失败"去判断会把成功当成失败。
 * 之前 buffer 一直打不开、只能退回 2.5Hz 的 sysfs 轮询，就栽在这个坑上。
 */
static int write_str_file(const char *path, const char *val)
{
    int fd;
    int len;
    ssize_t n;

    fd = open(path, O_WRONLY);

    if (fd < 0)
        return -1;

    len = (int)strlen(val);
    n = write(fd, val, len);
    close(fd);

    return (n == (ssize_t)len) ? 0 : -1;
}

/*
 * IIO buffer 流式采样。
 *
 * 这板子上 sysfs 读一次 in_accel_x_raw 要 130ms（驱动内部有等待），
 * 三轴一轮就 390ms，实际采样率只有 2.5Hz，跟代码里假设的 50Hz
 * 差了二十倍 —— 滤波、包络、积分全都慢半拍，手摇起来就是"一点点爬升"，
 * 松手也不肯掉下来。手感发钝的根子在这里，不在算法上。
 *
 * 改成 IIO buffer：打开 /dev/iio:deviceN 按记录读，一条 16 字节，
 * 内核按 50Hz 节拍推过来，读一条只要 1ms 左右，
 * 数据是硬件节拍对齐的，还带 64 位时间戳，dt 也能算准。
 */
/* 把 scan_elements 关干净，别把设备留在半配置状态 */
static void buffer_unmask(void)
{
    char path[320];
    const char *chs[3] = { "in_accel_x", "in_accel_y", "in_accel_z" };
    int i;

    for (i = 0; i < 3; i++)
    {
        snprintf(path, sizeof(path), "%s/scan_elements/%s_en", s_dir, chs[i]);
        write_str_file(path, "0");
    }

    snprintf(path, sizeof(path), "%s/scan_elements/in_timestamp_en", s_dir);
    write_str_file(path, "0");
}

static bool buffer_setup(void)
{
    char path[320];
    const char *base;
    const char *chs[3] = { "in_accel_x", "in_accel_y", "in_accel_z" };
    int i;

    base = strrchr(s_dir, '/');
    base = (base != NULL) ? (base + 1) : s_dir;
    snprintf(s_devnode, sizeof(s_devnode), "/dev/%s", base);

    snprintf(path, sizeof(path), "%s/buffer/enable", s_dir);
    write_str_file(path, "0");      /* 上一轮可能还开着，先关干净 */

    for (i = 0; i < 3; i++)
    {
        snprintf(path, sizeof(path), "%s/scan_elements/%s_en", s_dir, chs[i]);

        if (write_str_file(path, "1") != 0)
            goto fail;
    }

    snprintf(path, sizeof(path), "%s/scan_elements/in_timestamp_en", s_dir);

    if (write_str_file(path, "1") != 0)
        goto fail;                  /* 没时间戳记录长度就对不上，宁可退回 sysfs */

    snprintf(path, sizeof(path), "%s/buffer/length", s_dir);
    write_str_file(path, "64");

    s_buf_fd = open(s_devnode, O_RDONLY);

    if (s_buf_fd < 0)
        goto fail;

    snprintf(path, sizeof(path), "%s/buffer/enable", s_dir);

    if (write_str_file(path, "1") != 0)
        goto fail;

    return true;

fail:
    if (s_buf_fd >= 0)
    {
        close(s_buf_fd);
        s_buf_fd = -1;
    }

    buffer_unmask();

    return false;
}

static void buffer_teardown(void)
{
    char path[320];

    if (s_buf_fd < 0)
        return;

    snprintf(path, sizeof(path), "%s/buffer/enable", s_dir);
    write_str_file(path, "0");
    close(s_buf_fd);
    s_buf_fd = -1;

    buffer_unmask();
}

/*
 * 读一条 buffer 记录：x/y/z 是大端 int16，第 7、8 字节是对齐填充，跳过。
 * 时间戳在第 8 字节处，小端 int64，单位纳秒。
 */
static bool buffer_read(int *rx, int *ry, int *rz, double *dt)
{
    unsigned char b[BUF_RECORD_BYTES];
    int64_t ts;
    ssize_t n;

    n = read(s_buf_fd, b, sizeof(b));

    if (n < (ssize_t)sizeof(b))
        return false;

    *rx = (int)(int16_t)((b[0] << 8) | b[1]);
    *ry = (int)(int16_t)((b[2] << 8) | b[3]);
    *rz = (int)(int16_t)((b[4] << 8) | b[5]);

    memcpy(&ts, b + 8, sizeof(ts));

    if (s_ts_prev != 0 && ts > s_ts_prev)
    {
        *dt = (double)(ts - s_ts_prev) / 1e9;

        if (*dt < 0.005 || *dt > 0.2)
            *dt = SAMPLE_PERIOD_US / 1000000.0;
    }
    else
    {
        *dt = SAMPLE_PERIOD_US / 1000000.0;
    }

    s_ts_prev = ts;

    return true;
}

/*
 * 没有 buffer 时间戳时，用单调时钟自己算采样间隔。
 * 写死 20ms 的话，sysfs 兜底路径实际 400ms 才来一条，
 * "静止满 0.1 秒就归零"这种按时间算的逻辑就会拖成好几秒。
 */
static double wall_dt(void)
{
    static double prev;
    struct timespec ts;
    double now;
    double dt;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;

    if (prev <= 0.0)
    {
        prev = now;
        return SAMPLE_PERIOD_US / 1000000.0;
    }

    dt = now - prev;
    prev = now;

    if (dt < 0.005)
        dt = 0.005;
    else if (dt > 0.5)
        dt = 0.5;

    return dt;
}

/* 取一个样本：优先 buffer，打不开就退回 sysfs 逐轴读 */
static bool sample_once(int *rx, int *ry, int *rz, double *dt)
{
    char path[320];

    *dt = SAMPLE_PERIOD_US / 1000000.0;

    if (s_buf_fd >= 0)
        return buffer_read(rx, ry, rz, dt);

    snprintf(path, sizeof(path), "%s/in_accel_x_raw", s_dir);

    if (read_int_file(path, rx) != 0)
        return false;

    snprintf(path, sizeof(path), "%s/in_accel_y_raw", s_dir);

    if (read_int_file(path, ry) != 0)
        return false;

    snprintf(path, sizeof(path), "%s/in_accel_z_raw", s_dir);

    if (read_int_file(path, rz) != 0)
        return false;

    /* sysfs 三轴轮一遍要 400ms 左右，dt 必须按真实墙钟算，不能写死 20ms */
    *dt = wall_dt();

    return true;
}

/* ==================== 车速估算 ==================== */

/*
 * 每个采样点推一步。dt 由 buffer 时间戳算出来，拿不到就按 50Hz 的 20ms。
 * 所有平滑系数都按 dt 折算成时间常数，采样率变了手感也不变 ——
 * 系数写死成"每帧多少"的话，采样一慢（sysfs 逐轴读要 130ms）整个系统就变钝。
 */
static void speed_step(double gx, double gy, double gz, double dt)
{
    if (s_sp_mode == 0)
    {
        double dx;
        double dy;
        double dz;
        double mag;
        double target;
        double alpha;
        double kdc;

        if (!s_dc_init)
        {
            s_dc_x = gx;
            s_dc_y = gy;
            s_dc_z = gz;
            s_dc_init = true;
        }

        kdc = 1.0 - exp(-dt / SP_DEMO_DC_TAU_S);
        s_dc_x += kdc * (gx - s_dc_x);
        s_dc_y += kdc * (gy - s_dc_y);
        s_dc_z += kdc * (gz - s_dc_z);

        dx = gx - s_dc_x;
        dy = gy - s_dc_y;
        dz = gz - s_dc_z;
        mag = sqrt(dx * dx + dy * dy + dz * dz);

        /*
         * 软起：死区不是一刀切，而是整段扣掉。
         * 手轻碰一下的幅值本来就落在死区里，扣完就是 0，不会冒出几公里时速；
         * 真摇起来之后扣掉这点只相当于少算一点点，观感几乎看不出来。
         */
        if (mag <= SP_DEMO_DEAD_G)
        {
            mag = 0.0;
            s_sp_hold = 0;
            s_sp_still_s += dt;
        }
        else
        {
            s_sp_still_s = 0.0;
            mag -= SP_DEMO_DEAD_G;

            /* 连续几帧都有动作才承认在动，挡掉单次磕碰和桌面震动 */
            if (s_sp_hold < SP_DEMO_HOLD_FRAMES)
                s_sp_hold++;

            if (s_sp_hold < SP_DEMO_HOLD_FRAMES)
                mag = 0.0;
        }

        /*
         * tanh 软饱和：小幅度近似线性，大幅度自己压扁。
         * 直接用线性系数的话，抬手转板让重力重新分配，
         * 合向量偏差一大表针就顶到七八十，演示时很假。
         */
        target = SP_DEMO_KMH_SOFT_MAX * tanh(mag / SP_DEMO_MAG_SCALE_G) / 3.6;

        if (target > SP_MAX_KMH / 3.6)
            target = SP_MAX_KMH / 3.6;

        /*
         * 包络：涨的时候立刻跟上，跌的时候慢慢放。
         * 手摇是往复运动，瞬时幅值每个周期都会掉到 0 附近，
         * 直接跟瞬时值的话表针会一秒里来回抽两三次，很难看。
         *
         * 这里时间常数给到 2 秒：手摇过程中包络几乎不掉，表针稳；
         * 手真停了靠下面"停稳快速归零"分支硬切，不指望包络慢放。
         * 两件事拆开，才能既不掉针又归零快。
         */
        if (target > s_sp_env)
            s_sp_env = target;
        else
            s_sp_env += (1.0 - exp(-dt / SP_DEMO_ENV_TAU)) * (target - s_sp_env);

        if (s_sp_still_s >= SP_DEMO_STOP_SECONDS)
        {
            /*
             * 手停稳了，不再走包络那套慢放，直接按极短时间常数泄到 0。
             * 原来包络和显示值是两级级联，从 30km/h 落到 0 要 0.3 秒，
             * 演示时看起来就是"手都松了表还挂在十几上慢慢飘"。
             */
            s_sp_out -= s_sp_out * (1.0 - exp(-dt / SP_DEMO_STOP_TAU));

            if (s_sp_out * 3.6 < SP_DEMO_STOP_KMH)
                s_sp_out = 0.0;

            s_sp_env = s_sp_out;
        }
        else
        {
            /* 起速慢、回落快：摇起来是渐进的，手一停立刻往下掉 */
            alpha = 1.0 - exp(-dt / ((s_sp_env > s_sp_out) ? SP_DEMO_ALPHA_UP_TAU
                                                           : SP_DEMO_ALPHA_DOWN_TAU));

            s_sp_out += alpha * (s_sp_env - s_sp_out);

            /* 包络到底了就把显示值钉 0，省得表针在 1~2 km/h 上磨蹭 */
            if (s_sp_env < SP_DEMO_ENV_FLOOR && s_sp_out * 3.6 < SP_DEMO_ZERO_KMH)
                s_sp_out = 0.0;
        }

        s_sp_mps = s_sp_out;

        return;
    }

    {
        double a;
        double dyn;

        if (s_sp_axis < 0)
            s_sp_axis = SP_AXIS_DEFAULT;

        a = (s_sp_axis == 1) ? gy : ((s_sp_axis == 2) ? gz : gx);

        if (!s_sp_dc_init)
        {
            s_sp_dc = a;
            s_sp_dc_init = true;
        }

        s_sp_dc += (1.0 - exp(-dt / SP_DC_TAU_S)) * (a - s_sp_dc);

        dyn = a - s_sp_dc;

        if (fabs(dyn) < SP_DEADBAND_G)
            dyn = 0.0;

        s_sp_mps += dyn * GRAVITY * dt;

        if (dyn == 0.0)
            s_sp_still_s += dt;
        else
            s_sp_still_s = 0.0;

        if (s_sp_still_s >= SP_ZUPT_SECONDS)
            s_sp_mps = 0.0;
        else
            s_sp_mps -= s_sp_mps * SP_LEAK_PER_S * dt;

        if (s_sp_mps < 0.0)
            s_sp_mps = 0.0;
        else if (s_sp_mps > SP_MAX_KMH / 3.6)
            s_sp_mps = SP_MAX_KMH / 3.6;

        s_sp_out += (1.0 - exp(-dt / SP_OUT_TAU_S)) * (s_sp_mps - s_sp_out);
    }
}

/* ==================== 采样线程 ==================== */

static void *sample_thread(void *arg)
{
    long sum_x = 0;
    long sum_y = 0;
    long sum_z = 0;
    int  n_zero = 0;
    int  n_dbg = 0;
    double fx = 0.0;
    double fy = 0.0;
    double fz = 0.0;
    bool   first = true;

    (void)arg;

    while (!s_quit)
    {
        int rx, ry, rz;
        double dt;

        if (!sample_once(&rx, &ry, &rz, &dt))
        {
            usleep(2000);
            continue;
        }

        /* ---- 自动零点：板子静止时的读数就是零偏，开机取 1 秒平均 ---- */
        if (!s_calibrated)
        {
            sum_x += rx;
            sum_y += ry;
            sum_z += rz;
            n_zero++;

            if (n_zero >= ZERO_SAMPLES)
            {
                double ax = (double)sum_x / n_zero;
                double ay = (double)sum_y / n_zero;
                double az = (double)sum_z / n_zero;
                double mag;

                s_off_x = (int)ax;
                s_off_y = (int)ay;
                s_off_z = (int)az;

                /*
                 * 归一化基准：静止时三轴的合向量就是 1g。
                 * 拿它当分母，就不用关心 in_accel_scale 给的是
                 * m/s² 还是 g —— 有的内核给 0.000598（m/s²/LSB），
                 * 有的给 0.000244（g/LSB）。写死除以 9.8 的话，
                 * 后一种板子上算出来的倾角会小十倍，球拍几乎不动，
                 * 看起来就像"体感坏了"。
                 */
                mag = sqrt(ax * ax + ay * ay + az * az) * s_scale;

                s_grav = (mag > 1e-9) ? mag : GRAVITY;

                pthread_mutex_lock(&s_lock);
                s_calibrated = true;
                pthread_mutex_unlock(&s_lock);
            }

            if (s_buf_fd < 0)
                usleep(SAMPLE_PERIOD_US);

            continue;
        }

        /* ---- 扣掉零偏，再归一化成"1g = 1.0" ---- */
        {
            double gx = (double)(rx - s_off_x) * s_scale / s_grav;
            double gy = (double)(ry - s_off_y) * s_scale / s_grav;
            double gz = (double)(rz - s_off_z) * s_scale / s_grav;
            double kema = 1.0 - exp(-dt / EMA_TAU_S);

            if (first)
            {
                fx = gx;
                fy = gy;
                fz = gz;
                first = false;
            }
            else
            {
                /*
                 * 一阶低通（EMA，指数滑动平均）。
                 * 板子拿在手上会一直抖，原始读数能跳好几百 LSB，
                 * 不过滤的话球拍会跟着抖成帕金森。
                 * 系数按时间常数折算（EMA_TAU_S），采样率变化手感不变，
                 * 手慢慢倾斜跟得上，抖动被吃掉。
                 */
                fx = fx + kema * (gx - fx);
                fy = fy + kema * (gy - fy);
                fz = fz + kema * (gz - fz);
            }

            speed_step(gx, gy, gz, dt);

            pthread_mutex_lock(&s_lock);
            s_speed_kmh = s_sp_out * 3.6;
            s_latest.raw_x = rx;
            s_latest.raw_y = ry;
            s_latest.raw_z = rz;
            s_latest.g_x = fx;
            s_latest.g_y = fy;
            s_latest.g_z = fz;
            s_latest.valid = true;
            pthread_mutex_unlock(&s_lock);
        }

        if (s_debug && ++n_dbg >= 50)
        {
            n_dbg = 0;
            printf("[mpu] raw %d %d %d -> g %+.3f %+.3f %+.3f  (1g=%d LSB)  sp=%.1f km/h  mode=%s\n",
                   rx, ry, rz, fx, fy, fz, (int)(s_grav / s_scale),
                   s_speed_kmh, s_sp_mode == 0 ? "demo" : "real");
        }

        if (s_buf_fd < 0)
            usleep(SAMPLE_PERIOD_US);
    }

    return NULL;
}

/* ==================== 对外接口 ==================== */

bool mpu_accel_init(void)
{
    char path[320];

    /*
     * 引用计数：主页车速一直在用，弹球切到重力感应也要用。
     * 谁先起来都行，只有最后一个释放时才真正停采样线程，
     * 免得弹球切回触摸把主页车速的采样一起关掉。
     */
    s_users++;

    if (s_thread)
        return s_ready;

    s_dir[0] = '\0';

    if (!find_device(s_dir, (int)sizeof(s_dir)))
    {
        printf("[mpu] 没找到 IIO 加速度计设备，改用触摸拖动控制\n");
        s_ready = false;
        s_users--;
        return false;
    }

    /* 量程：1 个 LSB 对应多少 m/s²。读不到就用实测值兜底 */
    snprintf(path, sizeof(path), "%s/in_accel_scale", s_dir);

    if (read_double_file(path, &s_scale) != 0 || s_scale <= 0.0)
        s_scale = DEFAULT_SCALE;

    printf("[mpu] 设备 %s，scale=%f\n", s_dir, s_scale);

    if (buffer_setup())
        printf("[mpu] 采样走 IIO buffer（50Hz 流式，一条约 1ms）\n");
    else
        printf("[mpu] buffer 打不开，退回 sysfs 轮询（这板子上只有 2.5Hz，手感会发钝）\n");

    {
        const char *dbg  = getenv("MPU_DEBUG");
        const char *ax   = getenv("MPU_TILT_AXIS");
        const char *sp   = getenv("MPU_SPEED_AXIS");
        const char *mode = getenv("MPU_SPEED_MODE");

        s_debug = (dbg != NULL && dbg[0] == '1');

        if (ax != NULL && ax[0] != '\0')
        {
            s_axis = (ax[0] == 'y' || ax[0] == 'Y') ? 1 : 0;
            s_axis_lock = true;

            printf("[mpu] 转向轴锁定为 %c（MPU_TILT_AXIS）\n", s_axis ? 'Y' : 'X');
        }

        s_sp_mode = (mode != NULL && (mode[0] == 'r' || mode[0] == 'R')) ? 1 : 0;

        /*
         * 车速轴：板子在车里怎么装，车头方向落在哪根轴上就填哪个。
         * 不确定就保持默认 X，装好之后看 MPU_DEBUG=1 的打印再定。
         */
        if (sp != NULL && sp[0] != '\0')
        {
            s_sp_axis = (sp[0] == 'y' || sp[0] == 'Y') ? 1
                      : (sp[0] == 'z' || sp[0] == 'Z') ? 2
                      : 0;

            if (s_sp_mode == 1)
                printf("[mpu] 车速轴锁定为 %c（MPU_SPEED_AXIS）\n", "XYZ"[s_sp_axis]);
        }
        else
        {
            s_sp_axis = SP_AXIS_DEFAULT;
            if (s_sp_mode == 1)
                printf("[mpu] 车速轴默认 %c，不对就 export MPU_SPEED_AXIS=y\n",
                       "XYZ"[s_sp_axis]);
        }

        if (s_sp_mode == 0)
            printf("[mpu] 车速用运动强度映射（演示），想测真车速 export MPU_SPEED_MODE=real\n");
        else
            printf("[mpu] 车速用单轴积分（真车）\n");
    }

    /* 采样重启，积分器也得从零开始，不然上一轮的漂移会被接着积下去 */
    s_sp_mps = 0.0;
    s_sp_out = 0.0;
    s_sp_dc  = 0.0;
    s_sp_dc_init = false;
    s_dc_x = 0.0;
    s_dc_y = 0.0;
    s_dc_z = 0.0;
    s_dc_init = false;
    s_sp_hold = 0;
    s_sp_env  = 0.0;
    s_sp_still = 0;
    s_speed_kmh = 0.0;

    s_quit = false;
    s_calibrated = false;   /* 重启采样要重新取零点，板子放的姿势可能已经变了 */

    if (pthread_create(&s_tid, NULL, sample_thread, NULL) != 0)
    {
        printf("[mpu] 采样线程创建失败\n");
        s_ready = false;
        s_users--;
        return false;
    }

    s_thread = true;
    s_ready = true;

    return true;
}

bool mpu_accel_ok(void)
{
    bool ok;

    pthread_mutex_lock(&s_lock);
    ok = s_ready && s_calibrated;
    pthread_mutex_unlock(&s_lock);

    return ok;
}

bool mpu_accel_read(mpu_accel_t *out)
{
    bool ok;

    if (out == NULL)
        return false;

    pthread_mutex_lock(&s_lock);
    *out = s_latest;
    ok = s_ready && s_latest.valid;
    pthread_mutex_unlock(&s_lock);

    return ok;
}

static double tilt_of(double g)
{
    double t = g / FULL_SCALE_G;

    if (t > 1.0)
        t = 1.0;
    else if (t < -1.0)
        t = -1.0;

    return t;
}

double mpu_accel_tilt_x(void)
{
    mpu_accel_t s;

    if (!mpu_accel_read(&s))
        return 0.0;

    return tilt_of(s.g_x);
}

double mpu_accel_tilt_y(void)
{
    mpu_accel_t s;

    if (!mpu_accel_read(&s))
        return 0.0;

    return tilt_of(s.g_y);
}

/*
 * 车速估算：车头方向的加速度做积分。
 *
 * 这不是"模拟油门"，是拿真实三轴加速度算的：
 *   v = v + a * dt
 * 加速度计本身没速度输出，只能积出来，而纯积分一定会漂，
 * 所以配了四道防漂移（见 speed_step）：
 *   1) 死区   —— 噪声级的小加速度当 0，不然静止也在涨
 *   2) 直流跟踪 —— 慢速跟踪平均分量，抵消传感器零偏
 *   3) ZUPT   —— 连续静止 2 秒直接把速度归零（Zero Velocity Update）
 *   4) 慢漏   —— 每秒泄 6%，把残余漂移慢慢吃掉
 * 车辆真实加减速比这几个阈值猛得多，所以不影响真实读数。
 * 装车后把车头方向用 MPU_SPEED_AXIS=x/y 固定，读数才对得上。
 */
double mpu_accel_speed_kmh(void)
{
    double v;

    pthread_mutex_lock(&s_lock);
    v = s_speed_kmh;
    pthread_mutex_unlock(&s_lock);

    return v;
}

/*
 * 转向量：自动挑变化最大的那个轴。
 *
 * 板子在车机壳子里是竖着还是躺着，左右倾斜到底落在 X 轴还是 Y 轴，
 * 各板子都不一样。写死一个轴的话，换个摆放姿势就"体感失灵"，
 * 而且很难从现象上看出来是轴错了。
 *
 * 策略：谁绝对值大用谁；切换要领先 0.08g 且自身超过 0.12g，
 * 水平时噪声在 0.02g 上下抖，加迟滞就不会来回切。
 * 想固定轴就 export MPU_TILT_AXIS=x 或 y。
 */
double mpu_accel_tilt_steer(void)
{
    mpu_accel_t s;
    double ax;
    double ay;

    if (!mpu_accel_read(&s))
        return 0.0;

    ax = fabs(s.g_x);
    ay = fabs(s.g_y);

    if (!s_axis_lock)
    {
        if (s_axis == 0)
        {
            if (ay > ax + 0.08 && ay > 0.12)
                s_axis = 1;
        }
        else
        {
            if (ax > ay + 0.08 && ax > 0.12)
                s_axis = 0;
        }
    }

    return tilt_of(s_axis == 0 ? s.g_x : s.g_y);
}

void mpu_accel_shutdown(void)
{
    if (s_users > 0)
        s_users--;

    if (s_users > 0)
        return;

    if (!s_thread)
        return;

    s_quit = true;
    pthread_join(s_tid, NULL);
    buffer_teardown();
    s_ts_prev = 0;
    s_thread = false;
    s_ready = false;
}