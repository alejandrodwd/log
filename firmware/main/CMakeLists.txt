idf_component_register(SRCS "camera_main.c" "sensor.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_mm esp_driver_cam esp_driver_isp esp_driver_i2c esp_driver_sdmmc esp_hw_support esp_timer fatfs sdmmc sensor_init espressif__esp_cam_sensor esp_tinyusb esp_driver_usb_serial_jtag esp_rom)