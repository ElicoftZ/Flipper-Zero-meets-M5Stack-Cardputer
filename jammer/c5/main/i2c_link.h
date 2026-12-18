#pragma once

#include "esp_err.h"

/*
 * Installs the I2C slave peripheral and starts the register-file task.
 * Must be called after jammer_init() so commands have an engine to drive.
 */
esp_err_t i2c_link_init(void);
