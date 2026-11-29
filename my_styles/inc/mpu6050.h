/*
 * MPU6050 加速度计读取（走 Linux IIO 子系统的 sysfs 接口）
 *
 * 为什么不用陀螺仪：
 *   加速度计测的是重力在三个轴上的投影，静止时 z 轴就是一个 g。
 *   板子倾斜 θ 角，x 轴读到的就是 g·sinθ —— 直接反算出绝对倾角，
 *   不累积误差，关机重开也立刻是对的。
 *   陀螺仪测的是角速度（deg/s），要先积分才得到角度，积分误差会一路漂，
 *   几秒钟就能漂出好几度。球拍要的是"现在斜多少"，不是"转得多快"，
 *   所以这里只用加速度计。
 *
 * 为什么不用写驱动：
 *   RK3568 的内核已经把 MPU6050 挂在 IIO（Industrial I/O，工业 I/O）子系统下，
 *   /sys/bus/iio/devices/iio:deviceN/ 里直接就是原始读数，
 *   读文件就能拿到数据，一行驱动代码都不用写。
 */

#ifndef MPU6050_H
#define MPU6050_H

#include <stdbool.h>

typedef struct
{
    int    raw_x;   /* sysfs 原始读数（LSB，最低有效位） */
    int    raw_y;
    int    raw_z;
    double g_x;     /* 换算成重力加速度倍数，1.0 = 1g */
    double g_y;
    double g_z;
    bool   valid;   /* 设备找到 + 自动校准完成才为 true */
} mpu_accel_t;

/*
 * 找设备并启动后台采样线程。返回 false 表示没找到（PC 上跑 SDL 模拟时必然如此）。
 *
 * 采样线程固定 50Hz，比 UI 的刷新快，主线程随时取"最新一帧"就行，
 * 不会因为读 sysfs 而卡住界面。
 */
bool mpu_accel_init(void);

/* 设备是否可用（线程起来且校准完成） */
bool mpu_accel_ok(void);

/* 取最新一帧样本，成功返回 true */
bool mpu_accel_read(mpu_accel_t *out);

/*
 * 归一化倾斜量，范围 -1 ~ +1。
 * x：右倾为正；y：前倾（屏幕下端抬起）为正。
 * 把 ±45° 当作满量程，超过就截断 —— 不然稍微斜一点球拍就飞出去了。
 */
double mpu_accel_tilt_x(void);
double mpu_accel_tilt_y(void);

/* 停掉采样线程（正常流程不需要调，进程退出时内核会回收） */
void mpu_accel_shutdown(void);

#endif /* MPU6050_H */