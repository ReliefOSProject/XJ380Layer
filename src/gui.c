// SPDX-License-Identifier: Apache-2.0
#include "guest.h"
#include "gui.h"
#include "clipboard.h"
#include "paint_abi.h"
#include "xapi_text.h"

#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>
#include <errno.h>
#include <fcntl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <librsvg/rsvg.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <png.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    WINDOW_LIMIT = 32,
    MAX_WIDTH = 4096,
    MAX_HEIGHT = 4096,
    MENU_LIMIT = 32,
    MENU_HEIGHT = 26,
    MENU_WIDTH = 216,
    CONTROL_LIMIT = 192,
    RETURN_TEXT_LIMIT = 256,
    ANIMATION_LIMIT = 64,
    NOTIFICATION_LIMIT = 3,
    NOTICE_WIDTH = 364,
    NOTICE_HEIGHT = 126,
    ANIMATION_PENDING = 0,
    ANIMATION_RUNNING,
    ANIMATION_PAUSED,
    ANIMATION_COMPLETE,
    ANIMATION_CANCELLED,
};

enum { TEXT_READ_ONLY = 1, TEXT_PASSWORD = 2 };
enum { WINDOW_TYPE_MASK = 0x0f, WINDOW_FULLSCREEN = 2 };
enum { WINDOW_RAW_INPUT = 0x10, WINDOW_CLIENT_DECORATED = 0x20, WINDOW_RESIZABLE = 0x80 };
enum { WINDOW_MAXIMIZED = 1, WINDOW_DECORATED = 2, WINDOW_RESIZING = 4,
       WINDOW_MOVING = 8, WINDOW_MANAGED_FULLSCREEN = 16 };
enum { CHECKPOINT_SCENE, CHECKPOINT_WALLPAPER, CHECKPOINT_COUNT };

#define PAINT_TAG UINT64_C(0x7ffe000000000000)

struct control {
    uint64_t id, native;
    int type, x, y, width, height, value, extent;
    char text[RETURN_TEXT_LIMIT];
    size_t anchor, cursor;
    unsigned edit_flags;
};

struct menu_item {
    uint64_t id;
    char *label;
};

struct animation_desc {
    uint32_t size, version, target, flags;
    uint64_t window, tag, duration, delay;
    uint32_t curve, curve_reserved;
    int32_t parameters[4];
    uint32_t count, reserved;
    int32_t from[4], to[4];
    uint64_t reserved64[2];
};

struct animation_frame {
    uint32_t size, version, state, count;
    uint64_t handle, tag, elapsed;
    uint32_t progress, reserved;
    int32_t values[4];
    uint64_t sequence, reserved64;
};

struct animation {
    struct animation_desc desc;
    struct animation_frame frame;
    uint64_t start, paused_at;
    bool paused, notify;
};

struct window {
    uint64_t handle, callback, paint_handle, sequence;
    Window object;
    XIC input;
    cairo_surface_t *pixels, *paint, *output;
    cairo_surface_t *checkpoints[CHECKPOINT_COUNT], *pending_checkpoints[CHECKPOINT_COUNT];
    int width, height;
    unsigned flags;
    unsigned interactive;
    bool left_gesture;
    int gesture_x, gesture_y;
    bool timed, menu_open, paint_invalidated;
    bool keyboard_focus, input_focus, ime_position;
    unsigned ime_flags;
    int menu_x, menu_y;
    unsigned menu_count;
    struct menu_item menu[MENU_LIMIT];
    struct control controls[CONTROL_LIMIT];
    struct control *pending_controls;
    uint64_t focused;
    unsigned clip_profile, clip_formats;
    int64_t queued_paste;
    uint64_t paste_control;
};

struct notification {
    Window window;
    cairo_surface_t *output, *icon;
    uint64_t id, key, expires, action[2];
    unsigned style;
    char title[256], text[1025], label[2][96];
};

struct gui {
    Display *display;
    XIM input;
    Atom remove, utf8, wm_name;
    Atom clipboard, targets, selection_data, selection_target;
    Window selection;
    char *selection_text;
    size_t selection_size;
    uint64_t selection_window, selection_control;
    time_t selection_until;
    uint64_t serial;
    uint64_t animation_update;
    struct animation animations[ANIMATION_LIMIT];
    struct window *windows[WINDOW_LIMIT];
    uint64_t notification_callback, notification_serial;
    struct notification notices[NOTIFICATION_LIMIT];
};

static struct window *by_handle(struct gui *gui, uint64_t handle)
{
    if (!gui || !handle)
        return NULL;
    for (size_t i = 0; i < WINDOW_LIMIT; i++) {
        struct window *window = gui->windows[i];
        if (window && (window->handle == handle || window->paint_handle == handle))
            return window;
    }
    return NULL;
}

static void color(cairo_t *cr, uint32_t rgba, bool alpha)
{
    cairo_set_source_rgba(cr, ((rgba >> 16) & 255) / 255., ((rgba >> 8) & 255) / 255.,
                         (rgba & 255) / 255., alpha ? (rgba >> 24) / 255. : 1.);
}

static PangoLayout *text_layout(cairo_t *cr, const char *text, int pixels, int font,
                                PangoFontMap *font_map, const char *family)
{
    PangoLayout *layout;
    if (font_map) {
        PangoContext *context = pango_font_map_create_context(font_map);
        pango_cairo_update_context(cr, context);
        layout = pango_layout_new(context);
        g_object_unref(context);
    } else {
        layout = pango_cairo_create_layout(cr);
    }
    PangoFontDescription *desc = pango_font_description_new();
    pango_font_description_set_family(desc, family ? family :
        font == TEXT_MONO ? "monospace" : "sans-serif");
    if (!family && (font == TEXT_BOLD || font == TEXT_LIGHT))
        pango_font_description_set_weight(desc, font == TEXT_BOLD ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_LIGHT);
    if (pixels < 6)
        pixels = 6;
    if (pixels > 512)
        pixels = 512;
    pango_font_description_set_absolute_size(desc, pixels * PANGO_SCALE);
    pango_layout_set_font_description(layout, desc);
    char *valid = g_utf8_make_valid(text, -1);
    pango_layout_set_text(layout, valid, -1);
    g_free(valid);
    pango_font_description_free(desc);
    return layout;
}

static int draw_text(cairo_t *cr, const char *text, int x, int y, int size, uint32_t rgb)
{
    PangoLayout *layout = text_layout(cr, text, size, 0, NULL, NULL);
    int width;
    pango_layout_get_pixel_size(layout, &width, NULL);
    cairo_move_to(cr, x, y);
    color(cr, rgb, false);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    return width;
}

static void draw_control(cairo_t *cr, const struct control *control, bool focus)
{
    int x = control->x, y = control->y, width = control->width, height = control->height;
    color(cr, control->type == 3 ? 0xffffff : 0xe7e9ec, false);
    cairo_rectangle(cr, x + .5, y + .5, width - 1, height - 1);
    cairo_fill_preserve(cr);
    color(cr, focus ? 0x3b80c3 : 0x9aa1a9, false);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
    if (control->type == PAINT_CHECKBOX) {
        if (control->value) {
            color(cr, 0x21588d, false);
            cairo_set_line_width(cr, 2);
            cairo_move_to(cr, x + width * .23, y + height * .52);
            cairo_line_to(cr, x + width * .43, y + height * .71);
            cairo_line_to(cr, x + width * .78, y + height * .29);
            cairo_stroke(cr);
        }
    } else if (control->type == 4) {
        int length = height > width ? height : width;
        int max = length - control->extent;
        int value = control->value < 0 ? 0 : control->value > max ? max : control->value;
        color(cr, 0x86909d, false);
        if (value >= 0 && height > width)
            cairo_rectangle(cr, x, y + value, width, control->extent);
        else if (value >= 0)
            cairo_rectangle(cr, x + value, y, control->extent, height);
        cairo_fill(cr);
    } else {
        const char *label = control->type == 2 ? (control->value ? "On" : "Off") : control->text;
        char mask[RETURN_TEXT_LIMIT];
        int anchor = control->anchor, cursor = control->cursor;
        if (control->type == 3 && (control->edit_flags & TEXT_PASSWORD)) {
            size_t length = g_utf8_strlen(label, -1);
            memset(mask, '*', length);
            mask[length] = 0;
            anchor = g_utf8_strlen(label, anchor);
            cursor = g_utf8_strlen(label, cursor);
            label = mask;
        }
        cairo_save(cr);
        cairo_rectangle(cr, x + 4, y + 1, width - 8, height - 2);
        cairo_clip(cr);
        int left = x + 6, top = y + (height > 16 ? (height - 16) / 2 : 0);
        PangoLayout *layout = text_layout(cr, label, 13, 0, NULL, NULL);
        if (control->type == 3 && focus) {
            PangoRectangle start, end;
            pango_layout_get_cursor_pos(layout, anchor, &start, NULL);
            pango_layout_get_cursor_pos(layout, cursor, &end, NULL);
            int caret = PANGO_PIXELS(end.x), bound = PANGO_PIXELS(start.x);
            if (caret > width - 14)
                left -= caret - width + 14;
            color(cr, 0xb8d9f4, false);
            cairo_rectangle(cr, left + fmin(caret, bound), top, abs(caret - bound), 16);
            cairo_fill(cr);
            color(cr, 0x3b80c3, false);
            cairo_rectangle(cr, left + caret, top, 1, 16);
            cairo_fill(cr);
        }
        color(cr, 0x182330, false);
        cairo_move_to(cr, left, top);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
        cairo_restore(cr);
    }
}

static void present(struct gui *gui, struct window *window)
{
    cairo_t *cr = cairo_create(window->output);
    cairo_set_source_surface(cr, window->pixels, 0, 0);
    cairo_paint(cr);
    for (size_t i = 0; i < CONTROL_LIMIT; i++) {
        const struct control *control = &window->controls[i];
        if (control->type)
            draw_control(cr, control, control->native && control->native == window->focused);
    }
    if (window->menu_open) {
        color(cr, 0xf7f8fa, false);
        cairo_rectangle(cr, window->menu_x, window->menu_y, MENU_WIDTH, window->menu_count * MENU_HEIGHT);
        cairo_fill_preserve(cr);
        color(cr, 0x858c93, false);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        for (size_t i = 0; i < window->menu_count; i++)
            draw_text(cr, window->menu[i].label, window->menu_x + 8,
                      window->menu_y + (int)i * MENU_HEIGHT + 4, 14, 0x243240);
    }
    cairo_destroy(cr);
    cairo_surface_flush(window->output);
    XFlush(gui->display);
}

static void clear_menu(struct window *window)
{
    for (size_t i = 0; i < window->menu_count; i++)
        free(window->menu[i].label);
    window->menu_count = 0;
    window->menu_open = false;
}

static void clear_checkpoints(cairo_surface_t *checkpoints[CHECKPOINT_COUNT])
{
    for (size_t i = 0; i < CHECKPOINT_COUNT; i++) {
        if (checkpoints[i]) {
            cairo_surface_destroy(checkpoints[i]);
            checkpoints[i] = NULL;
        }
    }
}

static void destroy_window(struct guest *guest, struct gui *gui, struct window *window)
{
    clipboard_cancel_window(guest, window->handle);
    if (gui->selection_window == window->handle)
        gui->selection_window = 0;
    for (size_t i = 0; i < WINDOW_LIMIT; i++) {
        if (gui->windows[i] == window)
            gui->windows[i] = NULL;
    }
    task_window(guest, -1);
    for (size_t i = 0; i < ANIMATION_LIMIT; i++) {
        struct animation *animation = &gui->animations[i];
        if (animation->frame.handle && animation->desc.window == window->handle &&
            animation->frame.state < ANIMATION_COMPLETE) {
            animation->frame.state = ANIMATION_CANCELLED;
            animation->frame.sequence++;
            animation->notify = false;
        }
    }
    if (window->input)
        XDestroyIC(window->input);
    if (window->paint)
        cairo_surface_destroy(window->paint);
    clear_checkpoints(window->pending_checkpoints);
    clear_checkpoints(window->checkpoints);
    cairo_surface_destroy(window->output);
    cairo_surface_destroy(window->pixels);
    XDestroyWindow(gui->display, window->object);
    clear_menu(window);
    free(window->pending_controls);
    free(window);
}

static void close_notification(struct gui *gui, struct notification *notice)
{
    if (!notice->id)
        return;
    if (notice->icon)
        cairo_surface_destroy(notice->icon);
    cairo_surface_destroy(notice->output);
    XDestroyWindow(gui->display, notice->window);
    *notice = (struct notification){0};
}

void gui_close(struct guest *guest, int fork_child)
{
    struct gui *gui = guest->gui;
    guest->gui = NULL;
    if (!gui)
        return;
    if (fork_child) {
        // Xlib's buffers and resource IDs belong to the parent's connection.
        close(ConnectionNumber(gui->display));
        return;
    }
    for (size_t i = 0; i < WINDOW_LIMIT; i++)
        if (gui->windows[i])
            destroy_window(guest, gui, gui->windows[i]);
    for (size_t i = 0; i < NOTIFICATION_LIMIT; i++)
        close_notification(gui, &gui->notices[i]);
    if (gui->input)
        XCloseIM(gui->input);
    XCloseDisplay(gui->display);
    free(gui->selection_text);
    free(gui);
}

static int connect_display(struct guest *guest)
{
    if (guest->gui)
        return 0;
    struct gui *gui = calloc(1, sizeof(*gui));
    if (!gui)
        return -ENOMEM;
    gui->display = XOpenDisplay(NULL);
    if (!gui->display) {
        free(gui);
        return -ENODEV;
    }
    gui->utf8 = XInternAtom(gui->display, "UTF8_STRING", False);
    gui->wm_name = XInternAtom(gui->display, "_NET_WM_NAME", False);
    gui->remove = XInternAtom(gui->display, "WM_DELETE_WINDOW", False);
    XkbSetDetectableAutoRepeat(gui->display, True, NULL);
    XSetLocaleModifiers("");
    gui->input = XOpenIM(gui->display, NULL, NULL, NULL);
    guest->gui = gui;
    return 0;
}

static int file_dialog_result(struct gui *gui, char path[XJ_PATH], int fd, pid_t child)
{
    size_t used = 0;
    int error = 0;
    struct pollfd source = {.fd = fd, .events = POLLIN};
    while (used < XJ_PATH) {
        int ready = poll(&source, 1, 50);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            error = -errno;
            break;
        }
        if (ready) {
            ssize_t count = read(fd, path + used, XJ_PATH - used);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                if (count < 0)
                    error = -errno;
                break;
            }
            used += (size_t)count;
        }
        // Paint uncovered windows while the calling guest callback is suspended.
        for (size_t i = 0; i < WINDOW_LIMIT; i++) {
            struct window *window = gui->windows[i];
            XEvent event;
            if (window && XCheckTypedWindowEvent(gui->display, window->object, Expose, &event))
                present(gui, window);
        }
    }
    close(fd);
    if (used == XJ_PATH)
        error = -ENAMETOOLONG;
    if (error)
        kill(child, SIGTERM);
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (error)
        return error;
    if (waited < 0)
        return -errno;
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        return -EIO;
    path[used] = 0;
    return 0;
}

static int file_dialog(struct guest *guest, const uint64_t a[6])
{
    if (a[0] > 1 || !a[3] || !a[4])
        return -EINVAL;
    char input[XJ_PATH], initial[XJ_PATH], title[8192] = {0};
    int error = guest_check(guest, a[3], 1, PROT_WRITE);
    if (!error && a[1])
        error = guest_string(guest, a[1], title, sizeof(title));
    if (!error && a[2])
        error = guest_string(guest, a[2], input, sizeof(input));
    if (!error)
        error = volume_path(guest->cwd, a[2] && *input ? input : ".", initial);
    if (!error)
        error = connect_display(guest);
    if (error)
        return error;

    char program[4096];
    ssize_t length = readlink("/proc/self/exe", program, sizeof(program) - 1);
    if (length < 0)
        return -errno;
    program[length] = 0;
    char *basename = strrchr(program, '/');
    if (!basename || (size_t)(basename + 1 - program) + sizeof("xj380-gui") > sizeof(program))
        return -ENAMETOOLONG;
    strcpy(basename + 1, "xj380-gui");
    char *argv[] = {program, "--file-dialog", a[0] ? "save" : "open", title, initial, NULL};

    int channel[2];
    if (pipe2(channel, O_CLOEXEC) < 0)
        return -errno;
    pid_t child;
    posix_spawn_file_actions_t actions;
    error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        error = posix_spawn_file_actions_adddup2(&actions, channel[1], STDOUT_FILENO);
        if (!error)
            error = posix_spawn(&child, program, &actions, NULL, argv, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(channel[1]);
    if (error) {
        close(channel[0]);
        return -error;
    }

    char choice[XJ_PATH];
    error = file_dialog_result(guest->gui, choice, channel[0], child);
    if (error)
        return error;
    size_t size = strlen(choice) + 1;
    if (a[4] < size) {
        size = a[4];
        choice[size - 1] = 0;
    }
    return guest_write(guest, a[3], choice, size);
}

static int clipboard_window(struct guest *guest)
{
    int error = connect_display(guest);
    if (error)
        return error;
    struct gui *gui = guest->gui;
    if (!gui->selection) {
        gui->selection = XCreateSimpleWindow(gui->display, DefaultRootWindow(gui->display),
                                             0, 0, 1, 1, 0, 0, 0);
        gui->clipboard = XInternAtom(gui->display, "CLIPBOARD", False);
        gui->targets = XInternAtom(gui->display, "TARGETS", False);
        gui->selection_data = XInternAtom(gui->display, "XJ380LAYER_SELECTION", False);
    }
    return 0;
}

int gui_clipboard_offer(struct guest *guest, const char *text, size_t size)
{
    int error = clipboard_window(guest);
    if (error)
        return error;
    struct gui *gui = guest->gui;
    char *copy = malloc(size + 1);
    if (!copy)
        return -ENOMEM;
    memcpy(copy, text, size);
    copy[size] = 0;
    free(gui->selection_text);
    gui->selection_text = copy;
    gui->selection_size = size;
    XSetSelectionOwner(gui->display, gui->clipboard, gui->selection, CurrentTime);
    XFlush(gui->display);
    return 0;
}

void gui_clipboard_clear(struct guest *guest)
{
    struct gui *gui = guest->gui;
    if (!gui || !gui->selection_text)
        return;
    if (XGetSelectionOwner(gui->display, gui->clipboard) == gui->selection)
        XSetSelectionOwner(gui->display, gui->clipboard, None, CurrentTime);
    free(gui->selection_text);
    gui->selection_text = NULL;
    XFlush(gui->display);
}

static void title_window(struct gui *gui, struct window *window, const char *title)
{
    XStoreName(gui->display, window->object, title);
    XChangeProperty(gui->display, window->object, gui->wm_name, gui->utf8, 8,
                    PropModeReplace, (const unsigned char *)title, (int)strlen(title));
}

static void open_input(struct gui *gui, struct window *window)
{
    if (!gui->input)
        return;
    XIMStyles *styles = NULL;
    if (!XGetIMValues(gui->input, XNQueryInputStyle, &styles, NULL) && styles) {
        XIMStyle position = XIMPreeditPosition | XIMStatusNothing;
        for (unsigned i = 0; i < styles->count_styles; i++) {
            if (styles->supported_styles[i] != position)
                continue;
            XPoint spot = {0, 0};
            XVaNestedList preedit = XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
            if (preedit) {
                window->input = XCreateIC(gui->input, XNInputStyle, position,
                    XNClientWindow, window->object, XNFocusWindow, window->object,
                    XNPreeditAttributes, preedit, NULL);
                XFree(preedit);
            }
            window->ime_position = window->input != NULL;
            break;
        }
        XFree(styles);
    }
    if (!window->input)
        window->input = XCreateIC(gui->input, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
            XNClientWindow, window->object, XNFocusWindow, window->object, NULL);
    if (window->input) {
        long events = 0;
        XGetICValues(window->input, XNFilterEvents, &events, NULL);
        XWindowAttributes attrs;
        if (events && XGetWindowAttributes(gui->display, window->object, &attrs))
            XSelectInput(gui->display, window->object, attrs.your_event_mask | events);
    }
}

static int open_window(struct guest *guest, uint64_t out, uint64_t request)
{
    struct {
        uint32_t width, height;
        uint64_t title;
        uint8_t flags;
    } args;
    int error = guest_read(guest, &args, request, sizeof(args));
    if (!error)
        error = guest_write(guest, out, &(uint64_t){0}, 8);
    if (error)
        return error;
    bool fullscreen = (args.flags & WINDOW_TYPE_MASK) == WINDOW_FULLSCREEN;
    if (!fullscreen &&
        (!args.width || args.width > MAX_WIDTH || !args.height || args.height > MAX_HEIGHT))
        return -EINVAL;
    char title[XJ_PATH];
    error = guest_string(guest, args.title, title, sizeof(title));
    if (error || (error = connect_display(guest)))
        return error;

    struct gui *gui = guest->gui;
    Display *display = gui->display;
    int screen = DefaultScreen(display);
    int position = 32;
    if (fullscreen) {
        args.width = DisplayWidth(display, screen);
        args.height = DisplayHeight(display, screen);
        if (!args.width || args.width > MAX_WIDTH || !args.height || args.height > MAX_HEIGHT)
            return -EINVAL;
        position = 0;
    }
    size_t index = 0;
    while (index < WINDOW_LIMIT && gui->windows[index])
        index++;
    if (index == WINDOW_LIMIT)
        return -EMFILE;
    struct window *window = calloc(1, sizeof(*window));
    if (!window)
        return -ENOMEM;

    window->width = args.width;
    window->height = args.height;
    window->handle = ++gui->serial;
    window->flags = args.flags;
    window->object = XCreateSimpleWindow(display, RootWindow(display, screen), position, position,
        args.width, args.height, 0, 0, WhitePixel(display, screen));
    window->pixels = cairo_image_surface_create(CAIRO_FORMAT_RGB24, args.width, args.height);
    window->output = cairo_xlib_surface_create(display, window->object,
        DefaultVisual(display, screen), args.width, args.height);
    gui->windows[index] = window;
    if (cairo_surface_status(window->pixels) || cairo_surface_status(window->output)) {
        destroy_window(guest, gui, window);
        return -ENOMEM;
    }

    long events = ExposureMask | StructureNotifyMask | ButtonPressMask | ButtonReleaseMask |
                  PointerMotionMask | KeyPressMask | KeyReleaseMask | FocusChangeMask;
    if (args.flags & WINDOW_RAW_INPUT)
        events |= EnterWindowMask | LeaveWindowMask;
    XSelectInput(display, window->object, events);
    title_window(gui, window, title);
    XSetWMProtocols(display, window->object, &gui->remove, 1);
    XClassHint class_hint = {.res_name = "xj380", .res_class = "XJ380Layer"};
    XSetClassHint(display, window->object, &class_hint);
    Atom wm_pid = XInternAtom(display, "_NET_WM_PID", False);
    unsigned long pid = getpid();
    XChangeProperty(display, window->object, wm_pid, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&pid, 1);
    XSizeHints size_hint = {.flags = PMaxSize, .max_width = MAX_WIDTH, .max_height = MAX_HEIGHT};
    if (fullscreen) {
        Atom state = XInternAtom(display, "_NET_WM_STATE", False);
        Atom state_fullscreen = XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False);
        XChangeProperty(display, window->object, state, XA_ATOM, 32, PropModeReplace,
                        (unsigned char *)&state_fullscreen, 1);
    } else if (!(args.flags & WINDOW_RESIZABLE)) {
        size_hint.flags |= PMinSize;
        size_hint.min_width = size_hint.max_width = args.width;
        size_hint.min_height = size_hint.max_height = args.height;
    }
    if ((args.flags & (WINDOW_TYPE_MASK | WINDOW_CLIENT_DECORATED)) == WINDOW_CLIENT_DECORATED) {
        Atom hints = XInternAtom(display, "_MOTIF_WM_HINTS", False);
        unsigned long decoration[] = {2, 0, 0, 0, 0};
        XChangeProperty(display, window->object, hints, hints, 32, PropModeReplace,
                        (unsigned char *)decoration, G_N_ELEMENTS(decoration));
    }
    XSetWMNormalHints(display, window->object, &size_hint);
    window->ime_flags = 1;
    if (!(args.flags & WINDOW_RAW_INPUT))
        open_input(gui, window);
    cairo_t *cr = cairo_create(window->pixels);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_destroy(cr);
    task_window(guest, 1);
    error = guest_write(guest, out, &window->handle, 8);
    if (error) {
        destroy_window(guest, gui, window);
        return error;
    }
    XMapWindow(display, window->object);
    XFlush(display);
    return 0;
}

static void deliver(struct guest *guest, struct window *window, uint64_t type, uint64_t hi, uint64_t lo)
{
    if (window->callback)
        guest_call(guest, window->callback, (const uint64_t[]){type, hi, lo, 0, 0, 0});
}

static uint64_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void animation_frame(struct gui *gui, struct animation *animation, uint64_t now, bool finish)
{
    struct animation_frame *frame = &animation->frame;
    struct animation_desc *desc = &animation->desc;
    uint64_t elapsed = now > animation->start ? now - animation->start : 0;
    if (finish || elapsed > desc->duration)
        elapsed = desc->duration;
    unsigned state = now < animation->start && !finish ? ANIMATION_PENDING :
        elapsed >= desc->duration ? ANIMATION_COMPLETE :
        animation->paused ? ANIMATION_PAUSED : ANIMATION_RUNNING;
    if (state == frame->state && elapsed == frame->elapsed && frame->sequence)
        return;

    frame->state = state;
    frame->elapsed = elapsed;
    frame->progress = state == ANIMATION_COMPLETE ? 65536 :
        desc->duration ? elapsed * 65536 / desc->duration : 0;
    double fraction = frame->progress / 65536.;
    if (desc->curve == 1) {
        double inverse = 1. - fraction;
        fraction = 1. - inverse * inverse * inverse;
    }
    for (size_t i = 0; i < desc->count; i++)
        frame->values[i] = (int32_t)llround(desc->from[i] +
            ((double)desc->to[i] - desc->from[i]) * fraction);
    if (desc->target == 1 && state != ANIMATION_PENDING) {
        struct window *window = by_handle(gui, desc->window);
        if (window)
            XMoveWindow(gui->display, window->object, frame->values[0], frame->values[1]);
    }
    frame->sequence++;
    animation->notify = desc->flags & 2;
}

static void animations_poll(struct guest *guest, struct gui *gui)
{
    uint64_t now = monotonic_ms();
    if (now - gui->animation_update >= 16) {
        gui->animation_update = now;
        for (size_t i = 0; i < ANIMATION_LIMIT; i++) {
            struct animation *a = &gui->animations[i];
            if (a->frame.handle && a->frame.state < ANIMATION_COMPLETE)
                animation_frame(gui, a, a->paused ? a->paused_at : now, false);
        }
    }
    for (size_t i = 0; i < ANIMATION_LIMIT && guest->gui == gui; i++) {
        struct animation *a = &gui->animations[i];
        if (!a->notify)
            continue;
        a->notify = false;
        struct window *window = by_handle(gui, a->desc.window);
        if (window)
            deliver(guest, window, 17, a->frame.handle, a->desc.tag);
    }
}

static int animation_start(struct guest *guest, struct gui *gui, uint64_t input, uint64_t output)
{
    struct animation_desc desc;
    int error = guest_read(guest, &desc, input, sizeof(desc));
    if (error)
        return error;
    if (desc.size < sizeof(desc) || desc.version != 1 || (desc.flags & ~3U) ||
        desc.reserved || desc.reserved64[0] || desc.reserved64[1] || desc.curve > 1 ||
        desc.curve_reserved || desc.duration > 86400000 || desc.delay > 86400000 ||
        (desc.target != 1 && desc.target != 2) || !desc.count || desc.count > 4 ||
        (desc.target == 1 && desc.count != 2) || (desc.target == 2 && (desc.flags & 1)))
        return -EINVAL;
    for (size_t i = 0; i < 4; i++)
        if (desc.parameters[i] || (i >= desc.count && (desc.from[i] || desc.to[i])))
            return -EINVAL;
    struct window *window = by_handle(gui, desc.window);
    if (!window || window->handle != desc.window)
        return -ENOENT;
    size_t i = 0;
    while (i < ANIMATION_LIMIT && gui->animations[i].frame.handle)
        i++;
    if (i == ANIMATION_LIMIT)
        return -ENOSPC;
    if (desc.flags & 1) {
        Window child;
        int x = 0, y = 0;
        XTranslateCoordinates(gui->display, window->object, DefaultRootWindow(gui->display),
                              0, 0, &x, &y, &child);
        desc.from[0] = x;
        desc.from[1] = y;
    }
    uint64_t handle = ++gui->serial;
    error = guest_write(guest, output, &handle, sizeof(handle));
    if (error)
        return error;
    struct animation *animation = &gui->animations[i];
    *animation = (struct animation){
        .desc = desc,
        .frame = {.size = sizeof(animation->frame), .version = 1, .count = desc.count,
                  .handle = handle, .tag = desc.tag},
        .start = monotonic_ms() + desc.delay,
    };
    memcpy(animation->frame.values, desc.from, sizeof(desc.from));
    return 0;
}

static int animation_call(struct guest *guest, uint64_t number, const uint64_t args[6])
{
    struct gui *gui = guest->gui;
    if (number == 7487)
        return animation_start(guest, gui, args[0], args[1]);
    if (!gui || !args[0])
        return -ENOENT;
    size_t i = 0;
    while (i < ANIMATION_LIMIT && gui->animations[i].frame.handle != args[0])
        i++;
    if (i == ANIMATION_LIMIT)
        return -ENOENT;
    struct animation *a = &gui->animations[i];
    if (number == 7490) {
        *a = (struct animation){0};
        return 0;
    }
    if (number == 7489) {
        uint32_t header[2];
        int error = guest_read(guest, header, args[1], sizeof(header));
        if (error)
            return error;
        if (header[0] < sizeof(a->frame) || header[1] != 1)
            return -EINVAL;
        return guest_write(guest, args[1], &a->frame, sizeof(a->frame));
    }
    if (a->frame.state >= ANIMATION_COMPLETE)
        return -EALREADY;
    uint64_t now = monotonic_ms();
    switch (args[1]) {
    case 1:
        if (!a->paused) {
            a->paused = true;
            a->paused_at = now;
            animation_frame(gui, a, now, false);
        }
        return 0;
    case 2:
        if (a->paused) {
            a->start += now - a->paused_at;
            a->paused = false;
        }
        return 0;
    case 3:
        a->frame.state = ANIMATION_CANCELLED;
        a->frame.sequence++;
        a->notify = a->desc.flags & 2;
        return 0;
    case 4:
        animation_frame(gui, a, now, true);
        return 0;
    default:
        return -EINVAL;
    }
}

static struct control *find_control(struct window *, uint64_t id, bool native);
static int64_t apply_paste(struct guest *, struct window *, struct control *, uint64_t id);

static bool input_enabled(struct window *window)
{
    const struct control *control = window->focused ? find_control(window, window->focused, true) : NULL;
    return window->input && window->ime_flags == 1 &&
        (!control || !(control->edit_flags & TEXT_PASSWORD));
}

static void sync_input_focus(struct window *window)
{
    bool focus = window->keyboard_focus && input_enabled(window);
    if (focus == window->input_focus)
        return;
    window->input_focus = focus;
    if (focus) {
        XSetICFocus(window->input);
    } else {
        char *preedit = Xutf8ResetIC(window->input);
        if (preedit)
            XFree(preedit);
        XUnsetICFocus(window->input);
    }
}

static int ime_context(struct guest *guest, uint64_t address)
{
    struct {
        uint32_t size, version;
        uint64_t handle, control;
        uint32_t flags, reserved;
        int32_t x, y;
    } args;
    int error = guest_read(guest, &args, address, sizeof(args));
    if (error)
        return error;
    if (args.size < sizeof(args) || args.version != 1 || (args.flags & ~3U) || args.reserved)
        return -EINVAL;
    struct window *window = by_handle(guest->gui, args.handle);
    if (!window || window->handle != args.handle)
        return -ENOENT;
    window->ime_flags = args.flags;
    sync_input_focus(window);
    if (window->ime_position && input_enabled(window)) {
        XPoint spot = {
            .x = (short)CLAMP(args.x, 0, window->width),
            .y = (short)CLAMP(args.y, 0, window->height),
        };
        XVaNestedList preedit = XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
        if (preedit) {
            XSetICValues(window->input, XNPreeditAttributes, preedit, NULL);
            XFree(preedit);
        }
    }
    return 0;
}

static unsigned paste_formats(struct window *window, uint64_t control)
{
    return control && find_control(window, control, true) ? 1U : window->clip_formats;
}

static int64_t queue_paste(struct guest *guest, struct window *window, uint64_t control)
{
    if (!control)
        control = window->focused;
    struct control *native = control ? find_control(window, control, true) : NULL;
    unsigned formats = paste_formats(window, control);
    if (!formats)
        return control ? -ENOENT : -EOPNOTSUPP;
    if (!native && !window->callback)
        return -ENOTCONN;
    if (native && (native->edit_flags & TEXT_READ_ONLY))
        return -EROFS;
    struct gui *gui = guest->gui;
    if ((!native && window->queued_paste) || gui->selection_window == window->handle)
        return -EBUSY;

    if (guest->options->host_clipboard && (formats & 1) && !window->queued_paste &&
        !gui->selection_window &&
        !clipboard_window(guest)) {
        Window owner = XGetSelectionOwner(gui->display, gui->clipboard);
        if (owner && owner != gui->selection) {
            gui->selection_window = window->handle;
            gui->selection_control = control;
            gui->selection_target = gui->utf8;
            gui->selection_until = time(NULL) + 2;
            XConvertSelection(gui->display, gui->clipboard, gui->selection_target,
                              gui->selection_data, gui->selection, CurrentTime);
            XFlush(gui->display);
            return 0;
        }
    }
    int64_t request = clipboard_request(guest, window->handle, control, formats);
    if (request > 0) {
        if (native)
            return apply_paste(guest, window, native, request);
        window->queued_paste = request;
        window->paste_control = control;
    }
    return request;
}

static void selection_reply(struct gui *gui, const XSelectionRequestEvent *request)
{
    XEvent response = {0};
    response.xselection = (XSelectionEvent){.type = SelectionNotify, .display = gui->display,
        .requestor = request->requestor, .selection = request->selection,
        .target = request->target, .time = request->time};
    Atom property = request->property != None ? request->property : request->target;
    if (request->selection == gui->clipboard && gui->selection_text) {
        if (request->target == gui->targets) {
            Atom supported[] = {gui->targets, gui->utf8, XA_STRING};
            XChangeProperty(gui->display, request->requestor, property, XA_ATOM, 32,
                            PropModeReplace, (const unsigned char *)supported, 3);
            response.xselection.property = property;
        } else if (request->target == gui->utf8 || request->target == XA_STRING) {
            size_t length = gui->selection_size;
            char *converted = NULL;
            const char *text = gui->selection_text;
            if (request->target == XA_STRING) {
                converted = g_convert(text, length, "ISO-8859-1", "UTF-8", NULL, &length, NULL);
                text = converted;
            }
            long limit = XExtendedMaxRequestSize(gui->display);
            if (!limit)
                limit = XMaxRequestSize(gui->display);
            if (text && length <= (size_t)(limit - 16) * 4) {
                XChangeProperty(gui->display, request->requestor, property, request->target, 8,
                                PropModeReplace, (const unsigned char *)text, length);
                response.xselection.property = property;
            }
            g_free(converted);
        }
    }
    XSendEvent(gui->display, request->requestor, False, 0, &response);
    XFlush(gui->display);
}

static void complete_selection(struct guest *guest, const char *text, size_t size)
{
    struct gui *gui = guest->gui;
    struct window *window = by_handle(gui, gui->selection_window);
    uint64_t control = gui->selection_control;
    gui->selection_window = 0;
    if (!window)
        return;
    int64_t request = text ? clipboard_text_request(guest, window->handle, control, text, size)
        : clipboard_request(guest, window->handle, control, paste_formats(window, control));
    if (request > 0) {
        window->queued_paste = request;
        window->paste_control = control;
    }
}

static void selection_received(struct guest *guest, const XSelectionEvent *event)
{
    struct gui *gui = guest->gui;
    if (!gui->selection_window || event->requestor != gui->selection ||
        event->selection != gui->clipboard || event->target != gui->selection_target)
        return;
    if (event->property == None && gui->selection_target == gui->utf8) {
        gui->selection_target = XA_STRING;
        XConvertSelection(gui->display, gui->clipboard, XA_STRING, gui->selection_data,
                          gui->selection, CurrentTime);
        XFlush(gui->display);
        return;
    }
    unsigned char *data = NULL;
    Atom type;
    int format;
    unsigned long count, remaining;
    bool received = event->property == gui->selection_data &&
        XGetWindowProperty(gui->display, gui->selection, event->property, 0, CLIP_TEXT_LIMIT / 4,
                           True, AnyPropertyType, &type, &format, &count, &remaining, &data) == Success &&
        !remaining && format == 8 && (type == gui->utf8 || type == XA_STRING);
    if (received && type == XA_STRING) {
        size_t length;
        char *utf8 = g_convert((const char *)data, count, "UTF-8", "ISO-8859-1", NULL, &length, NULL);
        complete_selection(guest, utf8, utf8 ? length : 0);
        g_free(utf8);
    } else {
        complete_selection(guest, received ? (const char *)data : NULL, received ? count : 0);
    }
    if (data)
        XFree(data);
}

static void pointer_event(struct guest *guest, struct window *window, int type, int x, int y)
{
    if (window->timed) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t ns = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
        deliver(guest, window, UINT64_C(0x8000000000000000) | (++window->sequence << 8) | type,
                ns, (uint32_t)x | ((uint64_t)(uint32_t)y << 32));
    } else {
        deliver(guest, window, type, x, y);
    }
}

static unsigned special_key(KeySym key)
{
    static const KeySym positions[] = {
        XK_Escape, XK_BackSpace, XK_Tab, XK_Return, XK_Caps_Lock, XK_Shift_L, XK_Control_L, XK_Alt_L,
        XK_space, XK_F1, XK_F2, XK_F3, XK_F4, XK_F5, XK_F6, XK_F7, XK_F8, XK_F9, XK_F10, XK_F11, XK_F12,
        XK_Num_Lock, XK_Scroll_Lock, XK_Home, XK_Up, XK_Page_Up, XK_Left, XK_Right, XK_End, XK_Down,
        XK_Page_Down, XK_Insert, XK_Delete,
    };
    if (key == XK_KP_Enter)
        key = XK_Return;
    if (key == XK_Shift_R || key == XK_Control_R || key == XK_Alt_R)
        key--;
    for (unsigned i = 0; i < sizeof(positions) / sizeof(*positions); i++) {
        if (positions[i] == key)
            return 128 + i;
    }
    return key < 128 ? (unsigned)key : 0;
}

static struct control *find_control(struct window *window, uint64_t id, bool native)
{
    for (size_t i = 0; i < CONTROL_LIMIT; i++) {
        struct control *control = &window->controls[i];
        if (control->type && (native ? control->native : control->id) == id)
            return control;
    }
    return NULL;
}

static int edit_text(struct control *control, const char *text, size_t bytes)
{
    size_t length = strlen(control->text);
    size_t first = control->anchor < control->cursor ? control->anchor : control->cursor;
    size_t end = control->anchor > control->cursor ? control->anchor : control->cursor;
    if (control->edit_flags & TEXT_READ_ONLY)
        return -EROFS;
    if (end > length || bytes >= sizeof(control->text) - length + end - first)
        return -ENOSPC;
    memmove(control->text + first + bytes, control->text + end, length - end + 1);
    memcpy(control->text + first, text, bytes);
    control->anchor = control->cursor = first + bytes;
    return 0;
}

static int paste_text(struct control *control, const char *text, size_t length)
{
    char normalized[RETURN_TEXT_LIMIT];
    size_t used = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char ch = text[i];
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            if (ch == '\r' && i + 1 < length && text[i + 1] == '\n')
                i++;
            ch = ' ';
        } else if (ch < 32 || ch == 127) {
            return -EINVAL;
        }
        if (used == sizeof(normalized))
            return -ENOSPC;
        normalized[used++] = ch;
    }
    return edit_text(control, normalized, used);
}

static int64_t apply_paste(struct guest *guest, struct window *window, struct control *control, uint64_t id)
{
    const char *text;
    int64_t result = clipboard_read_value(guest, id, CLIP_TEXT, &text);
    if (result >= 0)
        result = paste_text(control, text, result);
    if (!result)
        present(guest->gui, window);
    clipboard_call(guest, (const uint64_t[6]){3, id});
    return result;
}

static void deliver_paste(struct guest *guest, struct window *window)
{
    uint64_t id = window->queued_paste, control_id = window->paste_control;
    window->queued_paste = 0;
    struct control *control = control_id ? find_control(window, control_id, true) : NULL;
    if (control)
        apply_paste(guest, window, control, id);
    else
        deliver(guest, window, 19, id, control_id);
}

static void on_key(struct guest *guest, struct window *window, XKeyEvent *event)
{
    KeySym key = NoSymbol;
    char text[1024];
    int count;
    if (input_enabled(window) && event->type == KeyPress) {
        Status status;
        count = Xutf8LookupString(window->input, event, text, sizeof(text), &key, &status);
        if (status == XBufferOverflow)
            count = 0;
    } else {
        count = XLookupString(event, text, sizeof(text), &key, NULL);
    }
    struct control *focus = window->focused ? find_control(window, window->focused, true) : NULL;
    bool ctrl = (event->state & ControlMask) != 0, shift = (event->state & ShiftMask) != 0;
    if (event->type == KeyPress && ctrl && (focus || window->clip_profile) &&
        shift == (!focus && window->clip_profile == 2)) {
        KeySym lower, upper;
        XConvertCase(key, &lower, &upper);
        if (lower == XK_v) {
            queue_paste(guest, window, focus ? focus->native : 0);
            return;
        }
        if (!focus && (lower == XK_c || lower == XK_x || lower == XK_a)) {
            uint64_t op = lower == XK_c ? 1 : lower == XK_x ? 2 : 3;
            int64_t id = clipboard_edit_request(guest, window->handle, 0);
            if (id > 0)
                deliver(guest, window, 18, op, id);
            return;
        }
        if (focus && (lower == XK_a || lower == XK_c || lower == XK_x)) {
            if (lower == XK_a) {
                focus->anchor = 0;
                focus->cursor = strlen(focus->text);
            } else if (!(focus->edit_flags & TEXT_PASSWORD) &&
                       (lower == XK_c || !(focus->edit_flags & TEXT_READ_ONLY))) {
                size_t start = focus->anchor < focus->cursor ? focus->anchor : focus->cursor;
                size_t length = focus->anchor > focus->cursor ? focus->anchor - start : focus->cursor - start;
                if (length && clipboard_set_text(guest, focus->text + start, length) > 0 && lower == XK_x)
                    edit_text(focus, "", 0);
            }
            present(guest->gui, window);
            return;
        }
    }
    unsigned special = special_key(key);
    uint64_t handle = window->handle;
    if (special)
        deliver(guest, window, event->type == KeyPress ? 10 : 9, 0, special);
    if (event->type != KeyPress)
        return;

    if (!by_handle(guest->gui, handle))
        return;
    int control_key = special == 131 ? '\n' : special == 129 ? '\b' : special == 130 ? '\t' : 0;
    focus = window->focused ? find_control(window, window->focused, true) : NULL;
    if (focus) {
        if (control_key == '\b' && (focus->anchor || focus->cursor) &&
            !(focus->edit_flags & TEXT_READ_ONLY)) {
            if (focus->anchor == focus->cursor) {
                char *previous = g_utf8_find_prev_char(focus->text, focus->text + focus->cursor);
                if (previous)
                    focus->anchor = previous - focus->text;
            }
            edit_text(focus, "", 0);
        } else if (!control_key && !ctrl && count > 0 && g_utf8_validate(text, count, NULL)) {
            edit_text(focus, text, count);
        }
        present(guest->gui, window);
    }
    if (control_key) {
        deliver(guest, window, 7, 0, control_key);
    } else if (!focus && !(event->state & ControlMask)) {
        for (int i = 0; i < count;) {
            unsigned char lead = (unsigned char)text[i];
            int n = lead < 128 ? 1 : lead < 224 ? 2 : lead < 240 ? 3 : 4;
            if (lead < 32 || n > count - i)
                break;
            uint64_t code = 0;
            memcpy(&code, text + i, n);
            deliver(guest, window, 0, 0, code);
            if (!by_handle(guest->gui, handle))
                break;
            i += n;
        }
    }
}

static void replace_backing(struct window *window, int width, int height)
{
    cairo_surface_t *pixels = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
    if (cairo_surface_status(pixels)) {
        cairo_surface_destroy(pixels);
        return;
    }
    cairo_t *cr = cairo_create(pixels);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_rectangle(cr, 0, 0, window->width, window->height);
    cairo_set_source_surface(cr, window->pixels, 0, 0);
    cairo_fill(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(window->pixels);
    window->width = width;
    window->height = height;
    window->pixels = pixels;
    window->paint_invalidated = window->paint != NULL;
    clear_checkpoints(window->checkpoints);
    cairo_xlib_surface_set_size(window->output, width, height);
}

static bool on_control_click(struct guest *guest, struct window *window, int x, int y)
{
    for (size_t i = 0; i < CONTROL_LIMIT; i++) {
        struct control *control = &window->controls[i];
        if (!control->type || x < control->x || y < control->y ||
            x >= (int64_t)control->x + control->width || y >= (int64_t)control->y + control->height)
            continue;
        if (control->type == 3) {
            window->focused = control->native;
            present(guest->gui, window);
        } else {
            if (control->type == 2 || control->type == PAINT_CHECKBOX)
                control->value = !control->value;
            if (control->type == PAINT_CHECKBOX && window->paint)
                window->paint_invalidated = true;
            if (control->type == 4)
                control->value = (control->height > control->width ? y - control->y : x - control->x);
            present(guest->gui, window);
            deliver(guest, window, 6, control->id, control->value);
        }
        return true;
    }
    window->focused = 0;
    return false;
}

static void on_button(struct guest *guest, struct window *window, XButtonEvent *event)
{
    int x = event->x, y = event->y;
    if (event->type == ButtonPress) {
        switch (event->button) {
        case Button1:
            pointer_event(guest, window, 13, x, y);
            break;
        case Button2:
            pointer_event(guest, window, 14, x, y);
            break;
        case Button3:
            pointer_event(guest, window, 15, x, y);
            break;
        case Button4:
        case Button5:
            deliver(guest, window, 5, event->button == Button4 ? 1 : (uint64_t)-1, 0);
            break;
        default:
            break;
        }
        return;
    }

    if (window->menu_open) {
        int index = y >= window->menu_y ? (y - window->menu_y) / MENU_HEIGHT : -1;
        bool picked = event->button == Button1 && index >= 0 && index < (int)window->menu_count &&
            x >= window->menu_x && x < window->menu_x + MENU_WIDTH;
        window->menu_open = false;
        present(guest->gui, window);
        if (picked)
            deliver(guest, window, 6, window->menu[index].id, 0);
        return;
    }

    if (event->button == Button1) {
        uint64_t handle = window->handle;
        if (!on_control_click(guest, window, x, y) && by_handle(guest->gui, handle))
            pointer_event(guest, window, 2, x, y);
        if (by_handle(guest->gui, handle))
            pointer_event(guest, window, 12, x, y);
    } else if (event->button == Button3) {
        uint64_t handle = window->handle;
        pointer_event(guest, window, 3, x, y);
        if (by_handle(guest->gui, handle) && window->menu_count) {
            window->menu_x = x + MENU_WIDTH > window->width ? window->width - MENU_WIDTH : x;
            int menu_height = window->menu_count * MENU_HEIGHT;
            window->menu_y = y + menu_height > window->height ? window->height - menu_height : y;
            window->menu_open = true;
            present(guest->gui, window);
        }
    } else if (event->button == Button2) {
        pointer_event(guest, window, 4, x, y);
    }
}

static unsigned raw_modifiers(unsigned state)
{
    return ((state & ShiftMask) ? 1 : 0) | ((state & ControlMask) ? 2 : 0) |
           ((state & Mod1Mask) ? 4 : 0) | ((state & Mod4Mask) ? 8 : 0) |
           ((state & LockMask) ? 16 : 0);
}

static void raw_key(struct guest *guest, struct window *window, const XKeyEvent *event)
{
    if (event->keycode <= 8)
        return;
    // The Linux Xorg evdev keymap offsets physical key numbers by eight.
    unsigned key = event->keycode - 8, state = event->state;
    unsigned changed = 0;
    switch (key) {
    case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: changed = ShiftMask; break;
    case KEY_LEFTCTRL: case KEY_RIGHTCTRL: changed = ControlMask; break;
    case KEY_LEFTALT: changed = Mod1Mask; break;
    case KEY_LEFTMETA: case KEY_RIGHTMETA: changed = Mod4Mask; break;
    case KEY_CAPSLOCK:
        if (event->type == KeyPress)
            state ^= LockMask;
        break;
    }
    state = event->type == KeyPress ? state | changed : state & ~changed;
    deliver(guest, window, event->type == KeyPress ? 22 : 23, key, raw_modifiers(state));
}

static void raw_button(struct guest *guest, struct window *window, const XButtonEvent *event)
{
    bool down = event->type == ButtonPress;
    switch (event->button) {
    case Button1:
        deliver(guest, window, 26, BTN_LEFT, down);
        break;
    case Button2:
        deliver(guest, window, 26, BTN_MIDDLE, down);
        break;
    case Button3:
        deliver(guest, window, 26, BTN_RIGHT, down);
        break;
    case Button4: case Button5:
        if (down)
            deliver(guest, window, 27, event->button == Button4 ? 1 : UINT64_MAX, 0);
        break;
    }
}

static GdkPixbuf *load_picture(struct guest *guest, uint64_t path_address);
static cairo_surface_t *image_surface(GdkPixbuf *picture);

static void notice_text(cairo_t *cr, const char *text, int x, int y, int width,
                        int size, int lines, bool bold)
{
    PangoLayout *layout = text_layout(cr, text, size, bold ? 3 : 0, NULL, NULL);
    pango_layout_set_width(layout, width * PANGO_SCALE);
    pango_layout_set_height(layout, -lines);
    pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    color(cr, 0x1e293b, false);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
}

static void draw_notification(struct notification *notice)
{
    static const uint32_t accent[] = {0x64748b, 0x326caf, 0x27834d, 0xa26322, 0xa63836, 0x326caf};
    cairo_t *cr = cairo_create(notice->output);
    color(cr, 0xf6f8fb, false);
    cairo_paint(cr);
    color(cr, accent[notice->style], false);
    cairo_rectangle(cr, 0, 0, 4, NOTICE_HEIGHT);
    cairo_fill(cr);
    int text_x = 16;
    if (notice->icon) {
        cairo_save(cr);
        cairo_translate(cr, 14, 14);
        cairo_scale(cr, 28. / cairo_image_surface_get_width(notice->icon),
                        28. / cairo_image_surface_get_height(notice->icon));
        cairo_set_source_surface(cr, notice->icon, 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
        text_x = 51;
    }
    notice_text(cr, notice->title, text_x, 11, 315 - text_x, 15, 1, true);
    notice_text(cr, notice->text, text_x, 36, NOTICE_WIDTH - text_x - 16, 13, 3, false);
    color(cr, 0x475569, false);
    cairo_set_line_width(cr, 1.5);
    cairo_move_to(cr, 337, 14);
    cairo_line_to(cr, 346, 23);
    cairo_move_to(cr, 346, 14);
    cairo_line_to(cr, 337, 23);
    cairo_stroke(cr);
    for (unsigned i = 0; i < 2; i++) {
        if (!notice->label[i][0])
            continue;
        int x = 14 + i * 174;
        color(cr, 0xdbe6f3, false);
        cairo_rectangle(cr, x, 93, 162, 25);
        cairo_fill(cr);
        notice_text(cr, notice->label[i], x + 7, 98, 148, 13, 1, false);
    }
    cairo_destroy(cr);
    cairo_surface_flush(notice->output);
}

static void expire_notifications(struct gui *gui)
{
    uint64_t now = monotonic_ms();
    for (size_t i = 0; i < NOTIFICATION_LIMIT; i++) {
        if (gui->notices[i].id && gui->notices[i].expires <= now)
            close_notification(gui, &gui->notices[i]);
    }
}

static bool on_notification(struct guest *guest, XEvent *event)
{
    struct gui *gui = guest->gui;
    for (size_t i = 0; i < NOTIFICATION_LIMIT; i++) {
        struct notification *notice = &gui->notices[i];
        if (!notice->id || notice->window != event->xany.window)
            continue;
        if (event->type == Expose && !event->xexpose.count)
            draw_notification(notice);
        if (event->type == ButtonRelease && event->xbutton.button == Button1) {
            int x = event->xbutton.x, y = event->xbutton.y;
            bool close = x >= 326 && y < 33;
            unsigned index = x >= 188;
            int left = 14 + index * 174;
            bool action = y >= 93 && y < 118 && x >= left && x < left + 162 &&
                notice->label[index][0];
            if (close || action) {
                uint64_t args[6] = {notice->id, action ? notice->action[index] : 0};
                close_notification(gui, notice);
                if (action && gui->notification_callback)
                    guest_call(guest, gui->notification_callback, args);
            }
        }
        return true;
    }
    return false;
}

static int64_t post_notification(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    struct {
        uint64_t key, title, text, style, icon, first, first_id, second, second_id;
    } request = {.title = a[0], .text = a[1], .style = 1};
    struct notification next = {0};
    int error = 0;
    if (number == 7465)
        error = guest_read(guest, &request, a[0], sizeof(request));
    if (error)
        return error;
    if (number == 7491) {
        static const unsigned styles[] = {0, 1, 1, 4, 3, 2};
        if (!a[0] || a[0] >= sizeof(styles) / sizeof(styles[0]))
            return -EINVAL;
        if (a[0] == 3 || a[0] == 4)
            return -EACCES;
        request.title = 0;
        request.style = styles[a[0]];
    }
    if (request.style > 5)
        return -EINVAL;
    if (request.title)
        error = guest_string(guest, request.title, next.title, sizeof(next.title));
    if (!error)
        error = guest_string(guest, request.text, next.text, sizeof(next.text));
    if (!error && request.first)
        error = guest_string(guest, request.first, next.label[0], sizeof(next.label[0]));
    if (!error && request.second)
        error = guest_string(guest, request.second, next.label[1], sizeof(next.label[1]));
    if (error)
        return error;
    if ((!next.title[0] && !next.text[0]) ||
        ((next.label[0][0] || next.label[1][0]) &&
         (!guest->gui || !guest->gui->notification_callback)))
        return -EINVAL;
    error = connect_display(guest);
    if (error)
        return error == -ENODEV ? 0 : error;

    struct gui *gui = guest->gui;
    expire_notifications(gui);
    size_t index = 0;
    for (size_t i = 0; i < NOTIFICATION_LIMIT; i++) {
        struct notification *notice = &gui->notices[i];
        if (request.key && notice->id && notice->key == request.key) {
            index = i;
            next.id = notice->id;
            break;
        }
        if (notice->id < gui->notices[index].id)
            index = i;
    }
    Display *display = gui->display;
    int screen = DefaultScreen(display);
    int x = DisplayWidth(display, screen) - NOTICE_WIDTH - 20;
    int y = DisplayHeight(display, screen) - 56 - (index + 1) * (NOTICE_HEIGHT + 8);
    if (next.id) {
        next.window = gui->notices[index].window;
        next.output = gui->notices[index].output;
    } else {
        XSetWindowAttributes attrs = {.override_redirect = True, .event_mask = ExposureMask | ButtonReleaseMask};
        next.window = XCreateWindow(display, RootWindow(display, screen), x > 0 ? x : 0, y > 0 ? y : 0,
            NOTICE_WIDTH, NOTICE_HEIGHT, 0, CopyFromParent, InputOutput, CopyFromParent,
            CWOverrideRedirect | CWEventMask, &attrs);
        next.output = cairo_xlib_surface_create(display, next.window, DefaultVisual(display, screen),
            NOTICE_WIDTH, NOTICE_HEIGHT);
        if (cairo_surface_status(next.output)) {
            cairo_surface_destroy(next.output);
            XDestroyWindow(display, next.window);
            return -ENOMEM;
        }
        close_notification(gui, &gui->notices[index]);
        next.id = ++gui->notification_serial;
    }
    if (gui->notices[index].icon)
        cairo_surface_destroy(gui->notices[index].icon);
    if (request.icon) {
        GdkPixbuf *image = load_picture(guest, request.icon);
        if (image) {
            next.icon = image_surface(image);
            g_object_unref(image);
        }
    }
    next.key = request.key;
    next.style = request.style;
    next.expires = monotonic_ms() + 10000;
    next.action[0] = request.first_id;
    next.action[1] = request.second_id;
    if (!next.title[0])
        snprintf(next.title, sizeof(next.title), "%s", guest->task.name);
    XStoreName(display, next.window, next.title);
    gui->notices[index] = next;
    XMapRaised(display, next.window);
    draw_notification(&gui->notices[index]);
    XFlush(display);
    return number == 7465 ? (int64_t)next.id : 0;
}

static int notification_callback(struct guest *guest, uint64_t address)
{
    if (address && guest_check(guest, address, 1, PROT_EXEC))
        return -EFAULT;
    int error = connect_display(guest);
    if (error)
        return error == -ENODEV ? 0 : error;
    guest->gui->notification_callback = address;
    return 0;
}

void gui_poll(struct guest *guest)
{
    struct gui *gui = guest->gui;
    if (!gui)
        return;
    expire_notifications(gui);
    animations_poll(guest, gui);
    if (guest->gui != gui)
        return;
    if (gui->selection_window && time(NULL) > gui->selection_until)
        complete_selection(guest, NULL, 0);
    for (size_t i = 0; i < WINDOW_LIMIT && guest->gui == gui; i++) {
        struct window *window = gui->windows[i];
        if (window && window->queued_paste)
            deliver_paste(guest, window);
    }
    for (int budget = 8; budget > 0 && guest->gui == gui && XPending(gui->display); budget--) {
        XEvent event;
        XNextEvent(gui->display, &event);
        if (on_notification(guest, &event))
            continue;
        if (event.type == SelectionRequest) {
            selection_reply(gui, &event.xselectionrequest);
            continue;
        }
        if (event.type == SelectionNotify) {
            selection_received(guest, &event.xselection);
            continue;
        }
        if (event.type == SelectionClear && event.xselectionclear.selection == gui->clipboard) {
            if (XGetSelectionOwner(gui->display, gui->clipboard) != gui->selection) {
                free(gui->selection_text);
                gui->selection_text = NULL;
            }
            continue;
        }
        struct window *window = NULL;
        for (size_t i = 0; i < WINDOW_LIMIT; i++) {
            if (gui->windows[i] && gui->windows[i]->object == event.xany.window) {
                window = gui->windows[i];
                break;
            }
        }
        if (!window)
            continue;
        if (event.type == KeyPress || event.type == KeyRelease)
            sync_input_focus(window);
        if (((event.type != KeyPress && event.type != KeyRelease) || input_enabled(window)) &&
            XFilterEvent(&event, None))
            continue;
        switch (event.type) {
        case FocusIn:
        case FocusOut:
            if (event.xfocus.mode == NotifyGrab || event.xfocus.mode == NotifyUngrab)
                break;
            window->keyboard_focus = event.type == FocusIn;
            sync_input_focus(window);
            if (window->flags & WINDOW_RAW_INPUT) {
                XkbStateRec keys = {0};
                if (window->keyboard_focus)
                    XkbGetState(gui->display, XkbUseCoreKbd, &keys);
                else
                    window->left_gesture = false;
                deliver(guest, window, 21, window->keyboard_focus, raw_modifiers(keys.mods));
            }
            break;
        case Expose:
            if (!event.xexpose.count)
                present(gui, window);
            break;
        case ConfigureNotify:
            if (event.xconfigure.width != window->width || event.xconfigure.height != window->height) {
                int width = event.xconfigure.width, height = event.xconfigure.height;
                if (width > 0 && width <= MAX_WIDTH && height > 0 && height <= MAX_HEIGHT) {
                    replace_backing(window, width, height);
                    present(gui, window);
                    deliver(guest, window, 8, window->width, window->height);
                }
            }
            break;
        case ButtonPress:
        case ButtonRelease:
            if (event.xbutton.button == Button1) {
                window->left_gesture = event.type == ButtonPress && !event.xbutton.send_event;
                window->gesture_x = event.xbutton.x_root;
                window->gesture_y = event.xbutton.y_root;
            }
            if (window->flags & WINDOW_RAW_INPUT)
                raw_button(guest, window, &event.xbutton);
            else
                on_button(guest, window, &event.xbutton);
            break;
        case MotionNotify:
            if (window->flags & WINDOW_RAW_INPUT)
                deliver(guest, window, 24, event.xmotion.x, event.xmotion.y);
            else
                pointer_event(guest, window, 1, event.xmotion.x, event.xmotion.y);
            break;
        case EnterNotify:
            if ((window->flags & WINDOW_RAW_INPUT) && event.xcrossing.mode == NotifyNormal)
                deliver(guest, window, 24, event.xcrossing.x, event.xcrossing.y);
            break;
        case LeaveNotify:
            if ((window->flags & WINDOW_RAW_INPUT) && event.xcrossing.mode == NotifyNormal)
                deliver(guest, window, 25, 0, 0);
            break;
        case KeyPress:
        case KeyRelease:
            if (window->flags & WINDOW_RAW_INPUT)
                raw_key(guest, window, &event.xkey);
            else
                on_key(guest, window, &event.xkey);
            break;
        case ClientMessage:
            if ((Atom)event.xclient.data.l[0] == gui->remove) {
                if ((window->flags & 0x40) && window->callback) {
                    deliver(guest, window, 20, 0, 0);
                } else {
                    destroy_window(guest, gui, window);
                    size_t remaining = 0;
                    for (size_t i = 0; i < WINDOW_LIMIT; i++)
                        remaining += gui->windows[i] != NULL;
                    if (remaining == 0)
                        guest_exit(guest, 0);
                }
            }
            break;
        }
    }
}

static int layout_text(struct guest *guest, uint64_t address)
{
    struct text_request request;
    int error = guest_read(guest, &request, address, sizeof(request));
    if (error)
        return error;
    uint64_t font_handle = 0;
    if (request.version == TEXT_LAYOUT_VERSION_FONT) {
        if (address > UINT64_MAX - sizeof(request) || request.size < sizeof(struct text_request_font))
            return -EINVAL;
        error = guest_read(guest, &font_handle, address + sizeof(request), sizeof(font_handle));
        if (error)
            return error;
    }
    if ((request.version != TEXT_LAYOUT_VERSION && request.version != TEXT_LAYOUT_VERSION_FONT) ||
        request.size < sizeof(request) || request.operation > TEXT_UNLOAD_FONT)
        return -EINVAL;

    if (request.operation == TEXT_LOAD_FONT || request.operation == TEXT_UNLOAD_FONT) {
        struct text_style empty_style = {0};
        struct text_rect empty_clip = {0};
        if (request.version != TEXT_LAYOUT_VERSION_FONT || font_handle || request.flags || request.handle ||
            request.x || request.y || memcmp(&request.style, &empty_style, sizeof(empty_style)) ||
            memcmp(&request.clip, &empty_clip, sizeof(empty_clip)) || request.rgb || request.offset ||
            !request.result || (request.operation == TEXT_UNLOAD_FONT && request.text))
            return -EINVAL;
        if (request.operation == TEXT_UNLOAD_FONT)
            return guest_font_unload(guest, request.result);
        char name[64];
        error = guest_string(guest, request.text, name, sizeof(name));
        return error ? error : guest_font_load(guest, name, request.result);
    }
    if (!request.style.pixels || request.style.pixels > 512 || request.style.font > TEXT_SPECIFY)
        return -EINVAL;
    if ((request.style.font == TEXT_SPECIFY) != (font_handle != 0))
        return request.style.font == TEXT_SPECIFY ? -EBADF : -EINVAL;

    PangoFontMap *font_map = NULL;
    const char *font_family = NULL;
    if (font_handle) {
        font_family = guest_font_family(guest, font_handle, &font_map);
        if (!font_family)
            return -EBADF;
    }

    char text[8192] = "";
    if (request.operation != TEXT_FONT_METRICS) {
        error = guest_string(guest, request.text, text, sizeof(text));
        if (error)
            return error;
    }
    if (request.operation == TEXT_CARET &&
        (request.offset > strlen(text) || ((unsigned char)text[request.offset] & 0xc0) == 0x80 ||
         !g_utf8_validate(text, -1, NULL)))
        return -EINVAL;

    struct window *window = by_handle(guest->gui, request.handle);
    if (request.operation == TEXT_DRAW && !window)
        return -EINVAL;
    cairo_surface_t *surface = window ? (window->paint_handle == request.handle ? window->paint : window->pixels)
        : cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1, 1);
    cairo_t *cr = cairo_create(surface);
    if (!window)
        cairo_surface_destroy(surface);

    PangoLayout *layout = text_layout(cr, text, request.style.pixels, request.style.font,
                                      font_map, font_family);
    PangoRectangle ink, logical;
    pango_layout_get_pixel_extents(layout, &ink, &logical);
    int baseline = PANGO_PIXELS(pango_layout_get_baseline(layout));
    int top = request.style.anchor == TEXT_BASELINE ? -baseline : 0;
    struct text_metrics metrics = {
        .size = sizeof(metrics), .version = 1, .ascent = baseline,
        .descent = logical.height - baseline, .height = logical.height,
        .ref_top = -baseline, .ref_bottom = logical.height - baseline,
        .xheight = (int32_t)(request.style.pixels * 0.55), .chwidth = (int32_t)(request.style.pixels * 0.60),
        .advance = logical.width, .left = ink.x, .top = ink.y + top,
        .right = ink.x + ink.width, .bottom = ink.y + top + ink.height,
        .glyphs = (uint32_t)g_utf8_strlen(pango_layout_get_text(layout), -1),
    };
    if (request.operation == TEXT_DRAW) {
        if (request.flags & TEXT_CLIP) {
            const struct text_rect *clip = &request.clip;
            cairo_rectangle(cr, clip->x, clip->y, clip->width, clip->height);
            cairo_clip(cr);
        }
        color(cr, request.rgb, true);
        cairo_move_to(cr, (double)request.x - ((request.flags & TEXT_INK_LEFT) ? ink.x : 0),
                      (double)request.y + top);
        pango_cairo_show_layout(cr, layout);
    } else if (request.operation == TEXT_CARET) {
        PangoRectangle cursor;
        pango_layout_get_cursor_pos(layout, request.offset, &cursor, NULL);
        metrics.advance = PANGO_PIXELS(cursor.x);
    }
    if (request.result)
        error = guest_write(guest, request.result, &metrics, sizeof(metrics));
    g_object_unref(layout);
    cairo_destroy(cr);
    return error;
}

static GdkPixbuf *load_png(const void *data, size_t size)
{
    png_image png = {.version = PNG_IMAGE_VERSION};
    GdkPixbuf *picture = NULL;
    if (png_image_begin_read_from_memory(&png, data, size) &&
        png.width && png.width <= MAX_WIDTH && png.height && png.height <= MAX_HEIGHT) {
        png.format = PNG_FORMAT_RGBA;
        picture = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, png.width, png.height);
        if (picture && !png_image_finish_read(&png, NULL, gdk_pixbuf_get_pixels(picture),
                                              gdk_pixbuf_get_rowstride(picture), NULL)) {
            g_clear_object(&picture);
        }
    }
    png_image_free(&png);
    return picture;
}

static GdkPixbuf *load_picture(struct guest *guest, uint64_t path_address)
{
    char path[XJ_PATH];
    if (guest_path(guest, -100, path_address, path))
        return NULL;
    void *data;
    size_t size;
    if (volume_image(&guest->volume, path, &data, &size))
        return NULL;
    if (size >= 8 && !png_sig_cmp(data, 0, 8)) {
        GdkPixbuf *picture = load_png(data, size);
        free(data);
        return picture;
    }
    GInputStream *stream = g_memory_input_stream_new_from_data(data, size, free);
    GdkPixbuf *image = gdk_pixbuf_new_from_stream(stream, NULL, NULL);
    g_object_unref(stream);
    return image;
}

static inline uint32_t to_pixel(const uint8_t *p, bool alpha)
{
    unsigned a = alpha ? p[3] : 255;
    return (a << 24) | ((p[0] * a / 255) << 16) | ((p[1] * a / 255) << 8) | (p[2] * a / 255);
}

static void from_pixel(uint32_t value, uint8_t *p, bool alpha)
{
    p[0] = (uint8_t)(value >> 16);
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)value;
    if (alpha)
        p[3] = 255;
}

static cairo_surface_t *image_surface(GdkPixbuf *picture)
{
    int width = gdk_pixbuf_get_width(picture), height = gdk_pixbuf_get_height(picture);
    if (width <= 0 || width > MAX_WIDTH || height <= 0 || height > MAX_HEIGHT)
        return NULL;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surface)) {
        cairo_surface_destroy(surface);
        return NULL;
    }

    unsigned char *dest = cairo_image_surface_get_data(surface);
    int stride = cairo_image_surface_get_stride(surface);
    const guchar *source = gdk_pixbuf_read_pixels(picture);
    int row = gdk_pixbuf_get_rowstride(picture);
    int bytes = gdk_pixbuf_get_n_channels(picture);
    for (int y = 0; y < height; y++) {
        uint32_t *pixels = (uint32_t *)(dest + y * stride);
        for (int x = 0; x < width; x++)
            pixels[x] = to_pixel(source + y * row + x * bytes, bytes == 4);
    }
    cairo_surface_mark_dirty(surface);
    return surface;
}

static int64_t draw_picture(struct guest *guest, cairo_t *cr, const uint64_t a[6])
{
    GdkPixbuf *picture = load_picture(guest, a[5]);
    if (!picture)
        return -ENOENT;
    cairo_surface_t *image = image_surface(picture);
    g_object_unref(picture);
    if (!image)
        return -ENOMEM;

    int width = cairo_image_surface_get_width(image), height = cairo_image_surface_get_height(image);
    cairo_translate(cr, (int32_t)a[1], (int32_t)a[2]);
    cairo_scale(cr, a[3] ? (double)(uint32_t)a[3] / width : 1.,
                a[4] ? (double)(uint32_t)a[4] / height : 1.);
    cairo_set_source_surface(cr, image, 0, 0);
    cairo_paint(cr);
    cairo_surface_destroy(image);
    return 0;
}

static RsvgHandle *load_svg(struct guest *guest, uint64_t address, bool named)
{
    enum { SVG_LIMIT = 2 * 1024 * 1024 };
    void *data;
    size_t size;
    if (named) {
        char name[XJ_NAME], path[XJ_PATH];
        if (guest_string(guest, address, name, sizeof(name)) || !*name ||
            strpbrk(name, "/\\:") || strstr(name, ".."))
            return NULL;
        snprintf(path, sizeof(path), "/system/resources/svg/%s.svg", name);
        if (volume_image_bounded(&guest->volume, path, &data, &size, SVG_LIMIT))
            return NULL;
    } else {
        data = malloc(SVG_LIMIT + 1);
        if (!data)
            return NULL;
        size = guest_string(guest, address, data, SVG_LIMIT + 1) ? 0 : strlen(data);
    }
    // An in-memory document has no base URL for resolving external files.
    RsvgHandle *svg = size && size <= SVG_LIMIT ? rsvg_handle_new_from_data(data, size, NULL) : NULL;
    free(data);
    return svg;
}

static double svg_aspect(RsvgHandle *svg)
{
    double width, height;
    if (rsvg_handle_get_intrinsic_size_in_pixels(svg, &width, &height) && width > 0 && height > 0)
        return height / width;
    gboolean has_viewbox;
    RsvgRectangle viewbox;
    rsvg_handle_get_intrinsic_dimensions(svg, NULL, NULL, NULL, NULL, &has_viewbox, &viewbox);
    return has_viewbox && viewbox.width > 0 ? viewbox.height / viewbox.width : 0;
}

static void invert_svg(cairo_surface_t *surface)
{
    cairo_surface_flush(surface);
    int width = cairo_image_surface_get_width(surface), height = cairo_image_surface_get_height(surface);
    int stride = cairo_image_surface_get_stride(surface);
    unsigned char *data = cairo_image_surface_get_data(surface);
    for (int y = 0; y < height; y++) {
        uint32_t *row = (uint32_t *)(data + y * stride);
        for (int x = 0; x < width; x++) {
            uint32_t pixel = row[x];
            unsigned alpha = pixel >> 24;
            // Cairo stores premultiplied RGB, so the inverted components are A - C.
            row[x] = (pixel & 0xff000000) |
                ((alpha - ((pixel >> 16) & 255)) << 16) |
                ((alpha - ((pixel >> 8) & 255)) << 8) |
                (alpha - (pixel & 255));
        }
    }
    cairo_surface_mark_dirty(surface);
}

static int draw_svg(struct guest *guest, cairo_t *cr, cairo_surface_t *surface,
                    const uint64_t a[6], bool named)
{
    int x = (int32_t)a[1], y = (int32_t)a[2];
    unsigned width = (uint32_t)a[3];
    int right = cairo_image_surface_get_width(surface), bottom = cairo_image_surface_get_height(surface);
    if (!width || x < 0 || x >= right || y < 0 || y >= bottom)
        return -1;
    if (width > (unsigned)(right - x))
        width = right - x;
    RsvgHandle *svg = load_svg(guest, a[4], named);
    if (!svg)
        return -1;
    double height = fmax(1, round(width * svg_aspect(svg)));
    int result = -1;
    if (height <= INT32_MAX) {
        RsvgRectangle viewport = {0, 0, width, height};
        cairo_surface_t *pixels = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width,
                                                              fmin(height, bottom - y));
        cairo_t *render = cairo_create(pixels);
        if (!cairo_status(render) && rsvg_handle_render_document(svg, render, &viewport, NULL)) {
            if (a[5])
                invert_svg(pixels);
            cairo_set_source_surface(cr, pixels, x, y);
            cairo_paint(cr);
            if (!cairo_status(cr))
                result = (int)height;
        }
        cairo_destroy(render);
        cairo_surface_destroy(pixels);
    }
    g_object_unref(svg);
    return result;
}

static int64_t image_to_buffer(struct guest *guest, const uint64_t a[6])
{
    if (!a[1] || a[1] > MAX_WIDTH || !a[2] || a[2] > MAX_HEIGHT)
        return 0;
    GdkPixbuf *picture = load_picture(guest, a[3]);
    if (!picture)
        return 0;
    GdkPixbuf *scaled = gdk_pixbuf_scale_simple(picture, a[1], a[2], GDK_INTERP_BILINEAR);
    g_object_unref(picture);
    if (!scaled)
        return 0;

    int bytes = gdk_pixbuf_get_n_channels(scaled);
    size_t row = gdk_pixbuf_get_rowstride(scaled);
    const guchar *data = gdk_pixbuf_read_pixels(scaled);
    uint8_t *out = malloc(a[1] * 4);
    int error = out ? 0 : -ENOMEM;
    for (size_t y = 0; !error && y < a[2]; y++) {
        for (size_t x = 0; x < a[1]; x++) {
            memcpy(out + x * 4, data + y * row + x * bytes, (size_t)bytes);
            if (bytes == 3)
                out[x * 4 + 3] = 255;
        }
        error = guest_write(guest, a[0] + y * a[1] * 4, out, a[1] * 4);
    }
    free(out);
    g_object_unref(scaled);
    return !error;
}

static int pixels_io(struct guest *guest, cairo_surface_t *surface, const uint64_t a[6],
                     bool write, bool alpha)
{
    if (a[3] > MAX_WIDTH || a[4] > MAX_HEIGHT)
        return -EINVAL;
    size_t channels = alpha ? 4 : 3, bytes = a[3] * channels;
    uint8_t *row = malloc(bytes ? bytes : 1);
    if (!row)
        return -ENOMEM;

    cairo_surface_flush(surface);
    uint8_t *data = cairo_image_surface_get_data(surface);
    size_t stride = cairo_image_surface_get_stride(surface);
    int width = cairo_image_surface_get_width(surface), height = cairo_image_surface_get_height(surface);
    int error = 0;
    for (size_t y = 0; !error && y < a[4]; y++) {
        int64_t py = (int32_t)a[2] + (int64_t)y;
        uint64_t address = a[5] + y * bytes;
        if (write) {
            error = guest_read(guest, row, address, bytes);
            if (error)
                break;
        } else {
            memset(row, 0, bytes);
        }
        if (py >= 0 && py < height) {
            uint32_t *pixels = (uint32_t *)(data + (size_t)py * stride);
            for (size_t x = 0; x < a[3]; x++) {
                int64_t px = (int32_t)a[1] + (int64_t)x;
                if (px < 0 || px >= width)
                    continue;
                if (write) {
                    const uint8_t *source = row + x * channels;
                    uint32_t pixel = to_pixel(source, alpha);
                    if (alpha && source[3] < 255) {
                        unsigned inverse = 255 - source[3];
                        uint32_t behind = pixels[px];
                        pixel = ((pixel & 0xff) + (behind & 0xff) * inverse / 255) |
                            ((((pixel >> 8) & 0xff) + ((behind >> 8) & 0xff) * inverse / 255) << 8) |
                            ((((pixel >> 16) & 0xff) + ((behind >> 16) & 0xff) * inverse / 255) << 16);
                    }
                    pixels[px] = pixel;
                } else {
                    from_pixel(pixels[px], row + x * channels, alpha);
                }
            }
        }
        if (!write)
            error = guest_write(guest, address, row, bytes);
    }
    if (write)
        cairo_surface_mark_dirty(surface);
    free(row);
    return error;
}

static int64_t draw(struct guest *guest, cairo_surface_t *surface, uint64_t number, const uint64_t a[6])
{
    int result = 0;
    bool point = number == 7396;
    int x = (int32_t)a[1], y = (int32_t)a[2], x2 = (int32_t)a[3], y2 = (int32_t)a[4];
    cairo_t *cr = cairo_create(surface);
    cairo_set_line_width(cr, 1);
    switch (number) {
    case 7396:
    case 7398:
    case 7399:
        color(cr, point ? (uint32_t)a[3] : (uint32_t)a[5], false);
        cairo_rectangle(cr, x + (number == 7398 ? .5 : 0), y + (number == 7398 ? .5 : 0),
                        point ? 1 : (double)x2 - x + (number == 7399),
                        point ? 1 : (double)y2 - y + (number == 7399));
        if (number == 7398)
            cairo_stroke(cr);
        else
            cairo_fill(cr);
        break;
    case 7397:
        color(cr, a[5], false);
        cairo_move_to(cr, x + .5, y + .5);
        cairo_line_to(cr, x2 + .5, y2 + .5);
        cairo_stroke(cr);
        break;
    case 7400:
    case 7401:
        if (x2 >= 0 && x2 <= MAX_WIDTH) {
            color(cr, a[4], false);
            cairo_arc(cr, x, y, x2, 0, 2 * M_PI);
            if (number == 7401)
                cairo_fill(cr);
            else
                cairo_stroke(cr);
        }
        break;
    case 7402:
    case 7414:
    case 7415: {
        char text[8192];
        bool measured = number == 7414;
        result = guest_string(guest, measured ? a[2] : a[3], text, sizeof(text));
        if (!result) {
            uint32_t width = draw_text(cr, text, measured ? (int32_t)(a[1] >> 32) : x,
                                      measured ? (int32_t)a[1] : y, measured ? x2 : y2,
                                      measured ? a[4] : a[5]);
            if (measured && a[5])
                result = guest_write(guest, a[5], &width, sizeof(width));
        }
        break;
    }
    case 7403:
    case 7404:
    case 7419:
        result = draw_picture(guest, cr, a);
        break;
    case 7446: case 7447:
        result = draw_svg(guest, cr, surface, a, number == 7447);
        break;
    default:
        result = -ENOSYS;
    }
    cairo_destroy(cr);
    return result;
}

static cairo_surface_t *copy_backing(cairo_surface_t *source)
{
    int width = cairo_image_surface_get_width(source);
    int height = cairo_image_surface_get_height(source);
    cairo_surface_t *copy = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
    cairo_t *cr = cairo_create(copy);
    cairo_set_source_surface(cr, source, 0, 0);
    cairo_paint(cr);
    cairo_status_t status = cairo_status(cr);
    cairo_destroy(cr);
    if (status == CAIRO_STATUS_SUCCESS)
        return copy;
    cairo_surface_destroy(copy);
    return NULL;
}

static bool paint_contains(cairo_surface_t *surface, const struct paint_rect *rect)
{
    return rect->x >= 0 && rect->y >= 0 && rect->width && rect->height &&
        (uint64_t)rect->x + rect->width <= (uint64_t)cairo_image_surface_get_width(surface) &&
        (uint64_t)rect->y + rect->height <= (uint64_t)cairo_image_surface_get_height(surface);
}

static int paint_bitmap_over(struct guest *guest, cairo_surface_t *paint, uint64_t address)
{
    struct paint_bitmap bitmap;
    int error = guest_read(guest, &bitmap, address, sizeof(bitmap));
    if (error)
        return error;
    if (bitmap.size != sizeof(bitmap) || bitmap.reserved)
        return -EINVAL;
    if (!paint_contains(paint, &bitmap.rect))
        return -ERANGE;
    size_t count = (size_t)bitmap.rect.width * bitmap.rect.height;
    if (count > PAINT_BITMAP_LIMIT / sizeof(uint32_t))
        return -E2BIG;

    cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                        bitmap.rect.width, bitmap.rect.height);
    if (cairo_surface_status(image)) {
        cairo_surface_destroy(image);
        return -ENOMEM;
    }
    cairo_surface_flush(image);
    uint8_t *data = cairo_image_surface_get_data(image);
    size_t row_bytes = (size_t)bitmap.rect.width * sizeof(uint32_t);
    size_t stride = cairo_image_surface_get_stride(image);
    error = guest_check(guest, bitmap.pixels, count * sizeof(uint32_t), PROT_READ);
    for (size_t y = 0; !error && y < bitmap.rect.height; y++) {
        uint8_t *row = data + y * stride;
        error = guest_read(guest, row, bitmap.pixels + y * row_bytes, row_bytes);
        if (error)
            break;
        uint32_t *pixels = (uint32_t *)row;
        for (size_t x = 0; x < bitmap.rect.width; x++)
            pixels[x] = to_pixel(row + x * sizeof(uint32_t), true);
    }
    if (!error) {
        cairo_surface_mark_dirty(image);
        cairo_t *cr = cairo_create(paint);
        cairo_set_source_surface(cr, image, bitmap.rect.x, bitmap.rect.y);
        cairo_paint(cr);
        error = cairo_status(cr) ? -EIO : 0;
        cairo_destroy(cr);
    }
    cairo_surface_destroy(image);
    return error;
}

static int paint_checkpoint(struct guest *guest, struct window *window, uint64_t op, uint64_t address)
{
    size_t layer = op < PAINT_SAVE_WALLPAPER ? CHECKPOINT_SCENE : CHECKPOINT_WALLPAPER;
    cairo_surface_t **pending = &window->pending_checkpoints[layer];
    if (op == PAINT_SAVE_CHECKPOINT || op == PAINT_SAVE_WALLPAPER) {
        if (*pending)
            return -EBUSY;
        *pending = copy_backing(window->paint);
        return *pending ? 0 : -ENOMEM;
    }

    struct paint_rect rect;
    int error = guest_read(guest, &rect, address, sizeof(rect));
    if (error)
        return error;
    cairo_surface_t *checkpoint = window->checkpoints[layer];
    if (layer == CHECKPOINT_WALLPAPER && *pending)
        checkpoint = *pending;
    if (!checkpoint)
        return -ENODATA;
    if (!paint_contains(window->paint, &rect))
        return -ERANGE;

    // The RGB24 backing store makes both wallpaper restores opaque.
    cairo_t *cr = cairo_create(window->paint);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_surface(cr, checkpoint, 0, 0);
    cairo_rectangle(cr, rect.x, rect.y, rect.width, rect.height);
    cairo_fill(cr);
    error = cairo_status(cr) ? -EIO : 0;
    cairo_destroy(cr);
    return error;
}

static int64_t paint_call(struct guest *guest, const uint64_t a[6])
{
    struct window *window = by_handle(guest->gui, a[1]);
    if (!window || window->handle != a[1])
        return -EINVAL;
    if (a[0] == 0) {
        if (a[2] != (uint64_t)window->width || a[3] != (uint64_t)window->height)
            return -EAGAIN;
        if (window->paint)
            return -EBUSY;
        window->paint = copy_backing(window->pixels);
        if (!window->paint)
            return -ENOMEM;
        window->paint_invalidated = false;
        window->paint_handle = PAINT_TAG | ++guest->gui->serial;
        return (int64_t)window->paint_handle;
    }
    if (!window->paint || window->paint_handle != a[2])
        return -EINVAL;
    if (a[0] >= PAINT_BITMAP_OVER && a[0] <= PAINT_RESTORE_OPAQUE_WALLPAPER) {
        if (window->paint_invalidated)
            return -EAGAIN;
        if (a[0] == PAINT_BITMAP_OVER)
            return paint_bitmap_over(guest, window->paint, a[3]);
        return paint_checkpoint(guest, window, a[0], a[3]);
    }
    if (a[0] == 3) {
        struct {uint32_t size, version, count, reserved; uint64_t items;} desc;
        int error = guest_read(guest, &desc, a[3], sizeof(desc));
        if (error || desc.version != 1 || desc.size < sizeof(desc) || desc.count > CONTROL_LIMIT)
            return error ? error : -EINVAL;
        struct control *pending = calloc(CONTROL_LIMIT, sizeof(*pending));
        if (!pending)
            return -ENOMEM;
        for (size_t i = 0; !error && i < desc.count; i++) {
            struct paint_control item;
            uint64_t item_address = desc.items + i * sizeof(item);
            error = guest_read(guest, &item, item_address, sizeof(item));
            if (error)
                break;
            if (item.type == PAINT_CHECKBOX) {
                item.width = item.width ? item.width : PAINT_CHECKBOX_SIZE;
                item.height = item.height ? item.height : PAINT_CHECKBOX_SIZE;
                if (!item.key || item.flags || item.width < PAINT_CHECKBOX_SIZE ||
                    item.height < PAINT_CHECKBOX_SIZE || item.x < 0 || item.y < 0 ||
                    item.x > window->width - item.width || item.y > window->height - item.height) {
                    error = -EINVAL;
                    break;
                }
                item.value = !!item.value;
            }
            if (item.type < 1 || item.type > PAINT_CHECKBOX || item.width <= 0 || item.height <= 0) {
                error = -EINVAL;
                break;
            }
            pending[i] = (struct control){.id = item.key, .type = item.type, .x = item.x, .y = item.y,
                .width = item.width, .height = item.height, .value = item.value, .extent = item.extent};
            memcpy(pending[i].text, item.text, sizeof(item.text) - 1);
            if (item.type == 3) {
                struct control *current = find_control(window, item.key, false);
                pending[i].native = current ? current->native : ++guest->gui->serial;
                if (current && !(item.flags & 2))
                    memcpy(pending[i].text, current->text, sizeof(item.text));
                error = guest_write(guest, item_address + 8, &pending[i].native, 8);
                if (item.flags & 1)
                    window->focused = pending[i].native;
            }
        }
        if (error) {
            free(pending);
            return error;
        }
        free(window->pending_controls);
        window->pending_controls = pending;
        return 0;
    }
    if (a[0] != 1 && a[0] != 2)
        return -EINVAL;
    int error = 0;
    if (a[0] == 1) {
        if (window->paint_invalidated) {
            error = -EAGAIN;
        } else {
            cairo_surface_destroy(window->pixels);
            window->pixels = cairo_surface_reference(window->paint);
            if (window->pending_controls)
                memcpy(window->controls, window->pending_controls, sizeof(window->controls));
            for (size_t i = 0; i < CHECKPOINT_COUNT; i++) {
                if (!window->pending_checkpoints[i])
                    continue;
                if (window->checkpoints[i])
                    cairo_surface_destroy(window->checkpoints[i]);
                window->checkpoints[i] = window->pending_checkpoints[i];
                window->pending_checkpoints[i] = NULL;
            }
            present(guest->gui, window);
        }
    }
    cairo_surface_destroy(window->paint);
    window->paint = NULL;
    window->paint_handle = 0;
    clear_checkpoints(window->pending_checkpoints);
    free(window->pending_controls);
    window->pending_controls = NULL;
    return error;
}

static int checkbox_call(struct gui *gui, uint64_t key, bool redraw)
{
    if (!gui || !key)
        return 0;
    for (size_t i = 0; i < WINDOW_LIMIT; i++) {
        struct window *window = gui->windows[i];
        if (!window)
            continue;
        for (size_t j = 0; j < CONTROL_LIMIT; j++) {
            const struct control *control = &window->controls[j];
            if (control->type != PAINT_CHECKBOX || control->id != key)
                continue;
            if (!redraw)
                return control->value;
            present(gui, window);
            break;
        }
    }
    return 0;
}

static int register_menu(struct guest *guest, struct window *window, uint64_t address, uint64_t count)
{
    if (count > MENU_LIMIT)
        return -E2BIG;
    clear_menu(window);
    for (size_t i = 0; i < count; i++) {
        uint64_t item[2];
        char text[RETURN_TEXT_LIMIT];
        int error = guest_read(guest, item, address + i * sizeof(item), sizeof(item));
        if (!error)
            error = guest_string(guest, item[1], text, sizeof(text));
        char *label = error ? NULL : strdup(text);
        if (!label) {
            clear_menu(window);
            return error ? error : -ENOMEM;
        }
        window->menu[window->menu_count++] = (struct menu_item){item[0], label};
    }
    return 0;
}

static int64_t control_call(struct guest *guest, struct window *window, uint64_t number,
                            const uint64_t a[6])
{
    if (number == 7457 || number == 7458) {
        if (!guest->gui)
            return -EINVAL;
        for (size_t i = 0; i < WINDOW_LIMIT; i++) {
            window = guest->gui->windows[i];
            struct control *control = window ? find_control(window, a[0], true) : NULL;
            if (control) {
                if (number == 7457)
                    return guest_write(guest, a[1], control->text, strlen(control->text) + 1);
                memset(control, 0, sizeof(*control));
                present(guest->gui, window);
                return 0;
            }
        }
        return -EINVAL;
    }
    if (!window)
        return -EINVAL;
    bool button = number == 7410 || number == 7411;
    bool create = button || number == 7456 || number == 7460 || number == 7467 || number == 7468;
    uint64_t id = button || !create ? a[1] : (number == 7460 ? a[4] : a[5]);
    struct control *control = number == 7456 ? NULL : find_control(window, id, false);
    if (create) {
        if (!control) {
            for (size_t i = 0; i < CONTROL_LIMIT; i++) {
                if (!window->controls[i].type) {
                    control = &window->controls[i];
                    break;
                }
            }
        }
        if (!control)
            return -ENOSPC;
        struct control updated = {.id = id, .type = 1, .x = (int32_t)a[2], .y = (int32_t)a[3],
            .height = 26, .width = 100};
        int error = 0;
        if (button) {
            error = guest_string(guest, a[4], updated.text, sizeof(updated.text));
        } else {
            updated.x = (int32_t)a[1];
            updated.y = (int32_t)a[2];
            if (number == 7456) {
                updated.type = 3;
                updated.native = ++guest->gui->serial;
                updated.id = updated.native;
                updated.width = (int32_t)a[3];
                if (a[4])
                    error = guest_string(guest, a[4], updated.text, sizeof(updated.text));
                if (!error && !g_utf8_validate(updated.text, -1, NULL))
                    error = -EINVAL;
                if (!error) {
                    updated.anchor = updated.cursor = strlen(updated.text);
                    window->focused = updated.native;
                }
            } else if (number == 7460) {
                updated.type = 2;
                updated.value = !!a[3];
                updated.width = 56;
            } else {
                updated.type = 4;
                updated.extent = (int32_t)a[4];
                updated.width = number == 7468 ? (int32_t)a[3] : 14;
                updated.height = number == 7467 ? (int32_t)a[3] : 14;
            }
        }
        if (error)
            return error;
        *control = updated;
    } else if (control) {
        if (number == 7461 || number == 7470)
            control->value = (int32_t)a[2];
        else
            memset(control, 0, sizeof(*control));
    }
    present(guest->gui, window);
    return number == 7456 && control ? (int64_t)control->native : 0;
}

static int set_icon(struct guest *guest, struct window *window, uint64_t address)
{
    GdkPixbuf *picture = load_picture(guest, address);
    if (!picture)
        return -ENOENT;
    GdkPixbuf *icon = gdk_pixbuf_scale_simple(picture, 48, 48, GDK_INTERP_BILINEAR);
    g_object_unref(picture);
    if (!icon)
        return -ENOMEM;
    unsigned long *data = malloc((48 * 48 + 2) * sizeof(*data));
    if (!data) {
        g_object_unref(icon);
        return -ENOMEM;
    }
    data[0] = data[1] = 48;
    size_t row = gdk_pixbuf_get_rowstride(icon), stride = gdk_pixbuf_get_n_channels(icon);
    const guchar *pixels = gdk_pixbuf_read_pixels(icon);
    for (size_t y = 0; y < 48; y++) {
        for (size_t x = 0; x < 48; x++) {
            const guchar *p = pixels + y * row + x * stride;
            data[2 + y * 48 + x] = (unsigned long)(stride == 4 ? p[3] : 255) << 24 |
                (unsigned long)p[0] << 16 | (unsigned long)p[1] << 8 | p[2];
        }
    }
    Atom property = XInternAtom(guest->gui->display, "_NET_WM_ICON", False);
    XChangeProperty(guest->gui->display, window->object, property, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)data, 48 * 48 + 2);
    free(data);
    g_object_unref(icon);
    return 0;
}

static int64_t clipboard_window_call(struct guest *guest, const uint64_t a[6])
{
    struct window *window = by_handle(guest->gui, a[1]);
    if (!window || window->handle != a[1])
        return -ENOENT;
    if (!a[0]) {
        if ((a[2] != 1 && a[2] != 2) || !a[3] || (a[3] & ~UINT64_C(7)))
            return -EINVAL;
        window->clip_profile = a[2];
        window->clip_formats = a[3];
        return 0;
    }
    if (a[0] == 1)
        return queue_paste(guest, window, a[2]);
    if (a[0] > 3)
        return -EINVAL;
    struct control *control = a[2] ? find_control(window, a[2], true) : NULL;
    if (!control)
        return -ENOENT;
    if (a[0] == 3) {
        if (a[3] & ~(uint64_t)(TEXT_READ_ONLY | TEXT_PASSWORD))
            return -EINVAL;
        control->edit_flags = a[3];
    } else {
        struct {
            uint32_t size, version;
            uint64_t anchor, cursor;
        } selection = {sizeof(selection), 1, control->anchor, control->cursor};
        if (!a[4])
            return guest_write(guest, a[3], &selection, sizeof(selection));
        if (a[4] != 1)
            return -EINVAL;
        int error = guest_read(guest, &selection, a[3], sizeof(selection));
        if (error)
            return error;
        size_t length = strlen(control->text);
        if (selection.size != sizeof(selection) || selection.version != 1 ||
            selection.anchor > length || selection.cursor > length ||
            ((unsigned char)control->text[selection.anchor] & 0xc0) == 0x80 ||
            ((unsigned char)control->text[selection.cursor] & 0xc0) == 0x80)
            return -EINVAL;
        control->anchor = selection.anchor;
        control->cursor = selection.cursor;
    }
    present(guest->gui, window);
    return 0;
}

static bool has_wm_atom(Display *display, Window window, const char *property, Atom atom)
{
    Atom type = None;
    int format;
    unsigned long count, remaining;
    unsigned char *data = NULL;
    bool found = false;
    if (XGetWindowProperty(display, window, XInternAtom(display, property, False), 0, 256,
                           False, XA_ATOM, &type, &format, &count, &remaining, &data) == Success &&
        type == XA_ATOM && format == 32) {
        const Atom *atoms = (const Atom *)data;
        for (unsigned long i = 0; i < count && !found; i++)
            found = atoms[i] == atom;
    }
    if (data)
        XFree(data);
    return found;
}

static bool wm_supports(Display *display, Atom atom)
{
    return has_wm_atom(display, DefaultRootWindow(display), "_NET_SUPPORTED", atom);
}

static bool send_wm_request(Display *display, Window window, Atom atom, long first, long second,
                            long third, long fourth, long fifth)
{
    XEvent event = {.xclient = {.type = ClientMessage, .display = display, .window = window,
                               .message_type = atom, .format = 32,
                               .data.l = {first, second, third, fourth, fifth}}};
    bool sent = XSendEvent(display, DefaultRootWindow(display), False,
                           SubstructureNotifyMask | SubstructureRedirectMask, &event);
    XFlush(display);
    return sent;
}

static unsigned window_state(Display *display, struct window *window)
{
    Atom horz = XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    Atom vert = XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    Atom full = XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False);
    unsigned state = 0;
    if ((window->flags & (WINDOW_TYPE_MASK | WINDOW_CLIENT_DECORATED)) == WINDOW_CLIENT_DECORATED)
        state |= WINDOW_DECORATED;
    if (has_wm_atom(display, window->object, "_NET_WM_STATE", horz) &&
        has_wm_atom(display, window->object, "_NET_WM_STATE", vert))
        state |= WINDOW_MAXIMIZED;
    if (has_wm_atom(display, window->object, "_NET_WM_STATE", full))
        state |= WINDOW_MANAGED_FULLSCREEN;
    if (window->interactive) {
        Window root, child;
        int rx, ry, x, y;
        unsigned buttons;
        if (!XQueryPointer(display, window->object, &root, &child, &rx, &ry, &x, &y, &buttons) ||
            !(buttons & Button1Mask))
            window->interactive = 0;
        state |= window->interactive;
    }
    return state;
}

static int window_move_resize(Display *display, struct window *window, bool move, uint64_t edge)
{
    static const int directions[] = {-1, 1, 5, -1, 7, 0, 6, -1, 3, 2, 4};
    if ((!move && (edge >= G_N_ELEMENTS(directions) || directions[edge] < 0)) || (move && edge))
        return -EINVAL;
    if (!window->left_gesture)
        return -EPERM;
    if (!move && !(window->flags & WINDOW_RESIZABLE))
        return -EOPNOTSUPP;
    Atom atom = XInternAtom(display, "_NET_WM_MOVERESIZE", False);
    if (!wm_supports(display, atom))
        return -EOPNOTSUPP;
    window->left_gesture = false;
    XUngrabPointer(display, CurrentTime);
    if (!send_wm_request(display, window->object, atom, window->gesture_x, window->gesture_y,
                         move ? 8 : directions[edge], Button1, 1))
        return -EIO;
    window->interactive = move ? WINDOW_MOVING : WINDOW_RESIZING;
    return window_state(display, window);
}

static int64_t window_control(struct guest *guest, struct window *window, const uint64_t a[6])
{
    enum { QUERY, MOVE, RESIZE, MINIMIZE, MAXIMIZE, RESTORE, ACTIVATE,
           POINTER_CAPS, POINTER_LOCK, POINTER_RELEASE, POINTER_STATUS,
           FULLSCREEN, UNFULLSCREEN, FULLSCREEN_CAPS };
    uint64_t operation = a[1], argument = a[2];
    if (operation > FULLSCREEN_CAPS ||
        (argument && operation != RESIZE && operation != POINTER_LOCK && operation != POINTER_RELEASE))
        return -EINVAL;
    if (operation == POINTER_CAPS)
        return 0;
    if (operation == FULLSCREEN_CAPS) {
        if (connect_display(guest))
            return 0;
        Display *display = guest->gui->display;
        return wm_supports(display, XInternAtom(display, "_NET_WM_STATE_FULLSCREEN", False));
    }
    if (!window || window->handle != a[0])
        return -EINVAL;
    Display *display = guest->gui->display;
    Window object = window->object;
    switch (operation) {
    case QUERY:
        return window_state(display, window);
    case POINTER_STATUS:
        return 0;
    case POINTER_LOCK: case POINTER_RELEASE:
        return -EOPNOTSUPP;
    case MOVE: case RESIZE:
        return window_move_resize(display, window, operation == MOVE, argument);
    case MINIMIZE:
        if (!XIconifyWindow(display, object, DefaultScreen(display)))
            return -EIO;
        XFlush(display);
        return window_state(display, window);
    case ACTIVATE: {
        Atom atom = XInternAtom(display, "_NET_ACTIVE_WINDOW", False);
        XMapWindow(display, object);
        if (wm_supports(display, atom))
            send_wm_request(display, object, atom, 1, CurrentTime, 0, 0, 0);
        XFlush(display);
        return window_state(display, window);
    }
    default:
        break;
    }

    bool fullscreen = operation == FULLSCREEN || operation == UNFULLSCREEN;
    Atom state = XInternAtom(display, "_NET_WM_STATE", False);
    Atom first = XInternAtom(display, fullscreen ? "_NET_WM_STATE_FULLSCREEN" : "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    Atom second = fullscreen ? None : XInternAtom(display, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    bool add = operation == FULLSCREEN || operation == MAXIMIZE;
    unsigned flag = fullscreen ? WINDOW_MANAGED_FULLSCREEN : WINDOW_MAXIMIZED;
    if (operation == RESTORE)
        XMapWindow(display, object);
    if ((window_state(display, window) & flag) == (add ? flag : 0))
        return window_state(display, window);
    if (!wm_supports(display, first) || (second && !wm_supports(display, second)))
        return -EOPNOTSUPP;
    if (!send_wm_request(display, object, state, add, first, second, 1, 0))
        return -EIO;
    uint64_t start = monotonic_ms();
    unsigned actual;
    do {
        actual = window_state(display, window);
        if ((actual & flag) == (add ? flag : 0))
            return actual;
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    } while (monotonic_ms() - start < 100);
    return actual;
}

int64_t gui_call(struct guest *guest, uint64_t number, const uint64_t a[6])
{
    struct gui *gui = guest->gui;
    struct window *window = by_handle(gui, a[0]);
    switch (number) {
    case 7392:
        return open_window(guest, a[0], a[1]);
    case 7429: case 7465: case 7491:
        return post_notification(guest, number, a);
    case 7466:
        return notification_callback(guest, a[0]);
    case 7431: {
        char text[8192];
        int error = guest_string(guest, a[0], text, sizeof(text));
        if (error)
            return error;
        cairo_surface_t *image = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 1, 1);
        cairo_t *cr = cairo_create(image);
        int width = draw_text(cr, text, 0, 0, a[1], 0);
        cairo_destroy(cr);
        cairo_surface_destroy(image);
        return width;
    }
    case 7440: {
        GdkPixbuf *picture = load_picture(guest, a[2]);
        if (!picture)
            return -ENOENT;
        uint32_t width = gdk_pixbuf_get_width(picture), height = gdk_pixbuf_get_height(picture);
        g_object_unref(picture);
        int error = a[0] ? guest_write(guest, a[0], &width, 4) : 0;
        return !error && a[1] ? guest_write(guest, a[1], &height, 4) : error;
    }
    case 7450:
        return file_dialog(guest, a);
    case 7463:
        return image_to_buffer(guest, a);
    case 7473: {
        if (guest_check(guest, a[2], sizeof(uint32_t), PROT_WRITE) ||
            guest_check(guest, a[3], sizeof(uint32_t), PROT_WRITE))
            return -EFAULT;
        int error = connect_display(guest);
        if (error)
            return error;
        Display *display = guest->gui->display;
        int screen = DefaultScreen(display);
        const uint32_t width = DisplayWidth(display, screen);
        const uint32_t height = DisplayHeight(display, screen);
        error = guest_write(guest, a[2], &width, sizeof(width));
        if (!error)
            error = guest_write(guest, a[3], &height, sizeof(height));
        if (error)
            return error;
        return a[0] ? -ENODEV : 0;
    }
    case 7484:
        return ime_context(guest, a[0]);
    case 7487: case 7488: case 7489: case 7490:
        return animation_call(guest, number, a);
    case 7493:
        return clipboard_window_call(guest, a);
    case 7494:
        return paint_call(guest, a);
    case 7522: case 7523:
        return checkbox_call(gui, a[0], number == 7522);
    case 7510:
        return window_control(guest, window, a);
    case 7511:
        return a[0] == 0 && !a[1] ? 0 : -EOPNOTSUPP;
    case TEXT_LAYOUT_SYSCALL:
        return layout_text(guest, a[0]);
    case 7410: case 7411: case 7432:
    case 7456: case 7457: case 7458: case 7460: case 7461: case 7462:
    case 7467: case 7468: case 7469: case 7470:
        return control_call(guest, window, number, a);
    case 7393: case 7394: case 7395: case 7396: case 7397: case 7398: case 7399: case 7400:
    case 7401: case 7402: case 7403: case 7404: case 7405: case 7406: case 7407: case 7408:
    case 7409: case 7414: case 7415: case 7417: case 7419: case 7426: case 7436: case 7437:
    case 7438: case 7446: case 7447:
        break;
    default:
        return XJ_UNHANDLED;
    }
    if (!window)
        return number == 7405 ? 0 : number == 7446 || number == 7447 ? -1 : -EINVAL;
    cairo_surface_t *surface = window->paint_handle == a[0] ? window->paint : window->pixels;
    switch (number) {
    case 7393: {
        char title[XJ_PATH];
        int error = guest_string(guest, a[1], title, sizeof(title));
        if (!error)
            title_window(gui, window, title);
        return error;
    }
    case 7394:
        destroy_window(guest, gui, window);
        return 0;
    case 7395:
        return set_icon(guest, window, a[1]);
    case 7405:
        window->callback = a[1];
        window->timed = a[2] & 1;
        return 1;
    case 7406: case 7407: case 7408: case 7417:
        return pixels_io(guest, surface, a, number == 7407 || number == 7408,
                         number == 7408 || number == 7417);
    case 7409:
    case 7438:
        present(gui, window);
        return 0;
    case 7426: {
        uint64_t width = window->width, height = window->height;
        int error = a[1] ? guest_write(guest, a[1], &width, 8) : 0;
        return !error && a[2] ? guest_write(guest, a[2], &height, 8) : error;
    }
    case 7436:
        return register_menu(guest, window, a[1], a[2]);
    case 7437:
        clear_menu(window);
        return 0;
    default:
        return draw(guest, surface, number, a);
    }
}
