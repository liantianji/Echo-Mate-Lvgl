#ifndef ZHI_EYE_PORT_XIAOZHI_NATIVE_BRIDGE_H
#define ZHI_EYE_PORT_XIAOZHI_NATIVE_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    XIAOZHI_NATIVE_STATE_IDLE = 0,
    XIAOZHI_NATIVE_STATE_LISTENING = 1,
    XIAOZHI_NATIVE_STATE_THINKING = 2,
    XIAOZHI_NATIVE_STATE_SPEAKING = 3,
    XIAOZHI_NATIVE_STATE_BINDING = 4,
    XIAOZHI_NATIVE_STATE_OFFLINE = 5,
    XIAOZHI_NATIVE_STATE_ERROR = 6,
};

typedef struct {
    int32_t running;
    int32_t state;
    int32_t network_online;
    int32_t bound;
    uint64_t revision;
    char status[64];
    char transcript[512];
    char emotion[32];
    char activation_code[32];
} xiaozhi_native_snapshot_t;

// Starts the in-process Xiaozhi runtime. This function returns immediately;
// network, audio, and MCP work runs on the ZhiBot agent threads.
void xiaozhi_native_start(void);

// Posts kExitApp without waiting, allowing the LVGL loop to remain responsive.
void xiaozhi_native_request_stop(void);

// Requests stop and joins the ZhiBot runtime. Safe to call repeatedly.
void xiaozhi_native_stop(void);

int32_t xiaozhi_native_is_running(void);
void xiaozhi_native_toggle_talk(void);
void xiaozhi_native_snapshot(xiaozhi_native_snapshot_t* out);

#ifdef __cplusplus
}
#endif

#endif  // ZHI_EYE_PORT_XIAOZHI_NATIVE_BRIDGE_H
