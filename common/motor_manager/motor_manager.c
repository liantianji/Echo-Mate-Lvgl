#include "motor_manager.h"
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>

/* 软件PWM参数: 周期10ms(100Hz), 分10个1ms时间片 -> 占空比分辨率10%
 * 对玩具级直流电机调速足够, 系统负载高时抖动也可接受
 */
#define PWM_SLICES   10
#define PWM_SLICE_US 1000

typedef struct {
    int ina_pin;
    int inb_pin;
    int ina_fd;          /* 缓存 sysfs value 句柄, 避免每次 fopen */
    int inb_fd;
    motor_dir_t dir;
    int duty;            /* 0~PWM_SLICES */
    int last_ina;        /* 上次写入值, 仅在变化时写, 减少sysfs开销 */
    int last_inb;
} motor_t;

static motor_t motors[MOTOR_NUM];
static pthread_t pwm_thread;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int running = 0;
static int inited = 0;

static void motor_write(motor_t *m, int ina, int inb)
{
#if LV_USE_SIMULATOR == 0
    if(ina != m->last_ina) {
        if(m->ina_fd < 0 || write(m->ina_fd, ina ? "1" : "0", 1) != 1)
            gpio_set_value(m->ina_pin, ina);
        m->last_ina = ina;
    }
    if(inb != m->last_inb) {
        if(m->inb_fd < 0 || write(m->inb_fd, inb ? "1" : "0", 1) != 1)
            gpio_set_value(m->inb_pin, inb);
        m->last_inb = inb;
    }
#else
    (void)m; (void)ina; (void)inb;
#endif
}

static void *pwm_loop(void *arg)
{
    (void)arg;
    while(running) {
        motor_dir_t dir[MOTOR_NUM];
        int duty[MOTOR_NUM];
        pthread_mutex_lock(&lock);
        for(int i = 0; i < MOTOR_NUM; i++) {
            dir[i]  = motors[i].dir;
            duty[i] = motors[i].duty;
        }
        pthread_mutex_unlock(&lock);

        for(int s = 0; s < PWM_SLICES && running; s++) {
            for(int i = 0; i < MOTOR_NUM; i++) {
                int ina = 0, inb = 0;
                switch(dir[i]) {
                    /* 电机实际接线极性与预期相反, 逻辑方向在此对调 */
                    case MOTOR_FWD:   inb = (s < duty[i]); break;
                    case MOTOR_REV:   ina = (s < duty[i]); break;
                    case MOTOR_BRAKE: ina = inb = 1;       break;
                    default: break; /* STOP: 0/0 */
                }
                motor_write(&motors[i], ina, inb);
            }
            usleep(PWM_SLICE_US);
        }
    }
    return NULL;
}

int motor_manager_init(void)
{
    if(inited) return 0;

    motors[0].ina_pin = MOTOR1_INA;
    motors[0].inb_pin = MOTOR1_INB;
    motors[1].ina_pin = MOTOR2_INA;
    motors[1].inb_pin = MOTOR2_INB;

    for(int i = 0; i < MOTOR_NUM; i++) {
        motor_t *m = &motors[i];
        m->dir = MOTOR_STOP;
        m->duty = 0;
        m->last_ina = -1;
        m->last_inb = -1;
        /* 导出并设为输出 (ui.c 的 _gpios_init 已做过, 这里幂等兜底) */
        gpio_init(m->ina_pin, OUT_DIRECTION);
        gpio_init(m->inb_pin, OUT_DIRECTION);
        gpio_set_value(m->ina_pin, 0);
        gpio_set_value(m->inb_pin, 0);
        m->ina_fd = -1;
        m->inb_fd = -1;
#if LV_USE_SIMULATOR == 0
        char path[50];
        snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", m->ina_pin);
        m->ina_fd = open(path, O_WRONLY);
        snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", m->inb_pin);
        m->inb_fd = open(path, O_WRONLY);
#endif
    }

    inited = 1;
#if LV_USE_SIMULATOR == 0
    running = 1;
    if(pthread_create(&pwm_thread, NULL, pwm_loop, NULL) != 0) {
        running = 0;
        inited = 0;
        return -1;
    }
#endif
    return 0;
}

void motor_manager_deinit(void)
{
    if(!inited) return;
    motor_stop_all();
    if(running) {
        running = 0;
        pthread_join(pwm_thread, NULL);
    }
    for(int i = 0; i < MOTOR_NUM; i++) {
        motor_write(&motors[i], 0, 0);
        if(motors[i].ina_fd >= 0) { close(motors[i].ina_fd); motors[i].ina_fd = -1; }
        if(motors[i].inb_fd >= 0) { close(motors[i].inb_fd); motors[i].inb_fd = -1; }
    }
    inited = 0;
}

void motor_set(int motor_id, motor_dir_t dir, int duty)
{
    if(motor_id < 0 || motor_id >= MOTOR_NUM) return;
    if(duty < 0) duty = 0;
    if(duty > 100) duty = 100;
    pthread_mutex_lock(&lock);
    motors[motor_id].dir  = dir;
    motors[motor_id].duty = duty * PWM_SLICES / 100;
    pthread_mutex_unlock(&lock);
}

void motor_stop(int motor_id)
{
    motor_set(motor_id, MOTOR_STOP, 0);
}

void motor_stop_all(void)
{
    for(int i = 0; i < MOTOR_NUM; i++) motor_stop(i);
}