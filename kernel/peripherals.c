/* Host-backed peripheral access used by the QEMU desktop bridge.  On a
 * physical boot, USB Bluetooth discovery continues to use drivers/usb.c. */
#include "kernel.h"
#include <string.h>
#include <stdio.h>

#define HOST_BT_MAX 24
#define CAMERA_JPEG_MAX (96u * 1024u)

typedef struct {
    char address[18];
    char name[64];
} host_bt_device_t;

static int g_host_bridge;
static int g_host_bt_state = -1;  /* -1 unknown, 0 unavailable, 1 ready */
static int g_host_bt_scanning;
static char g_host_bt_status[112] = "Waiting for the host device bridge";
static char g_host_bt_scan_status[96] = "";
static host_bt_device_t g_host_bt_devices[HOST_BT_MAX];
static int g_host_bt_count;

static int g_camera_state = -1;   /* -1 unknown, 0 unavailable, 1 ready */
static int g_camera_pending;
static int g_camera_save_on_arrival;
static int g_camera_deferred_action; /* 1 preview, 2 saved capture */
static char g_camera_status_text[160] = "Waiting for the host camera bridge";
static char g_camera_path[128];
static image_t g_camera_image;
static unsigned g_camera_sequence;

static int g_location_state;           /* 0 idle/error, 1 ready, 2 request pending */
static char g_location_status[160] = "No location has been requested";
static char g_location_place[144], g_location_lat[24], g_location_lon[24];

extern void voice_serial_puts(const char *s);
extern int kernel_voice_bridge_connected(void);
extern void desktop_invalidate(void);

static void send_host(const char *line)
{
    if (!line || !kernel_voice_bridge_connected()) return;
    voice_serial_puts(line);
    voice_serial_puts("\n");
}

void peripherals_host_probe(void)
{
    if (!kernel_voice_bridge_connected()) return;
    g_host_bridge = 1;
    g_host_bt_state = -1;
    g_camera_state = -1;
    snprintf(g_host_bt_status, sizeof(g_host_bt_status), "Checking the host Bluetooth adapter");
    snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Checking for a host camera");
    send_host("HW:PROBE");
}

int host_bt_status(char *out, size_t n)
{
    if (!out || !n) return -1;
    if (!g_host_bridge || !kernel_voice_bridge_connected()) {
        snprintf(out, n, "Host Bluetooth bridge is not connected");
        return -1;
    }
    snprintf(out, n, "%s", g_host_bt_status);
    return g_host_bt_state;
}

int host_bt_scan(void)
{
    if (!g_host_bridge || !kernel_voice_bridge_connected()) return -1;
    if (g_host_bt_scanning) return 0;
    g_host_bt_count = 0;
    g_host_bt_scanning = 1;
    snprintf(g_host_bt_scan_status, sizeof(g_host_bt_scan_status), "Scanning nearby devices...");
    send_host("HW:BT:SCAN");
    desktop_invalidate();
    return 0;
}

int host_bt_scanning(void) { return g_host_bt_scanning; }

const char *host_bt_scan_status(void)
{
    return g_host_bt_scan_status;
}

int host_bt_device(int index, char *name, size_t name_n, char *address, size_t address_n)
{
    if (index < 0 || index >= g_host_bt_count) return -1;
    if (name && name_n) snprintf(name, name_n, "%s", g_host_bt_devices[index].name);
    if (address && address_n) snprintf(address, address_n, "%s", g_host_bt_devices[index].address);
    return 0;
}

int host_location_request(void)
{
    if (!g_host_bridge || !kernel_voice_bridge_connected()) {
        snprintf(g_location_status, sizeof(g_location_status), "Online location needs the host bridge used by make run");
        g_location_state = 0;
        desktop_invalidate();
        return -1;
    }
    if (g_location_state == 2) return 0;
    g_location_place[0] = g_location_lat[0] = g_location_lon[0] = 0;
    snprintf(g_location_status, sizeof(g_location_status), "Checking the approximate location from the public IP address...");
    g_location_state = 2;
    send_host("HW:LOC:GET");
    desktop_invalidate();
    return 0;
}

int host_location_state(char *status, size_t n)
{
    if (!g_host_bridge || !kernel_voice_bridge_connected()) {
        if (status && n) snprintf(status, n, "No online host location bridge is connected");
        return -1;
    }
    if (status && n) snprintf(status, n, "%s", g_location_status);
    return g_location_state;
}

int host_location_get(char *place, size_t place_n, char *lat, size_t lat_n, char *lon, size_t lon_n)
{
    if (g_location_state != 1) return -1;
    if (place && place_n) snprintf(place, place_n, "%s", g_location_place);
    if (lat && lat_n) snprintf(lat, lat_n, "%s", g_location_lat);
    if (lon && lon_n) snprintf(lon, lon_n, "%s", g_location_lon);
    return 0;
}

void host_location_clear(void)
{
    g_location_state = 0;
    g_location_place[0] = g_location_lat[0] = g_location_lon[0] = 0;
    snprintf(g_location_status, sizeof(g_location_status), "Location permission is off");
    desktop_invalidate();
}

int camera_status(char *out, size_t n)
{
    if (!out || !n) return -1;
    snprintf(out, n, "%s", g_camera_status_text);
    return g_camera_state;
}

int camera_is_ready(void) { return g_camera_state == 1; }
int camera_capture_pending(void) { return g_camera_pending; }
const char *camera_last_path(void) { return g_camera_path; }
const image_t *camera_latest_image(void) { return g_camera_image.px ? &g_camera_image : NULL; }

int camera_capture_request(void)
{
    if (g_host_bridge && kernel_voice_bridge_connected() && g_camera_state < 0) {
        g_camera_pending = 1;
        g_camera_save_on_arrival = 1;
        g_camera_deferred_action = 2;
        snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Checking camera before capture...");
        send_host("HW:CAM:STATUS?");
        desktop_invalidate();
        return 0;
    }
    if (g_camera_state != 1 || !g_host_bridge || !kernel_voice_bridge_connected()) {
        if (g_camera_state < 0)
            snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Camera bridge is not connected");
        else if (g_camera_state == 0)
            snprintf(g_camera_status_text, sizeof(g_camera_status_text), "No camera is available to the host");
        desktop_invalidate();
        return -1;
    }
    if (g_camera_pending) return 0;
    g_camera_pending = 1;
    g_camera_save_on_arrival = 1;
    snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Capturing a photo...");
    send_host("HW:CAM:CAPTURE");
    desktop_invalidate();
    return 0;
}

int camera_preview_request(void)
{
    if (g_host_bridge && kernel_voice_bridge_connected() && g_camera_state < 0) {
        g_camera_pending = 1;
        g_camera_save_on_arrival = 0;
        g_camera_deferred_action = 1;
        snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Checking camera before preview...");
        send_host("HW:CAM:STATUS?");
        desktop_invalidate();
        return 0;
    }
    if (g_camera_state != 1 || !g_host_bridge || !kernel_voice_bridge_connected()) {
        if (g_camera_state < 0)
            snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Camera bridge is not connected");
        else if (g_camera_state == 0)
            snprintf(g_camera_status_text, sizeof(g_camera_status_text), "No camera is available to the host");
        desktop_invalidate();
        return -1;
    }
    if (g_camera_pending) return 0;
    g_camera_pending = 1;
    g_camera_save_on_arrival = 0;
    snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Opening camera preview...");
    send_host("HW:CAM:PREVIEW");
    desktop_invalidate();
    return 0;
}

static int base64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int decode_base64(const char *s, size_t n, uint8_t *out, size_t cap, size_t *written)
{
    size_t o = 0;
    unsigned acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '=') break;
        int v = base64_value(c);
        if (v < 0) {
            if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
            return -1;
        }
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    *written = o;
    return 0;
}

static void camera_accept_frame(const char *encoded)
{
    size_t enc_n = strlen(encoded);
    if (!enc_n || enc_n > 128u * 1024u) {
        snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Camera frame exceeded the transfer limit");
        g_camera_pending = 0;
        return;
    }
    uint8_t *jpeg = (uint8_t *)kmalloc_large(CAMERA_JPEG_MAX);
    if (!jpeg) {
        snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Not enough memory to receive the photo");
        g_camera_pending = 0;
        return;
    }
    size_t jpeg_n = 0;
    int rc = decode_base64(encoded, enc_n, jpeg, CAMERA_JPEG_MAX, &jpeg_n);
    image_t image = {0};
    char error[96] = "Invalid camera image";
    if (rc == 0 && jpeg_n && image_decode(jpeg, jpeg_n, &image, error, sizeof(error)) == 0) {
        if (image.w > 1280 || image.h > 960 || image.w < 1 || image.h < 1) {
            image_free(&image);
            snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Camera returned an unsupported frame size");
        } else {
            if (g_camera_save_on_arrival) {
                if (!vfs_is_dir("/kryzen/data/Pictures")) vfs_mkdir("/kryzen/data/Pictures");
                if (!vfs_is_dir("/kryzen/data/Pictures/Camera")) vfs_mkdir("/kryzen/data/Pictures/Camera");
                char path[128];
                int saved = -1;
                for (int attempt = 0; attempt < 16; attempt++) {
                    unsigned seq = ++g_camera_sequence;
                    snprintf(path, sizeof(path), "/kryzen/data/Pictures/Camera/photo-%llu-%u.jpg",
                             (unsigned long long)g_kstate.uptime_ticks, seq);
                    if (!vfs_exists(path)) {
                        saved = vfs_write_file(path, jpeg, jpeg_n);
                        break;
                    }
                }
                if (saved == 0) {
                    image_free(&g_camera_image);
                    g_camera_image = image;
                    snprintf(g_camera_path, sizeof(g_camera_path), "%s", path);
                    snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Photo saved: %s", path);
                    g_kstate.camera_ready = 1;
                    scheduler_post_event("Camera photo saved");
                } else {
                    image_free(&image);
                    snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Photo captured, but it could not be saved");
                }
            } else {
                image_free(&g_camera_image);
                g_camera_image = image;
                snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Camera preview ready. Choose Take photo to save it.");
            }
        }
    } else {
        snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Could not decode camera photo: %.96s", error);
        image_free(&image);
    }
    kfree_large(jpeg, CAMERA_JPEG_MAX);
    g_camera_pending = 0;
    g_camera_save_on_arrival = 0;
    desktop_invalidate();
}

/* Returns 1 when a host peripheral message was consumed. */
int peripherals_host_line(const char *line)
{
    if (!line) return 0;
    if (!strncmp(line, "HW:LOC:RESULT:", 14)) {
        if (!setting_get_int("location_enabled", 0)) {
            host_location_clear();
            return 1;
        }
        char fields[256];
        snprintf(fields, sizeof(fields), "%s", line + 14);
        char *part[5] = { fields, NULL, NULL, NULL, NULL };
        int valid = 1;
        for (int i = 1; i < 5; i++) {
            char *sep = strchr(part[i - 1], '|');
            if (!sep) { valid = 0; break; }
            *sep = 0;
            part[i] = sep + 1;
        }
        if (!valid || !part[0][0] || !part[3][0] || !part[4][0]) {
            g_location_state = 0;
            snprintf(g_location_status, sizeof(g_location_status), "The location response was incomplete");
        } else {
            snprintf(g_location_place, sizeof(g_location_place), "%s%s%s%s%s",
                     part[0], part[1][0] ? ", " : "", part[1], part[2][0] ? ", " : "", part[2]);
            snprintf(g_location_lat, sizeof(g_location_lat), "%s", part[3]);
            snprintf(g_location_lon, sizeof(g_location_lon), "%s", part[4]);
            g_location_state = 1;
            snprintf(g_location_status, sizeof(g_location_status), "Approximate area from public IP; it is not GPS or an address");
        }
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:LOC:ERROR:", 13)) {
        if (!setting_get_int("location_enabled", 0)) {
            host_location_clear();
            return 1;
        }
        g_location_state = 0;
        snprintf(g_location_status, sizeof(g_location_status), "Location lookup failed: %.120s", line + 13);
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:BT:STATUS:", 13)) {
        const char *s = line + 13;
        if (!strncmp(s, "READY:", 6)) {
            g_host_bt_state = 1;
            snprintf(g_host_bt_status, sizeof(g_host_bt_status), "%s", s + 6);
        } else {
            g_host_bt_state = 0;
            snprintf(g_host_bt_status, sizeof(g_host_bt_status), "%s", s[0] ? s : "No Bluetooth adapter on the host");
        }
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:BT:SCAN:STARTED", 18)) {
        g_host_bt_scanning = 1;
        snprintf(g_host_bt_scan_status, sizeof(g_host_bt_scan_status), "Scanning nearby devices...");
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:BT:DEVICE:", 13)) {
        const char *p = line + 13;
        if (strlen(p) >= 18 && p[17] == ':' && g_host_bt_count < HOST_BT_MAX) {
            host_bt_device_t *d = &g_host_bt_devices[g_host_bt_count++];
            memcpy(d->address, p, 17); d->address[17] = 0;
            snprintf(d->name, sizeof(d->name), "%s", p + 18);
        }
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:BT:SCAN:END:", 15)) {
        g_host_bt_scanning = 0;
        snprintf(g_host_bt_scan_status, sizeof(g_host_bt_scan_status), "%s", line + 15);
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:CAM:STATUS:", 14)) {
        const char *s = line + 14;
        int deferred = g_camera_deferred_action;
        g_camera_deferred_action = 0;
        if (!strncmp(s, "READY:", 6)) {
            g_camera_state = 1;
            g_kstate.camera_ready = 1;
            snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Camera ready: %.120s", s + 6);
        } else {
            g_camera_state = 0;
            g_kstate.camera_ready = 0;
            snprintf(g_camera_status_text, sizeof(g_camera_status_text), "%s", s[0] ? s : "No camera is available to the host");
        }
        if (deferred) {
            g_camera_pending = 0;
            if (g_camera_state == 1) {
                if (deferred == 2) camera_capture_request();
                else camera_preview_request();
            }
        }
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:CAM:ERROR:", 13)) {
        g_camera_pending = 0;
        g_camera_save_on_arrival = 0;
        snprintf(g_camera_status_text, sizeof(g_camera_status_text), "Camera: %.140s", line + 13);
        desktop_invalidate();
        return 1;
    }
    if (!strncmp(line, "HW:CAM:FRAME:", 13)) {
        camera_accept_frame(line + 13);
        return 1;
    }
    return 0;
}
