#include "ui_MotorPage.h"
#include "../../../common/motor_manager/motor_manager.h"
#include <stdint.h>

///////////////////// VARIABLES ////////////////////

#define BOTH_ID 2                 /* "同时" 控制行 */
#define ROW_NUM 3

/* 有线 PCB 安全保护: 每次启动前进/反转后自动停止 */
#define MOTOR_AUTO_STOP_MS 2000U

static lv_obj_t * ui_MotorScreen;
static lv_obj_t * ui_DirBtn[ROW_NUM][3];      /* 正转 / 停止 / 反转 */
static lv_obj_t * ui_SpeedSlider[ROW_NUM];
static lv_obj_t * ui_SpeedLabel[ROW_NUM];

static motor_dir_t cur_dir[ROW_NUM];
static int cur_duty[ROW_NUM];

/* 每个电机一个自动停止定时器; "同时" 按钮会给两路分别启动定时器 */
static lv_timer_t * auto_stop_timer[MOTOR_NUM];
static int auto_stop_timer_id[MOTOR_NUM];

typedef struct {
    int id;
    motor_dir_t dir;
} dir_btn_data_t;
static dir_btn_data_t dir_btn_data[ROW_NUM][3];

static const char * dir_txt[3] = {"正转", "停止", "反转"};
static const motor_dir_t dir_map[3] = {MOTOR_FWD, MOTOR_STOP, MOTOR_REV};

///////////////////// FUNCTIONS ////////////////////

static void back_btn_event_cb(lv_event_t * e)
{
    if(lv_event_get_code(e) == LV_EVENT_CLICKED) {
        lv_lib_pm_OpenPrePage(&page_manager);
    }
}

/* 高亮某一行的当前方向按钮 */
static void dir_highlight(int row, motor_dir_t dir)
{
    for(int i = 0; i < 3; i++) {
        if(dir_map[i] == dir)
            lv_obj_add_state(ui_DirBtn[row][i], LV_STATE_CHECKED);
        else
            lv_obj_remove_state(ui_DirBtn[row][i], LV_STATE_CHECKED);
    }
}

static void auto_stop_cancel(int id)
{
    if(id < 0 || id >= MOTOR_NUM) return;
    if(auto_stop_timer[id]) {
        lv_timer_delete(auto_stop_timer[id]);
        auto_stop_timer[id] = NULL;
    }
}

static void auto_stop_timer_cb(lv_timer_t * timer);
static void auto_stop_start(int id)
{
    auto_stop_cancel(id);
    auto_stop_timer_id[id] = id;
    auto_stop_timer[id] = lv_timer_create(auto_stop_timer_cb, MOTOR_AUTO_STOP_MS,
                                          &auto_stop_timer_id[id]);
}

static void motor_stop_update_ui(int id)
{
    if(id < 0 || id >= MOTOR_NUM) return;
    cur_dir[id] = MOTOR_STOP;
    motor_stop(id);
    dir_highlight(id, MOTOR_STOP);

    /* "同时" 行跟随两路实际状态: 同方向保持高亮, 方向不同则不选 */
    if(cur_dir[MOTOR_1] == cur_dir[MOTOR_2])
        dir_highlight(BOTH_ID, cur_dir[MOTOR_1]);
    else
        dir_highlight(BOTH_ID, MOTOR_STOP);
}

static void auto_stop_timer_cb(lv_timer_t * timer)
{
    int id = *(int *)lv_timer_get_user_data(timer);
    auto_stop_timer[id] = NULL;
    lv_timer_delete(timer);
    motor_stop_update_ui(id);
}

static void dir_btn_event_cb(lv_event_t * e)
{
    if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    dir_btn_data_t * d = (dir_btn_data_t *)lv_event_get_user_data(e);
    bool auto_run = (d->dir == MOTOR_FWD || d->dir == MOTOR_REV);
    cur_dir[d->id] = d->dir;

    if(d->id == BOTH_ID) {
        /* 同时控制: 两路同方向, 速度取本行滑条值, 并同步到两路单独行 */
        for(int m = 0; m < MOTOR_NUM; m++) {
            cur_dir[m]  = d->dir;
            cur_duty[m] = cur_duty[BOTH_ID];
            lv_slider_set_value(ui_SpeedSlider[m], cur_duty[BOTH_ID], LV_ANIM_OFF);
            lv_label_set_text_fmt(ui_SpeedLabel[m], "%d%%", cur_duty[BOTH_ID]);
            motor_set(m, d->dir, cur_duty[BOTH_ID]);
            dir_highlight(m, d->dir);

            if(auto_run)
                auto_stop_start(m);
            else
                auto_stop_cancel(m);
        }
        dir_highlight(BOTH_ID, d->dir);
    } else {
        motor_set(d->id, d->dir, cur_duty[d->id]);
        dir_highlight(d->id, d->dir);

        if(auto_run)
            auto_stop_start(d->id);
        else
            auto_stop_cancel(d->id);
    }
}

static void speed_slider_event_cb(lv_event_t * e)
{
    if(lv_event_get_code(e) != LV_EVENT_VALUE_CHANGED) return;
    int id = (int)(intptr_t)lv_event_get_user_data(e);
    int v = lv_slider_get_value(ui_SpeedSlider[id]);
    cur_duty[id] = v;
    lv_label_set_text_fmt(ui_SpeedLabel[id], "%d%%", v);

    if(id == BOTH_ID) {
        /* 同时调速: 两路都改, 单独行滑条同步显示 */
        for(int m = 0; m < MOTOR_NUM; m++) {
            cur_duty[m] = v;
            lv_slider_set_value(ui_SpeedSlider[m], v, LV_ANIM_OFF);
            lv_label_set_text_fmt(ui_SpeedLabel[m], "%d%%", v);
            motor_set(m, cur_dir[m], v);
        }
    } else {
        motor_set(id, cur_dir[id], v);
    }
}

static void motor_panel_create(lv_obj_t * parent, int id, int y)
{
    lv_obj_t * panel = lv_obj_create(parent);
    lv_obj_set_size(panel, 304, 64);
    lv_obj_set_align(panel, LV_ALIGN_TOP_MID);
    lv_obj_set_y(panel, y);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(panel, 10, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(panel, 3, LV_PART_MAIN | LV_STATE_DEFAULT);

    /* 行名: 同时 / 电机1 / 电机2 */
    lv_obj_t * name = lv_label_create(panel);
    if(id == BOTH_ID)
        lv_label_set_text(name, "同时");
    else
        lv_label_set_text_fmt(name, "电机%d", id + 1);
    lv_obj_set_style_text_font(name, &ui_font_alipuhui16, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_pos(name, 2, 6);

    /* 方向按钮 正转 / 停止 / 反转 */
    for(int i = 0; i < 3; i++) {
        lv_obj_t * btn = lv_button_create(panel);
        lv_obj_set_size(btn, 60, 30);
        lv_obj_set_pos(btn, 56 + i * 70, 2);
        lv_obj_set_style_radius(btn, 8, LV_PART_MAIN | LV_STATE_DEFAULT);

        lv_obj_t * label = lv_label_create(btn);
        lv_label_set_text(label, dir_txt[i]);
        lv_obj_set_style_text_font(label, &ui_font_alipuhui16, LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_center(label);

        /* 选中态配色: 正转蓝 / 停止灰 / 反转红 */
        lv_color_t c = (i == 0) ? lv_palette_main(LV_PALETTE_BLUE) :
                       (i == 1) ? lv_palette_main(LV_PALETTE_GREY) :
                                  lv_palette_main(LV_PALETTE_RED);
        lv_obj_set_style_bg_color(btn, c, LV_PART_MAIN | LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(btn, 255, LV_PART_MAIN | LV_STATE_CHECKED);

        dir_btn_data[id][i].id  = id;
        dir_btn_data[id][i].dir = dir_map[i];
        lv_obj_add_event_cb(btn, dir_btn_event_cb, LV_EVENT_CLICKED, &dir_btn_data[id][i]);
        ui_DirBtn[id][i] = btn;
    }

    /* 速度滑条 0~100% */
    lv_obj_t * slider = lv_slider_create(panel);
    lv_slider_set_range(slider, 0, 100);
    lv_slider_set_value(slider, cur_duty[id], LV_ANIM_OFF);
    lv_obj_set_size(slider, 190, 10);
    lv_obj_set_pos(slider, 56, 40);
    lv_obj_add_event_cb(slider, speed_slider_event_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)id);
    ui_SpeedSlider[id] = slider;

    lv_obj_t * pct = lv_label_create(panel);
    lv_label_set_text_fmt(pct, "%d%%", cur_duty[id]);
    lv_obj_set_style_text_font(pct, &ui_font_alipuhui16, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_pos(pct, 252, 36);
    ui_SpeedLabel[id] = pct;
}

///////////////////// SCREEN init ////////////////////

void ui_MotorPage_init(void)
{
    motor_manager_init();

    /* 每次进入页面复位为停止状态, 保证安全 */
    for(int i = 0; i < ROW_NUM; i++) {
        cur_dir[i]  = MOTOR_STOP;
        cur_duty[i] = 50;
    }
    motor_stop_all();

    ui_MotorScreen = lv_obj_create(NULL);
    lv_obj_remove_flag(ui_MotorScreen, LV_OBJ_FLAG_SCROLLABLE);

    /* 返回按钮 */
    lv_obj_t * back = lv_button_create(ui_MotorScreen);
    lv_obj_set_size(back, 44, 28);
    lv_obj_set_pos(back, 4, 4);
    lv_obj_t * back_label = lv_label_create(back);
    lv_label_set_text(back_label, LV_SYMBOL_LEFT);
    lv_obj_center(back_label);
    lv_obj_add_event_cb(back, back_btn_event_cb, LV_EVENT_CLICKED, NULL);

    /* 标题 */
    lv_obj_t * title = lv_label_create(ui_MotorScreen);
    lv_label_set_text(title, "电机测试");
    lv_obj_set_style_text_font(title, &ui_font_alipuhui20, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_align(title, LV_ALIGN_TOP_MID);
    lv_obj_set_y(title, 8);

    /* 三行: 同时 / 电机1 / 电机2 */
    motor_panel_create(ui_MotorScreen, BOTH_ID, 38);
    motor_panel_create(ui_MotorScreen, MOTOR_1, 106);
    motor_panel_create(ui_MotorScreen, MOTOR_2, 174);

    /* 默认高亮 停止 */
    for(int i = 0; i < ROW_NUM; i++)
        dir_highlight(i, MOTOR_STOP);

    /* load page */
    lv_scr_load_anim(ui_MotorScreen, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 100, 0, true);
}

///////////////////// SCREEN deinit ////////////////////

void ui_MotorPage_deinit(void)
{
    /* 离开页面时停止所有电机, 防止后台一直转 */
    motor_stop_all();
}