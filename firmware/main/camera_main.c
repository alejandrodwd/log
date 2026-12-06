/*
 * Still capture: OV5647 (Pi Camera v1) -> MIPI-CSI -> PSRAM -> USB serial.
 *
 * Raw capture, no colour conversion. No SD card code in this version.
 *
 * Flow: power MIPI PHY -> alloc 2 frame buffers in PSRAM -> init sensor ->
 *       init CSI (+ ISP) -> keep one frame -> stop camera ->
 *       send the frame as base64 text over serial (capture.py decodes it).
 */
#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_private/esp_cache_private.h"   /* declares esp_cache_get_alignment() */
#include "esp_ldo_regulator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/i2c_master.h"
#include "driver/isp.h"
#include "esp_cam_ctlr_csi.h"
#include "esp_cam_ctlr.h"
#include "example_sensor_init.h"
#include "example_config.h"   /* only used for the SCCB (I2C) pin numbers */

static const char *TAG = "rawcam";

/* ------------------------------------------------------------------------
 * Test switches.
 *
 * TEST_SMALL_RAW8 = 1: small 800x640 RAW8 image (the mode Espressif's own
 *                      example uses). Set to 0 later for 1920x1080 RAW10.
 *
 * USE_ISP_PASSTHROUGH = 1: ISP on with raw in = raw out. Required on this
 *                          setup (0 gets no frames).
 * ---------------------------------------------------------------------- */
#define TEST_SMALL_RAW8           0
#define USE_ISP_PASSTHROUGH       1

#if TEST_SMALL_RAW8
#define CAM_HRES                  800
#define CAM_VRES                  1280
#define CAM_FORMAT_NAME           "MIPI_2lane_24Minput_RAW8_800x1280_50fps"
#define CAM_LANE_BITRATE_MBPS     200
#define CAM_COLOR                 CAM_CTLR_COLOR_RAW8
#define ISP_COLOR                 ISP_COLOR_RAW8
#define OUT_BITS_PER_PIXEL        8

#else
#define CAM_HRES                  1280
#define CAM_VRES                  960
#define CAM_FORMAT_NAME           "MIPI_2lane_24Minput_RAW10_1280x960_binning_45fps"
#define CAM_LANE_BITRATE_MBPS     442
#define CAM_COLOR                 CAM_CTLR_COLOR_RAW10
#define ISP_COLOR                 ISP_COLOR_RAW10
#define OUT_BITS_PER_PIXEL        10
#define OUT_FORMAT_NAME           "RAW10"
#endif

/* Frames to skip before keeping one. */
#define SETTLE_FRAMES             10

#define FRAME_BYTES               ((size_t)CAM_HRES * CAM_VRES * OUT_BITS_PER_PIXEL / 8)

/* Two ping-pong frame buffers. Once a frame is chosen as the keeper, the
 * driver is only ever handed the *other* buffer, so the keeper is never
 * overwritten while we send it. */
static uint8_t *s_buf[2];
static size_t s_buf_size;
static int s_next = 1;                       /* toggled before first use -> buffer 0 */
static volatile uint32_t s_frames;           /* frames finished */
static volatile uint32_t s_get_calls;        /* buffers requested by the driver */
static void *volatile s_keeper;
static volatile size_t s_keeper_received;
static SemaphoreHandle_t s_done;

static bool s_get_new_trans(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t *trans, void *user_data)
{
    uint8_t *buf;
    s_get_calls++;
    if (s_keeper) {
        buf = (s_keeper == s_buf[0]) ? s_buf[1] : s_buf[0];
    } else {
        s_next ^= 1;
        buf = s_buf[s_next];
    }
    trans->buffer = buf;
    trans->buflen = s_buf_size;
    return false;
}

static bool s_trans_finished(esp_cam_ctlr_handle_t handle, esp_cam_ctlr_trans_t *trans, void *user_data)
{
    BaseType_t woken = pdFALSE;
    s_frames++;
    if (!s_keeper && s_frames >= SETTLE_FRAMES) {
        s_keeper_received = trans->received_size;   /* drop this line if it doesn't compile */
        s_keeper = trans->buffer;
        xSemaphoreGiveFromISR(s_done, &woken);
    }
    return woken == pdTRUE;
}

/* Send the frame over USB/serial as base64 text so a script on the Mac can rebuild it. */
static void dump_frame_base64(const uint8_t *d, size_t n)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char line[80];
    size_t li = 0;
    int lines = 0;
    printf("\nBEGIN_FRAME %d %d %d %u\n", CAM_HRES, CAM_VRES, OUT_BITS_PER_PIXEL, (unsigned)n);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16;
        if (i + 1 < n) v |= (uint32_t)d[i + 1] << 8;
        if (i + 2 < n) v |= d[i + 2];
        line[li++] = t[(v >> 18) & 63];
        line[li++] = t[(v >> 12) & 63];
        line[li++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        line[li++] = (i + 2 < n) ? t[v & 63] : '=';
        if (li >= 76) {
            line[li] = 0;
            puts(line);
            li = 0;
            if ((++lines & 63) == 0) vTaskDelay(1);
        }
    }
    if (li) { line[li] = 0; puts(line); }
    printf("END_FRAME\n");
    fflush(stdout);
}

void app_main(void)
{
    //---------------MIPI PHY power------------------//
    esp_ldo_channel_handle_t ldo_mipi_phy = NULL;
    esp_ldo_channel_config_t ldo_mipi_phy_config = {
        .chan_id = CONFIG_EXAMPLE_USED_LDO_CHAN_ID,
        .voltage_mv = CONFIG_EXAMPLE_USED_LDO_VOLTAGE_MV,
    };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldo_mipi_phy_config, &ldo_mipi_phy));
    ESP_LOGI(TAG, "MIPI PHY LDO: channel %d at %d mV", CONFIG_EXAMPLE_USED_LDO_CHAN_ID, CONFIG_EXAMPLE_USED_LDO_VOLTAGE_MV);

    //---------------Frame buffers (PSRAM, cache-line aligned)------------------//
    size_t align = 0;
    ESP_ERROR_CHECK(esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &align));
    s_buf_size = (FRAME_BYTES + align - 1) & ~(align - 1);
    for (int i = 0; i < 2; i++) {
        s_buf[i] = heap_caps_aligned_calloc(align, 1, s_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_buf[i]) {
            ESP_LOGE(TAG, "cannot allocate %zu bytes in PSRAM (is CONFIG_SPIRAM enabled?)", s_buf_size);
            return;
        }
        /* Push the zeroes out of the CPU cache now, so they can't overwrite
         * the camera's DMA data later. */
        ESP_ERROR_CHECK(esp_cache_msync(s_buf[i], s_buf_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M));
    }
    ESP_LOGI(TAG, "frame size %zu bytes, buffer %zu bytes x2", FRAME_BYTES, s_buf_size);
    s_done = xSemaphoreCreateBinary();

    //---------------Sensor + SCCB (I2C) init------------------//
    example_sensor_handle_t sensor_handle = {
        .sccb_handle = NULL,
        .i2c_bus_handle = NULL,
    };
    example_sensor_config_t cam_sensor_config = {
        .i2c_port_num = I2C_NUM_0,
        .i2c_sda_io_num = EXAMPLE_MIPI_CSI_CAM_SCCB_SDA_IO,
        .i2c_scl_io_num = EXAMPLE_MIPI_CSI_CAM_SCCB_SCL_IO,
        .port = ESP_CAM_SENSOR_MIPI_CSI,
        .format_name = CAM_FORMAT_NAME,
    };
    example_sensor_init(&cam_sensor_config, &sensor_handle);

    //---------------CSI init------------------//
    esp_cam_ctlr_csi_config_t csi_config = {
        .ctlr_id = 0,
        .h_res = CAM_HRES,
        .v_res = CAM_VRES,
        .lane_bit_rate_mbps = CAM_LANE_BITRATE_MBPS,
        .input_data_color_type = CAM_COLOR,
        .output_data_color_type = CAM_COLOR,
        .data_lane_num = 2,
        .byte_swap_en = false,
        .queue_items = 1,
    };
    esp_cam_ctlr_handle_t cam_handle = NULL;
    esp_err_t ret = esp_cam_new_csi_ctlr(&csi_config, &cam_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "csi init fail[%d]", ret);
        return;
    }

    esp_cam_ctlr_evt_cbs_t cbs = {
        .on_get_new_trans = s_get_new_trans,
        .on_trans_finished = s_trans_finished,
    };
    ESP_ERROR_CHECK(esp_cam_ctlr_register_event_callbacks(cam_handle, &cbs, NULL));
    ESP_ERROR_CHECK(esp_cam_ctlr_enable(cam_handle));

#if USE_ISP_PASSTHROUGH
    //---------------ISP init (raw in = raw out)------------------//
    isp_proc_handle_t isp_proc = NULL;
    esp_isp_processor_cfg_t isp_config = {
        .clk_hz = 80 * 1000 * 1000,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .input_data_color_type = ISP_COLOR,
        .output_data_color_type = ISP_COLOR,
        .has_line_start_packet = false,
        .has_line_end_packet = false,
        .h_res = CAM_HRES,
        .v_res = CAM_VRES,
		.flags.bypass_isp = true,
    };
    ESP_ERROR_CHECK(esp_isp_new_processor(&isp_config, &isp_proc));
    //ESP_ERROR_CHECK(esp_isp_enable(isp_proc));
#endif

    ESP_ERROR_CHECK(esp_cam_ctlr_start(cam_handle));

    //---------------Wait for the keeper frame------------------//
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "no frames in 5 s (buffers requested by driver: %lu, frames finished: %lu)",
                 (unsigned long)s_get_calls, (unsigned long)s_frames);
        esp_cam_ctlr_stop(cam_handle);
        return;
    }
    ESP_ERROR_CHECK(esp_cam_ctlr_stop(cam_handle));
    ESP_ERROR_CHECK(esp_cam_ctlr_disable(cam_handle));

    uint8_t *keeper = (uint8_t *)s_keeper;
    size_t received = s_keeper_received;
    ESP_LOGI(TAG, "captured frame #%lu, driver reports %zu bytes (expected %zu)",
             (unsigned long)s_frames, received, FRAME_BYTES);

    /* DMA wrote to PSRAM behind the cache; invalidate before the CPU reads it. */
    ESP_ERROR_CHECK(esp_cache_msync(keeper, s_buf_size, ESP_CACHE_MSYNC_FLAG_DIR_M2C));

    //---------------Send to the Mac over serial------------------//
    while (1) {                        /* resend the picture every few seconds */
        vTaskDelay(pdMS_TO_TICKS(5000));
        dump_frame_base64(keeper, FRAME_BYTES);
    }
}