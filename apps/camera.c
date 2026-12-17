/*
 * Kryzen OS Camera. The desktop window is native; in QEMU the host bridge
 * captures one frame on demand from the host's V4L2 camera and sends its JPEG
 * into the guest. Opening the app requests a preview but does not save it.
 */
#define CAM_TOOLBAR_H 52
#define CAM_WINDOW_MAX 8

typedef struct {
    wm_window_t *window;
    int hover;
} camera_window_t;

static camera_window_t cam_windows[CAM_WINDOW_MAX];
static camera_window_t *cam_current = &cam_windows[0];
enum { CAM_PREVIEW, CAM_CAPTURE, CAM_PHOTOS, CAM_BUTTONS };

static void cam_bind(wm_window_t *win)
{
    if (win && win->user_data) cam_current = (camera_window_t *)win->user_data;
}

static camera_window_t *cam_state_alloc(void)
{
    for (int i = 0; i < CAM_WINDOW_MAX; i++) {
        if (cam_windows[i].window && desktop_window_is_open(cam_windows[i].window)) continue;
        memset(&cam_windows[i], 0, sizeof(cam_windows[i]));
        cam_current = &cam_windows[i];
        return cam_current;
    }
    return NULL;
}

static void cam_button_rect(int button, int x, int y, int *bx, int *bw)
{
    static const int left[] = { 14, 150, 286 };
    static const int width[] = { 124, 124, 112 };
    *bx = x + left[button];
    *bw = width[button];
    (void)y;
}

static int cam_button_at(int mx, int my, int x, int y)
{
    if (my < y + 8 || my >= y + 42) return -1;
    for (int i = 0; i < CAM_BUTTONS; i++) {
        int bx, bw;
        cam_button_rect(i, x, y, &bx, &bw);
        if (mx >= bx && mx < bx + bw) return i;
    }
    return -1;
}

static void cam_blit(const image_t *img, int dx, int dy)
{
    if (!img || !img->px || img->w <= 0 || img->h <= 0) return;
    fb_clip_t clip = fb_get_clip();
    uint32_t *fb = fb_get_base();
    int sw = (int)fb_get_width();
    int x0 = dx < clip.x0 ? clip.x0 - dx : 0;
    int x1 = dx + img->w > clip.x1 ? clip.x1 - dx : img->w;
    for (int y = 0; y < img->h; y++) {
        int yy = dy + y;
        if (yy < clip.y0 || yy >= clip.y1) continue;
        if (x1 > x0)
            memcpy(fb + (size_t)yy * sw + dx + x0,
                   img->px + (size_t)y * img->w + x0,
                   (size_t)(x1 - x0) * sizeof(uint32_t));
    }
}

static void cam_draw(wm_window_t *win, uint32_t *framebuffer)
{
    (void)framebuffer;
    cam_bind(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    fb_fill_rect(x, y, w, h, T(WINDOW));
    fb_fill_rect(x, y, w, CAM_TOOLBAR_H, T(SURFACE));
    fb_fill_rect(x, y + CAM_TOOLBAR_H - 1, w, 1, T(BORDER));

    static const char *const labels[CAM_BUTTONS] = { "Refresh preview", "Take photo", "Open in Photos" };
    for (int i = 0; i < CAM_BUTTONS; i++) {
        int bx, bw;
        cam_button_rect(i, x, y, &bx, &bw);
        uint32_t bg = cam_current->hover == i ? T(HOVER) : T(WINDOW);
        if (i == CAM_CAPTURE) bg = cam_current->hover == i ? fb_alpha_blend(T(ACCENT), 0xFFFFFF, 220) : T(ACCENT);
        fb_fill_rounded_rect(bx, y + 9, bw, 32, 6, bg);
        fb_draw_rounded_rect(bx, y + 9, bw, 32, 6, T(BORDER));
        ui_text_center(bx, y + 18, bw, labels[i], i == CAM_CAPTURE ? T(ACCENT_TEXT) : T(TEXT));
    }

    char status[160];
    camera_status(status, sizeof(status));
    int area_y = y + CAM_TOOLBAR_H + 32;
    int area_h = h - CAM_TOOLBAR_H - 88;
    const image_t *img = camera_latest_image();
    if (img && img->px) {
        int px = x + (w - img->w) / 2;
        int py = area_y + (area_h - img->h) / 2;
        if (px < x + 12) px = x + 12;
        if (py < area_y) py = area_y;
        fb_fill_rounded_rect(px - 4, py - 4, img->w + 8, img->h + 8, 8, 0x001A1A1A);
        cam_blit(img, px, py);
    } else {
        fb_fill_rounded_rect(x + 18, area_y, w - 36, area_h, 14, T(SURFACE));
        fb_draw_rounded_rect(x + 18, area_y, w - 36, area_h, 14, T(BORDER));
        ui_text_center(x + 24, area_y + area_h / 2 - 20, w - 48, "No camera preview yet", T(TEXT));
        ui_text_center(x + 24, area_y + area_h / 2 + 8, w - 48, "Use Refresh preview to check the connected camera.", T(TEXT_DIM));
    }

    int sy = y + h - 38;
    fb_fill_rect(x, sy, w, 38, T(SURFACE));
    fb_fill_rect(x, sy, w, 1, T(BORDER));
    ui_text_fit(x + 14, sy + 11, w - 28, status, T(TEXT_DIM));
}

static void cam_action(int action)
{
    if (action == CAM_PREVIEW) {
        if (camera_preview_request() != 0) notification_show("Camera", "No camera is connected through the current device bridge.", NOTIF_WARNING, 4000);
    } else if (action == CAM_CAPTURE) {
        if (camera_capture_request() != 0) notification_show("Camera", "A host camera is not available. Connect a camera and reopen Camera.", NOTIF_WARNING, 4000);
    } else if (action == CAM_PHOTOS) {
        const char *path = camera_last_path();
        if (path && path[0]) photos_open_file(path);
        else notification_show("Camera", "Take a photo first; it will then open in Photos.", NOTIF_INFO, 3500);
    }
    desktop_invalidate();
}

static void cam_event(wm_window_t *win, wm_input_event_t *e)
{
    cam_bind(win);
    int x, y, w, h;
    wm_get_client(win, &x, &y, &w, &h);
    switch (e->type) {
    case IE_MOUSE_MOVE: {
        int b = cam_button_at(e->data.mouse.x, e->data.mouse.y, x, y);
        if (b != cam_current->hover) { cam_current->hover = b; desktop_invalidate(); }
        return;
    }
    case IE_MOUSE_DOWN:
        if (e->data.mouse.button == 1) {
            int b = cam_button_at(e->data.mouse.x, e->data.mouse.y, x, y);
            if (b >= 0) cam_action(b);
        }
        return;
    case IE_TEXT_INPUT:
        if (e->data.text.ch == ' ') cam_action(CAM_CAPTURE);
        else if (e->data.text.ch == 'r' || e->data.text.ch == 'R') cam_action(CAM_PREVIEW);
        return;
    case IE_KEY_DOWN:
        if (e->data.keyboard.key == WM_KEY_F1 + 4) cam_action(CAM_PREVIEW);
        return;
    default: return;
    }
}

wm_window_t *camera_app_open(int x, int y, int w, int h)
{
    camera_window_t *state = cam_state_alloc();
    if (!state) return NULL;
    wm_window_t *win = wm_create_window("Camera", x, y, w, h, WS_DEFAULT, cam_draw, cam_event);
    if (!win) return NULL;
    state->window = win;
    state->hover = -1;
    win->user_data = state;
    win->icon = ICON_CAMERA;
    win->min_w = 520;
    win->min_h = 360;
    (void)cam_draw;
    camera_preview_request();
    return win;
}
