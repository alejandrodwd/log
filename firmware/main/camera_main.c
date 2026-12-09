/*
 * log: still capture to SD card.
 *
 * OV5647 (Pi Camera v1) -> MIPI-CSI -> ISP (bypassed) -> PSRAM -> microSD.
 * No colour processing on the camera: each photo is the sensor's packed
 * MIPI RAW10 data, written as-is to /sdcard/IMG_nnnn.RAW.
 *
 * Every boot takes one photo. Pressing BOOT (GPIO35) takes another.
 *
 * Board (DFRobot FireBeetle 2 ESP32-P4):
 *   SD card on SDMMC slot 0 IO MUX pins: CLK 43, CMD 44, D0-D3 39-42.
 *   Card IO voltage comes from on-chip LDO channel 4 (ESP_LDO_VO4).
 *   Card VDD is switched by a P-MOSFET whose gate is SD1_PWRN = GPIO45
 *   (low = powered; a pull-down on the board keeps it on by default).
 */
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include "sdkconfig.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_private/esp_cache_private.h"   /* declares esp_cache_get_alignment() */
#include "esp_ldo_regulator.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "driver/i2c_master.h"
#include "driver/isp.h"
#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"
#include "esp_vfs_fat.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "esp_cam_ctlr_csi.h"
#include "esp_cam_ctlr.h"
#include "hal/isp_ll.h"
#include "sensor.h"
#include "example_config.h"   /* only used for the SCCB (I2C) pin numbers */

static const char *TAG = "log";

/* ------------------------------------------------------------------------
 * Sensor mode. Full size is the OV5647's whole pixel array, using our own
 * register list (sensor.c). The ESP-IDF ISP driver refuses frames wider than
 * 1920, but the ISP is bypassed here and its size registers are 12 bits wide,
 * so we create it at 1920x1080 and then write the real size into it.
 * ---------------------------------------------------------------------- */
#define FULL_SIZE                 1

#if FULL_SIZE
#define CAM_HRES                  2592
#define CAM_VRES                  1944
#else
#define CAM_HRES                  1920
#define CAM_VRES                  1080
#define CAM_FORMAT_NAME           "MIPI_2lane_24Minput_RAW10_1920x1080_30fps"
#endif
#define CAM_LANE_BITRATE_MBPS     408   /* 81.67 MHz pixel clock x 10 bits / 2 lanes */

/* Auto-exposure target (sensor default 0x50). Lower keeps more highlight
 * detail in the raw file; the develop step brightens it back up. */
#define AE_TARGET                 0x30
#define CAM_COLOR                 CAM_CTLR_COLOR_RAW10
#define ISP_COLOR                 ISP_COLOR_RAW10
#define OUT_BITS_PER_PIXEL        10

/* Frames to skip before keeping one (lets auto exposure settle). */
#define SETTLE_FRAMES             20

#define FRAME_BYTES               ((size_t)CAM_HRES * CAM_VRES * OUT_BITS_PER_PIXEL / 8)

/* ---- SD card ---- */
#define SD_MOUNT                  "/sdcard"
#define SD_PIN_PWRN               GPIO_NUM_45
#define SD_LDO_CHAN               4
#define SHUTTER_PIN               GPIO_NUM_35   /* BOOT button, has a pull-up */

/* ------------------------------------------------------------------------
 * Frame capture. Two ping-pong buffers; once a frame is chosen as the keeper,
 * the driver only gets the other buffer so the keeper is never overwritten.
 * ---------------------------------------------------------------------- */
static uint8_t *s_buf[2];
static size_t s_buf_size;
static int s_next = 1;
static volatile uint32_t s_frames;
static volatile uint32_t s_get_calls;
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
        s_keeper_received = trans->received_size;
        s_keeper = trans->buffer;
        xSemaphoreGiveFromISR(s_done, &woken);
    }
    return woken == pdTRUE;
}

/* Run the camera until a settled frame arrives, then stop it.
 * Returns the frame (cache already invalidated) or NULL. */
static uint8_t *capture_frame_once(esp_cam_ctlr_handle_t cam)
{
    s_keeper = NULL;
    s_frames = 0;
    s_get_calls = 0;
    xSemaphoreTake(s_done, 0);

    ESP_ERROR_CHECK(esp_cam_ctlr_start(cam));
    bool ok = xSemaphoreTake(s_done, pdMS_TO_TICKS(5000)) == pdTRUE;
    ESP_ERROR_CHECK(esp_cam_ctlr_stop(cam));
    if (!ok) {
        ESP_LOGE(TAG, "no frames in 5 s (buffers requested: %lu, frames finished: %lu)",
                 (unsigned long)s_get_calls, (unsigned long)s_frames);
        return NULL;
    }
    uint8_t *keeper = (uint8_t *)s_keeper;
    ESP_LOGI(TAG, "captured frame #%lu, driver reports %zu bytes (expected %zu)",
             (unsigned long)s_frames, (size_t)s_keeper_received, FRAME_BYTES);
    /* DMA wrote to PSRAM behind the cache; invalidate before the CPU reads it. */
    ESP_ERROR_CHECK(esp_cache_msync(keeper, s_buf_size, ESP_CACHE_MSYNC_FLAG_DIR_M2C));
    return keeper;
}

/* The sensor sometimes doesn't stream after a soft reset; restarting the
 * CSI receiver usually recovers it. */
static uint8_t *capture_frame(esp_cam_ctlr_handle_t cam)
{
    for (int attempt = 1; attempt <= 3; attempt++) {
        uint8_t *f = capture_frame_once(cam);
        if (f) return f;
        ESP_LOGW(TAG, "capture attempt %d failed, retrying", attempt);
    }
    return NULL;
}

/* ------------------------------------------------------------------------
 * SD card
 * ---------------------------------------------------------------------- */
static sdmmc_card_t *s_card;

static tinyusb_msc_storage_handle_t s_storage;
static SemaphoreHandle_t s_card_lock;   /* camera loop vs. serial commands */

static void msc_event(tinyusb_msc_storage_handle_t h, tinyusb_msc_event_t *e, void *arg)
{
    switch (e->id) {
    case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
        ESP_LOGI(TAG, "card now belongs to: %s",
                 e->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB ? "USB host (Mac)" : "camera");
        break;
    case TINYUSB_MSC_EVENT_MOUNT_FAILED:
    case TINYUSB_MSC_EVENT_FORMAT_REQUIRED:
        ESP_LOGE(TAG, "card mount failed or card is not formatted (FAT32/exFAT)");
        break;
    default:
        break;
    }
}

/* Bring up the card and hand it to the TinyUSB MSC storage layer, which owns
 * the FAT mount at /sdcard and moves the card between the camera and the USB
 * host: never both at once. */
static esp_err_t sd_mount(void)
{
    /* Card VDD switch: drive the P-MOSFET gate low (on). */
    gpio_config_t pwr = {
        .pin_bit_mask = 1ULL << SD_PIN_PWRN,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&pwr), TAG, "SD power pin");
    gpio_set_level(SD_PIN_PWRN, 0);
    vTaskDelay(pdMS_TO_TICKS(10));

    static sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;   /* 40 MHz, 4-bit */

    /* Card IO voltage from on-chip LDO channel 4. */
    sd_pwr_ctrl_ldo_config_t ldo_config = { .ldo_chan_id = SD_LDO_CHAN };
    sd_pwr_ctrl_handle_t pwr_ctrl = NULL;
    ESP_RETURN_ON_ERROR(sd_pwr_ctrl_new_on_chip_ldo(&ldo_config, &pwr_ctrl), TAG, "SD LDO");
    host.pwr_ctrl_handle = pwr_ctrl;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    /* Board has 51k pull-ups on every line; the internal ones help a bit too. */
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    ESP_RETURN_ON_ERROR(host.init(), TAG, "SDMMC host");
    ESP_RETURN_ON_ERROR(sdmmc_host_init_slot(host.slot, &slot), TAG, "SDMMC slot");
    s_card = calloc(1, sizeof(sdmmc_card_t));
    esp_err_t err = sdmmc_card_init(&host, s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no SD card: %s", esp_err_to_name(err));
        return err;
    }
    sdmmc_card_print_info(stdout, s_card);

    tinyusb_msc_storage_config_t cfg = {
        .medium.card = s_card,
        .mount_point = TINYUSB_MSC_STORAGE_MOUNT_APP,
        .fat_fs = {
            .base_path = SD_MOUNT,
            .config = { .max_files = 4, .allocation_unit_size = 64 * 1024 },
            .do_not_format = true,      /* never wipe a card we can't read */
        },
    };
    ESP_RETURN_ON_ERROR(tinyusb_msc_new_storage_sdmmc(&cfg, &s_storage), TAG, "MSC storage");
    ESP_RETURN_ON_ERROR(tinyusb_msc_set_storage_callback(msc_event, NULL), TAG, "MSC callback");
    tinyusb_msc_mount_point_t mp;
    tinyusb_msc_get_storage_mount_point(s_storage, &mp);
    if (mp != TINYUSB_MSC_STORAGE_MOUNT_APP) {
        ESP_LOGE(TAG, "card did not mount for the camera");
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Start USB mass storage on the High-Speed port (the second USB-C).
 * When a host is attached the card is handed to it automatically. */
static void usb_event(tinyusb_event_t *e, void *arg)
{
    if (e->id == TINYUSB_EVENT_ATTACHED) ESP_LOGI(TAG, "USB host connected");
    else if (e->id == TINYUSB_EVENT_DETACHED) ESP_LOGI(TAG, "USB host disconnected");
}

static void usb_start(void)
{
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(usb_event, NULL);
    tusb_cfg.port = TINYUSB_PORT_HIGH_SPEED_0;
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    ESP_LOGI(TAG, "USB mass storage started on the High-Speed port");
}

/* Take the card back from the USB host (it sees the media vanish). */
static bool card_to_camera(void)
{
    tinyusb_msc_mount_point_t mp;
    tinyusb_msc_get_storage_mount_point(s_storage, &mp);
    if (mp == TINYUSB_MSC_STORAGE_MOUNT_APP) return false;
    ESP_ERROR_CHECK(tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_APP));
    return true;
}

/* Next free IMG_nnnn.RAW number (1 + the highest one on the card). */
static int next_photo_number(void)
{
    int max = 0;
    DIR *d = opendir(SD_MOUNT);
    if (!d) return 1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        int n;
        if (sscanf(e->d_name, "IMG_%4d.RAW", &n) == 1 && n > max) max = n;
    }
    closedir(d);
    return max + 1;
}

/* Write the frame, then read it back and compare CRC32s. */
static esp_err_t save_photo(const uint8_t *data, size_t len)
{
    char path[48];
    int n = next_photo_number();
    snprintf(path, sizeof(path), SD_MOUNT "/IMG_%04d.RAW", n);

    uint32_t crc = esp_rom_crc32_le(0, data, len);

    int64_t t0 = esp_timer_get_time();
    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "cannot create %s", path);
        return ESP_FAIL;
    }
    setvbuf(f, NULL, _IONBF, 0);              /* hand big blocks straight to FATFS */
    size_t wrote = fwrite(data, 1, len, f);
    int closed = fclose(f);
    int64_t t1 = esp_timer_get_time();
    if (wrote != len || closed != 0) {
        ESP_LOGE(TAG, "write failed: %zu of %zu bytes", wrote, len);
        return ESP_FAIL;
    }
    double secs = (t1 - t0) / 1e6;
    ESP_LOGI(TAG, "saved %s: %zu bytes in %.2f s (%.1f MB/s)", path, len, secs, len / secs / 1e6);

    /* Read back in chunks and check. Plain read(): newlib's fread() on an
     * unbuffered stream fetches one byte per call, which is ~100x slower. */
    const size_t chunk = 64 * 1024;
    uint8_t *tmp = heap_caps_aligned_alloc(64, chunk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    int fd = open(path, O_RDONLY);
    if (fd < 0 || !tmp) {
        ESP_LOGE(TAG, "read-back open failed");
        if (fd >= 0) close(fd);
        free(tmp);
        return ESP_FAIL;
    }
    uint32_t crc2 = 0;
    size_t total = 0;
    ssize_t got;
    int64_t t2 = esp_timer_get_time();
    while ((got = read(fd, tmp, chunk)) > 0) {
        crc2 = esp_rom_crc32_le(crc2, tmp, got);
        total += got;
    }
    int64_t t3 = esp_timer_get_time();
    close(fd);
    free(tmp);
    secs = (t3 - t2) / 1e6;
    if (total != len || crc2 != crc) {
        ESP_LOGE(TAG, "VERIFY FAILED %s: read %zu bytes crc %08lx, expected %zu crc %08lx",
                 path, total, (unsigned long)crc2, len, (unsigned long)crc);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "verified %s: crc32 %08lx, read back at %.1f MB/s", path, (unsigned long)crc, total / secs / 1e6);
    printf("PHOTO_SAVED %s %d %d %d %u %08lx\n", path, CAM_HRES, CAM_VRES, OUT_BITS_PER_PIXEL,
           (unsigned)len, (unsigned long)crc);
    return ESP_OK;
}


/* ------------------------------------------------------------------------
 * Serial commands on the USB serial/JTAG port (fallback transfer, and dev):
 *   ls          -> "FILE <name> <bytes>" per photo, then "END_LS"
 *   get <name>  -> "BEGIN_FILE <name> <bytes>", base64 lines, "END_FILE <crc32>"
 * ---------------------------------------------------------------------- */
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void cmd_ls(void)
{
    DIR *d = opendir(SD_MOUNT);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        char path[300];
        struct stat st;
        snprintf(path, sizeof(path), SD_MOUNT "/%s", e->d_name);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) printf("FILE %s %ld\n", e->d_name, (long)st.st_size);
    }
    if (d) closedir(d);
    printf("END_LS\n");
}

static void cmd_get(const char *name)
{
    char path[300];
    snprintf(path, sizeof(path), SD_MOUNT "/%s", name);
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        printf("ERROR no such file %s\n", name);
        if (fd >= 0) close(fd);
        return;
    }
    printf("BEGIN_FILE %s %ld\n", name, (long)st.st_size);
    /* 57 input bytes -> one 76-char base64 line. Read 57*1024 at a time. */
    const size_t in_chunk = 57 * 1024;
    uint8_t *in = heap_caps_aligned_alloc(64, in_chunk, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    char *out = heap_caps_malloc(77 * 1024 + 1, MALLOC_CAP_SPIRAM);
    uint32_t crc = 0;
    ssize_t got;
    while (in && out && (got = read(fd, in, in_chunk)) > 0) {
        crc = esp_rom_crc32_le(crc, in, got);
        char *o = out;
        for (ssize_t i = 0; i < got; i += 57) {
            ssize_t n = got - i < 57 ? got - i : 57;
            for (ssize_t j = 0; j < n; j += 3) {
                uint32_t v = in[i + j] << 16;
                if (j + 1 < n) v |= in[i + j + 1] << 8;
                if (j + 2 < n) v |= in[i + j + 2];
                *o++ = B64[(v >> 18) & 63];
                *o++ = B64[(v >> 12) & 63];
                *o++ = j + 1 < n ? B64[(v >> 6) & 63] : '=';
                *o++ = j + 2 < n ? B64[v & 63] : '=';
            }
            *o++ = '\n';
        }
        fwrite(out, 1, o - out, stdout);
    }
    fflush(stdout);
    close(fd);
    free(in);
    free(out);
    printf("END_FILE %08lx\n", (unsigned long)crc);
}

static void command_task(void *arg)
{
    char line[128];
    while (1) {
        if (!fgets(line, sizeof(line), stdin)) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        xSemaphoreTake(s_card_lock, portMAX_DELAY);
        bool was_usb = card_to_camera();
        if (strcmp(line, "ls") == 0) cmd_ls();
        else if (strncmp(line, "get ", 4) == 0) cmd_get(line + 4);
        else printf("ERROR unknown command: %s\n", line);
        if (was_usb) tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_USB);
        xSemaphoreGive(s_card_lock);
        fflush(stdout);
    }
}

static void commands_start(void)
{
    usb_serial_jtag_driver_config_t cfg = {
        .tx_buffer_size = 64 * 1024,
        .rx_buffer_size = 1024,
    };
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
    usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, NULL, _IONBF, 0);
    xTaskCreate(command_task, "cmd", 8192, NULL, 4, NULL);
}

/* ------------------------------------------------------------------------ */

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

    //---------------SD card------------------//
    s_card_lock = xSemaphoreCreateMutex();
    bool sd_ok = sd_mount() == ESP_OK;

    //---------------Frame buffers (PSRAM, cache-line aligned)------------------//
    size_t align = 0;
    ESP_ERROR_CHECK(esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &align));
    s_buf_size = (FRAME_BYTES + align - 1) & ~(align - 1);
    for (int i = 0; i < 2; i++) {
        s_buf[i] = heap_caps_aligned_calloc(align, 1, s_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_buf[i]) {
            ESP_LOGE(TAG, "cannot allocate %zu bytes in PSRAM", s_buf_size);
            return;
        }
        /* Push the zeroes out of the CPU cache now, so they can't overwrite
         * the camera's DMA data later. */
        ESP_ERROR_CHECK(esp_cache_msync(s_buf[i], s_buf_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M));
    }
    ESP_LOGI(TAG, "mode %dx%d RAW%d, frame %zu bytes", CAM_HRES, CAM_VRES, OUT_BITS_PER_PIXEL, FRAME_BYTES);
    s_done = xSemaphoreCreateBinary();

    //---------------Sensor + SCCB (I2C) init------------------//
    static sensor_t sensor;
    sensor_config_t sensor_cfg = {
        .sda = EXAMPLE_MIPI_CSI_CAM_SCCB_SDA_IO,
        .scl = EXAMPLE_MIPI_CSI_CAM_SCCB_SCL_IO,
        .full_size = FULL_SIZE,
#if !FULL_SIZE
        .driver_format_name = CAM_FORMAT_NAME,
#endif
        .ae_target = AE_TARGET,
    };
    ESP_ERROR_CHECK(sensor_start(&sensor_cfg, &sensor));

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

    //---------------ISP (bypassed: raw in = raw out)------------------//
    isp_proc_handle_t isp_proc = NULL;
    esp_isp_processor_cfg_t isp_config = {
        .clk_hz = 80 * 1000 * 1000,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .input_data_color_type = ISP_COLOR,
        .output_data_color_type = ISP_COLOR,
        .has_line_start_packet = false,
        .has_line_end_packet = false,
        .h_res = CAM_HRES > ISP_LL_HSIZE_MAX ? ISP_LL_HSIZE_MAX : CAM_HRES,
        .v_res = CAM_VRES > ISP_LL_VSIZE_MAX ? ISP_LL_VSIZE_MAX : CAM_VRES,
        .flags.bypass_isp = true,
    };
    ESP_ERROR_CHECK(esp_isp_new_processor(&isp_config, &isp_proc));
    /* The real frame size (see the note at the top). */
#if FULL_SIZE
    /* Bypassed, the ISP input counts each line in 32-bit words, not pixels. */
    isp_ll_set_intput_data_h_pixel_num(ISP_LL_GET_HW(0), (CAM_HRES * OUT_BITS_PER_PIXEL + 31) / 32);
    isp_ll_set_intput_data_v_row_num(ISP_LL_GET_HW(0), CAM_VRES);
#endif

    //---------------Shutter button------------------//
    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << SHUTTER_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn));

    //---------------Take a photo now, then one per button press------------------//
    bool usb_started = false;
    while (1) {
        uint8_t *frame = capture_frame(cam_handle);
        if (sd_ok) xSemaphoreTake(s_card_lock, portMAX_DELAY);
        bool was_usb = sd_ok && card_to_camera();
        if (frame && sd_ok) {
            save_photo(frame, FRAME_BYTES);
        } else if (frame) {
            ESP_LOGW(TAG, "no SD card: photo not saved");
        }
        if (was_usb) {
            ESP_ERROR_CHECK(tinyusb_msc_set_storage_mount_point(s_storage, TINYUSB_MSC_STORAGE_MOUNT_USB));
        }
        if (sd_ok) xSemaphoreGive(s_card_lock);
        if (sd_ok && !usb_started) {
            usb_start();
            commands_start();
            usb_started = true;
        }
        ESP_LOGI(TAG, "ready: press BOOT for another photo");
        while (gpio_get_level(SHUTTER_PIN) == 1) vTaskDelay(pdMS_TO_TICKS(20));
        vTaskDelay(pdMS_TO_TICKS(30));                       /* debounce */
        while (gpio_get_level(SHUTTER_PIN) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    }
}
