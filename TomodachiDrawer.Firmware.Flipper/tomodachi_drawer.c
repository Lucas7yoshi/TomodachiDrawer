#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_usb.h>
#include <usb.h>
#include <usb_std.h>
#include <usb_hid.h>
#include <gui/gui.h>
#include <storage/storage.h>
#include <dialogs/dialogs.h>

#include "tdld_player.h"

#define TDLD_DIRECTORY EXT_PATH("apps_data/tomodachi_drawer")
#define TDLD_EXTENSION ".tdld"

// Control endpoint packet size the firmware initializes the USB stack with.
#define USB_EP0_SIZE 8

#define HID_EP_IN    0x81
#define HID_EP_SIZE  64
#define HID_INTERVAL 8

// Give up on a report when the console has not polled for this long.
#define HID_SEND_TIMEOUT_MS 1000

// The console gets this many neutral reports, one every STARTUP_REPORT_MS,
// before playback starts. Without them the first inputs are lost.
#define STARTUP_REPORTS   6
#define STARTUP_REPORT_MS 500

#define SCREEN_REFRESH_MS 250
#define READ_BUFFER_SIZE  256

typedef enum {
    AppStateWaiting,
    AppStateStarting,
    AppStatePlaying,
    AppStateDone,
    AppStateUsbLost,
    AppStateCorrupt,
} AppState;

typedef struct {
    ViewPort* view_port;
    FuriMessageQueue* input_queue;
    File* file;
    uint8_t read_buffer[READ_BUFFER_SIZE];
    size_t read_length;
    size_t read_position;
    uint64_t file_size;
    uint64_t file_consumed;
    uint32_t last_refresh;
    uint8_t report[TDLD_REPORT_SIZE];
    AppState state;
    bool abort_requested;
} App;

// Same descriptors as TomodachiDrawer.Firmware/usb_descriptors.c
static const uint8_t hid_report_desc[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x15, 0x00, 0x25, 0x01, 0x35, 0x00, 0x45, 0x01,
    0x75, 0x01, 0x95, 0x10, 0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x81, 0x02, 0x05, 0x01,
    0x25, 0x07, 0x46, 0x3B, 0x01, 0x75, 0x04, 0x95, 0x01, 0x65, 0x14, 0x09, 0x39, 0x81,
    0x42, 0x65, 0x00, 0x95, 0x01, 0x81, 0x01, 0x26, 0xFF, 0x00, 0x46, 0xFF, 0x00, 0x09,
    0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x75, 0x08, 0x95, 0x04, 0x81, 0x02, 0xC0,
};

struct GamepadIntfDescriptor {
    struct usb_interface_descriptor hid;
    struct usb_hid_descriptor hid_desc;
    struct usb_endpoint_descriptor hid_ep_in;
} FURI_PACKED;

struct GamepadConfigDescriptor {
    struct usb_config_descriptor config;
    struct GamepadIntfDescriptor intf;
} FURI_PACKED;

static const struct usb_string_descriptor gamepad_manufacturer_desc =
    USB_STRING_DESC("HORI CO., LTD.");
static const struct usb_string_descriptor gamepad_product_desc =
    USB_STRING_DESC("POKKEN CONTROLLER");

// String indexes 1 and 2 are served by furi_hal_usb from the interface below.
static struct usb_device_descriptor gamepad_device_desc = {
    .bLength = sizeof(struct usb_device_descriptor),
    .bDescriptorType = USB_DTYPE_DEVICE,
    .bcdUSB = VERSION_BCD(2, 0, 0),
    .bDeviceClass = USB_CLASS_PER_INTERFACE,
    .bDeviceSubClass = USB_SUBCLASS_NONE,
    .bDeviceProtocol = USB_PROTO_NONE,
    .bMaxPacketSize0 = USB_EP0_SIZE,
    .idVendor = 0x0F0D,
    .idProduct = 0x0092,
    .bcdDevice = VERSION_BCD(1, 0, 0),
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = NO_DESCRIPTOR,
    .bNumConfigurations = 1,
};

static const struct GamepadConfigDescriptor gamepad_config_desc = {
    .config =
        {
            .bLength = sizeof(struct usb_config_descriptor),
            .bDescriptorType = USB_DTYPE_CONFIGURATION,
            .wTotalLength = sizeof(struct GamepadConfigDescriptor),
            .bNumInterfaces = 1,
            .bConfigurationValue = 1,
            .iConfiguration = NO_DESCRIPTOR,
            .bmAttributes = USB_CFG_ATTR_RESERVED | USB_CFG_ATTR_SELFPOWERED,
            .bMaxPower = USB_CFG_POWER_MA(500),
        },
    .intf =
        {
            .hid =
                {
                    .bLength = sizeof(struct usb_interface_descriptor),
                    .bDescriptorType = USB_DTYPE_INTERFACE,
                    .bInterfaceNumber = 0,
                    .bAlternateSetting = 0,
                    .bNumEndpoints = 1,
                    .bInterfaceClass = USB_CLASS_HID,
                    .bInterfaceSubClass = USB_HID_SUBCLASS_NONBOOT,
                    .bInterfaceProtocol = USB_HID_PROTO_NONBOOT,
                    .iInterface = NO_DESCRIPTOR,
                },
            .hid_desc =
                {
                    .bLength = sizeof(struct usb_hid_descriptor),
                    .bDescriptorType = USB_DTYPE_HID,
                    .bcdHID = VERSION_BCD(1, 1, 1),
                    .bCountryCode = USB_HID_COUNTRY_NONE,
                    .bNumDescriptors = 1,
                    .bDescriptorType0 = USB_DTYPE_HID_REPORT,
                    .wDescriptorLength0 = sizeof(hid_report_desc),
                },
            .hid_ep_in =
                {
                    .bLength = sizeof(struct usb_endpoint_descriptor),
                    .bDescriptorType = USB_DTYPE_ENDPOINT,
                    .bEndpointAddress = HID_EP_IN,
                    .bmAttributes = USB_EPTYPE_INTERRUPT,
                    .wMaxPacketSize = HID_EP_SIZE,
                    .bInterval = HID_INTERVAL,
                },
        },
};

// State shared with the USB callbacks, which run outside the app thread.
static usbd_device* usb_dev;
static FuriSemaphore* hid_semaphore; // available when the endpoint can take a report
static volatile bool usb_configured;
static volatile bool usb_suspended;
static uint8_t usb_last_report[TDLD_REPORT_SIZE];

static bool usb_ready(void) {
    return usb_configured && !usb_suspended;
}

static void gamepad_ep_callback(usbd_device* dev, uint8_t event, uint8_t ep) {
    UNUSED(dev);
    UNUSED(ep);
    if(event == usbd_evt_eptx) {
        // Fails when the semaphore is already available, which is fine.
        furi_semaphore_release(hid_semaphore);
    }
}

static usbd_respond gamepad_ep_config(usbd_device* dev, uint8_t cfg) {
    switch(cfg) {
    case 0:
        usb_configured = false;
        usbd_ep_deconfig(dev, HID_EP_IN);
        usbd_reg_endpoint(dev, HID_EP_IN, NULL);
        return usbd_ack;
    case 1:
        usbd_ep_config(dev, HID_EP_IN, USB_EPTYPE_INTERRUPT, HID_EP_SIZE);
        usbd_reg_endpoint(dev, HID_EP_IN, gamepad_ep_callback);
        // A freshly configured endpoint is idle, so it can take a report.
        // Fails when the semaphore is already available, which is fine.
        furi_semaphore_release(hid_semaphore);
        usb_configured = true;
        return usbd_ack;
    default:
        return usbd_fail;
    }
}

static usbd_respond
    gamepad_control(usbd_device* dev, usbd_ctlreq* req, usbd_rqc_callback* callback) {
    UNUSED(callback);
    if(req->wIndex != 0) return usbd_fail;

    uint8_t type = req->bmRequestType & (USB_REQ_RECIPIENT | USB_REQ_TYPE);

    if(type == (USB_REQ_INTERFACE | USB_REQ_STANDARD) &&
       req->bRequest == USB_STD_GET_DESCRIPTOR) {
        switch(req->wValue >> 8) {
        case USB_DTYPE_HID:
            dev->status.data_ptr = (uint8_t*)&gamepad_config_desc.intf.hid_desc;
            dev->status.data_count = sizeof(gamepad_config_desc.intf.hid_desc);
            return usbd_ack;
        case USB_DTYPE_HID_REPORT:
            dev->status.data_ptr = (uint8_t*)hid_report_desc;
            dev->status.data_count = sizeof(hid_report_desc);
            return usbd_ack;
        default:
            return usbd_fail;
        }
    }

    if(type == (USB_REQ_INTERFACE | USB_REQ_CLASS)) {
        switch(req->bRequest) {
        case USB_HID_SETIDLE:
            return usbd_ack;
        case USB_HID_GETREPORT:
            dev->status.data_ptr = usb_last_report;
            dev->status.data_count = sizeof(usb_last_report);
            return usbd_ack;
        default:
            return usbd_fail;
        }
    }

    return usbd_fail;
}

static void gamepad_init(usbd_device* dev, FuriHalUsbInterface* intf, void* ctx) {
    UNUSED(intf);
    UNUSED(ctx);
    usb_dev = dev;
    usb_configured = false;
    usb_suspended = false;
    usbd_reg_config(dev, gamepad_ep_config);
    usbd_reg_control(dev, gamepad_control);
    usbd_connect(dev, true);
}

static void gamepad_deinit(usbd_device* dev) {
    usb_configured = false;
    // This code is unloaded with the app, so no callback may stay registered.
    usbd_ep_deconfig(dev, HID_EP_IN);
    usbd_reg_endpoint(dev, HID_EP_IN, NULL);
    usbd_reg_config(dev, NULL);
    usbd_reg_control(dev, NULL);
}

static void gamepad_wakeup(usbd_device* dev) {
    UNUSED(dev);
    usb_suspended = false;
}

static void gamepad_suspend(usbd_device* dev) {
    UNUSED(dev);
    usb_suspended = true;
}

static FuriHalUsbInterface gamepad_usb_interface = {
    .init = gamepad_init,
    .deinit = gamepad_deinit,
    .wakeup = gamepad_wakeup,
    .suspend = gamepad_suspend,
    .dev_descr = &gamepad_device_desc,
    .str_manuf_descr = (void*)&gamepad_manufacturer_desc,
    .str_prod_descr = (void*)&gamepad_product_desc,
    .str_serial_descr = NULL,
    .cfg_descr = (void*)&gamepad_config_desc,
};

static void app_set_state(App* app, AppState state) {
    app->state = state;
    view_port_update(app->view_port);
}

// Waits up to timeout ticks for a key and handles it.
static void app_process_input(App* app, uint32_t timeout) {
    InputEvent event;
    if(furi_message_queue_get(app->input_queue, &event, timeout) != FuriStatusOk) return;
    if(event.key == InputKeyBack &&
       (event.type == InputTypeShort || event.type == InputTypeLong)) {
        app->abort_requested = true;
    }
}

// Waits while watching the Back key. Returns false when the user asked to stop.
static bool app_wait(App* app, uint32_t ms) {
    uint32_t start = furi_get_tick();
    uint32_t ticks = furi_ms_to_ticks(ms);
    while(!app->abort_requested) {
        uint32_t elapsed = furi_get_tick() - start;
        if(elapsed >= ticks) break;
        app_process_input(app, ticks - elapsed);
    }
    return !app->abort_requested;
}

// Queues the report once the console has taken the previous one, so that no
// input is ever overwritten before it was sent. The console keeps the last
// state it received, so a report is only needed when something changes.
static bool app_send_report(App* app) {
    uint32_t start = furi_get_tick();
    while(usb_ready() && !app->abort_requested) {
        if(furi_semaphore_acquire(hid_semaphore, furi_ms_to_ticks(10)) == FuriStatusOk) {
            memcpy(usb_last_report, app->report, sizeof(usb_last_report));
            if(usbd_ep_write(usb_dev, HID_EP_IN, app->report, sizeof(app->report)) >= 0) {
                return true;
            }
            // The endpoint is still busy. Its completion event releases the semaphore again.
        }
        app_process_input(app, 0);
        if(furi_get_tick() - start >= furi_ms_to_ticks(HID_SEND_TIMEOUT_MS)) break;
    }
    return false;
}

static bool app_io_read(void* ctx, uint8_t* byte) {
    App* app = ctx;
    if(app->read_position >= app->read_length) {
        app->read_length = storage_file_read(app->file, app->read_buffer, READ_BUFFER_SIZE);
        app->read_position = 0;
        if(app->read_length == 0) return false;
    }
    *byte = app->read_buffer[app->read_position++];
    app->file_consumed++;
    return true;
}

static bool app_io_send(void* ctx, const uint8_t* report) {
    UNUSED(report); // the player works directly on app->report
    return app_send_report(ctx);
}

static bool app_io_delay(void* ctx, uint32_t ms) {
    App* app = ctx;
    uint32_t now = furi_get_tick();
    if(now - app->last_refresh >= furi_ms_to_ticks(SCREEN_REFRESH_MS)) {
        app->last_refresh = now;
        view_port_update(app->view_port);
    }
    return app_wait(app, ms);
}

// Waits until the console has configured the gamepad and has been sent the
// neutral reports. Returns false when the user asked to stop.
static bool app_wait_for_console(App* app) {
    while(!app->abort_requested) {
        app_set_state(app, AppStateWaiting);
        while(!usb_ready()) {
            if(!app_wait(app, 50)) return false;
        }

        app_set_state(app, AppStateStarting);
        bool started = true;
        for(uint8_t i = 0; i < STARTUP_REPORTS && started; i++) {
            started = app_send_report(app) && app_wait(app, STARTUP_REPORT_MS);
        }
        if(started) return true;
    }
    return false;
}

static void app_run(App* app) {
    if(!app_wait_for_console(app)) return;

    app_set_state(app, AppStatePlaying);
    const TdldIo io = {
        .read = app_io_read,
        .send = app_io_send,
        .delay = app_io_delay,
        .ctx = app,
    };
    TdldResult result = tdld_play(&io, app->report);
    if(app->abort_requested) return;

    if(result == TdldResultDone) {
        app_set_state(app, AppStateDone);
    } else if(result == TdldResultCorrupt) {
        app_set_state(app, AppStateCorrupt);
    } else {
        app_set_state(app, AppStateUsbLost);
    }

    // Stay a released controller until the user leaves.
    tdld_report_reset(app->report);
    app_send_report(app);
    while(!app->abort_requested) {
        app_process_input(app, FuriWaitForever);
    }
}

static void app_render_callback(Canvas* canvas, void* ctx) {
    App* app = ctx;
    const char* status = "";
    const char* hint = "Back: stop";
    bool show_progress = false;

    switch(app->state) {
    case AppStateWaiting:
        status = "Connect to the Switch";
        hint = "Back: cancel";
        break;
    case AppStateStarting:
        status = "Connected, starting...";
        break;
    case AppStatePlaying:
        status = "Drawing...";
        show_progress = true;
        break;
    case AppStateDone:
        status = "Done!";
        hint = "Back: exit";
        break;
    case AppStateUsbLost:
        status = "USB connection lost";
        hint = "Back: exit";
        show_progress = true;
        break;
    case AppStateCorrupt:
        status = "TDLD file is corrupt";
        hint = "Back: exit";
        show_progress = true;
        break;
    }

    canvas_clear(canvas);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 2, 10, "Tomodachi Drawer");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 2, 24, status);

    if(show_progress && app->file_size > 0) {
        uint32_t percent = (uint32_t)(app->file_consumed * 100 / app->file_size);
        if(percent > 100) percent = 100;
        char text[8];
        snprintf(text, sizeof(text), "%lu%%", (unsigned long)percent);
        canvas_draw_frame(canvas, 2, 31, 98, 9);
        canvas_draw_box(canvas, 4, 33, percent * 94 / 100, 5);
        canvas_draw_str(canvas, 104, 39, text);
    }

    canvas_draw_str(canvas, 2, 62, hint);
}

static void app_input_callback(InputEvent* event, void* ctx) {
    furi_message_queue_put(ctx, event, 0);
}

// Opens the file and checks its header. The file is left at the first record.
static bool app_open_file(App* app, const char* path) {
    uint8_t header[TDLD_HEADER_SIZE];
    if(!storage_file_open(app->file, path, FSAM_READ, FSOM_OPEN_EXISTING)) return false;
    if(storage_file_read(app->file, header, sizeof(header)) != sizeof(header)) return false;
    if(!tdld_header_valid(header)) return false;
    app->file_size = storage_file_size(app->file);
    app->file_consumed = sizeof(header);
    return true;
}

int32_t tomodachi_drawer_app(void* p) {
    UNUSED(p);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    DialogsApp* dialogs = furi_record_open(RECORD_DIALOGS);
    FuriString* file_path = furi_string_alloc_set(TDLD_DIRECTORY);
    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(App));
    app->file = storage_file_alloc(storage);
    tdld_report_reset(app->report);

    storage_simply_mkdir(storage, TDLD_DIRECTORY);

    DialogsFileBrowserOptions browser_options;
    dialog_file_browser_set_basic_options(&browser_options, TDLD_EXTENSION, NULL);
    browser_options.base_path = STORAGE_EXT_PATH_PREFIX;
    browser_options.skip_assets = true;

    bool selected = dialog_file_browser_show(dialogs, file_path, file_path, &browser_options);
    bool opened = selected && app_open_file(app, furi_string_get_cstr(file_path));

    if(selected && !opened) {
        dialog_message_show_storage_error(dialogs, "Not a version 3\nTDLD file");
    }

    if(opened) {
        app->input_queue = furi_message_queue_alloc(8, sizeof(InputEvent));
        app->view_port = view_port_alloc();
        hid_semaphore = furi_semaphore_alloc(1, 1);

        view_port_draw_callback_set(app->view_port, app_render_callback, app);
        view_port_input_callback_set(app->view_port, app_input_callback, app->input_queue);

        Gui* gui = furi_record_open(RECORD_GUI);
        gui_add_view_port(gui, app->view_port, GuiLayerFullscreen);

        FuriHalUsbInterface* previous_interface = furi_hal_usb_get_config();
        furi_hal_usb_unlock();
        if(furi_hal_usb_set_config(&gamepad_usb_interface, NULL)) {
            app_run(app);

            // Never leave the console with a held input.
            tdld_report_reset(app->report);
            app->abort_requested = false;
            if(app_send_report(app)) {
                // Wait for the console to take it before the gamepad goes away.
                furi_semaphore_acquire(hid_semaphore, furi_ms_to_ticks(HID_INTERVAL * 4));
            }

            furi_hal_usb_set_config(previous_interface, NULL);
        }

        gui_remove_view_port(gui, app->view_port);
        furi_record_close(RECORD_GUI);
        view_port_free(app->view_port);
        furi_semaphore_free(hid_semaphore);
        hid_semaphore = NULL;
        furi_message_queue_free(app->input_queue);
    }

    storage_file_close(app->file);
    storage_file_free(app->file);
    free(app);
    furi_string_free(file_path);
    furi_record_close(RECORD_DIALOGS);
    furi_record_close(RECORD_STORAGE);

    return 0;
}
