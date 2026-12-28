#include "ui_XiaozhiPage.h"

#include <stdio.h>
#include <string.h>

#include "xiaozhi_native_bridge.h"

LV_FONT_DECLARE(xiaozhi_font_16);

#define XIAOZHI_IMAGE(name) extern const lv_image_dsc_t xiaozhi_emotion_##name
XIAOZHI_IMAGE(angry);
XIAOZHI_IMAGE(confident);
XIAOZHI_IMAGE(confused);
XIAOZHI_IMAGE(crying);
XIAOZHI_IMAGE(delicious);
XIAOZHI_IMAGE(disappointed);
XIAOZHI_IMAGE(disgusted);
XIAOZHI_IMAGE(embarrassed);
XIAOZHI_IMAGE(excited);
XIAOZHI_IMAGE(funny);
XIAOZHI_IMAGE(happy);
XIAOZHI_IMAGE(laughing);
XIAOZHI_IMAGE(listening);
XIAOZHI_IMAGE(loving);
XIAOZHI_IMAGE(neutral);
XIAOZHI_IMAGE(relaxed);
XIAOZHI_IMAGE(sad);
XIAOZHI_IMAGE(scared);
XIAOZHI_IMAGE(shocked);
XIAOZHI_IMAGE(silly);
XIAOZHI_IMAGE(sleepy);
XIAOZHI_IMAGE(surprised);
XIAOZHI_IMAGE(thinking);
XIAOZHI_IMAGE(winking);
XIAOZHI_IMAGE(worried);
#undef XIAOZHI_IMAGE

///////////////////// VARIABLES ////////////////////

static lv_obj_t * ui_XiaozhiScreen;
static lv_obj_t * ui_StatusLabel;
static lv_obj_t * ui_TranscriptLabel;
static lv_obj_t * ui_ActivationLabel;
static lv_obj_t * ui_FaceImage;
static lv_obj_t * ui_TalkButton;
static lv_obj_t * ui_TalkLabel;
static lv_obj_t * ui_ExitButton;
static lv_timer_t * ui_XiaozhiTimer = NULL;
static bool ui_XiaozhiExitPending = false;
static int ui_XiaozhiLastState = -1;
static int ui_XiaozhiLastRunning = -1;
static const lv_image_dsc_t * ui_XiaozhiCurrentImage = NULL;

///////////////////// HELPERS ////////////////////

static void xiaozhi_set_label(lv_obj_t * label, const char * text)
{
    if(label == NULL || text == NULL) return;
    const char * current = lv_label_get_text(label);
    if(current != NULL && strcmp(current, text) == 0) return;
    lv_label_set_text(label, text);
}

static lv_obj_t * xiaozhi_make_button(lv_obj_t * parent, const char * text,
                                      int width, int height, lv_color_t color,
                                      lv_event_cb_t callback)
{
    lv_obj_t * button = lv_button_create(parent);
    lv_obj_set_size(button, width, height);
    lv_obj_set_style_radius(button, 8, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(button, color, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t * label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &xiaozhi_font_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(label, lv_color_hex(0xffffff),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, callback, LV_EVENT_CLICKED, NULL);
    return button;
}

static const char * xiaozhi_localize_status(const xiaozhi_native_snapshot_t * snapshot)
{
    if(snapshot == NULL) return "";
    if(strcmp(snapshot->status, "STARTING") == 0) return "正在启动";
    if(strcmp(snapshot->status, "READY") == 0 || strcmp(snapshot->status, "Ready") == 0)
        return "准备就绪";
    if(strcmp(snapshot->status, "LISTENING") == 0) return "正在聆听";
    if(strcmp(snapshot->status, "THINKING") == 0) return "思考中";
    if(strcmp(snapshot->status, "SPEAKING") == 0) return "正在说话";
    if(strcmp(snapshot->status, "OFFLINE") == 0) return "网络离线";
    if(strcmp(snapshot->status, "BINDING") == 0) return "正在绑定";
    if(strcmp(snapshot->status, "DISCONNECTED") == 0) return "连接已断开";
    if(strcmp(snapshot->status, "ERROR") == 0) return "连接失败";
    if(snapshot->status[0] != '\0') return snapshot->status;

    switch(snapshot->state) {
        case XIAOZHI_NATIVE_STATE_LISTENING: return "正在聆听";
        case XIAOZHI_NATIVE_STATE_THINKING: return "思考中";
        case XIAOZHI_NATIVE_STATE_SPEAKING: return "正在说话";
        case XIAOZHI_NATIVE_STATE_BINDING: return "正在绑定";
        case XIAOZHI_NATIVE_STATE_OFFLINE: return "网络离线";
        case XIAOZHI_NATIVE_STATE_ERROR: return "连接失败";
        default: return "准备就绪";
    }
}

static const lv_image_dsc_t * xiaozhi_lookup_emotion(const char * emotion)
{
    if(emotion == NULL || emotion[0] == '\0') return &xiaozhi_emotion_neutral;
    if(strcmp(emotion, "angry") == 0) return &xiaozhi_emotion_angry;
    if(strcmp(emotion, "confident") == 0) return &xiaozhi_emotion_confident;
    if(strcmp(emotion, "confused") == 0) return &xiaozhi_emotion_confused;
    if(strcmp(emotion, "crying") == 0) return &xiaozhi_emotion_crying;
    if(strcmp(emotion, "delicious") == 0) return &xiaozhi_emotion_delicious;
    if(strcmp(emotion, "disappointed") == 0) return &xiaozhi_emotion_disappointed;
    if(strcmp(emotion, "disgusted") == 0) return &xiaozhi_emotion_disgusted;
    if(strcmp(emotion, "embarrassed") == 0) return &xiaozhi_emotion_embarrassed;
    if(strcmp(emotion, "excited") == 0) return &xiaozhi_emotion_excited;
    if(strcmp(emotion, "funny") == 0) return &xiaozhi_emotion_funny;
    if(strcmp(emotion, "happy") == 0) return &xiaozhi_emotion_happy;
    if(strcmp(emotion, "laughing") == 0) return &xiaozhi_emotion_laughing;
    if(strcmp(emotion, "loving") == 0) return &xiaozhi_emotion_loving;
    if(strcmp(emotion, "relaxed") == 0) return &xiaozhi_emotion_relaxed;
    if(strcmp(emotion, "sad") == 0) return &xiaozhi_emotion_sad;
    if(strcmp(emotion, "scared") == 0) return &xiaozhi_emotion_scared;
    if(strcmp(emotion, "shocked") == 0) return &xiaozhi_emotion_shocked;
    if(strcmp(emotion, "silly") == 0) return &xiaozhi_emotion_silly;
    if(strcmp(emotion, "sleepy") == 0) return &xiaozhi_emotion_sleepy;
    if(strcmp(emotion, "surprised") == 0) return &xiaozhi_emotion_surprised;
    if(strcmp(emotion, "thinking") == 0) return &xiaozhi_emotion_thinking;
    if(strcmp(emotion, "winking") == 0) return &xiaozhi_emotion_winking;
    if(strcmp(emotion, "worried") == 0) return &xiaozhi_emotion_worried;
    return &xiaozhi_emotion_neutral;
}

static const lv_image_dsc_t * xiaozhi_pick_image(const xiaozhi_native_snapshot_t * snapshot)
{
    if(snapshot == NULL) return &xiaozhi_emotion_relaxed;
    switch(snapshot->state) {
        case XIAOZHI_NATIVE_STATE_LISTENING:
            return &xiaozhi_emotion_listening;
        case XIAOZHI_NATIVE_STATE_THINKING:
            return &xiaozhi_emotion_thinking;
        case XIAOZHI_NATIVE_STATE_SPEAKING:
            if(snapshot->emotion[0] == '\0' || strcmp(snapshot->emotion, "neutral") == 0)
                return &xiaozhi_emotion_happy;
            return xiaozhi_lookup_emotion(snapshot->emotion);
        case XIAOZHI_NATIVE_STATE_BINDING:
            return &xiaozhi_emotion_confident;
        case XIAOZHI_NATIVE_STATE_OFFLINE:
            return &xiaozhi_emotion_sad;
        case XIAOZHI_NATIVE_STATE_ERROR:
            return &xiaozhi_emotion_worried;
        default:
            return &xiaozhi_emotion_relaxed;
    }
}

static bool xiaozhi_in_conversation(int state)
{
    return state == XIAOZHI_NATIVE_STATE_LISTENING ||
           state == XIAOZHI_NATIVE_STATE_THINKING ||
           state == XIAOZHI_NATIVE_STATE_SPEAKING;
}

static void xiaozhi_apply_snapshot(const xiaozhi_native_snapshot_t * snapshot)
{
    if(snapshot == NULL) return;

    if(ui_XiaozhiExitPending) {
        xiaozhi_set_label(ui_StatusLabel, "正在退出");
        return;
    }

    xiaozhi_set_label(ui_StatusLabel, xiaozhi_localize_status(snapshot));
    xiaozhi_set_label(ui_TranscriptLabel, snapshot->transcript);

    const lv_image_dsc_t * face_image = xiaozhi_pick_image(snapshot);
    if(ui_FaceImage != NULL && face_image != ui_XiaozhiCurrentImage) {
        lv_image_set_src(ui_FaceImage, face_image);
        ui_XiaozhiCurrentImage = face_image;
    }

    if(snapshot->state == XIAOZHI_NATIVE_STATE_BINDING &&
       snapshot->activation_code[0] != '\0') {
        char activation[96];
        snprintf(activation, sizeof(activation),
                 "绑定码: %s\n请到 xiaozhi.me 绑定设备", snapshot->activation_code);
        xiaozhi_set_label(ui_ActivationLabel, activation);
        lv_obj_remove_flag(ui_ActivationLabel, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ui_ActivationLabel, LV_OBJ_FLAG_HIDDEN);
    }

    if(snapshot->state != ui_XiaozhiLastState ||
       snapshot->running != ui_XiaozhiLastRunning) {
        const bool in_conversation = xiaozhi_in_conversation(snapshot->state);
        xiaozhi_set_label(ui_TalkLabel,
                          snapshot->running && in_conversation ? "结束" : "说话");
        lv_obj_set_style_bg_color(ui_TalkButton,
                                  in_conversation ? lv_color_hex(0x943a3a)
                                                  : lv_color_hex(0x2f6fb0),
                                  LV_PART_MAIN | LV_STATE_DEFAULT);
        ui_XiaozhiLastState = snapshot->state;
        ui_XiaozhiLastRunning = snapshot->running;
    }
}

///////////////////// EVENTS ////////////////////

static void xiaozhi_talk_event_cb(lv_event_t * event)
{
    if(lv_event_get_code(event) != LV_EVENT_CLICKED) return;
    if(ui_XiaozhiExitPending || !xiaozhi_native_is_running()) return;
    xiaozhi_native_toggle_talk();
}

static void xiaozhi_exit_event_cb(lv_event_t * event)
{
    if(lv_event_get_code(event) != LV_EVENT_CLICKED) return;
    if(ui_XiaozhiExitPending) return;
    ui_XiaozhiExitPending = true;
    xiaozhi_set_label(ui_StatusLabel, "正在退出");
    xiaozhi_native_request_stop();
}

static void xiaozhi_timer_cb(lv_timer_t * timer)
{
    (void)timer;
    xiaozhi_native_snapshot_t snapshot;
    xiaozhi_native_snapshot(&snapshot);

    if(ui_XiaozhiExitPending) {
        xiaozhi_set_label(ui_StatusLabel, "正在退出");
        if(!snapshot.running) {
            xiaozhi_native_stop();
            if(ui_XiaozhiTimer != NULL) {
                lv_timer_delete(ui_XiaozhiTimer);
                ui_XiaozhiTimer = NULL;
            }
            ui_XiaozhiExitPending = false;
            lv_lib_pm_OpenPrePage(&page_manager);
        }
        return;
    }

    xiaozhi_apply_snapshot(&snapshot);
}

///////////////////// SCREEN init ////////////////////

void ui_XiaozhiPage_init(void)
{
    ui_XiaozhiExitPending = false;
    ui_XiaozhiLastState = -1;
    ui_XiaozhiLastRunning = -1;
    ui_XiaozhiCurrentImage = NULL;

    ui_XiaozhiScreen = lv_obj_create(NULL);
    lv_obj_remove_flag(ui_XiaozhiScreen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(ui_XiaozhiScreen, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(ui_XiaozhiScreen, lv_color_hex(0x101418),
                              LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ui_XiaozhiScreen, LV_OPA_COVER,
                            LV_PART_MAIN | LV_STATE_DEFAULT);

    lv_obj_t * title = lv_label_create(ui_XiaozhiScreen);
    lv_label_set_text(title, "小智");
    lv_obj_set_style_text_font(title, &xiaozhi_font_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(title, lv_color_hex(0xe6edf3),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_pos(title, 10, 9);

    ui_StatusLabel = lv_label_create(ui_XiaozhiScreen);
    lv_label_set_text(ui_StatusLabel, "正在启动");
    lv_obj_set_style_text_font(ui_StatusLabel, &xiaozhi_font_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui_StatusLabel, lv_color_hex(0x9aa8b2),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui_StatusLabel, LV_ALIGN_TOP_MID, 0, 10);

    ui_ExitButton = xiaozhi_make_button(ui_XiaozhiScreen, "退出", 64, 28,
                                         lv_color_hex(0x4a5560),
                                         xiaozhi_exit_event_cb);
    lv_obj_set_pos(ui_ExitButton, 250, 6);

    ui_FaceImage = lv_image_create(ui_XiaozhiScreen);
    lv_image_set_src(ui_FaceImage, &xiaozhi_emotion_relaxed);
    lv_obj_align(ui_FaceImage, LV_ALIGN_CENTER, 0, -18);
    lv_obj_remove_flag(ui_FaceImage, LV_OBJ_FLAG_CLICKABLE);

    ui_ActivationLabel = lv_label_create(ui_XiaozhiScreen);
    lv_label_set_text(ui_ActivationLabel, "");
    lv_obj_set_width(ui_ActivationLabel, 300);
    lv_label_set_long_mode(ui_ActivationLabel, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(ui_ActivationLabel, &xiaozhi_font_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui_ActivationLabel, lv_color_hex(0xf0b429),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_align(ui_ActivationLabel, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui_ActivationLabel, LV_ALIGN_CENTER, 0, 58);
    lv_obj_add_flag(ui_ActivationLabel, LV_OBJ_FLAG_HIDDEN);

    ui_TranscriptLabel = lv_label_create(ui_XiaozhiScreen);
    lv_label_set_text(ui_TranscriptLabel, "");
    lv_obj_set_width(ui_TranscriptLabel, 304);
    lv_label_set_long_mode(ui_TranscriptLabel, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_height(ui_TranscriptLabel, 42,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(ui_TranscriptLabel, &xiaozhi_font_16,
                               LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(ui_TranscriptLabel, lv_color_hex(0xcfd8e0),
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_text_align(ui_TranscriptLabel, LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_align(ui_TranscriptLabel, LV_ALIGN_BOTTOM_MID, 0, -52);

    ui_TalkButton = xiaozhi_make_button(ui_XiaozhiScreen, "说话", 110, 38,
                                         lv_color_hex(0x2f6fb0),
                                         xiaozhi_talk_event_cb);
    lv_obj_align(ui_TalkButton, LV_ALIGN_BOTTOM_MID, 0, -6);
    ui_TalkLabel = lv_obj_get_child(ui_TalkButton, 0);

    lv_scr_load_anim(ui_XiaozhiScreen, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 100, 0, true);

    xiaozhi_native_start();
    ui_XiaozhiTimer = lv_timer_create(xiaozhi_timer_cb, 50, NULL);
}

///////////////////// SCREEN deinit ////////////////////

void ui_XiaozhiPage_deinit(void)
{
    if(ui_XiaozhiTimer != NULL) {
        lv_timer_delete(ui_XiaozhiTimer);
        ui_XiaozhiTimer = NULL;
    }
    xiaozhi_native_request_stop();
    xiaozhi_native_stop();
    ui_XiaozhiExitPending = false;
    ui_XiaozhiScreen = NULL;
    ui_StatusLabel = NULL;
    ui_TranscriptLabel = NULL;
    ui_ActivationLabel = NULL;
    ui_FaceImage = NULL;
    ui_XiaozhiCurrentImage = NULL;
    ui_TalkButton = NULL;
    ui_TalkLabel = NULL;
    ui_ExitButton = NULL;
}
