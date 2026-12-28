// FILE: user/lib/vos_display.c
// The C client library of the vOS window server; see vos_display.h and docs/display-protocol.md.

#define _GNU_SOURCE
#include "vos_display.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <time.h>
#include <unistd.h>

enum {
    VERSION = 1, HEADER = 8, MAX_MESSAGE = 4096, DISPLAY = 1,
    // Display requests and events
    HELLO = 0, CREATE_BUFFER = 1, CREATE_WINDOW = 2,
    WELCOME = 0, ERROR = 1,
    // Buffers, windows, callbacks
    BUFFER_DESTROY = 0,
    WINDOW_DESTROY = 0, WINDOW_ATTACH = 1, WINDOW_DAMAGE = 2, WINDOW_FRAME = 3, WINDOW_COMMIT = 4,
    WINDOW_SET_TITLE = 5, WINDOW_SET_APP_ID = 7, WINDOW_SET_CURSOR = 8, WINDOW_MINIMIZE = 9,
    WINDOW_SET_STYLE = 14, WINDOW_SET_DRAG_REGIONS = 15, DRAG_REGIONS_MAX = 16,
    CONFIGURE = 0, CLOSE = 1, FOCUS = 2, POINTER_ENTER = 3, POINTER_LEAVE = 4, POINTER_MOTION = 5,
    POINTER_BUTTON = 6, SCROLL = 7, KEY = 8,
    START_DRAG = 12, DRAG_SET_DATA = 13, DRAG_ACCEPT = 14, DRAG_FINISH = 15, TRACE = 18,
    DRAG_ENTER = 10, DRAG_MOTION = 11, DRAG_LEAVE = 12, DRAG_DROP = 13, DRAG_ENDED = 14,
    WINDOW_SET_ROLE = 6, WINDOW_SET_SCALE = 10, WINDOW_MOVE = 11,
    WINDOW_TEXT_INPUT = 16, WINDOW_TEXT_CURSOR = 17, WINDOW_TEXT_SURROUNDING = 18,
    PREEDIT = 15, COMMIT_TEXT = 16, DELETE_SURROUNDING = 17,
    // The input method (display requests and events)
    IM_BIND = 20, IM_KEY_DONE = 21, IM_PREEDIT = 22, IM_COMMIT = 23, IM_DELETE_SURROUNDING = 24,
    IM_ACTIVATE = 10, IM_DEACTIVATE = 11, IM_KEY = 12, IM_CURSOR = 13, IM_SURROUNDING = 14,
    IM_STATUS = 25, IM_SELECT_EVENT = 16,
    MAX_DRAG_DATA = 1048576,
    XRGB8888 = 1, ARGB8888 = 2,
    MAX_DAMAGE = 32,
};

struct vd_window {
    vd_connection *conn;
    vd_window *next;
    uint32_t id, buffer_id, frame_id;
    int width, height;
    uint32_t *canvas;
    uint32_t *shared;
    int memfd;
    int busy, waiting;
    int alpha;          // ARGB8888 buffers (premultiplied)
    int ndamage;
    int damage[MAX_DAMAGE][4];
};

struct vd_connection {
    int fd;
    int width, height;
    int scale;
    uint32_t next_id;
    vd_window *windows;
    vd_event *queue;
    int head, count, cap;
    int failed;
    int64_t frame_period_ns;
    int64_t frame_due_ns;
    char *owned[2];     // strings of the event vd_next_event() last returned
};

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

struct message {
    uint8_t data[MAX_MESSAGE];
    size_t size;
};

static void begin(struct message *m, uint32_t object, uint16_t opcode)
{
    memcpy(m->data, &object, 4);
    memcpy(m->data + 4, &opcode, 2);
    m->size = HEADER;
}

static void put(struct message *m, int32_t v)
{
    if (m->size + 4 <= MAX_MESSAGE) {
        memcpy(m->data + m->size, &v, 4);
        m->size += 4;
    }
}

static void put_text(struct message *m, const char *s)
{
    size_t n = strlen(s);
    size_t padded = (n + 3) & ~(size_t)3;
    if (m->size + 4 + padded > MAX_MESSAGE) {
        n = padded = 0;
    }
    put(m, (int32_t)n);
    memset(m->data + m->size, 0, padded);
    memcpy(m->data + m->size, s, n);
    m->size += padded;
}

static int send_message2(vd_connection *c, struct message *m, int fd, int fd2);

static int send_message(vd_connection *c, struct message *m, int fd)
{
    return send_message2(c, m, fd, -1);
}

// Sends m with up to two descriptors
static int send_message2(vd_connection *c, struct message *m, int fd, int fd2)
{
    if (fd < 0 && fd2 >= 0) {
        fd = fd2;
        fd2 = -1;
    }
    uint16_t size = (uint16_t)m->size;
    memcpy(m->data + 6, &size, 2);
    struct iovec iov = {m->data, m->size};
    union {
        char buf[CMSG_SPACE(sizeof(int) * 2)];
        struct cmsghdr align;
    } control;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    if (fd >= 0) {
        int fds[2] = {fd, fd2};
        int nfd = fd2 >= 0 ? 2 : 1;
        msg.msg_control = control.buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfd);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfd);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)nfd);
    }
    if (sendmsg(c->fd, &msg, MSG_NOSIGNAL) < 0) {
        c->failed = 1;
        return -1;
    }
    return 0;
}

static int simple(vd_connection *c, uint32_t object, uint16_t opcode, int nargs, const int32_t *args)
{
    struct message m;
    begin(&m, object, opcode);
    for (int i = 0; i < nargs; i++) {
        put(&m, args[i]);
    }
    return send_message(c, &m, -1);
}

static void push_event(vd_connection *c, const vd_event *ev)
{
    if (c->count == c->cap) {
        int cap = c->cap ? c->cap * 2 : 32;
        vd_event *q = malloc(sizeof(vd_event) * (size_t)cap);
        if (!q) {
            return;
        }
        for (int i = 0; i < c->count; i++) {
            q[i] = c->queue[(c->head + i) % c->cap];
        }
        free(c->queue);
        c->queue = q;
        c->cap = cap;
        c->head = 0;
    }
    c->queue[(c->head + c->count) % c->cap] = *ev;
    c->count++;
}

static vd_window *find_window(vd_connection *c, uint32_t id)
{
    for (vd_window *w = c->windows; w; w = w->next) {
        if (w->id == id || w->buffer_id == id || (w->frame_id && w->frame_id == id)) {
            return w;
        }
    }
    return NULL;
}

static int32_t arg(const uint8_t *data, size_t size, size_t *pos)
{
    int32_t v = 0;
    if (*pos + 4 <= size) {
        memcpy(&v, data + *pos, 4);
    }
    *pos += 4;
    return v;
}

static int handle_message(vd_connection *c, const uint8_t *data, size_t n, int *fds, int nfds);

// Reads and handles one message; returns -1 on failure
static int read_message(vd_connection *c)
{
    uint8_t data[MAX_MESSAGE];
    union {
        char buf[CMSG_SPACE(sizeof(int) * 4)];
        struct cmsghdr align;
    } control;
    struct iovec iov = {data, sizeof(data)};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.buf,
                         .msg_controllen = sizeof(control.buf)};
    ssize_t n = recvmsg(c->fd, &msg, MSG_CMSG_CLOEXEC);
    if (n <= 0) {
        if (n == 0) {
            errno = ECONNRESET;
        }
        c->failed = 1;
        return -1;
    }
    // Only DRAG_DROP carries descriptors that are kept; the rest are closed below
    int fds[4] = {-1, -1, -1, -1}, nfds = 0;
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    if (cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
        nfds = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        if (nfds > 4) {
            nfds = 4;
        }
        memcpy(fds, CMSG_DATA(cm), sizeof(int) * (size_t)nfds);
    }
    int r = handle_message(c, data, (size_t)n, fds, nfds);
    for (int i = 0; i < nfds; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
    return r;
}

// A string argument as a new NUL-terminated copy (NULL if malformed)
static char *text_arg(const uint8_t *data, size_t size, size_t *pos)
{
    int32_t len = arg(data, size, pos);
    if (len < 0 || *pos + (size_t)len > size) {
        return NULL;
    }
    char *s = malloc((size_t)len + 1);
    if (s) {
        memcpy(s, data + *pos, (size_t)len);
        s[len] = 0;
    }
    *pos += ((size_t)len + 3) & ~(size_t)3;
    return s;
}

static int handle_message(vd_connection *c, const uint8_t *data, size_t n, int *fds, int nfds)
{
    if (n < HEADER) {
        return 0;
    }
    uint32_t object;
    uint16_t opcode;
    memcpy(&object, data, 4);
    memcpy(&opcode, data + 4, 2);
    size_t size = (size_t)n, pos = HEADER;
    if (object == DISPLAY) {
        if (opcode == WELCOME) {
            arg(data, size, &pos);
            c->width = arg(data, size, &pos);
            c->height = arg(data, size, &pos);
            c->scale = pos + 4 <= size ? arg(data, size, &pos) : 1;
            if (c->scale < 1) {
                c->scale = 1;
            }
        } else if (opcode == IM_SELECT_EVENT) {
            vd_event ev = {.file_fd = -1, .type = VD_IM_SELECT};
            ev.text = text_arg(data, size, &pos);
            push_event(c, &ev);
        } else if (opcode >= IM_ACTIVATE && opcode <= IM_SURROUNDING) {
            vd_event ev = {.file_fd = -1};
            ev.type = VD_IM_ACTIVATE + (opcode - IM_ACTIVATE);
            if (opcode == IM_KEY) {
                ev.serial = arg(data, size, &pos);
            }
            ev.context = arg(data, size, &pos);
            if (opcode == IM_ACTIVATE) {
                ev.purpose = arg(data, size, &pos);
                ev.text = text_arg(data, size, &pos);
            } else if (opcode == IM_KEY) {
                ev.code = arg(data, size, &pos);
                ev.pressed = arg(data, size, &pos);
                ev.ch = arg(data, size, &pos);
                ev.mods = arg(data, size, &pos);
            } else if (opcode == IM_CURSOR) {
                ev.x = arg(data, size, &pos);
                ev.y = arg(data, size, &pos);
                ev.width = arg(data, size, &pos);
                ev.height = arg(data, size, &pos);
            } else if (opcode == IM_SURROUNDING) {
                ev.text = text_arg(data, size, &pos);
                ev.x = arg(data, size, &pos);
                ev.y = arg(data, size, &pos);
            }
            push_event(c, &ev);
        } else if (opcode == ERROR) {
            int32_t obj = arg(data, size, &pos), code = arg(data, size, &pos);
            int32_t len = arg(data, size, &pos);
            if (len < 0 || pos + (size_t)len > size) {
                len = 0;
            }
            fprintf(stderr, "vos_display: server error %d on object %d: %.*s\n", code, obj, len,
                    (const char *)data + pos);
            errno = EPROTO;
            c->failed = 1;
            return -1;
        }
        return 0;
    }
    vd_window *w = find_window(c, object);
    if (!w) {
        return 0;
    }
    vd_event ev = {.window = w, .file_fd = -1};
    if (object == w->frame_id) {
        w->frame_id = 0;
        ev.type = VD_FRAME;
        ev.time = (uint32_t)arg(data, size, &pos);
        if (pos + 8 <= size) {
            int32_t period_us = arg(data, size, &pos);
            int32_t next_us = arg(data, size, &pos);
            if (period_us > 0) {
                if (next_us < 0) {
                    next_us = 0;
                }
                ev.period_us = (uint32_t)period_us;
                ev.next_frame_us = (uint32_t)next_us;
                c->frame_period_ns = (int64_t)period_us * 1000LL;
                c->frame_due_ns = now_ns() + (int64_t)next_us * 1000LL;
            }
        }
        push_event(c, &ev);
        return 0;
    }
    if (object == w->buffer_id) {
        w->busy = 0;
        if (w->waiting) {
            return vd_present(w);
        }
        return 0;
    }
    switch (opcode) {
    case CONFIGURE:
        ev.type = VD_CONFIGURE;
        ev.width = arg(data, size, &pos);
        ev.height = arg(data, size, &pos);
        break;
    case CLOSE:
        ev.type = VD_CLOSE;
        break;
    case FOCUS:
        ev.type = VD_FOCUS;
        ev.focused = arg(data, size, &pos);
        break;
    case POINTER_ENTER:
    case POINTER_MOTION:
        ev.type = opcode == POINTER_ENTER ? VD_POINTER_ENTER : VD_POINTER_MOTION;
        ev.x = arg(data, size, &pos);
        ev.y = arg(data, size, &pos);
        break;
    case POINTER_LEAVE:
        ev.type = VD_POINTER_LEAVE;
        break;
    case POINTER_BUTTON:
        ev.type = VD_POINTER_BUTTON;
        ev.button = arg(data, size, &pos);
        ev.pressed = arg(data, size, &pos);
        ev.x = arg(data, size, &pos);
        ev.y = arg(data, size, &pos);
        break;
    case SCROLL:
        ev.type = VD_SCROLL;
        ev.dx = arg(data, size, &pos);
        ev.dy = arg(data, size, &pos);
        break;
    case KEY:
        ev.type = VD_KEY;
        ev.code = arg(data, size, &pos);
        ev.pressed = arg(data, size, &pos);
        ev.ch = arg(data, size, &pos);
        ev.mods = arg(data, size, &pos);
        break;
    case DRAG_ENTER:
        ev.type = VD_DRAG_ENTER;
        ev.x = arg(data, size, &pos);
        ev.y = arg(data, size, &pos);
        ev.actions = arg(data, size, &pos);
        ev.action = arg(data, size, &pos);
        ev.count = arg(data, size, &pos);
        ev.text = text_arg(data, size, &pos);
        break;
    case DRAG_MOTION:
        ev.type = VD_DRAG_MOTION;
        ev.x = arg(data, size, &pos);
        ev.y = arg(data, size, &pos);
        ev.action = arg(data, size, &pos);
        break;
    case DRAG_LEAVE:
        ev.type = VD_DRAG_LEAVE;
        break;
    case DRAG_DROP: {
        ev.type = VD_DRAG_DROP;
        ev.x = arg(data, size, &pos);
        ev.y = arg(data, size, &pos);
        ev.action = arg(data, size, &pos);
        ev.mime = text_arg(data, size, &pos);
        int32_t len = arg(data, size, &pos);
        int at = 0;
        ev.file_fd = -1;
        char *text = calloc(1, 1);
        if (len > 0 && len <= MAX_DRAG_DATA && nfds > 0) {
            void *m = mmap(NULL, (size_t)len, PROT_READ, MAP_SHARED, fds[0], 0);
            if (m != MAP_FAILED) {
                free(text);
                text = malloc((size_t)len + 1);
                if (text) {
                    memcpy(text, m, (size_t)len);
                    text[len] = 0;
                    ev.length = len;
                }
                munmap(m, (size_t)len);
            }
            at = 1;
        }
        ev.text = text;
        if (nfds > at) {
            ev.file_fd = fds[at];
            fds[at] = -1;   // the program's now
        }
        break;
    }
    case DRAG_ENDED:
        ev.type = VD_DRAG_ENDED;
        ev.accepted = arg(data, size, &pos);
        ev.action = arg(data, size, &pos);
        break;
    case PREEDIT:
        ev.type = VD_PREEDIT;
        ev.text = text_arg(data, size, &pos);
        ev.x = arg(data, size, &pos);
        ev.y = arg(data, size, &pos);
        break;
    case COMMIT_TEXT:
        ev.type = VD_COMMIT_TEXT;
        ev.text = text_arg(data, size, &pos);
        break;
    case DELETE_SURROUNDING:
        ev.type = VD_DELETE_SURROUNDING;
        ev.x = arg(data, size, &pos);
        ev.y = arg(data, size, &pos);
        break;
    default:
        return 0;
    }
    push_event(c, &ev);
    return 0;
}

vd_connection *vd_connect(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    const char *path = getenv("VOS_DISPLAY");
    if (path && *path) {
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    } else if (getuid() == 0) {
        snprintf(addr.sun_path, sizeof(addr.sun_path), "/run/vos-display");
    } else {
        snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/vos-display-%u", (unsigned)getuid());
    }
    vd_connection *c = calloc(1, sizeof(*c));
    if (!c) {
        return NULL;
    }
    c->next_id = 2;
    c->fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (c->fd < 0 || connect(c->fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        int saved = errno;
        if (c->fd >= 0) {
            close(c->fd);
        }
        free(c);
        errno = saved;
        return NULL;
    }
    int32_t version = VERSION;
    if (simple(c, DISPLAY, HELLO, 1, &version) < 0) {
        vd_disconnect(c);
        return NULL;
    }
    while (c->width == 0) {
        if (read_message(c) < 0) {
            int saved = errno;
            vd_disconnect(c);
            errno = saved;
            return NULL;
        }
    }
    return c;
}

void vd_disconnect(vd_connection *c)
{
    if (!c) {
        return;
    }
    while (c->windows) {
        vd_destroy_window(c->windows);
    }
    close(c->fd);
    while (c->count > 0) {
        vd_event *ev = &c->queue[c->head];
        free((char *)ev->mime);
        free((char *)ev->text);
        c->head = (c->head + 1) % c->cap;
        c->count--;
    }
    free(c->owned[0]);
    free(c->owned[1]);
    free(c->queue);
    free(c);
}

int vd_fd(vd_connection *c)
{
    return c->fd;
}

void vd_screen_size(vd_connection *c, int *width, int *height)
{
    *width = c->width;
    *height = c->height;
}

static void release_buffer(vd_window *w)
{
    if (w->buffer_id) {
        simple(w->conn, w->buffer_id, BUFFER_DESTROY, 0, NULL);
        w->buffer_id = 0;
    }
    if (w->shared) {
        munmap(w->shared, (size_t)w->width * (size_t)w->height * 4);
        w->shared = NULL;
    }
    if (w->memfd >= 0) {
        close(w->memfd);
        w->memfd = -1;
    }
}

int vd_resize(vd_window *w, int width, int height)
{
    if (width < 1 || height < 1 || width > 8192 || height > 8192) {
        errno = EINVAL;
        return -1;
    }
    release_buffer(w);
    size_t size = (size_t)width * (size_t)height * 4;
    uint32_t *canvas = calloc((size_t)width * (size_t)height, 4);
    if (!canvas) {
        return -1;
    }
    free(w->canvas);
    w->canvas = canvas;
    w->width = width;
    w->height = height;
    w->memfd = memfd_create("vd-window", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (w->memfd < 0 || ftruncate(w->memfd, (off_t)size) < 0 ||
        fcntl(w->memfd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) < 0) {
        return -1;
    }
    w->shared = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, w->memfd, 0);
    if (w->shared == MAP_FAILED) {
        w->shared = NULL;
        return -1;
    }
    w->buffer_id = w->conn->next_id++;
    struct message m;
    begin(&m, DISPLAY, CREATE_BUFFER);
    put(&m, (int32_t)w->buffer_id);
    put(&m, width);
    put(&m, height);
    put(&m, width * 4);
    put(&m, w->alpha ? ARGB8888 : XRGB8888);
    w->busy = w->waiting = 0;
    w->ndamage = 0;
    return send_message(w->conn, &m, w->memfd);
}

vd_window *vd_create_window(vd_connection *c, int width, int height, const char *title)
{
    vd_window *w = calloc(1, sizeof(*w));
    if (!w) {
        return NULL;
    }
    w->conn = c;
    w->memfd = -1;
    w->id = c->next_id++;
    struct message m;
    begin(&m, DISPLAY, CREATE_WINDOW);
    put(&m, (int32_t)w->id);
    put(&m, width);
    put(&m, height);
    put_text(&m, title ? title : "");
    // The program's name is the app id, which docks match windows by
    struct message app;
    begin(&app, w->id, WINDOW_SET_APP_ID);
    put_text(&app, program_invocation_short_name ? program_invocation_short_name : "");
    if (send_message(c, &m, -1) < 0 || send_message(c, &app, -1) < 0 || vd_resize(w, width, height) < 0) {
        int saved = errno;
        release_buffer(w);
        free(w->canvas);
        free(w);
        errno = saved;
        return NULL;
    }
    w->next = c->windows;
    c->windows = w;
    return w;
}

void vd_destroy_window(vd_window *w)
{
    vd_connection *c = w->conn;
    simple(c, w->id, WINDOW_DESTROY, 0, NULL);
    release_buffer(w);
    for (vd_window **p = &c->windows; *p; p = &(*p)->next) {
        if (*p == w) {
            *p = w->next;
            break;
        }
    }
    // Drop queued events for the window
    for (int i = 0; i < c->count; i++) {
        vd_event *ev = &c->queue[(c->head + i) % c->cap];
        if (ev->window == w) {
            ev->type = 0;
        }
    }
    free(w->canvas);
    free(w);
}

int vd_set_title(vd_window *w, const char *title)
{
    struct message m;
    begin(&m, w->id, WINDOW_SET_TITLE);
    put_text(&m, title ? title : "");
    return send_message(w->conn, &m, -1);
}

int vd_trace(vd_connection *c, int mode, const char *path)
{
    struct message m;
    begin(&m, DISPLAY, TRACE);
    put(&m, mode);
    put_text(&m, path ? path : "");
    return send_message(c, &m, -1);
}

int vd_set_cursor(vd_window *w, int shape)
{
    struct message m;
    begin(&m, w->id, WINDOW_SET_CURSOR);
    put(&m, shape);
    return send_message(w->conn, &m, -1);
}

int vd_set_style(vd_window *w, int flags)
{
    struct message m;
    begin(&m, w->id, WINDOW_SET_STYLE);
    put(&m, flags);
    return send_message(w->conn, &m, -1);
}

int vd_set_drag_regions(vd_window *w, const int *rects, int count)
{
    if (count < 0 || count > DRAG_REGIONS_MAX) {
        return -1;
    }
    struct message m;
    begin(&m, w->id, WINDOW_SET_DRAG_REGIONS);
    put(&m, count);
    for (int i = 0; i < 4 * count; i++) {
        put(&m, rects[i]);
    }
    return send_message(w->conn, &m, -1);
}

int vd_screen_scale(vd_connection *c)
{
    return c->scale > 0 ? c->scale : 1;
}

int vd_set_alpha(vd_window *w, int on)
{
    w->alpha = on != 0;
    return vd_resize(w, w->width, w->height);
}

int vd_set_role(vd_window *w, int role)
{
    int32_t a = role;
    return simple(w->conn, w->id, WINDOW_SET_ROLE, 1, &a);
}

int vd_set_scale(vd_window *w, int scale)
{
    int32_t a = scale;
    return simple(w->conn, w->id, WINDOW_SET_SCALE, 1, &a);
}

int vd_move(vd_window *w, int x, int y)
{
    int32_t a[2] = {x, y};
    return simple(w->conn, w->id, WINDOW_MOVE, 2, a);
}

int vd_set_text_input(vd_window *w, int on, int purpose)
{
    int32_t a[2] = {on != 0, purpose};
    return simple(w->conn, w->id, WINDOW_TEXT_INPUT, 2, a);
}

int vd_set_text_cursor(vd_window *w, int x, int y, int width, int height)
{
    int32_t a[4] = {x, y, width, height};
    return simple(w->conn, w->id, WINDOW_TEXT_CURSOR, 4, a);
}

int vd_set_text_surrounding(vd_window *w, const char *text, int cursor, int anchor)
{
    struct message m;
    begin(&m, w->id, WINDOW_TEXT_SURROUNDING);
    put_text(&m, text ? text : "");
    put(&m, cursor);
    put(&m, anchor);
    return send_message(w->conn, &m, -1);
}

int vd_im_bind(vd_connection *c)
{
    return simple(c, DISPLAY, IM_BIND, 0, NULL);
}

int vd_im_key_done(vd_connection *c, int serial, int handled)
{
    int32_t a[2] = {serial, handled != 0};
    return simple(c, DISPLAY, IM_KEY_DONE, 2, a);
}

int vd_im_preedit(vd_connection *c, int context, const char *text, int cursor_begin, int cursor_end)
{
    struct message m;
    begin(&m, DISPLAY, IM_PREEDIT);
    put(&m, context);
    put_text(&m, text ? text : "");
    put(&m, cursor_begin);
    put(&m, cursor_end);
    return send_message(c, &m, -1);
}

int vd_im_commit(vd_connection *c, int context, const char *text)
{
    struct message m;
    begin(&m, DISPLAY, IM_COMMIT);
    put(&m, context);
    put_text(&m, text ? text : "");
    return send_message(c, &m, -1);
}

int vd_im_status(vd_connection *c, const char *current, const char *sources)
{
    struct message m;
    begin(&m, DISPLAY, IM_STATUS);
    put_text(&m, current ? current : "");
    put_text(&m, sources ? sources : "");
    return send_message(c, &m, -1);
}

int vd_im_delete_surrounding(vd_connection *c, int context, int before, int after)
{
    int32_t a[3] = {context, before, after};
    return simple(c, DISPLAY, IM_DELETE_SURROUNDING, 3, a);
}

int vd_minimize(vd_window *w)
{
    struct message m;
    begin(&m, w->id, WINDOW_MINIMIZE);
    return send_message(w->conn, &m, -1);
}

uint32_t *vd_pixels(vd_window *w)
{
    return w->canvas;
}

int vd_width(vd_window *w)
{
    return w->width;
}

int vd_height(vd_window *w)
{
    return w->height;
}

void vd_damage(vd_window *w, int x, int y, int width, int height)
{
    if (w->ndamage == MAX_DAMAGE) {
        w->ndamage = 1;
        x = y = 0;
        width = w->width;
        height = w->height;
    }
    int *d = w->damage[w->ndamage++];
    d[0] = x;
    d[1] = y;
    d[2] = width;
    d[3] = height;
}

int vd_present(vd_window *w)
{
    vd_connection *c = w->conn;
    if (w->busy) {
        w->waiting = 1;
        return 0;
    }
    w->waiting = 0;
    if (w->ndamage == 0) {
        vd_damage(w, 0, 0, w->width, w->height);
    }
    for (int i = 0; i < w->ndamage; i++) {
        int *d = w->damage[i];
        int x0 = d[0] < 0 ? 0 : d[0], y0 = d[1] < 0 ? 0 : d[1];
        int x1 = d[0] + d[2] > w->width ? w->width : d[0] + d[2];
        int y1 = d[1] + d[3] > w->height ? w->height : d[1] + d[3];
        for (int y = y0; y < y1 && x1 > x0; y++) {
            memcpy(w->shared + (size_t)y * (size_t)w->width + (size_t)x0,
                   w->canvas + (size_t)y * (size_t)w->width + (size_t)x0, (size_t)(x1 - x0) * 4);
        }
    }
    int32_t buffer = (int32_t)w->buffer_id;
    if (simple(c, w->id, WINDOW_ATTACH, 1, &buffer) < 0) {
        return -1;
    }
    for (int i = 0; i < w->ndamage; i++) {
        if (simple(c, w->id, WINDOW_DAMAGE, 4, w->damage[i]) < 0) {
            return -1;
        }
    }
    w->ndamage = 0;
    if (!w->frame_id) {
        w->frame_id = c->next_id++;
        int32_t id = (int32_t)w->frame_id;
        if (simple(c, w->id, WINDOW_FRAME, 1, &id) < 0) {
            return -1;
        }
    }
    if (simple(c, w->id, WINDOW_COMMIT, 0, NULL) < 0) {
        return -1;
    }
    w->busy = 1;
    return 0;
}

int vd_busy(vd_window *w)
{
    return w->busy || w->waiting;
}

int64_t vd_frame_period_ns(vd_connection *c)
{
    if (!c || c->frame_period_ns <= 0) {
        return 16666667LL;
    }
    return c->frame_period_ns;
}

int64_t vd_next_frame_ns(vd_connection *c)
{
    int64_t now = now_ns();
    if (!c || c->frame_period_ns <= 0) {
        return now + 16666667LL;
    }
    int64_t period = c->frame_period_ns;
    int64_t due = c->frame_due_ns;
    if (due < now) {
        due += ((now - due) / period + 1LL) * period;
    }
    return due;
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int vd_next_event(vd_connection *c, vd_event *ev, int timeout_ms)
{
    int64_t deadline = timeout_ms >= 0 ? now_ms() + timeout_ms : -1;
    free(c->owned[0]);
    free(c->owned[1]);
    c->owned[0] = c->owned[1] = NULL;
    for (;;) {
        while (c->count > 0) {
            *ev = c->queue[c->head];
            c->head = (c->head + 1) % c->cap;
            c->count--;
            if (ev->type != 0) {
                c->owned[0] = (char *)ev->mime;
                c->owned[1] = (char *)ev->text;
                return 1;
            }
            free((char *)ev->mime);
            free((char *)ev->text);
            if (ev->file_fd > 0) {
                close(ev->file_fd);
            }
        }
        if (c->failed) {
            return -1;
        }
        int wait = -1;
        if (deadline >= 0) {
            int64_t left = deadline - now_ms();
            wait = left > 0 ? (int)left : 0;
        }
        struct pollfd p = {c->fd, POLLIN, 0};
        int ready = poll(&p, 1, wait);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (ready == 0) {
            return 0;
        }
        // Messages such as buffer releases produce no event; keep waiting until the deadline
        do {
            if (read_message(c) < 0) {
                return -1;
            }
            p.revents = 0;
        } while (poll(&p, 1, 0) > 0);
    }
}

// A memfd holding n bytes, sealed so the server can trust its size; -1 on failure
static int sealed_memfd(const char *name, const char *bytes, size_t n)
{
    int fd = (int)syscall(SYS_memfd_create, name, MFD_ALLOW_SEALING | MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    for (size_t off = 0; off < n;) {
        ssize_t w = write(fd, bytes + off, n - off);
        if (w <= 0) {
            close(fd);
            return -1;
        }
        off += (size_t)w;
    }
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
    return fd;
}

int vd_start_drag(vd_window *w, int actions, int count, int n, const char *const *mimes,
                  const char *const *data, const int *lengths, int file_fd)
{
    vd_connection *c = w->conn;
    struct message m;
    begin(&m, DISPLAY, START_DRAG);
    int32_t head[7] = {(int32_t)w->id, actions, count, 0, 0, 0, 0};
    for (int i = 0; i < 7; i++) {
        put(&m, head[i]);
    }
    char list[1024] = "";
    for (int i = 0; i < n; i++) {
        if (strlen(list) + strlen(mimes[i]) + 2 >= sizeof(list)) {
            break;
        }
        if (i > 0) {
            strcat(list, "\n");
        }
        strcat(list, mimes[i]);
    }
    put_text(&m, list);
    if (send_message(c, &m, -1) < 0) {
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (lengths[i] < 0 || lengths[i] > MAX_DRAG_DATA) {
            continue;
        }
        begin(&m, DISPLAY, DRAG_SET_DATA);
        put_text(&m, mimes[i]);
        put(&m, lengths[i]);
        int fd = lengths[i] > 0 ? sealed_memfd("drag-data", data[i], (size_t)lengths[i]) : -1;
        if (lengths[i] > 0 && fd < 0) {
            return -1;
        }
        int extra = strcmp(mimes[i], "text/uri-list") == 0 ? file_fd : -1;
        int r = send_message2(c, &m, fd, extra);
        if (fd >= 0) {
            close(fd);
        }
        if (r < 0) {
            return -1;
        }
    }
    return 0;
}

int vd_drag_accept(vd_window *w, const char *mime, int action)
{
    struct message m;
    begin(&m, DISPLAY, DRAG_ACCEPT);
    put(&m, (int32_t)w->id);
    put(&m, action);
    put_text(&m, mime ? mime : "");
    return send_message(w->conn, &m, -1);
}

int vd_drag_finish(vd_window *w, int accepted)
{
    int32_t args[2] = {(int32_t)w->id, accepted ? 1 : 0};
    return simple(w->conn, DISPLAY, DRAG_FINISH, 2, args);
}

int vd_realtime(int priority)
{
    // musl's sched_setscheduler() always fails with ENOSYS, so make the system call directly
    struct sched_param sp = {.sched_priority = priority};
    return syscall(SYS_sched_setscheduler, 0, SCHED_RR, &sp) == 0 ? 0 : -1;
}

int vd_peer_pid(int fd)
{
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len < sizeof(cred)) {
        return 0;
    }
    return (int)cred.pid;
}

int vd_peer_uid(int fd)
{
    // The user of the process at the other end of a Unix socket, for the window server's sessions
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len < sizeof(cred)) {
        return -1;
    }
    return (int)cred.uid;
}
