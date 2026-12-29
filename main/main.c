#include <inttypes.h>
#include <math.h>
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
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/gpio_types.h"
#include "hal/lcd_types.h"
#include "host_state.h"
#include "nvs_flash.h"
#include "pax_codecs.h"
#include "pax_fonts.h"
#include "pax_gfx.h"
#include "pax_text.h"
#include "pax_types.h"
#include "portmacro.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"

static char const TAG[] = "main";

#if defined(CONFIG_BSP_TARGET_KAMI)
#define BLACK 0
#define WHITE 1
#define RED   2
#else
#define BLACK 0xFF000000
#define WHITE 0xFFFFFFFF
#define RED   0xFFFF0000
#endif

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
    uint8_t const*               icon_png;
    uint8_t const*               icon_png_end;
    bool                         supported;  // Supported by the board, the icon is only shown if supported
    storage_state_t              state;
    int                          lun;  // MSC logical unit number, -1 if not exposed to the USB host
    tinyusb_msc_storage_handle_t handle;
    pax_buf_t                    icon;       // Icon in color
    pax_buf_t                    icon_grey;  // Greyed out icon
    bool                         icon_loaded;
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
            .icon_png     = sd64_png_start,
            .icon_png_end = sd64_png_end,
            .lun          = -1,
        },
    [STORAGE_INTERNAL] =
        {
            .type         = BSP_STORAGE_TYPE_INTERNAL,
            .icon_png     = chip64_png_start,
            .icon_png_end = chip64_png_end,
            .lun          = -1,
        },
};

// USB host state, updated from the TinyUSB task and evaluated by the main task
static host_state_t host = {0};

static volatile uint32_t lun_last_activity[HOST_MAX_DRIVES] = {0};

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
    lun_last_activity[lun] = now_ms();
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
    lun_last_activity[lun] = now_ms();
    host_write(&host, lun, bufsize, now_ms());
    int32_t res = __real_tud_msc_write10_cb(lun, lba, offset, buffer, bufsize);
    if (res == TUD_MSC_RET_ERROR) {
        host_failed(&host, lun);
    }
    return res;
}

/* Status screen **************************************************************/

#define ICON_SIZE        64
#define ICON_MARGIN      4  // Space between the icon and the activity border
#define ICON_BORDER      4  // Width of the activity border
#define ICON_SLOT        (ICON_SIZE + 2 * (ICON_MARGIN + ICON_BORDER))
#define ICON_SPACING     24  // Space between the icons
#define TEXT_SPACING     12  // Space between the icons and the text
#define CROSS_THICKNESS  6
#define ACTIVITY_HOLD_MS 150  // Show the activity border for at least this long after a read or write
#define UI_REFRESH_MS    50

typedef struct {
    bool visible;
    bool in_color;
    bool crossed;
    bool active;
} icon_view_t;

typedef struct {
    icon_view_t icons[STORAGE_COUNT];
    char const* message;
} screen_state_t;

static char const*    status_message = "";
static screen_state_t drawn_state    = {0};
static bool           screen_drawn   = false;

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

static icon_view_t get_icon_view(storage_t const* storage, uint32_t now) {
    icon_view_t view = {0};
    view.visible     = storage->supported;
    view.crossed     = storage->state == STORAGE_UNAVAILABLE;
    if (storage->state == STORAGE_AVAILABLE && storage->lun >= 0) {
        // In color while the storage is in use (mounted) by the USB host
        view.in_color = host.connected && host_drive_in_use(&host, storage->lun);
        // Red border while the USB host is reading or writing
        uint32_t last = lun_last_activity[storage->lun];
        view.active   = (last != 0) && ((int32_t)(now - last) < ACTIVITY_HOLD_MS);
    }
    return view;
}

// pax_draw_thick_line() in pax-gfx 2.2.2 ignores the buffer orientation, so draw the line as two
// triangles: pax_simple_tri() does apply the orientation.
static void draw_thick_line(pax_col_t color, float x0, float y0, float x1, float y1, float thickness) {
    float dx     = x1 - x0;
    float dy     = y1 - y0;
    float length = sqrtf(dx * dx + dy * dy);
    if (length <= 0) {
        return;
    }
    float tx = -dy / length * thickness * 0.5f;
    float ty = dx / length * thickness * 0.5f;
    pax_simple_tri(&fb, color, x0 + tx, y0 + ty, x1 + tx, y1 + ty, x1 - tx, y1 - ty);
    pax_simple_tri(&fb, color, x0 + tx, y0 + ty, x1 - tx, y1 - ty, x0 - tx, y0 - ty);
}

static void draw_icon(storage_t const* storage, icon_view_t const* view, float x, float y) {
    if (view->active) {
        float offset = ICON_MARGIN + ICON_BORDER;
        pax_simple_rect(&fb, RED, x - offset, y - offset, ICON_SIZE + 2 * offset, ICON_SIZE + 2 * offset);
        pax_simple_rect(&fb, WHITE, x - ICON_MARGIN, y - ICON_MARGIN, ICON_SIZE + 2 * ICON_MARGIN,
                        ICON_SIZE + 2 * ICON_MARGIN);
    }
    if (storage->icon_loaded) {
        pax_draw_image(&fb, view->in_color ? &storage->icon : &storage->icon_grey, x, y);
    }
    if (view->crossed) {
        draw_thick_line(RED, x, y + ICON_SIZE, x + ICON_SIZE, y, CROSS_THICKNESS);
    }
}

static void render_screen(screen_state_t const* state) {
    if (pax_buf_get_width(&fb) <= 0) {
        ESP_LOGI(TAG, "%s", state->message);
        return;
    }

    float width     = pax_buf_get_width(&fb);
    float height    = pax_buf_get_height(&fb);
    float font_size = (height >= 300) ? 27 : 18;

    pax_background(&fb, WHITE);

    int visible = 0;
    for (int i = 0; i < STORAGE_COUNT; i++) {
        visible += state->icons[i].visible ? 1 : 0;
    }

    // Center the icons and the text below them as a group
    pax_2vec2f text_size  = pax_text_size_adv(pax_font_saira_regular, font_size, state->message, strlen(state->message),
                                              PAX_ALIGN_CENTER, PAX_ALIGN_BEGIN, -1);
    float      icons_h    = (visible > 0) ? (ICON_SLOT + TEXT_SPACING) : 0;
    float      top        = (height - (icons_h + text_size.y0)) / 2;
    float      icons_w    = visible * ICON_SLOT + (visible - 1) * ICON_SPACING;
    float      slot_x     = (width - icons_w) / 2;
    float      icon_inset = ICON_MARGIN + ICON_BORDER;

    for (int i = 0; i < STORAGE_COUNT; i++) {
        if (state->icons[i].visible) {
            draw_icon(&storages[i], &state->icons[i], slot_x + icon_inset, top + icon_inset);
            slot_x += ICON_SLOT + ICON_SPACING;
        }
    }

    pax_center_text(&fb, BLACK, pax_font_saira_regular, font_size, width / 2, top + icons_h, state->message);
    blit();
}

// Redraw the screen if anything changed since it was last drawn
static void update_screen(void) {
    screen_state_t state;
    memset(&state, 0, sizeof(state));
    uint32_t now = now_ms();
    for (int i = 0; i < STORAGE_COUNT; i++) {
        state.icons[i] = get_icon_view(&storages[i], now);
    }
    state.message = status_message;

    if (screen_drawn && memcmp(state.icons, drawn_state.icons, sizeof(state.icons)) == 0 &&
        strcmp(state.message, drawn_state.message) == 0) {
        return;
    }
    render_screen(&state);
    drawn_state  = state;
    screen_drawn = true;
}

static void display_message(char const* message) {
    status_message = message;
    update_screen();
}

/* Storage ********************************************************************/

// Initialize the storage devices for raw access by the USB host, without mounting their filesystems
static void storage_init(void) {
    if (storages[STORAGE_SDCARD].supported) {
        display_message("Initializing SD card...");
        esp_err_t res = bsp_storage_initialize_without_mounting(BSP_STORAGE_TYPE_SDCARD);
        if (res == ESP_OK) {
            res = bsp_storage_get_sdcard_handle(&s_card);
        }
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "SD card initialization failed: %s", esp_err_to_name(res));
            s_card = NULL;
        }
        storages[STORAGE_SDCARD].state = (s_card != NULL) ? STORAGE_AVAILABLE : STORAGE_UNAVAILABLE;
    }

    if (storages[STORAGE_INTERNAL].supported) {
        display_message("Initializing internal storage...");
        esp_err_t res = bsp_storage_initialize_without_mounting(BSP_STORAGE_TYPE_INTERNAL);
        if (res == ESP_OK) {
            res = bsp_storage_get_internal_handle(&s_wl_handle);
        }
        if (res != ESP_OK) {
            ESP_LOGE(TAG, "Internal flash initialization failed: %s", esp_err_to_name(res));
            s_wl_handle = WL_INVALID_HANDLE;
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
    display_message("Finishing...\nDo not unplug yet");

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
        display_message("A read or write has failed\nCheck the files on the computer");
    } else if (!ok) {
        display_message("A drive did not close properly\nCheck it on the computer");
    } else {
        display_message("Done, safe to unplug\nBack to the launcher...");
    }
    vTaskDelay(pdMS_TO_TICKS(failed || !ok ? 5000 : 1500));  // Time to read, and for a console to connect
    ESP_LOGI(TAG, "Leaving: read %" PRIu32 " KiB, written %" PRIu32 " KiB, %s", host.sectors_read / 2,
             host.sectors_written / 2, failed ? "transfer failed" : (ok ? "storage closed" : "storage not closed"));
    vTaskDelay(pdMS_TO_TICKS(100));
    bsp_device_restart_to_launcher();
}

/******************************************************************************/

// Text for the user, depending on what the host does with the drives
static char const* advice_message(void) {
    switch (host_advice(&host, now_ms())) {
        case HOST_ADVICE_SAFE:
            return "Safe to leave\nPress Esc to exit";
        case HOST_ADVICE_IN_USE:
            return "In use by the computer, eject it there first\nPress Esc to exit";
        case HOST_ADVICE_LOST:
            return "Disconnected without an eject\nPress Esc to exit";
        case HOST_ADVICE_CONFIRM:
            return "Still in use by the computer!\nPress Esc again to exit anyway";
        case HOST_ADVICE_WAIT_WRITING:
            return "The computer is writing\nWait until it is done";
        case HOST_ADVICE_CONNECT:
        default:
            return "Connect to a computer using USB\nPress Esc to exit";
    }
}

void app_main(void) {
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
        display_message("No storage available\nPress Esc to exit");
        goto wait_for_exit;
    }

    display_message("Starting USB...");

    res = msc_storage_init();
    if (res != ESP_OK) {
        display_message("Failed to set up USB storage\nPress Esc to exit");
        goto wait_for_exit;
    }

    // Route the USB port to the full-speed USB OTG controller (away from the USB serial/JTAG debug controller)
    res = bsp_usb_device_mode_set(BSP_USB_MODE_DEVICE);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "Failed to switch USB to device mode: %s", esp_err_to_name(res));
        display_message("USB device mode not supported\nPress Esc to exit");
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
        display_message("Failed to start USB\nPress Esc to exit");
        goto wait_for_exit;
    }
    usb_installed = true;

wait_for_exit:
    while (1) {
        if (usb_installed) {
            display_message(advice_message());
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
