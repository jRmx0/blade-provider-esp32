#pragma once

typedef enum {
    WIFI_STATE_CONNECTING,
    WIFI_STATE_CONNECTED,
    WIFI_STATE_DISCONNECTED,
} wifi_state_t;

/* Written by wifi.c, read by led.c. Assignment of a 32-bit aligned enum is
   atomic on both Xtensa and RISC-V cores, so volatile is sufficient here. */
extern volatile wifi_state_t g_wifi_state;

void led_init(void);
void led_task(void *arg);
