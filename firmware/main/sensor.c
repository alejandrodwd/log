/*
 * OV5647 bring-up for log, including a full-sensor 2592x1944 RAW10 mode that
 * the esp_cam_sensor driver doesn't ship.
 *
 * The full-size register list is the driver's own 1920x1080 RAW10 table (same
 * 24 MHz input, same PLL, so the same 408 Mbit/s per MIPI lane), with the
 * crop window, output size and line/frame lengths changed to cover the whole
 * pixel array, using the timing the Linux ov5647 driver uses for 2592x1944:
 *   HTS 2844, VTS 1968 -> 81.67 MHz / (2844 * 1968) = 14.6 fps.
 * Window start and offsets are all even, so the Bayer order stays GBRG.
 */
#include <string.h>
#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2c_master.h"
#include "esp_cam_sensor.h"
#include "esp_sccb_i2c.h"
#include "esp_sccb_intf.h"
#include "ov5647.h"
#include "sensor.h"

static const char *TAG = "sensor";

typedef struct {
    uint16_t reg;
    uint8_t val;
} reg_t;                         /* same layout as the driver's ov5647_reginfo_t */
#define REG_END                  0xffff

static const reg_t s_full_regs[] = {
    {0x3034, 0x1a},              /* 10-bit */
    {0x3035, 0x21},
    {0x3036, 0x62},              /* PLL multiplier (as the 1080p mode) */
    {0x303c, 0x11},
    {0x3106, 0xf5},
    {0x3821, 0x02},              /* mirror as the driver's modes, no binning */
    {0x3820, 0x00},              /* no flip, no binning */
    {0x3827, 0xec},
    {0x370c, 0x03},
    {0x3612, 0x5b},
    {0x3618, 0x04},
    {0x5000, 0xff},              /* lens shading + black/white pixel cancel */
    {0x583e, 0xf0},
    {0x583f, 0x4f},
    {0x5003, 0x08},
    {0x5a00, 0x08},
    {0x3000, 0x00},
    {0x3001, 0x00},
    {0x3002, 0x00},
    {0x3016, 0x08},
    {0x3017, 0xe0},
    {0x3018, 0x44},              /* 2-lane MIPI */
    {0x301c, 0xf8},
    {0x301d, 0xf0},
    {0x3a18, 0x03},              /* gain ceiling */
    {0x3a19, 0xff},
    {0x3c00, 0x40},
    {0x3b07, 0x0c},
    {0x380c, 0x0b},              /* HTS = 2844 */
    {0x380d, 0x1c},
    {0x380e, 0x07},              /* VTS = 1968 */
    {0x380f, 0xb0},
    {0x3814, 0x11},              /* no subsampling */
    {0x3815, 0x11},
    {0x3708, 0x64},
    {0x3709, 0x12},
    {0x3808, 0x0a},              /* output 2592 x 1944 */
    {0x3809, 0x20},
    {0x380a, 0x07},
    {0x380b, 0x98},
    {0x3800, 0x00},              /* window: whole array, 0,0 .. 2623,1955 */
    {0x3801, 0x00},
    {0x3802, 0x00},
    {0x3803, 0x00},
    {0x3804, 0x0a},
    {0x3805, 0x3f},
    {0x3806, 0x07},
    {0x3807, 0xa3},
    {0x3811, 0x10},              /* x offset 16 */
    {0x3813, 0x06},              /* y offset 6 */
    {0x3630, 0x2e},
    {0x3632, 0xe2},
    {0x3633, 0x23},
    {0x3634, 0x44},
    {0x3636, 0x06},
    {0x3620, 0x64},
    {0x3621, 0xe0},
    {0x3600, 0x37},
    {0x3704, 0xa0},
    {0x3703, 0x5a},
    {0x3715, 0x78},
    {0x3717, 0x01},
    {0x3731, 0x02},
    {0x370b, 0x60},
    {0x3705, 0x1a},
    {0x3f05, 0x02},
    {0x3f06, 0x10},
    {0x3f01, 0x0a},
    {0x3a08, 0x01},              /* banding steps; the driver recomputes these */
    {0x3a09, 0x08},
    {0x3a0a, 0x00},
    {0x3a0b, 0xdc},
    {0x3a0d, 0x08},
    {0x3a0e, 0x07},
    {0x4001, 0x02},
    {0x4004, 0x04},
    {0x4000, 0x09},
    {0x4837, 0x19},
    {0x4800, 0x34},
    {REG_END, 0x00},
};

static const esp_cam_sensor_isp_info_t s_full_isp_info = {
    .isp_v1_info = {
        .version = SENSOR_ISP_INFO_VERSION_DEFAULT,
        .pclk = 81666700,
        .vts = 1968,
        .hts = 2844,
        .bayer_type = ESP_CAM_SENSOR_BAYER_GBRG,
    },
};

static const esp_cam_sensor_format_t s_full_format = {
    .name = "MIPI_2lane_24Minput_RAW10_2592x1944_15fps",
    .format = ESP_CAM_SENSOR_PIXFORMAT_RAW10,
    .port = ESP_CAM_SENSOR_MIPI_CSI,
    .xclk = 24000000,
    .width = 2592,
    .height = 1944,
    .regs = s_full_regs,
    .regs_size = sizeof(s_full_regs) / sizeof(s_full_regs[0]),
    .fps = 15,
    .isp_info = &s_full_isp_info,
    .mipi_info = {
        .mipi_clk = 81666700ULL * 5,
        .lane_num = 2,
        .line_sync_en = false,
    },
    .reserved = NULL,
};

esp_err_t sensor_write(sensor_t *s, uint16_t reg, uint8_t val)
{
    return esp_sccb_transmit_reg_a16v8(s->sccb, reg, val);
}

esp_err_t sensor_read(sensor_t *s, uint16_t reg, uint8_t *val)
{
    return esp_sccb_transmit_receive_reg_a16v8(s->sccb, reg, val);
}

/* Auto-exposure target: the sensor keeps the average (8-bit) brightness between
 * 0.92x and 1.08x of this. The driver default is 0x50. */
esp_err_t sensor_set_ae_target(sensor_t *s, int target)
{
    int hi = target * 27 / 25, lo = target * 23 / 25;
    int fast_hi = hi * 2 > 255 ? 255 : hi * 2, fast_lo = lo / 2;
    esp_err_t r = ESP_OK;
    r |= sensor_write(s, 0x3a0f, hi);
    r |= sensor_write(s, 0x3a10, lo);
    r |= sensor_write(s, 0x3a1b, hi);
    r |= sensor_write(s, 0x3a1e, lo);
    r |= sensor_write(s, 0x3a11, fast_hi);
    r |= sensor_write(s, 0x3a1f, fast_lo);
    return r;
}

esp_err_t sensor_start(const sensor_config_t *cfg, sensor_t *out)
{
    i2c_master_bus_config_t bus_cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .sda_io_num = cfg->sda,
        .scl_io_num = cfg->scl,
        .i2c_port = I2C_NUM_0,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &out->bus), TAG, "i2c bus");

    sccb_i2c_config_t sccb_cfg = {
        .scl_speed_hz = 10000,          /* as the ESP-IDF camera examples */
        .device_address = OV5647_SCCB_ADDR,
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
    };
    ESP_RETURN_ON_ERROR(sccb_new_i2c_io(out->bus, &sccb_cfg, &out->sccb), TAG, "sccb");

    esp_cam_sensor_config_t cam_cfg = {
        .sccb_handle = out->sccb,
        .reset_pin = -1,
        .pwdn_pin = -1,
        .xclk_pin = -1,
        .sensor_port = ESP_CAM_SENSOR_MIPI_CSI,
    };
    out->dev = ov5647_detect(&cam_cfg);
    ESP_RETURN_ON_FALSE(out->dev, ESP_ERR_NOT_FOUND, TAG, "no OV5647 found");

    const esp_cam_sensor_format_t *fmt = NULL;
    if (cfg->full_size) {
        fmt = &s_full_format;
    } else {
        esp_cam_sensor_format_array_t arr = {0};
        esp_cam_sensor_query_format(out->dev, &arr);
        for (int i = 0; i < arr.count; i++) {
            if (!strcmp(arr.format_array[i].name, cfg->driver_format_name)) fmt = &arr.format_array[i];
        }
        ESP_RETURN_ON_FALSE(fmt, ESP_ERR_NOT_FOUND, TAG, "format %s not found", cfg->driver_format_name);
    }
    ESP_RETURN_ON_ERROR(esp_cam_sensor_set_format(out->dev, fmt), TAG, "set format");
    ESP_LOGI(TAG, "mode %s", fmt->name);

    if (cfg->ae_target) ESP_RETURN_ON_ERROR(sensor_set_ae_target(out, cfg->ae_target), TAG, "AE target");

    int on = 1;
    ESP_RETURN_ON_ERROR(esp_cam_sensor_ioctl(out->dev, ESP_CAM_SENSOR_IOC_S_STREAM, &on), TAG, "stream on");
    return ESP_OK;
}
