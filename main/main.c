#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/led.h"
#include "bsp/power.h"
#include "bsp/storage.h"
#include "bsp/usb_device.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_types.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/gpio_types.h"
#include "hal/lcd_types.h"
#include "host_state.h"
#include "nvs_flash.h"
#include "pax_codecs.h"
#include "pax_gfx.h"
#include "pax_types.h"
#include "portmacro.h"
#include "screen.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"

static char const TAG[] = "main";

static size_t                     display_h_res        = 0;
static size_t                     display_v_res        = 0;
static bsp_display_color_format_t display_color_format = 0;
static bsp_display_endianness_t   display_data_endian  = 0;
static pax_buf_t                  fb                   = {0};
static QueueHandle_t              input_event_queue    = NULL;

#if defined(CONFIG_BSP_TARGET_KAMI)
static pax_col_t palette[] = {0xffffffff, 0xff000000, 0xffff0000};
#endif

static void blit(void) {
    esp_err_t res = bsp_display_blit(0, 0, display_h_res, display_v_res, pax_buf_get_pixels(&fb));
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to blit to display: %d", res);
    }
}

/* USB MSC descriptors ********************************************************/

#define TUSB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)

enum {
    ITF_NUM_MSC = 0,
    ITF_NUM_TOTAL,
};

enum {
    EDPT_MSC_OUT = 0x01,
    EDPT_MSC_IN  = 0x81,
};

static tusb_desc_device_t descriptor_config = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A,
    .idProduct          = 0x8001,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

static uint8_t const msc_fs_configuration_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, TUSB_DESC_TOTAL_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_MSC_DESCRIPTOR(ITF_NUM_MSC, 0, EDPT_MSC_OUT, EDPT_MSC_IN, 64),
};

#define USB_STRING_LENGTH 32
static char usb_manufacturer[USB_STRING_LENGTH] = "Nicolai Electronics";  // Replaced by the BSP device manufacturer
static char usb_product[USB_STRING_LENGTH]      = "USB disk drive";       // Replaced by the BSP device name

static char const* string_desc_arr[] = {
    (const char[]){0x09, 0x04},  // 0: language = English
    usb_manufacturer,            // 1: Manufacturer
    usb_product,                 // 2: Product
    "123456789ABC",              // 3: Serial number
};

/******************************************************************************/

// LUN 0: SD card (if supported by the board), LUN 1: internal flash (locfd partition)
static sdmmc_card_t* s_card      = NULL;
static wl_handle_t   s_wl_handle = WL_INVALID_HANDLE;

/* Storage and USB host state *************************************************/

typedef enum {
    STORAGE_PENDING = 0,  // Not initialized (yet)
    STORAGE_UNAVAILABLE,  // Initialization failed
    STORAGE_AVAILABLE,    // Initialized and exposed to the USB host
} storage_state_t;

typedef struct {
    bsp_storage_type_t           type;
    char const*                  name;
    uint8_t const*               icon_png;
    uint8_t const*               icon_png_end;
    bool                         supported;  // Supported by the board, the icon is only shown if supported
    storage_state_t              state;
    int                          lun;  // MSC logical unit number, -1 if not exposed to the USB host
    tinyusb_msc_storage_handle_t handle;
    pax_buf_t                    icon;       // Icon in color
    pax_buf_t                    icon_grey;  // Greyed out icon
    bool                         icon_loaded;
    uint64_t                     size;  // In bytes, 0 if unknown
    uint64_t                     free;  // In bytes
    bool                         free_known;
} storage_t;

extern uint8_t const sd64_png_start[] asm("_binary_sd64_png_start");
extern uint8_t const sd64_png_end[] asm("_binary_sd64_png_end");
extern uint8_t const chip64_png_start[] asm("_binary_chip64_png_start");
extern uint8_t const chip64_png_end[] asm("_binary_chip64_png_end");

enum {
    STORAGE_SDCARD = 0,
    STORAGE_INTERNAL,
    STORAGE_COUNT,
};

static storage_t storages[STORAGE_COUNT] = {
    [STORAGE_SDCARD] =
        {
            .type         = BSP_STORAGE_TYPE_SDCARD,
            .name         = "SD card",
            .icon_png     = sd64_png_start,
            .icon_png_end = sd64_png_end,
            .lun          = -1,
        },
    [STORAGE_INTERNAL] =
        {
            .type         = BSP_STORAGE_TYPE_INTERNAL,
            .name         = "Internal storage",
            .icon_png     = chip64_png_start,
            .icon_png_end = chip64_png_end,
            .lun          = -1,
        },
};

// USB host state, updated from the TinyUSB task and evaluated by the main task
static host_state_t host = {0};

static uint32_t now_ms(void) {
    return pdTICKS_TO_MS(xTaskGetTickCount());
}

static void usb_event_callback(tinyusb_event_t* event, void* arg) {
    switch (event->id) {
        case TINYUSB_EVENT_ATTACHED:
            host_attached(&host, now_ms());
            break;
        case TINYUSB_EVENT_DETACHED:  // SET CONFIGURATION 0, not an unplugged cable
            host_released(&host, now_ms());
            break;
        case TINYUSB_EVENT_RESUMED:
            host_suspended(&host, false, now_ms());
            break;
        case TINYUSB_EVENT_SUSPENDED:  // Also reported when the cable is unplugged, VBUS isn't monitored
            host_suspended(&host, true, now_ms());
            break;
        default:
            break;
    }
}

// The TinyUSB MSC class driver provides weak versions of these callbacks, esp_tinyusb doesn't implement them

// Called for every completed WRITE(10) command, also if it failed
void tud_msc_write10_complete_cb(uint8_t lun) {
    host_write_done(&host, now_ms());
}

// Called for every completed SCSI command other than READ(10) and WRITE(10)
void tud_msc_scsi_complete_cb(uint8_t lun, uint8_t const scsi_cmd[16]) {
    if (scsi_cmd[0] == SCSI_CMD_START_STOP_UNIT) {
        scsi_start_stop_unit_t const* cmd = (scsi_start_stop_unit_t const*)scsi_cmd;
        host_start_stop(&host, lun, cmd->start, cmd->load_eject, now_ms());
    } else if (scsi_cmd[0] == SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL) {
        scsi_prevent_allow_medium_removal_t const* cmd = (scsi_prevent_allow_medium_removal_t const*)scsi_cmd;
        host_prevent_removal(&host, lun, cmd->prohibit_removal & 1, now_ms());
    }
}

// esp_tinyusb implements these callbacks. They are wrapped by the linker (see CMakeLists.txt) to report an
// ejected medium as not present, which esp_tinyusb can't, to count the transferred data, and to notice errors:
// esp_tinyusb reports a write that failed in the background with the next command, whichever that is.

bool    __real_tud_msc_test_unit_ready_cb(uint8_t lun);
int32_t __real_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize);
int32_t __real_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize);

static bool medium_present(uint8_t lun) {
    if (!host_medium_present(&host, lun)) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);  // Medium not present
        return false;
    }
    return true;
}

bool __wrap_tud_msc_test_unit_ready_cb(uint8_t lun) {
    if (!medium_present(lun)) {
        return false;
    }
    bool ready = __real_tud_msc_test_unit_ready_cb(lun);
    if (!ready) {
        host_failed(&host, lun);
    }
    return ready;
}

int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
    if (!medium_present(lun)) {
        return TUD_MSC_RET_ERROR;
    }
    host_read(&host, lun, lba == 0 && offset == 0, bufsize, now_ms());
    int32_t res = __real_tud_msc_read10_cb(lun, lba, offset, buffer, bufsize);
    if (res == TUD_MSC_RET_ERROR) {
        host_failed(&host, lun);
    }
    return res;
}

int32_t __wrap_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
    if (!medium_present(lun)) {
        return TUD_MSC_RET_ERROR;
    }
    host_write(&host, lun, bufsize, now_ms());
    int32_t res = __real_tud_msc_write10_cb(lun, lba, offset, buffer, bufsize);
    if (res == TUD_MSC_RET_ERROR) {
        host_failed(&host, lun);
    }
    return res;
}

/* Status screen **************************************************************/

#define UI_REFRESH_MS  50
#define UI_KEYS        "Esc: back to the launcher"
#define RATE_WINDOW_MS 1000  // Transfer rates are measured over this time

static screen_t drawn_screen = {0};
static bool     screen_drawn = false;

// Decode an embedded PNG icon and create a greyed out copy of it
static void load_icon(storage_t* storage) {
    size_t png_len = storage->icon_png_end - storage->icon_png;
    if (!pax_decode_png_buf(&storage->icon, storage->icon_png, png_len, PAX_BUF_32_8888ARGB, 0)) {
        ESP_LOGE(TAG, "Failed to decode icon");
        return;
    }
    int width  = pax_buf_get_width(&storage->icon);
    int height = pax_buf_get_height(&storage->icon);
    if (!pax_buf_init(&storage->icon_grey, NULL, width, height, PAX_BUF_32_8888ARGB)) {
        ESP_LOGE(TAG, "Failed to allocate greyed out icon");
        pax_buf_destroy(&storage->icon);
        return;
    }
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            pax_col_t color = pax_get_pixel(&storage->icon, x, y);
            uint32_t  r     = (color >> 16) & 0xFF;
            uint32_t  g     = (color >> 8) & 0xFF;
            uint32_t  b     = color & 0xFF;
            uint32_t  luma  = (r * 77 + g * 150 + b * 29) >> 8;
            uint32_t  grey  = 96 + ((luma * 159) >> 8);  // Washed out: 96 - 255
            pax_set_pixel(&storage->icon_grey, (color & 0xFF000000) | (grey << 16) | (grey << 8) | grey, x, y);
        }
    }
    storage->icon_loaded = true;
}

static void format_size(char* out, size_t out_size, uint64_t bytes) {
    uint32_t mb = bytes / 1000000;
    if (mb >= 1000) {
        snprintf(out, out_size, "%" PRIu32 ".%" PRIu32 " GB", mb / 1000, mb / 100 % 10);
    } else {
        snprintf(out, out_size, "%" PRIu32 ".%" PRIu32 " MB", mb, (uint32_t)(bytes / 100000 % 10));
    }
}

static void describe_drive(storage_t const* storage, screen_drive_t* out) {
    static char const* const statuses[] = {
        [HOST_DRIVE_NOT_IN_USE]  = "Not in use",
        [HOST_DRIVE_IN_USE]      = "In use",
        [HOST_DRIVE_NOT_EJECTED] = "Not ejected",
        [HOST_DRIVE_EJECTED]     = "Ejected",
    };

    bool                shared = storage->state == STORAGE_AVAILABLE && storage->lun >= 0;
    host_drive_status_t status = shared ? host_drive_status(&host, storage->lun) : HOST_DRIVE_NOT_IN_USE;

    out->visible = storage->supported;
    out->crossed = storage->state == STORAGE_UNAVAILABLE;
    out->name    = storage->name;
    if (storage->icon_loaded) {
        out->icon = (status == HOST_DRIVE_IN_USE) ? &storage->icon : &storage->icon_grey;
    }
    if (shared) {
        out->status = statuses[status];
    } else {
        out->status = out->crossed ? "Not available" : "";
    }
    if (storage->size > 0) {
        char size[16];
        format_size(size, sizeof(size), storage->size);
        if (storage->free_known) {
            char free[16];
            format_size(free, sizeof(free), storage->free);
            snprintf(out->size, sizeof(out->size), "%s, %s free at start", size, free);
        } else {
            snprintf(out->size, sizeof(out->size), "%s", size);
        }
    }
}

// Describe the connection and the transfers. The rates change at most once every RATE_WINDOW_MS, so that drawing
// takes little time from the transfers.
static void describe_transfers(screen_t* out) {
    static uint32_t since = 0, last_read = 0, last_written = 0, read_rate = 0, write_rate = 0;

    uint32_t now      = now_ms();
    uint32_t duration = now - since;
    if (duration >= RATE_WINDOW_MS) {
        uint32_t sectors_read = host.sectors_read, sectors_written = host.sectors_written;
        read_rate    = (uint64_t)(sectors_read - last_read) * 512 / duration;  // Bytes per ms: kB/s
        write_rate   = (uint64_t)(sectors_written - last_written) * 512 / duration;
        last_read    = sectors_read;
        last_written = sectors_written;
        since        = now;
    }

    char read[16], written[16];
    format_size(read, sizeof(read), (uint64_t)last_read * 512);
    format_size(written, sizeof(written), (uint64_t)last_written * 512);
    snprintf(out->total, sizeof(out->total), "Total: %s read, %s written", read, written);

    if (!host.connected) {
        snprintf(out->connection, sizeof(out->connection), "%s",
                 host.attached ? "Not connected, or the computer sleeps" : "Not connected");
    } else if (read_rate == 0 && write_rate == 0) {
        snprintf(out->connection, sizeof(out->connection), "Connected, no transfer");
    } else {
        snprintf(out->connection, sizeof(out->connection), "Connected, %s %" PRIu32 " kB/s",
                 write_rate >= read_rate ? "writing" : "reading", write_rate >= read_rate ? write_rate : read_rate);
    }
}

static void set_advice(screen_t* out, screen_tone_t tone, char const* first, char const* second) {
    out->tone = tone;
    snprintf(out->advice[0], sizeof(out->advice[0]), "%s", first);
    snprintf(out->advice[1], sizeof(out->advice[1]), "%s", second);
}

// Tell the user whether it is safe to leave, depending on what the host does with the drives
static void describe_advice(screen_t* out) {
    bool sdcard      = storages[STORAGE_SDCARD].lun >= 0 && host_drive_in_use(&host, storages[STORAGE_SDCARD].lun);
    bool internal    = storages[STORAGE_INTERNAL].lun >= 0 && host_drive_in_use(&host, storages[STORAGE_INTERNAL].lun);
    char const* used = "a drive";
    if (sdcard && internal) {
        used = "both drives";
    } else if (sdcard) {
        used = "the SD card";
    } else if (internal) {
        used = "the internal storage";
    }
    char text[48];
    switch (host_advice(&host, now_ms())) {
        case HOST_ADVICE_SAFE:
            set_advice(out, SCREEN_TONE_GOOD, "Safe to leave.", "");
            break;
        case HOST_ADVICE_IN_USE:
            snprintf(text, sizeof(text), "The computer uses %s.", used);
            set_advice(out, SCREEN_TONE_NORMAL, text, "Eject on the computer before you leave.");
            break;
        case HOST_ADVICE_LOST:
            snprintf(text, sizeof(text), "but it did not eject %s.", used);
            set_advice(out, SCREEN_TONE_WARNING, "The computer is gone or asleep,", text);
            break;
        case HOST_ADVICE_CONFIRM:
            snprintf(text, sizeof(text), "The computer uses %s!", used);
            set_advice(out, SCREEN_TONE_WARNING, text, "Press Esc again to leave, data may get lost.");
            break;
        case HOST_ADVICE_WAIT_WRITING:
            set_advice(out, SCREEN_TONE_NORMAL, "The computer is writing.", "Wait until it is done.");
            break;
        case HOST_ADVICE_CONNECT:
        default:
            set_advice(out, SCREEN_TONE_NORMAL, "Connect the USB cable to a computer.", "");
            break;
    }
}

// Draw the screen if anything changed since it was last drawn
static void update_screen(screen_t const* screen) {
    if (screen_drawn && memcmp(screen, &drawn_screen, sizeof(*screen)) == 0) {
        return;
    }
    if (pax_buf_get_width(&fb) > 0) {
        screen_draw(&fb, screen);
        blit();
    } else {
        ESP_LOGI(TAG, "%s %s", screen->advice[0], screen->advice[1]);
    }
    memcpy(&drawn_screen, screen, sizeof(*screen));
    screen_drawn = true;
}

static void display_status(void) {
    screen_t screen;
    memset(&screen, 0, sizeof(screen));  // Including the padding, for memcmp
    for (int i = 0; i < STORAGE_COUNT; i++) {
        describe_drive(&storages[i], &screen.drives[i]);
    }
    describe_transfers(&screen);
    describe_advice(&screen);
    screen.keys = UI_KEYS;
    update_screen(&screen);
}

// Show a message instead of the transfers and the advice
static void display_message(screen_tone_t tone, char const* first, char const* second, char const* keys) {
    screen_t screen;
    memset(&screen, 0, sizeof(screen));
    for (int i = 0; i < STORAGE_COUNT; i++) {
        describe_drive(&storages[i], &screen.drives[i]);
    }
    set_advice(&screen, tone, first, second);
    screen.keys = keys;
    update_screen(&screen);
}

/* Storage ********************************************************************/

// Mount the filesystem for a moment to find out how much room is left
static void read_free_space(storage_t* storage) {
    if (bsp_storage_mount(storage->type, "/drive") == ESP_OK) {
        uint64_t total      = 0;
        storage->free_known = esp_vfs_fat_info("/drive", &total, &storage->free) == ESP_OK;
        bsp_storage_unmount(storage->type);
    }
}

// Initialize the storage devices for raw access by the USB host, without mounting their filesystems
static void storage_init(void) {
    if (storages[STORAGE_SDCARD].supported) {
        display_message(SCREEN_TONE_NORMAL, "Reading the SD card...", "", "");
        read_free_space(&storages[STORAGE_SDCARD]);
        esp_err_t res = bsp_storage_initialize_without_mounting(BSP_STORAGE_TYPE_SDCARD);
        if (res == ESP_OK) {
            res = bsp_storage_get_sdcard_handle(&s_card);
        }
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "SD card initialization failed: %s", esp_err_to_name(res));
            s_card = NULL;
        } else {
            storages[STORAGE_SDCARD].size = (uint64_t)s_card->csd.capacity * s_card->csd.sector_size;
        }
        storages[STORAGE_SDCARD].state = (s_card != NULL) ? STORAGE_AVAILABLE : STORAGE_UNAVAILABLE;
    }

    if (storages[STORAGE_INTERNAL].supported) {
        display_message(SCREEN_TONE_NORMAL, "Reading the internal storage...", "", "");
        read_free_space(&storages[STORAGE_INTERNAL]);
        esp_err_t res = bsp_storage_initialize_without_mounting(BSP_STORAGE_TYPE_INTERNAL);
        if (res == ESP_OK) {
            res = bsp_storage_get_internal_handle(&s_wl_handle);
        }
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Internal flash initialization failed: %s", esp_err_to_name(res));
            s_wl_handle = WL_INVALID_HANDLE;
        } else {
            storages[STORAGE_INTERNAL].size = wl_size(s_wl_handle);
        }
        storages[STORAGE_INTERNAL].state = (s_wl_handle != WL_INVALID_HANDLE) ? STORAGE_AVAILABLE : STORAGE_UNAVAILABLE;
    }
}

/* TinyUSB MSC storage ********************************************************/

// The write buffer of esp_tinyusb is not aligned for DMA, so the SDMMC driver copies the data through a buffer of
// its own. The one of the BSP holds 2 KiB, which makes several write commands of every USB transfer.
static void use_larger_write_buffer(sdmmc_card_t* card) {
    void* buffer = heap_caps_malloc(CONFIG_TINYUSB_MSC_BUFSIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (buffer != NULL &&
        card->host.check_buffer_alignment(card->host.slot, buffer, heap_caps_get_allocated_size(buffer))) {
        card->host.dma_aligned_buffer = buffer;
    } else {
        free(buffer);  // Keep using the buffer of the BSP
    }
}

static esp_err_t msc_storage_init(void) {
    // Disable automatic remounting: the storage stays exposed to the USB host and is never
    // mounted (or formatted) by this app when the host disconnects.
    const tinyusb_msc_driver_config_t msc_driver_config = {
        .user_flags.auto_mount_off = 1,
    };
    esp_err_t res = tinyusb_msc_install_driver(&msc_driver_config);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB MSC driver install failed: %s", esp_err_to_name(res));
        return res;
    }

    // LUNs are assigned in creation order: SD card first, then internal flash
    int lun = 0;
    if (s_card != NULL) {
        use_larger_write_buffer(s_card);
        const tinyusb_msc_storage_config_t storage_config = {
            .medium.card          = s_card,
            .fat_fs.do_not_format = true,
            .mount_point          = TINYUSB_MSC_STORAGE_MOUNT_USB,
        };
        res = tinyusb_msc_new_storage_sdmmc(&storage_config, &storages[STORAGE_SDCARD].handle);
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to expose SD card over USB: %s", esp_err_to_name(res));
            s_card                         = NULL;
            storages[STORAGE_SDCARD].state = STORAGE_UNAVAILABLE;
        } else {
            host.drives[lun].shared      = true;
            storages[STORAGE_SDCARD].lun = lun++;
        }
    }

    if (s_wl_handle != WL_INVALID_HANDLE) {
        const tinyusb_msc_storage_config_t storage_config = {
            .medium.wl_handle     = s_wl_handle,
            .fat_fs.do_not_format = true,
            .mount_point          = TINYUSB_MSC_STORAGE_MOUNT_USB,
        };
        res = tinyusb_msc_new_storage_spiflash(&storage_config, &storages[STORAGE_INTERNAL].handle);
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to expose internal flash over USB: %s", esp_err_to_name(res));
            s_wl_handle                      = WL_INVALID_HANDLE;
            storages[STORAGE_INTERNAL].state = STORAGE_UNAVAILABLE;
        } else {
            host.drives[lun].shared        = true;
            storages[STORAGE_INTERNAL].lun = lun++;
        }
    }

    if (s_card == NULL && s_wl_handle == WL_INVALID_HANDLE) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Leaving ********************************************************************/

static bool is_leave_key(bsp_input_event_t const* event) {
    if (event->type == INPUT_EVENT_TYPE_NAVIGATION && event->args_navigation.state) {
        return event->args_navigation.key == BSP_INPUT_NAVIGATION_KEY_ESC ||
               event->args_navigation.key == BSP_INPUT_NAVIGATION_KEY_F1;
    }
    return event->type == INPUT_EVENT_TYPE_ACTION && event->args_action.state &&
           event->args_action.type == BSP_INPUT_ACTION_TYPE_POWER_BUTTON;
}

// Finish all writes, give the USB port back to the debug console and restart to the launcher
static void leave(bool usb_installed) {
    display_message(SCREEN_TONE_WARNING, "Finishing...", "Do not unplug yet.", "");

    bool ok = true;
    if (usb_installed) {
        // Refuse new transfers and drop off the bus, then wait until the storage worker task has written what the
        // host sent before. Uninstalling the driver deletes the TinyUSB task: if that task were in the middle of
        // a flash write the wear levelling lock would stay taken, and bsp_storage_unmount() would wait forever.
        host.closed = true;
        tud_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
        for (int i = 0; i < STORAGE_COUNT; i++) {
            if (storages[i].handle != NULL) {
                // This waits for the writes, and fails if one of them failed
                uint8_t const synchronize_cache[16] = {0x35};
                if (tud_msc_scsi_cb(storages[i].lun, synchronize_cache, NULL, 0) < 0) {
                    host_failed(&host, storages[i].lun);
                }
                esp_err_t res = tinyusb_msc_delete_storage(storages[i].handle);
                if (res != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to close storage %d: %s", i, esp_err_to_name(res));
                    ok = false;
                }
            }
        }
        tinyusb_driver_uninstall();
    }
    bool failed = host_any_failed(&host);

    for (int i = 0; i < STORAGE_COUNT; i++) {
        if (storages[i].supported && bsp_storage_unmount(storages[i].type) != ESP_OK) {
            ok = false;
        }
    }
    bsp_usb_device_mode_set(BSP_USB_MODE_DEBUG);

    if (failed) {
        display_message(SCREEN_TONE_WARNING, "A read or write has failed.", "Check the files on the computer.", "");
    } else if (!ok) {
        display_message(SCREEN_TONE_WARNING, "A drive did not close properly.", "Check it on the computer.", "");
    } else {
        display_message(SCREEN_TONE_GOOD, "Done, safe to unplug.", "Back to the launcher...", "");
    }
    vTaskDelay(pdMS_TO_TICKS(failed || !ok ? 5000 : 1500));  // Time to read, and for a console to connect
    ESP_LOGI(TAG, "Leaving: read %" PRIu32 " KiB, written %" PRIu32 " KiB, %s", host.sectors_read / 2,
             host.sectors_written / 2, failed ? "transfer failed" : (ok ? "storage closed" : "storage not closed"));
    vTaskDelay(pdMS_TO_TICKS(100));
    bsp_device_restart_to_launcher();
}

/******************************************************************************/

// The launcher's choice of app survives a panic, so the same app starts again
static bool restarted_after_crash(void) {
    esp_reset_reason_t reason = esp_reset_reason();
    return reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT ||
           reason == ESP_RST_WDT || reason == ESP_RST_CPU_LOCKUP;
}

void app_main(void) {
    if (restarted_after_crash()) {
        bsp_usb_device_mode_set(BSP_USB_MODE_DEBUG);  // The USB mode survives too
        bsp_device_restart_to_launcher();
    }

    gpio_install_isr_service(0);

    esp_err_t res = nvs_flash_init();
    if (res == ESP_ERR_NVS_NO_FREE_PAGES || res == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        res = nvs_flash_erase();
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to erase NVS flash: %d", res);
            return;
        }
        res = nvs_flash_init();
    }
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize NVS flash: %d", res);
        return;
    }

    const bsp_configuration_t bsp_configuration = {
        .display =
            {
                .requested_color_format = BSP_DISPLAY_COLOR_FORMAT_24_888RGB,
                .num_fbs                = 1,
            },
    };
    res = bsp_device_initialize(&bsp_configuration);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize BSP: %d", res);
        return;
    }

    // This app does not use WiFi or Bluetooth: keep the radio powered off
    res = bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_OFF);
    if (res != ESP_OK && res != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "Failed to turn off radio: %s", esp_err_to_name(res));
    }

    res = bsp_display_get_parameters(&display_h_res, &display_v_res, &display_color_format, &display_data_endian);
    if (res != ESP_ERR_NOT_SUPPORTED) {
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Failed to get display parameters: %d", res);
            return;
        }

        pax_buf_type_t format = PAX_BUF_24_888RGB;
        switch (display_color_format) {
            case BSP_DISPLAY_COLOR_FORMAT_1_PAL:
                format = PAX_BUF_1_PAL;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_2_PAL:
                format = PAX_BUF_2_PAL;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_4_PAL:
                format = PAX_BUF_4_PAL;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_8_PAL:
                format = PAX_BUF_8_PAL;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_16_PAL:
                format = PAX_BUF_16_PAL;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_1_GREY:
                format = PAX_BUF_1_GREY;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_2_GREY:
                format = PAX_BUF_2_GREY;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_4_GREY:
                format = PAX_BUF_4_GREY;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_8_GREY:
                format = PAX_BUF_8_GREY;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_8_332RGB:
                format = PAX_BUF_8_332RGB;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_16_565RGB:
                format = PAX_BUF_16_565RGB;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_4_1111ARGB:
                format = PAX_BUF_4_1111ARGB;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_8_2222ARGB:
                format = PAX_BUF_8_2222ARGB;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_16_4444ARGB:
                format = PAX_BUF_16_4444ARGB;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_24_888RGB:
                format = PAX_BUF_24_888RGB;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_32_8888ARGB:
                format = PAX_BUF_32_8888ARGB;
                break;
            case BSP_DISPLAY_COLOR_FORMAT_18_666RGB:
            default:
                ESP_LOGW(TAG, "BSP requests color format not supported by PAX (%u)", format);
                break;
        }

        bsp_display_rotation_t display_rotation = bsp_display_get_default_rotation();
        pax_orientation_t      orientation      = PAX_O_UPRIGHT;
        switch (display_rotation) {
            case BSP_DISPLAY_ROTATION_90:
                orientation = PAX_O_ROT_CCW;
                break;
            case BSP_DISPLAY_ROTATION_180:
                orientation = PAX_O_ROT_HALF;
                break;
            case BSP_DISPLAY_ROTATION_270:
                orientation = PAX_O_ROT_CW;
                break;
            case BSP_DISPLAY_ROTATION_0:
            default:
                orientation = PAX_O_UPRIGHT;
                break;
        }

        pax_buf_init(&fb, NULL, display_h_res, display_v_res, format);
        pax_buf_reversed(&fb, display_data_endian == BSP_DISPLAY_ENDIAN_BIG);
#if defined(CONFIG_BSP_TARGET_KAMI)
        fb.palette      = palette;
        fb.palette_size = sizeof(palette) / sizeof(pax_col_t);
#endif
        pax_buf_set_orientation(&fb, orientation);
    } else {
        ESP_LOGI(TAG, "This board has no display support");
    }

    ESP_ERROR_CHECK(bsp_input_get_queue(&input_event_queue));

    bsp_device_get_manufacturer(usb_manufacturer, sizeof(usb_manufacturer));
    bsp_device_get_name(usb_product, sizeof(usb_product));

    bool usb_installed = false;

    for (int i = 0; i < STORAGE_COUNT; i++) {
        storages[i].supported = bsp_storage_get_supported(storages[i].type);
        if (storages[i].supported) {
            load_icon(&storages[i]);
        }
    }

    storage_init();

    if (s_card == NULL && s_wl_handle == WL_INVALID_HANDLE) {
        display_message(SCREEN_TONE_WARNING, "No storage available.", "", UI_KEYS);
        goto wait_for_exit;
    }

    display_message(SCREEN_TONE_NORMAL, "Starting USB...", "", "");

    res = msc_storage_init();
    if (res != ESP_OK) {
        display_message(SCREEN_TONE_WARNING, "Failed to set up USB storage.", "", UI_KEYS);
        goto wait_for_exit;
    }

    // Route the USB port to the full-speed USB OTG controller (away from the USB serial/JTAG debug controller)
    res = bsp_usb_device_mode_set(BSP_USB_MODE_DEVICE);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to switch USB to device mode: %s", esp_err_to_name(res));
        display_message(SCREEN_TONE_WARNING, "USB device mode not supported.", "", UI_KEYS);
        goto wait_for_exit;
    }

    tinyusb_config_t tusb_cfg             = TINYUSB_CONFIG_FULL_SPEED(usb_event_callback, NULL);
    tusb_cfg.descriptor.device            = &descriptor_config;
    tusb_cfg.descriptor.string            = string_desc_arr;
    tusb_cfg.descriptor.string_count      = sizeof(string_desc_arr) / sizeof(string_desc_arr[0]);
    tusb_cfg.descriptor.full_speed_config = msc_fs_configuration_desc;
    res                                   = tinyusb_driver_install(&tusb_cfg);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB driver install failed: %s", esp_err_to_name(res));
        display_message(SCREEN_TONE_WARNING, "Failed to start USB.", "", UI_KEYS);
        goto wait_for_exit;
    }
    usb_installed = true;

wait_for_exit:
    while (1) {
        if (usb_installed) {
            display_status();
        }

        bsp_input_event_t event;
        bool              leave_pressed = false;
        if (xQueueReceive(input_event_queue, &event, pdMS_TO_TICKS(UI_REFRESH_MS)) == pdTRUE) {
            leave_pressed = is_leave_key(&event);
        }
        if (host_should_leave(&host, leave_pressed, now_ms())) {
            leave(usb_installed);
        }
    }
}
