#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <pthread.h>
#include <unistd.h>

#include "mpu6050.h"

#define SAMPLE_PERIOD_US   20000   /* 50Hz */
#define ZERO_SAMPLES       50      /* 静止 1 秒取零点 */
#define EMA_ALPHA          0.12    /* 一阶低通，压手抖 */
#define GRAVITY            9.80665
#define FULL_SCALE_G       0.70    /* sin(45°)≈0.707，当作满量程 */
#define DEFAULT_SCALE      0.000598

static char   s_dir[256];
static double s_scale = DEFAULT_SCALE;
static bool   s_ready;          /* 设备已找到 */
static bool   s_calibrated;     /* 自动零点已完成 */

static int s_off_x;
static int s_off_y;

static mpu_accel_t     s_latest;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       s_tid;
static bool            s_thread;
static volatile bool   s_quit;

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

/* ==================== 采样线程 ==================== */

static void *sample_thread(void *arg)
{
    long sum_x = 0;
    long sum_y = 0;
    int  n_zero = 0;
    double fx = 0.0;
    double fy = 0.0;
    double fz = 0.0;
    bool   first = true;

    (void)arg;

    while (!s_quit)
    {
        char path[320];
        int rx, ry, rz;

        snprintf(path, sizeof(path), "%s/in_accel_x_raw", s_dir);

        if (read_int_file(path, &rx) != 0)
        {
            usleep(SAMPLE_PERIOD_US);
            continue;
        }

        snprintf(path, sizeof(path), "%s/in_accel_y_raw", s_dir);
        if (read_int_file(path, &ry) != 0)
        {
            usleep(SAMPLE_PERIOD_US);
            continue;
        }

        snprintf(path, sizeof(path), "%s/in_accel_z_raw", s_dir);
        if (read_int_file(path, &rz) != 0)
        {
            usleep(SAMPLE_PERIOD_US);
            continue;
        }

        /* ---- 自动零点：板子平放静止时的读数就是零偏，开机取 1 秒平均 ---- */
        if (!s_calibrated)
        {
            sum_x += rx;
            sum_y += ry;
            n_zero++;

            if (n_zero >= ZERO_SAMPLES)
            {
                s_off_x = (int)(sum_x / n_zero);
                s_off_y = (int)(sum_y / n_zero);

                pthread_mutex_lock(&s_lock);
                s_calibrated = true;
                pthread_mutex_unlock(&s_lock);
            }

            usleep(SAMPLE_PERIOD_US);
            continue;
        }

        /* ---- 扣掉零偏，再按 scale 换成 g ---- */
        {
            double gx = (double)(rx - s_off_x) * s_scale / GRAVITY;
            double gy = (double)(ry - s_off_y) * s_scale / GRAVITY;
            double gz = (double)rz * s_scale / GRAVITY;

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
                 * 50Hz 采样配 0.12 的系数，截止频率大概 1Hz 出头，
                 * 手慢慢倾斜跟得上，抖动被吃掉。
                 */
                fx = fx + EMA_ALPHA * (gx - fx);
                fy = fy + EMA_ALPHA * (gy - fy);
                fz = fz + EMA_ALPHA * (gz - fz);
            }

            pthread_mutex_lock(&s_lock);
            s_latest.raw_x = rx;
            s_latest.raw_y = ry;
            s_latest.raw_z = rz;
            s_latest.g_x = fx;
            s_latest.g_y = fy;
            s_latest.g_z = fz;
            s_latest.valid = true;
            pthread_mutex_unlock(&s_lock);
        }

        usleep(SAMPLE_PERIOD_US);
    }

    return NULL;
}

/* ==================== 对外接口 ==================== */

bool mpu_accel_init(void)
{
    char path[320];

    if (s_thread)
        return s_ready;

    s_dir[0] = '\0';

    if (!find_device(s_dir, (int)sizeof(s_dir)))
    {
        printf("[mpu] 没找到 IIO 加速度计设备，改用触摸拖动控制\n");
        s_ready = false;
        return false;
    }

    /* 量程：1 个 LSB 对应多少 m/s²。读不到就用实测值兜底 */
    snprintf(path, sizeof(path), "%s/in_accel_scale", s_dir);

    if (read_double_file(path, &s_scale) != 0 || s_scale <= 0.0)
        s_scale = DEFAULT_SCALE;

    printf("[mpu] 设备 %s，scale=%f\n", s_dir, s_scale);

    s_quit = false;

    if (pthread_create(&s_tid, NULL, sample_thread, NULL) != 0)
    {
        printf("[mpu] 采样线程创建失败\n");
        s_ready = false;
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

void mpu_accel_shutdown(void)
{
    if (!s_thread)
        return;

    s_quit = true;
    pthread_join(s_tid, NULL);
    s_thread = false;
    s_ready = false;
}