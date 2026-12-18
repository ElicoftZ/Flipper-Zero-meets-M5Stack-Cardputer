#include "esp_check.h"
#include "esp_log.h"

#include "i2c_link.h"
#include "jammer.h"

static const char *TAG = "c5jam";

void app_main(void)
{
    ESP_ERROR_CHECK(jammer_init());
    ESP_ERROR_CHECK(i2c_link_init());
    ESP_LOGI(TAG, "idle: waiting for a command on the I2C link");
}
