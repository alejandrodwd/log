#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/i2c_master.h"
#include "esp_cam_sensor.h"
#include "esp_sccb_types.h"

typedef struct {
    int sda, scl;
    bool full_size;                     /* 2592x1944 RAW10 (our own mode) */
    const char *driver_format_name;     /* otherwise: one of the driver's modes */
    int ae_target;                      /* 0 = driver default (0x50) */
} sensor_config_t;

typedef struct {
    i2c_master_bus_handle_t bus;
    esp_sccb_io_handle_t sccb;
    esp_cam_sensor_device_t *dev;
} sensor_t;

esp_err_t sensor_start(const sensor_config_t *cfg, sensor_t *out);
esp_err_t sensor_set_ae_target(sensor_t *s, int target);
esp_err_t sensor_write(sensor_t *s, uint16_t reg, uint8_t val);
esp_err_t sensor_read(sensor_t *s, uint16_t reg, uint8_t *val);
