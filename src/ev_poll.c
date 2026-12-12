#include "svcman.h"
#include <poll.h>

static int g_listen_fd = -1;
static sv_conn_cb g_conn_cb;
static void *g_conn_ud;
static sv_tick_cb g_tick_cb;
static void *g_tick_ud;
static long g_tick_ms;
static int g_break;
static int g_is_abstract;

#define EV_MAX_WATCH 8
static struct { int fd; sv_watch_cb cb; void *ud; } g_watch[EV_MAX_WATCH];
static int g_nwatch;

int ev_add_watch(int fd, sv_watch_cb cb, void *ud)
{
    int i;

    for (i = 0; i < EV_MAX_WATCH; i++) {
        if (g_watch[i].fd == 0) {
            g_watch[i].fd = fd + 1;      /* 0 means free slot */
            g_watch[i].cb = cb;
            g_watch[i].ud = ud;
            g_nwatch++;
            return 0;
        }
    }
    return -1;
}

int ev_init(char *err, size_t errlen)
{
    (void)err;
    (void)errlen;
    signal(SIGPIPE, SIG_IGN);
    return 0;
}

int ev_add_listener(const struct sockaddr_un *sa, size_t salen, int is_abstract,
                    int sock_perm, const char *sock_group,
                    sv_conn_cb cb, void *ud, char *err, size_t errlen)
{
    int fd;

    g_is_abstract = is_abstract;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(err, errlen, "socket: %s", strerror(errno));
        return -errno_exitcode(errno);
    }
    if (!is_abstract) {
        /* pidfile flock already guarantees we are the only daemon */
        unlink(sa->sun_path);
    }
    if (bind(fd, (const struct sockaddr *)sa, salen) != 0) {
        int e = errno;
        close(fd);
        snprintf(err, errlen, "bind %s: %s",
                 is_abstract ? "(abstract)" : sa->sun_path, errno_hint(e));
        return -errno_exitcode(e);
    }
    if (!is_abstract) {
        char merr[256];
        if (sv_sock_meta(sa->sun_path, sock_perm, sock_group,
                         merr, sizeof merr) != 0)
            fprintf(stderr, "svcman: warning: %s\n", merr);
    }
    if (listen(fd, 64) != 0) {
        int e = errno;
        close(fd);
        snprintf(err, errlen, "listen: %s", strerror(e));
        return -errno_exitcode(e);
    }
    g_listen_fd = fd;
    g_conn_cb = cb;
    g_conn_ud = ud;
    return 0;
}

int ev_add_tick(long ms, sv_tick_cb cb, void *ud)
{
    g_tick_ms = ms;
    g_tick_cb = cb;
    g_tick_ud = ud;
    return 0;
}

int ev_run(void)
{
    while (!g_break) {
        struct pollfd pfd[1 + EV_MAX_WATCH];
        int n = 0, i, rc;

        pfd[n].fd = g_listen_fd;
        pfd[n].events = POLLIN;
        pfd[n].revents = 0;
        n++;
        for (i = 0; i < EV_MAX_WATCH; i++) {
            if (!g_watch[i].fd)
                continue;
            pfd[n].fd = g_watch[i].fd - 1;
            pfd[n].events = POLLIN;
            pfd[n].revents = 0;
            n++;
        }
        rc = poll(pfd, (nfds_t)n, (int)g_tick_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                if (g_tick_cb)
                    g_tick_cb(g_tick_ud);
                continue;
            }
            return -1;
        }
        if (rc > 0 && (pfd[0].revents & POLLIN)) {
            int cfd = accept(g_listen_fd, NULL, NULL);
            if (cfd >= 0) {
                fcntl(cfd, F_SETFD, FD_CLOEXEC);
                g_conn_cb(cfd, g_conn_ud);
            }
        }
        if (rc > 0) {
            int slot = 1;
            for (i = 0; i < EV_MAX_WATCH; i++) {
                if (!g_watch[i].fd)
                    continue;
                if (pfd[slot].revents & (POLLIN | POLLHUP | POLLERR))
                    if (g_watch[i].cb)
                        g_watch[i].cb(g_watch[i].fd - 1, g_watch[i].ud);
                slot++;
            }
        }
        if (g_tick_cb)
            g_tick_cb(g_tick_ud);
    }
    return 0;
}

void ev_break(void)
{
    g_break = 1;
}

void ev_shutdown(void)
{
    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        g_listen_fd = -1;
    }
    (void)g_is_abstract;
}
