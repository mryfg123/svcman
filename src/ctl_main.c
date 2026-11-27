#include "svcman.h"

int sv_is_root = 0;
int sv_foreground = 1;

static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int valid_pid_string(const char *s, int *out)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || end == s || *trim(end) != '\0' || v <= 1 || v > INT_MAX)
        return -1;
    *out = (int)v;
    return 0;
}

/*
 * One request per connection. The first response line carries the status:
 *   OK / OK <pid> / ERROR <code> <msg> / NEED_CONFIRM
 * and the remaining lines are payload.
 */
static int talk(const char *sock_desc, const char *request, int pid_mode)
{
    struct sockaddr_un sa;
    size_t salen;
    int is_abstract, fd, rc;
    char err[128];
    char *resp;
    size_t used = 0;
    ssize_t n;
    char *first, *rest, *nl;

    if (sock_parse(sock_desc, &sa, &salen, &is_abstract, err, sizeof err) != 0) {
        fprintf(stderr, "svcmanctl: %s\n", err);
        return SV_EX_CONFIG;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "svcmanctl: socket: %s\n", strerror(errno));
        return SV_EX_USAGE;
    }
    if (connect(fd, (struct sockaddr *)&sa, salen) != 0) {
        fprintf(stderr, "daemon not running (socket: %s)\n", sock_desc);
        close(fd);
        return SV_EX_NO_DAEMON;
    }
    if (write_all(fd, request, strlen(request)) != 0) {
        fprintf(stderr, "svcmanctl: write: %s\n", strerror(errno));
        close(fd);
        return SV_EX_USAGE;
    }

    resp = xmalloc(65536);
    while (used < 65535) {
        n = read(fd, resp + used, 65535 - used);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        used += (size_t)n;
    }
    close(fd);
    resp[used] = '\0';
    if (used == 0) {
        fprintf(stderr, "bad response: empty\n");
        free(resp);
        return SV_EX_CONFIG;
    }

    nl = strchr(resp, '\n');
    if (!nl) {
        first = resp;
        rest = resp + strlen(resp);
    } else {
        *nl = '\0';
        first = resp;
        rest = nl + 1;
    }

    if (strncmp(first, "OK", 2) == 0 && (first[2] == '\0' || first[2] == ' ')) {
        if (pid_mode) {
            char *p = first + 2;
            int pid;
            while (*p == ' ')
                p++;
            if (valid_pid_string(p, &pid) != 0) {
                fprintf(stderr, "bad response: %s\n", first);
                free(resp);
                return SV_EX_CONFIG;
            }
            printf("%d\n", pid);
        } else {
            fputs(rest, stdout);
        }
        free(resp);
        return SV_EX_OK;
    }
    if (strncmp(first, "ERROR ", 6) == 0) {
        int code = atoi(first + 6);
        char *msg = strchr(first + 6, ' ');
        fprintf(stderr, "%s\n", msg ? trim(msg + 1) : first + 6);
        fputs(rest, stderr);
        free(resp);
        return code > 0 ? code : SV_EX_CONFIG;
    }
    if (strcmp(first, "NEED_CONFIRM") == 0) {
        fputs(rest, stderr);
        free(resp);
        return SV_EX_CANCEL;
    }
    fprintf(stderr, "bad response: %s\n", first);
    free(resp);
    return SV_EX_CONFIG;
}

static int notify_reload(const char *desc)
{
    char req[] = "reload\n";
    int fd;
    struct sockaddr_un sa;
    size_t salen;
    int is_abstract;
    char err[128];

    if (sock_parse(desc, &sa, &salen, &is_abstract, err, sizeof err) != 0)
        return -1;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    if (connect(fd, (struct sockaddr *)&sa, salen) != 0) {
        close(fd);
        return -1;      /* daemon not running: nothing to refresh */
    }
    write_all(fd, req, sizeof req - 1);
    close(fd);
    return 0;
}

static int ask_yes(void)
{
    char line[64];
    char *t;

    fprintf(stderr, "type y to confirm, anything else cancels: ");
    fflush(stderr);
    if (!fgets(line, sizeof line, stdin))
        return 0;
    t = trim(line);
    return *t == 'y' || *t == 'Y';
}

static void usage(void)
{
    fprintf(stderr,
        "usage: svcmanctl [--config FILE] [--socket DESC] [-y] <command> [args]\n"
        "commands:\n"
        "  status [name]   start <name>   stop <name>   restart <name>\n"
        "  pid [name]      reread         update         reload\n"
        "  enable <name>   disable <name> is-enabled <name>   ping   shutdown\n");
}

int main(int argc, char **argv)
{
    const char *conf = SV_CONF_PATH;
    const char *sock_opt = NULL;
    const char *sock_desc = NULL;
    const char *cmd = NULL;
    int cmd_index = 0;
    int assume_yes = 0;
    int i, rc;
    char err[256];
    cfg *c = NULL;

    signal(SIGPIPE, SIG_IGN);
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
            conf = argv[++i];
        else if (strncmp(argv[i], "--config=", 9) == 0)
            conf = argv[i] + 9;
        else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc)
            sock_opt = argv[++i];
        else if (strncmp(argv[i], "--socket=", 9) == 0)
            sock_opt = argv[i] + 9;
        else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--yes") == 0)
            assume_yes = 1;
        else if (strcmp(argv[i], "--non-root") == 0)
            ;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (!cmd) {
            cmd = argv[i];
            cmd_index = i;
        } else {
            /* remaining non-option words are command arguments */
        }
    }
    if (!cmd || strcmp(cmd, "help") == 0) {
        usage();
        return cmd ? 0 : SV_EX_USAGE;
    }

    /* socket resolution: --socket > SVCMAN_SOCK > conf [svcman] > default */
    {
        cfg light;
        int loaded = 0;

        rc = cfg_load_light(&light, conf, err, sizeof err);
        if (rc == 0)
            loaded = 1;
        else if (rc == -1) {
            fprintf(stderr, "svcmanctl: %s\n", err);
            return SV_EX_CONFIG;
        }
        if (sock_opt)
            sock_desc = sock_opt;
        else if ((sock_desc = getenv("SVCMAN_SOCK")) && *sock_desc)
            ;
        else if (loaded)
            sock_desc = light.sockfile;
        else
            sock_desc = SV_DEFAULT_SOCK;
    }

    /* enable / disable / is-enabled work on the filesystem, not the daemon */
    if (strcmp(cmd, "enable") == 0 || strcmp(cmd, "disable") == 0 ||
        strcmp(cmd, "is-enabled") == 0) {
        char out[2048] = "", err2[512], warn[2048] = "";
        const char *name = argv[argc - 1];
        char link[SV_PATHMAX];
        struct stat st;

        c = xmalloc(sizeof *c);
        if (cfg_load_full(c, conf, err2, sizeof err2) != 0) {
            fprintf(stderr, "svcmanctl: %s\n", err2);
            return SV_EX_CONFIG;
        }
        if (strcmp(cmd, "is-enabled") == 0) {
            program *p = cfg_find(c, name);
            int on = 0;
            if (!p) {
                fprintf(stderr, "unknown program: %s\n", name);
                return SV_EX_CONFIG;
            }
            if (p->is_static) {
                puts("enabled");
                return SV_EX_OK;
            }
            if (path_join(link, sizeof link, c->enable_dir, name) != 0 ||
                strlen(link) + 4 >= sizeof link) {
                fprintf(stderr, "svcmanctl: path too long\n");
                return SV_EX_CONFIG;
            }
            strcat(link, ".ini");
            on = (lstat(link, &st) == 0 &&
                  (S_ISLNK(st.st_mode) || S_ISREG(st.st_mode)));
            puts(on ? "enabled" : "disabled");
            return on ? SV_EX_OK : 1;
        }
        if (strcmp(cmd, "enable") == 0) {
            rc = cmd_enable(c, name, out, sizeof out, err2, sizeof err2);
            if (rc != 0) {
                fprintf(stderr, "%s\n", err2);
                return rc;
            }
            fputs(out, stdout);
            notify_reload(sock_desc);
            return SV_EX_OK;
        }
        {
            int count = cmd_disable_warn(c, name, warn, sizeof warn);
            if (count > 0) {
                fprintf(stderr, "warning: %s is required by enabled service(s):\n%s",
                        name, warn);
                fprintf(stderr, "these services will not start after disable.\n");
                if (!assume_yes && !ask_yes()) {
                    fprintf(stderr, "canceled\n");
                    return SV_EX_CANCEL;
                }
            }
            rc = cmd_disable(c, name, out, sizeof out, err2, sizeof err2);
            if (rc != SV_EX_OK) {
                fprintf(stderr, "%s\n", err2);
                return rc;
            }
            fputs(out, stdout);
            notify_reload(sock_desc);
            return SV_EX_OK;
        }
    }

    {
        char request[1024];
        int pid_mode = (strcmp(cmd, "pid") == 0);
        size_t used = 0;

        used += (size_t)snprintf(request, sizeof request, "%s", cmd);
        for (i = cmd_index + 1; i < argc; i++) {
            if (argv[i][0] == '-')
                continue;
            if (used >= sizeof request - 1)
                break;
            used += (size_t)snprintf(request + used, sizeof request - used,
                                     " %s", argv[i]);
        }
        snprintf(request + used, sizeof request - used, "\n");
        return talk(sock_desc, request, pid_mode);
    }
}
