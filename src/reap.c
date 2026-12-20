/*
 * Child reaping hooks for the event loop.
 *
 * SIGCHLD only sets a byte on a non-blocking self-pipe (the handler stays
 * async-signal-safe); the event loop watches the read end, drains it and
 * calls proc_reap(), which runs waitpid(-1, WNOHANG) until no child is left.
 *
 * With "subreaper=true" in the [svcman] section, Linux also makes the daemon
 * a child subreaper (PR_SET_CHILD_SUBREAPER): grandchildren whose own parent
 * died (for instance after a service was killed with SIGKILL) are reparented
 * to svcman instead of init, so their exits reach us as SIGCHLD and get
 * reaped here too. Without the option the flag is left alone (init or an
 * ancestor subreaper takes them); direct children are always reaped.
 */
#include "svcman.h"
#include <fcntl.h>
#include <signal.h>
#ifdef __linux__
#include <sys/prctl.h>
#ifndef PR_SET_CHILD_SUBREAPER
#define PR_SET_CHILD_SUBREAPER 36
#endif
#endif

static int g_sigpipe[2] = { -1, -1 };

int sv_reap_fd(void)
{
    return g_sigpipe[0];
}

static void on_sigchld(int sig)
{
    int saved = errno;
    char b = 0;
    ssize_t n;

    (void)sig;
    if (g_sigpipe[1] >= 0) {
        n = write(g_sigpipe[1], &b, 1);   /* pipe is non-blocking: never blocks */
        (void)n;
    }
    errno = saved;
}

/* event-loop callback: one or more SIGCHLD bytes are pending */
void sv_reap_on_event(int fd, void *ud)
{
    char buf[64];
    ssize_t n;

    (void)fd;
    for (;;) {
        n = read(g_sigpipe[0], buf, sizeof buf);
        if (n > 0)
            continue;
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    /* Reap after draining: an exit happening while we are in waitpid()
     * queues another SIGCHLD byte and wakes the loop again. */
    proc_reap((cfg *)ud);
}

int sv_reap_init(cfg *c, char *err, size_t errlen)
{
    struct sigaction sa;
    int i;

    if (g_sigpipe[0] >= 0)
        return 0;
    if (pipe(g_sigpipe) != 0) {
        snprintf(err, errlen, "reap pipe: %s", strerror(errno));
        return -1;
    }
    for (i = 0; i < 2; i++) {
        int fl = fcntl(g_sigpipe[i], F_GETFL, 0);
        if (fl >= 0)
            fcntl(g_sigpipe[i], F_SETFL, fl | O_NONBLOCK);
        fcntl(g_sigpipe[i], F_SETFD, FD_CLOEXEC);
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigchld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &sa, NULL) != 0) {
        snprintf(err, errlen, "sigaction(SIGCHLD): %s", strerror(errno));
        return -1;
    }
#ifdef __linux__
    if (c->subreaper && prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0)
        dlog(c, T("warning: cannot become child subreaper: %s"),
             errno_hint(errno));
#else
    if (c->subreaper)
        dlog(c, T("warning: cannot become child subreaper: %s"),
             "not supported on this platform");
#endif
    return 0;
}