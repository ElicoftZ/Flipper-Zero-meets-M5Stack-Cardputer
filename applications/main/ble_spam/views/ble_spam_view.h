#pragma once

#include <gui/view.h>
#include <gui/view_dispatcher.h>

typedef struct {
    char attack_name[24];
    char device_name[48];
    uint32_t packet_count;
    uint32_t delay_ms;
    /* Measured press -> first PDU in ms (HAL bring-up included on a cold
     * start), so the screen carries the proof that the start is quick. */
    uint32_t start_ms;
    /* Empty while spam runs; the radio refusal text from
     * ble_spam_hal_result_text() when the last cycle was refused. */
    char error[24];
    bool running;
} BleSpamRunningModel;

View* ble_spam_view_alloc(void);
void ble_spam_view_free(View* view);
