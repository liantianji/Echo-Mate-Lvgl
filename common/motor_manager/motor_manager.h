#ifndef MOTOR_MANAGER_H
#define MOTOR_MANAGER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "../gpio_manager/gpio_manager.h"

/* 电机编号 */
#define MOTOR_1   0
#define MOTOR_2   1
#define MOTOR_NUM 2

/* 转动方向 (TC118S 真值表 INA/INB)
 * STOP : 0/0   滑行停止
 * FWD  : 0/PWM 正转 (接线极性相反, 驱动层已对调)
 * REV  : PWM/0 反转
 * BRAKE: 1/1   刹车
 */
typedef enum {
    MOTOR_STOP  = 0,
    MOTOR_FWD   = 1,
    MOTOR_REV   = 2,
    MOTOR_BRAKE = 3,
} motor_dir_t;

/* 初始化电机管理: 导出GPIO并启动软件PWM线程, 可重复调用 */
int  motor_manager_init(void);
/* 停止所有电机并释放资源 */
void motor_manager_deinit(void);

/* 设置电机方向与速度
 * motor_id: MOTOR_1 / MOTOR_2
 * dir     : motor_dir_t
 * duty    : 0~100 (%), 软件PWM占空比
 */
void motor_set(int motor_id, motor_dir_t dir, int duty);

/* 停止单个电机 / 所有电机 (滑行) */
void motor_stop(int motor_id);
void motor_stop_all(void);

#ifdef __cplusplus
} /*extern "C"*/
#endif

#endif