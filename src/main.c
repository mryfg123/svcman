#include "svcman.h"

static cfg g_cfg;
static volatile sig_atomic_t g_quit;
static int g_sock_abstract;
static int g_pidfd = -1;
static char g_sock_path[SV_PATHMAX];

int sv_is_root = 0;
int sv_foreground = 1;

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

static void on_tick(void *ud)
{
    (void)ud;
    if (g_quit || sv_shutdown_request) {
        sv_runtime_active = 0;
        ev_break();
        return;
    }
    proc_poll(&g_cfg);
    proc_drain(&g_cfg);
    sv_log_tick(&g_cfg);
}

static void write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        buf += n;
        len -= (size_t)n;
    }
}

static void inject_provider_env(program *p, const char *address)
{
    char item[SV_PATHMAX];
    size_t have = strlen(p->environment);

    snprintf(item, sizeof item, "%sDBUS_SYSTEM_BUS_ADDRESS=%s",
             have ? "," : "", address);
    if (have + strlen(item) + 1 < sizeof p->environment)
        snprintf(p->environment + have, sizeof p->environment - have,
                 "%s", item);
}

static void dbus_watch(int fd, void *ud)
{
    (void)fd;
    (void)ud;
    sv_dbus_dispatch();
}

/*
 * Take over the bus when nothing answers: if the configuration carries a
 * program named dbus-system (or dbus), start it, wait for the socket, retry.
 * The wait is bounded on purpose; a stuck provider must not hang start-up.
 */
static program *provider_program(cfg *c)
{
    program *p = NULL;

    if (strcasecmp(c->dbus_provider, "none") == 0)
        return NULL;
    if (strcasecmp(c->dbus_provider, "auto") == 0 ||
        strcasecmp(c->dbus_provider, "dbus-system") == 0)
        p = cfg_find(c, "dbus-system");
    if (!p && (strcasecmp(c->dbus_provider, "auto") == 0 ||
               strcasecmp(c->dbus_provider, "dbus") == 0))
        p = cfg_find(c, "dbus");
    if (p && !p->enabled)
        return NULL;
    return p;
}

static int dbus_phase(cfg *c)
{
    char err[512];
    program *p;
    int waited_ms = 0;
    int limit_ms = c->dbus_provider_wait * 1000;

    sv_dbus_set_takeover(0);
    if (!c->dbus_on)
        return 0;
    if (sv_dbus_start(c, err, sizeof err) == 0)
        return 0;

    p = provider_program(c);
    if (!p) {
        dlog(c, T("cannot attach to D-Bus: %s"), err);
        return -1;
    }

    sv_dbus_set_takeover(1);
    dlog(c, T("bus unavailable, starting '%s' to take it over"), p->name);
    if (c->dbus_address[0])
        inject_provider_env(p, c->dbus_address);
    {
        char serr[256];
        if (proc_start(c, p, serr, sizeof serr) != 0) {
            dlog(c, T("cannot start '%s': %s"), p->name, serr);
            return -1;
        }
    }
    while (waited_ms < limit_ms) {
        usleep(50 * 1000);
        waited_ms += 50;
        proc_poll(c);
        if (p->state == ST_FATAL)
            break;
        if (sv_dbus_start(c, err, sizeof err) == 0)
            return 0;
    }
    dlog(c, T("gave up taking over the bus: %s"), err);
    return -1;
}

static void on_conn(int fd, void *ud)
{
    char line[1024];
    char *resp;
    size_t got = 0;
    ssize_t n;

    (void)ud;
    if (!sv_peer_allowed(&g_cfg, fd)) {
        static time_t last;
        static int denied;
        time_t now = time(NULL);

        denied++;
        if (denied == 1 || now - last >= 60) {
            dlog(&g_cfg, T("refused %d connection(s) from other uids"),
                 denied);
            last = now;
            denied = 0;
        }
        close(fd);
        return;
    }
    {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0)
            fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    }
    while (got < sizeof line - 1) {
        n = read(fd, line + got, sizeof line - 1 - got);
        if (n <= 0)
            break;
        got += (size_t)n;
        if (memchr(line, '\n', got))
            break;
    }
    if (got == 0) {
        close(fd);
        return;
    }
    line[got] = '\0';
    {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        if (nl) {
            while (nl > line && (nl[-1] == '\r'))
                *--nl = '\0';
        }
    }
    resp = xmalloc(16384);
    ctl_dispatch(&g_cfg, line, resp, 16384);
    write_all(fd, resp, strlen(resp));
    free(resp);
    close(fd);
}

static int lock_pidfile(cfg *c)
{
    char buf[64];
    int fd, len;

    fd = open(c->pidfile, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, T("svcman: pidfile %s: %s\n"), c->pidfile,
                errno_hint(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            memset(buf, 0, sizeof buf);
            len = (int)read(fd, buf, sizeof buf - 1);
            fprintf(stderr, T("svcman: already running, pid=%s\n"),
                    len > 0 ? trim(buf) : "?");
        } else {
            fprintf(stderr, T("svcman: flock %s: %s\n"), c->pidfile,
                    errno_hint(errno));
        }
        close(fd);
        return -1;
    }
    snprintf(buf, sizeof buf, "%d\n", (int)getpid());
    if (ftruncate(fd, 0) != 0 ||
        write(fd, buf, strlen(buf)) < 0) {
        fprintf(stderr, T("svcman: cannot write pidfile %s\n"), c->pidfile);
        close(fd);
        return -1;
    }
    g_pidfd = fd;
    return 0;
}

static int apply_rlimits(cfg *c)
{
    struct rlimit rl;

    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && c->minfds > 0 &&
        (long)rl.rlim_cur < c->minfds) {
        rl.rlim_cur = (rlim_t)c->minfds;
        if (rl.rlim_max < rl.rlim_cur)
            rl.rlim_max = rl.rlim_cur;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
            dlog(c, T("warning: cannot raise RLIMIT_NOFILE: %s"), errno_hint(errno));
    }
    if (getrlimit(RLIMIT_NPROC, &rl) == 0 && c->minprocs > 0 &&
        (long)rl.rlim_cur < c->minprocs) {
        rl.rlim_cur = (rlim_t)c->minprocs;
        if (rl.rlim_max < rl.rlim_cur)
            rl.rlim_max = rl.rlim_cur;
        if (setrlimit(RLIMIT_NPROC, &rl) != 0)
            dlog(c, T("warning: cannot raise RLIMIT_NPROC: %s"), errno_hint(errno));
    }
    return 0;
}

static int daemonize(void)
{
    pid_t pid;
    int fd;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid > 0)
        _exit(0);
    if (setsid() < 0)
        return -1;
    pid = fork();
    if (pid < 0)
        return -1;
    if (pid > 0)
        _exit(0);
    if (chdir("/") != 0) {
        /* not fatal: relative paths are already resolved */
    }
    fd = open("/dev/null", O_RDWR);
    if (fd >= 0) {
        dup2(fd, 0);
        dup2(fd, 1);
        dup2(fd, 2);
        if (fd > 2)
            close(fd);
    }
    sv_foreground = 0;
    return 0;
}

static void usage(FILE *out)
{
    fprintf(out,
        T("usage: svcman [--config FILE] [--socket DESC] [--non-root] [-d] [-h]\n"
          "  --config FILE   main configuration (default %s)\n"
          "  --socket DESC   unix:///path or unix_abstract:name\n"
          "  --non-root      suppress the non-root warning\n"
          "  -d, --daemon    detach and run in the background\n"
          "  -f, --foreground  stay in the foreground (default)\n"),
        SV_CONF_PATH);
}

int main(int argc, char **argv)
{
    const char *conf = SV_CONF_PATH;
    const char *sock_override = NULL;
    int conf_given = 0;
    int non_root_flag = 0, daemon_flag = 0;
    struct stat st;
    int i, rc;
    char err[256];
    struct sockaddr_un sa;
    size_t salen;
    int is_abstract;

    sv_i18n_init(NULL);
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            conf = argv[++i];
            conf_given = 1;
        } else if (strncmp(argv[i], "--config=", 9) == 0) {
            conf = argv[i] + 9;
            conf_given = 1;
        }
        else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc)
            sock_override = argv[++i];
        else if (strncmp(argv[i], "--socket=", 9) == 0)
            sock_override = argv[i] + 9;
        else if (strcmp(argv[i], "--non-root") == 0)
            non_root_flag = 1;
        else if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--daemon") == 0)
            daemon_flag = 1;
        else if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--foreground") == 0)
            daemon_flag = 0;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            return SV_EX_USAGE;
        }
    }

    sv_is_root = (geteuid() == 0);
    sv_foreground = !daemon_flag;
    if (!sv_is_root && !non_root_flag)
        fputs(T("svcman: warning: non-root: 'user' and resource limits "
                "(minfds/minprocs) are ignored (pass --non-root to silence)\n"),
              stderr);

    /* an explicitly named config must exist; the default path may not */
    if (conf_given && stat(conf, &st) != 0) {
        fprintf(stderr, T("svcman: config %s: %s\n"), conf, errno_hint(errno));
        return SV_EX_CONFIG;
    }

    rc = cfg_load_full(&g_cfg, conf, err, sizeof err);
    if (rc != 0) {
        fprintf(stderr, T("svcman: %s\n"), err);
        return SV_EX_CONFIG;
    }
    if (sock_override)
        snprintf(g_cfg.sockfile, sizeof g_cfg.sockfile, "%s", sock_override);
    sv_i18n_init(g_cfg.lang);

    sv_log_init(&g_cfg);

    if (sv_is_root)
        apply_rlimits(&g_cfg);

    if (daemon_flag && daemonize() != 0) {
        fputs(T("svcman: cannot daemonize\n"), stderr);
        return SV_EX_USAGE;
    }

    if (lock_pidfile(&g_cfg) != 0)
        return SV_EX_USAGE;

    if (sock_parse(g_cfg.sockfile, &sa, &salen, &is_abstract, err, sizeof err) != 0) {
        fprintf(stderr, T("svcman: socket: %s\n"), err);
        return SV_EX_CONFIG;
    }
    g_sock_abstract = is_abstract;
    if (!is_abstract)
        snprintf(g_sock_path, sizeof g_sock_path, "%s", sa.sun_path);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    if (ev_init(err, sizeof err) != 0) {
        fprintf(stderr, T("svcman: %s\n"), err);
        return SV_EX_USAGE;
    }
    if (sv_reap_init(&g_cfg, err, sizeof err) != 0) {
        fprintf(stderr, T("svcman: %s\n"), err);
        return SV_EX_USAGE;
    }
    if (dbus_phase(&g_cfg) != 0) {
        unlink(g_cfg.pidfile);
        if (g_pidfd >= 0)
            close(g_pidfd);
        return SV_EX_NO_BUS;
    }
    if (ev_add_listener(&sa, salen, is_abstract, g_cfg.sock_perm,
                        g_cfg.sock_group[0] ? g_cfg.sock_group : NULL,
                        on_conn, NULL, err, sizeof err) != 0) {
        fprintf(stderr, T("svcman: %s\n"), err);
        return errno_exitcode(errno);
    }
    if (sv_reap_fd() >= 0)
        ev_add_watch(sv_reap_fd(), sv_reap_on_event, &g_cfg);
    if (sv_dbus_fd() >= 0)
        ev_add_watch(sv_dbus_fd(), dbus_watch, NULL);
    if (g_cfg.sock_perm & 0022) {
        if (sv_is_root)
            dlog(&g_cfg, T("socket permission %04o lets any local user "
                           "control this daemon, use 0600"), g_cfg.sock_perm);
        else
            dlog(&g_cfg, T("socket permission %04o is wider than needed; "
                           "access is still decided by caller uid (%d) and "
                           "allow list"), g_cfg.sock_perm, (int)getuid());
    }
    ev_add_tick(200, on_tick, NULL);

    dlog(&g_cfg, T("control interface '%s' initialized, listening on %s"),
         "svcman", g_cfg.sockfile);
    if (daemon_flag)
        dlog(&g_cfg, T("daemonizing the svcman process"));
    dlog(&g_cfg, T("svcman %s started with pid %d (%d programs)"),
         SVCMAN_VERSION, (int)getpid(), g_cfg.nprogs);

    graph_start_all_enabled(&g_cfg, NULL, 0);

    sv_runtime_active = 1;
    ev_run();
    sv_runtime_active = 0;

    dlog(&g_cfg, T("received exit request, shutting down"));
    sv_dbus_stop();
    proc_stop_all(&g_cfg);
    proc_drain(&g_cfg);
    proc_reap(&g_cfg);          /* collect anything that exited meanwhile */
    sv_log_close();
    ev_shutdown();
    if (!g_sock_abstract && g_sock_path[0])
        unlink(g_sock_path);
    unlink(g_cfg.pidfile);
    if (g_pidfd >= 0)
        close(g_pidfd);
    return 0;
}
