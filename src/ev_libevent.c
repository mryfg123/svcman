#include "svcman.h"
#include <event2/event.h>
#include <event2/listener.h>

static struct event_base *g_base;
static struct event *g_tick;
static struct evconnlistener *g_listener;
static sv_conn_cb g_conn_cb;
static void *g_conn_ud;
static sv_tick_cb g_tick_cb;
static void *g_tick_ud;
static char g_sock_path[SV_PATHMAX];
static int g_is_abstract;

int ev_init(char *err, size_t errlen)
{
    (void)err;
    (void)errlen;
    signal(SIGPIPE, SIG_IGN);
    g_base = event_base_new();
    if (!g_base) {
        snprintf(err, errlen, "libevent: cannot create event base");
        return -1;
    }
    return 0;
}

static void on_accept(struct evconnlistener *l, evutil_socket_t fd,
                      struct sockaddr *sa, int socklen, void *ud)
{
    (void)l;
    (void)sa;
    (void)socklen;
    (void)ud;
    g_conn_cb((int)fd, g_conn_ud);
}

int ev_add_listener(const struct sockaddr_un *sa, size_t salen, int is_abstract,
                    int sock_perm, const char *sock_group,
                    sv_conn_cb cb, void *ud, char *err, size_t errlen)
{
    g_conn_cb = cb;
    g_conn_ud = ud;
    g_is_abstract = is_abstract;
    if (!is_abstract) {
        snprintf(g_sock_path, sizeof g_sock_path, "%s", sa->sun_path);
        unlink(g_sock_path);
    }
    g_listener = evconnlistener_new_bind(
        g_base, on_accept, NULL,
        LEV_OPT_CLOSE_ON_FREE | LEV_OPT_CLOSE_ON_EXEC | LEV_OPT_REUSEABLE, 64,
        (struct sockaddr *)sa, (int)salen);
    if (!g_listener) {
        snprintf(err, errlen, "bind %s: %s",
                 is_abstract ? "(abstract)" : sa->sun_path,
                 errno_hint(errno));
        return -errno_exitcode(errno);
    }
    if (!is_abstract) {
        char merr[256];
        if (sv_sock_meta(sa->sun_path, sock_perm, sock_group,
                         merr, sizeof merr) != 0)
            fprintf(stderr, "svcman: warning: %s\n", merr);
    }
    return 0;
}

static void on_tick(evutil_socket_t fd, short what, void *arg)
{
    (void)fd;
    (void)what;
    (void)arg;
    if (g_tick_cb)
        g_tick_cb(g_tick_ud);
}

struct sv_watch {
    sv_watch_cb cb;
    void *ud;
};

static void on_watch(int fd, short what, void *arg)
{
    struct sv_watch *w = arg;
    (void)what;
    if (w && w->cb)
        w->cb(fd, w->ud);
}

int ev_add_watch(int fd, sv_watch_cb cb, void *ud)
{
    struct event *ev;
    struct sv_watch *w = xmalloc(sizeof *w);

    w->cb = cb;
    w->ud = ud;
    ev = event_new(g_base, fd, EV_READ | EV_PERSIST, on_watch, w);
    if (!ev) {
        free(w);
        return -1;
    }
    event_add(ev, NULL);
    return 0;
}

int ev_add_tick(long ms, sv_tick_cb cb, void *ud)
{
    struct timeval tv;

    g_tick_cb = cb;
    g_tick_ud = ud;
    g_tick = event_new(g_base, -1, EV_PERSIST, on_tick, NULL);
    if (!g_tick)
        return -1;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    evtimer_add(g_tick, &tv);
    return 0;
}

int ev_run(void)
{
    return event_base_dispatch(g_base) < 0 ? -1 : 0;
}

void ev_break(void)
{
    if (g_base)
        event_base_loopbreak(g_base);
}

void ev_shutdown(void)
{
    if (g_listener)
        evconnlistener_free(g_listener);
    if (g_tick)
        event_free(g_tick);
    if (g_base)
        event_base_free(g_base);
    g_listener = NULL;
    g_tick = NULL;
    g_base = NULL;
    if (!g_is_abstract && g_sock_path[0])
        unlink(g_sock_path);
}
