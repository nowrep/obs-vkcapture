/*
OBS Linux Vulkan/OpenGL game capture
Copyright (C) 2021 David Rosca <nowrep@gmail.com>

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include "capture.h"
#include "utils.h"

#include <stdio.h>
#include <string.h>

#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include <libgen.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/un.h>
#include <sys/socket.h>

typedef uint32_t vkcap_xcb_window_t;
typedef uint32_t vkcap_xcb_atom_t;
typedef struct xcb_connection_t vkcap_xcb_connection_t;

typedef struct {
    unsigned int sequence;
} vkcap_xcb_cookie_t;

typedef struct {
    uint8_t response_type;
    uint8_t pad0;
    uint16_t sequence;
    uint32_t length;
    vkcap_xcb_atom_t atom;
} vkcap_xcb_intern_atom_reply_t;

typedef struct {
    uint8_t response_type;
    uint8_t format;
    uint16_t sequence;
    uint32_t length;
    vkcap_xcb_atom_t type;
    uint32_t bytes_after;
    uint32_t value_len;
    uint8_t pad0[12];
} vkcap_xcb_get_property_reply_t;

typedef struct {
    uint8_t response_type;
    uint8_t pad0;
    uint16_t sequence;
    uint32_t length;
    vkcap_xcb_window_t root;
    vkcap_xcb_window_t parent;
    uint16_t children_len;
    uint8_t pad1[14];
} vkcap_xcb_query_tree_reply_t;

typedef struct {
    uint8_t response_type;
    uint8_t error_code;
    uint16_t sequence;
    uint32_t resource_id;
    uint16_t minor_code;
    uint8_t major_code;
    uint8_t pad0;
    uint32_t pad[5];
    uint32_t full_sequence;
} vkcap_xcb_generic_error_t;

#define VKCAP_XCB_ATOM_WM_NAME 39
#define VKCAP_XCB_GET_PROPERTY_TYPE_ANY 0

struct xcb_title_api {
    void *lib;
    vkcap_xcb_connection_t *(*connect)(const char *displayname, int *screenp);
    int (*connection_has_error)(vkcap_xcb_connection_t *c);
    void (*disconnect)(vkcap_xcb_connection_t *c);
    vkcap_xcb_cookie_t (*intern_atom)(vkcap_xcb_connection_t *c, uint8_t only_if_exists,
            uint16_t name_len, const char *name);
    vkcap_xcb_intern_atom_reply_t *(*intern_atom_reply)(vkcap_xcb_connection_t *c,
            vkcap_xcb_cookie_t cookie, vkcap_xcb_generic_error_t **e);
    vkcap_xcb_cookie_t (*get_property)(vkcap_xcb_connection_t *c, uint8_t _delete,
            vkcap_xcb_window_t window, vkcap_xcb_atom_t property, vkcap_xcb_atom_t type,
            uint32_t long_offset, uint32_t long_length);
    vkcap_xcb_get_property_reply_t *(*get_property_reply)(vkcap_xcb_connection_t *c,
            vkcap_xcb_cookie_t cookie, vkcap_xcb_generic_error_t **e);
    void *(*get_property_value)(const vkcap_xcb_get_property_reply_t *r);
    int (*get_property_value_length)(const vkcap_xcb_get_property_reply_t *r);
    vkcap_xcb_cookie_t (*query_tree)(vkcap_xcb_connection_t *c, vkcap_xcb_window_t window);
    vkcap_xcb_query_tree_reply_t *(*query_tree_reply)(vkcap_xcb_connection_t *c,
            vkcap_xcb_cookie_t cookie, vkcap_xcb_generic_error_t **e);
};

static _Atomic uint32_t x11_winid_atomic = 0;

static struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    bool cond_init;
    pthread_t thread;
    bool started;
    bool quit;
    uint32_t winid;
    char title[256];
    uint64_t seq;
} title_state = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
};

static struct {
    int connfd;
    bool accepted;
    bool capturing;
    bool no_modifiers;
    bool linear;
    bool map_host;
    bool need_reinit;
    uint8_t device_uuid[16];
    uint64_t sent_title_seq;
} data;

static bool load_xcb_api(struct xcb_title_api *api)
{
    memset(api, 0, sizeof(*api));
    api->lib = dlopen("libxcb.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!api->lib) {
        return false;
    }

    api->connect = dlsym(api->lib, "xcb_connect");
    api->connection_has_error = dlsym(api->lib, "xcb_connection_has_error");
    api->disconnect = dlsym(api->lib, "xcb_disconnect");
    api->intern_atom = dlsym(api->lib, "xcb_intern_atom");
    api->intern_atom_reply = dlsym(api->lib, "xcb_intern_atom_reply");
    api->get_property = dlsym(api->lib, "xcb_get_property");
    api->get_property_reply = dlsym(api->lib, "xcb_get_property_reply");
    api->get_property_value = dlsym(api->lib, "xcb_get_property_value");
    api->get_property_value_length = dlsym(api->lib, "xcb_get_property_value_length");
    api->query_tree = dlsym(api->lib, "xcb_query_tree");
    api->query_tree_reply = dlsym(api->lib, "xcb_query_tree_reply");

    if (!api->connect || !api->connection_has_error || !api->disconnect ||
        !api->intern_atom || !api->intern_atom_reply || !api->get_property ||
        !api->get_property_reply || !api->get_property_value ||
        !api->get_property_value_length || !api->query_tree || !api->query_tree_reply) {
        dlclose(api->lib);
        api->lib = NULL;
        return false;
    }
    return true;
}

static bool read_title_prop(const struct xcb_title_api *api, vkcap_xcb_connection_t *conn,
        vkcap_xcb_window_t win, vkcap_xcb_atom_t prop, char *out, size_t out_size)
{
    vkcap_xcb_cookie_t cookie = api->get_property(
        conn, 0, win, prop, VKCAP_XCB_GET_PROPERTY_TYPE_ANY, 0, (uint32_t)(out_size / 4));
    vkcap_xcb_generic_error_t *err = NULL;
    vkcap_xcb_get_property_reply_t *reply = api->get_property_reply(conn, cookie, &err);
    if (err) {
        free(err);
    }
    if (!reply) {
        return false;
    }

    bool ok = false;
    if (reply->format == 8) {
        int len = api->get_property_value_length(reply);
        if (len > 0) {
            const char *val = (const char *)api->get_property_value(reply);
            size_t copy_len = (size_t)len < out_size - 1 ? (size_t)len : out_size - 1;
            memcpy(out, val, copy_len);
            out[copy_len] = '\0';
            ok = true;
        }
    }
    free(reply);
    return ok;
}

static bool query_window_title(const struct xcb_title_api *api, vkcap_xcb_connection_t *conn,
        vkcap_xcb_atom_t net_wm_name_atom, vkcap_xcb_window_t win, char *out, size_t out_size)
{
    vkcap_xcb_window_t cur = win;
    for (int depth = 0; depth < 16 && cur != 0; depth++) {
        if (net_wm_name_atom != 0 &&
            read_title_prop(api, conn, cur, net_wm_name_atom, out, out_size)) {
            return true;
        }
        if (read_title_prop(api, conn, cur, VKCAP_XCB_ATOM_WM_NAME, out, out_size)) {
            return true;
        }

        vkcap_xcb_cookie_t tcookie = api->query_tree(conn, cur);
        vkcap_xcb_generic_error_t *terr = NULL;
        vkcap_xcb_query_tree_reply_t *treply = api->query_tree_reply(conn, tcookie, &terr);
        if (terr) {
            free(terr);
        }
        if (!treply) {
            break;
        }

        vkcap_xcb_window_t parent = treply->parent;
        vkcap_xcb_window_t root = treply->root;
        free(treply);

        if (parent == 0 || parent == root || parent == cur) {
            break;
        }
        cur = parent;
    }
    return false;
}

static void *title_thread_run(void *arg)
{
    (void)arg;
    struct xcb_title_api api;
    if (!load_xcb_api(&api)) {
        return NULL;
    }

    vkcap_xcb_connection_t *conn = NULL;
    vkcap_xcb_atom_t net_wm_name_atom = 0;

    while (true) {
        pthread_mutex_lock(&title_state.mutex);
        if (title_state.quit) {
            pthread_mutex_unlock(&title_state.mutex);
            break;
        }
        uint32_t winid = title_state.winid;
        pthread_mutex_unlock(&title_state.mutex);

        if (winid != 0) {
            if (!conn || api.connection_has_error(conn)) {
                if (conn) {
                    api.disconnect(conn);
                    conn = NULL;
                    net_wm_name_atom = 0;
                }
                conn = api.connect(NULL, NULL);
                if (conn && !api.connection_has_error(conn)) {
                    const char atom_name[] = "_NET_WM_NAME";
                    vkcap_xcb_cookie_t c = api.intern_atom(conn, 0, sizeof(atom_name) - 1, atom_name);
                    vkcap_xcb_generic_error_t *err = NULL;
                    vkcap_xcb_intern_atom_reply_t *r = api.intern_atom_reply(conn, c, &err);
                    if (err) {
                        free(err);
                    }
                    if (r) {
                        net_wm_name_atom = r->atom;
                        free(r);
                    }
                }
            }

            if (conn && !api.connection_has_error(conn)) {
                char new_title[256] = {0};
                if (query_window_title(&api, conn, net_wm_name_atom, winid, new_title, sizeof(new_title))) {
                    pthread_mutex_lock(&title_state.mutex);
                    if (strncmp(title_state.title, new_title, sizeof(title_state.title)) != 0) {
                        memcpy(title_state.title, new_title, sizeof(title_state.title));
                        title_state.title[sizeof(title_state.title) - 1] = '\0';
                        title_state.seq++;
                    }
                    pthread_mutex_unlock(&title_state.mutex);
                }
            }
        }

        pthread_mutex_lock(&title_state.mutex);
        if (title_state.quit) {
            pthread_mutex_unlock(&title_state.mutex);
            break;
        }
        if (title_state.winid == winid) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += 1;
            pthread_cond_timedwait(&title_state.cond, &title_state.mutex, &ts);
        }
        pthread_mutex_unlock(&title_state.mutex);
    }

    if (conn) {
        api.disconnect(conn);
    }
    if (api.lib) {
        dlclose(api.lib);
    }
    return NULL;
}

__attribute__((destructor))
static void capture_fini()
{
    pthread_mutex_lock(&title_state.mutex);
    if (title_state.started) {
        title_state.quit = true;
        pthread_cond_signal(&title_state.cond);
        pthread_mutex_unlock(&title_state.mutex);
        pthread_join(title_state.thread, NULL);
        pthread_mutex_lock(&title_state.mutex);
        title_state.started = false;
    }
    if (title_state.cond_init) {
        pthread_cond_destroy(&title_state.cond);
        title_state.cond_init = false;
    }
    pthread_mutex_unlock(&title_state.mutex);
}

void capture_set_x11_winid(uint32_t winid)
{
    if (!winid || atomic_load_explicit(&x11_winid_atomic, memory_order_relaxed) == winid) {
        return;
    }
    atomic_store_explicit(&x11_winid_atomic, winid, memory_order_relaxed);

    pthread_mutex_lock(&title_state.mutex);
    title_state.winid = winid;
    if (!title_state.started && !title_state.quit) {
        if (!title_state.cond_init) {
            pthread_condattr_t attr;
            if (pthread_condattr_init(&attr) == 0) {
                pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
                if (pthread_cond_init(&title_state.cond, &attr) == 0) {
                    title_state.cond_init = true;
                }
                pthread_condattr_destroy(&attr);
            }
        }
        if (title_state.cond_init &&
            pthread_create(&title_state.thread, NULL, title_thread_run, NULL) == 0) {
            title_state.started = true;
        }
    } else if (title_state.started) {
        pthread_cond_signal(&title_state.cond);
    }
    pthread_mutex_unlock(&title_state.mutex);
}

static bool get_wine_exe(char *buf, size_t bufsize)
{
    FILE *f = fopen("/proc/self/comm", "r");
    if (!f) {
        return false;
    }
    size_t n = fread(buf, sizeof(char), bufsize, f);
    fclose(f);
    if (n < 1) {
        return false;
    }
    buf[n - 1] = '\0';
    return true;
}

static bool get_exe(char *buf, size_t bufsize)
{
    char *custom_name = getenv("OBS_VKCAPTURE_NAME");
    if (custom_name) {
        strncpy(buf, custom_name, bufsize);
        buf[bufsize - 1] = '\0';
        return true;
    }
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, PATH_MAX);
    if (n <= 0) {
        return false;
    }
    exe[n] = '\0';
    strncpy(buf, basename(exe), bufsize);
    buf[bufsize - 1] = '\0';
    if (!strcmp(buf, "wine-preloader") || !strcmp(buf, "wine64-preloader")) {
        return get_wine_exe(buf, bufsize);
    }
    return true;
}

static bool capture_try_connect()
{
    const char sockname[] = "/com/obsproject/vkcapture";

    struct sockaddr_un addr;
    addr.sun_family = PF_LOCAL;
    addr.sun_path[0] = '\0'; // Abstract socket
    memcpy(&addr.sun_path[1], sockname, sizeof(sockname) - 1);

    int sock = socket(PF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int ret = connect(sock, (const struct sockaddr *)&addr, sizeof(addr.sun_family) + sizeof(sockname));
    if (ret == -1) {
        close(sock);
        return false;
    }

    data.connfd = sock;
    data.sent_title_seq = 0;

    struct capture_client_data cd = {0};
    cd.type = CAPTURE_CLIENT_DATA_TYPE;
    get_exe(cd.exe, sizeof(cd.exe));

    struct msghdr msg = {0};
    struct iovec io = {
        .iov_base = &cd,
        .iov_len = CAPTURE_CLIENT_DATA_SIZE,
    };
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    const ssize_t sent = sendmsg(data.connfd, &msg, MSG_NOSIGNAL);
    if (sent < 0) {
        hlog("Socket sendmsg error %s", strerror(errno));
    }

    return true;
}

static void capture_send_title_if_changed()
{
    if (data.connfd < 0) {
        return;
    }

    struct capture_title_data td = {0};
    uint64_t seq = 0;

    pthread_mutex_lock(&title_state.mutex);
    if (title_state.seq == data.sent_title_seq) {
        pthread_mutex_unlock(&title_state.mutex);
        return;
    }
    td.type = CAPTURE_TITLE_DATA_TYPE;
    memcpy(td.title, title_state.title, sizeof(td.title));
    td.title[sizeof(td.title) - 1] = '\0';
    seq = title_state.seq;
    pthread_mutex_unlock(&title_state.mutex);

    struct msghdr msg = {0};
    struct iovec io = {
        .iov_base = &td,
        .iov_len = CAPTURE_TITLE_DATA_SIZE,
    };
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    const ssize_t sent = sendmsg(data.connfd, &msg, MSG_NOSIGNAL);
    if (sent == CAPTURE_TITLE_DATA_SIZE) {
        data.sent_title_seq = seq;
    } else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        hlog("Socket sendmsg title error %s", strerror(errno));
    }
}

void capture_init()
{
    memset(&data, 0, sizeof(data));
    data.connfd = -1;
}

void capture_update_socket()
{
    static int64_t last_check = 0;
    const int64_t now = os_time_get_nano();
    if (now - last_check < 1000000000) {
        return;
    }
    last_check = now;

    if (data.connfd < 0 && !capture_try_connect()) {
        return;
    }

    capture_send_title_if_changed();

    struct capture_control_data control;
    ssize_t n = recv(data.connfd, &control, sizeof(control), 0);
    if (n == sizeof(control)) {
        const bool old_no_modifiers = data.no_modifiers;
        const bool old_linear = data.linear;
        const bool old_map_host = data.map_host;
        data.accepted = control.capturing == 1;
        data.no_modifiers = control.no_modifiers == 1;
        data.linear = control.linear == 1;
        data.map_host = control.map_host == 1;
        memcpy(data.device_uuid, control.device_uuid, 16);
        if (data.capturing && (old_no_modifiers != data.no_modifiers
            || old_linear != data.linear
            || old_map_host != data.map_host)) {
            data.need_reinit = true;
        }
    }
    if (n == -1) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        if (errno != ECONNRESET) {
            hlog("Socket recv error %s", strerror(errno));
        }
    }
    if (n <= 0) {
        close(data.connfd);
        data.connfd = -1;
        data.accepted = false;
        data.sent_title_seq = 0;
    }
}

void capture_init_shtex(
        int width, int height, int format, int strides[4],
        int offsets[4], uint64_t modifier, uint32_t winid,
        bool flip, uint32_t color_space, int nfd, int fds[4])
{
    struct capture_texture_data td = {0};
    td.type = CAPTURE_TEXTURE_DATA_TYPE;
    td.nfd = nfd;
    td.width = width;
    td.height = height;
    td.format = format;
    memcpy(td.strides, strides, sizeof(int) * nfd);
    memcpy(td.offsets, offsets, sizeof(int) * nfd);
    td.modifier = modifier;
    td.winid = winid;
    td.flip = flip;
    td.color_space = color_space;

    struct msghdr msg = {0};

    struct iovec io = {
        .iov_base = &td,
        .iov_len = CAPTURE_TEXTURE_DATA_SIZE,
    };
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    char cmsg_buf[CMSG_SPACE(sizeof(int) * 4)];
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfd);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * nfd);
    memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * nfd);

    const ssize_t sent = sendmsg(data.connfd, &msg, MSG_NOSIGNAL);
    if (sent < 0) {
        hlog("Socket sendmsg error %s", strerror(errno));
    }

    data.capturing = true;
    data.need_reinit = false;
}

void capture_stop()
{
    data.capturing = false;
}

bool capture_should_stop()
{
    return data.capturing && (data.connfd < 0 || !data.accepted || data.need_reinit);
}

bool capture_should_init()
{
    return !data.capturing && data.connfd >= 0 && data.accepted;
}

bool capture_ready()
{
    return data.capturing;
}

bool capture_allocate_no_modifiers()
{
    return data.no_modifiers;
}

bool capture_allocate_linear()
{
    return data.linear;
}

bool capture_allocate_map_host()
{
    return data.map_host;
}

bool capture_compare_device_uuid(uint8_t uuid[16])
{
    return memcmp(data.device_uuid, uuid, 16) == 0;
}
