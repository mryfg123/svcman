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

/* ---- json helpers ---------------------------------------------------- */

static void jerr(int code, const char *cmd, const char *msg)
{
    jsonw w;

    jw_init(&w);
    jw_obj(&w);
    jw_key(&w, "ok");      jw_bool(&w, 0);
    if (cmd && *cmd) {
        jw_key(&w, "command"); jw_str(&w, cmd);
    }
    jw_key(&w, "error");   jw_obj(&w);
    jw_key(&w, "code");    jw_int(&w, (long)code);
    jw_key(&w, "message"); jw_str(&w, msg);
    jw_obj_end(&w);
    jw_obj_end(&w);
    fprintf(stderr, "%s\n", jw_ok(&w) ? jw_cstr(&w) : "{\"ok\":false}");
    jw_free(&w);
}

/* {"ok":true,"command":"start","messages":["started web", ...]} */
static void jmessages(const char *cmd, const char *name, const char *text)
{
    jsonw w;
    const char *p = text;

    jw_init(&w);
    jw_obj(&w);
    jw_key(&w, "ok"); jw_bool(&w, 1);
    jw_key(&w, "command"); jw_str(&w, cmd);
    if (name && *name) {
        jw_key(&w, "program"); jw_str(&w, name);
    }
    jw_key(&w, "messages"); jw_arr(&w);
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0) {
            char *tmp = xmalloc(len + 1);
            memcpy(tmp, p, len);
            tmp[len] = '\0';
            jw_str(&w, trim(tmp));
            free(tmp);
        }
        p = nl ? nl + 1 : NULL;
    }
    jw_arr_end(&w);
    jw_obj_end(&w);
    printf("%s\n", jw_ok(&w) ? jw_cstr(&w) : "{\"ok\":true}");
    jw_free(&w);
}

/*
 * One request per connection. The first response line carries the status:
 *   OK / OK <pid> / ERROR <code> <msg> / NEED_CONFIRM
 * and the remaining lines are payload.
 */
static int talk(const char *sock_desc, const char *request,
                int pid_mode, int json_mode, const char *cmd,
                const char *name)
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
        if (json_mode)
            jerr(SV_EX_CONFIG, cmd, err);
        else
            fprintf(stderr, T("svcmanctl: %s\n"), err);
        return SV_EX_CONFIG;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (json_mode)
            jerr(SV_EX_USAGE, cmd, strerror(errno));
        else
            fprintf(stderr, T("svcmanctl: socket: %s\n"), strerror(errno));
        return SV_EX_USAGE;
    }
    if (connect(fd, (struct sockaddr *)&sa, salen) != 0) {
        if (json_mode) {
            char msg[512];
            snprintf(msg, sizeof msg, T("daemon not running (socket: %s)"),
                     sock_desc);
            jerr(SV_EX_NO_DAEMON, cmd, msg);
        } else {
            fprintf(stderr, T("daemon not running (socket: %s)\n"), sock_desc);
        }
        close(fd);
        return SV_EX_NO_DAEMON;
    }
    if (write_all(fd, request, strlen(request)) != 0) {
        if (json_mode)
            jerr(SV_EX_USAGE, cmd, strerror(errno));
        else
            fprintf(stderr, T("svcmanctl: write: %s\n"), strerror(errno));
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
        if (json_mode)
            jerr(SV_EX_CONFIG, cmd, T("bad response: empty"));
        else
            fprintf(stderr, T("bad response: empty\n"));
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
                if (json_mode)
                    jerr(SV_EX_CONFIG, cmd, T("bad response"));
                else
                    fprintf(stderr, T("bad response: %s\n"), first);
                free(resp);
                return SV_EX_CONFIG;
            }
            if (json_mode) {
                jsonw w;
                jw_init(&w);
                jw_obj(&w);
                jw_key(&w, "ok"); jw_bool(&w, 1);
                jw_key(&w, "command"); jw_str(&w, "pid");
                if (name && *name) {
                    jw_key(&w, "program"); jw_str(&w, name);
                }
                jw_key(&w, "pid"); jw_int(&w, (long)pid);
                jw_obj_end(&w);
                printf("%s\n", jw_ok(&w) ? jw_cstr(&w) : "{\"ok\":true}");
                jw_free(&w);
            } else {
                printf("%d\n", pid);
            }
        } else if (json_mode && strcmp(cmd, "status") == 0) {
            /* the server already produced the JSON document */
            if (rest[0] == '{') {
                fputs(rest, stdout);
                if (rest[0] && rest[strlen(rest) - 1] != '\n')
                    putchar('\n');
            } else
                jerr(SV_EX_CONFIG, cmd, T("malformed json from daemon"));
        } else if (json_mode) {
            jmessages(cmd, name, rest);
        } else {
            fputs(rest, stdout);
        }
        free(resp);
        return SV_EX_OK;
    }
    if (strncmp(first, "ERROR ", 6) == 0) {
        int code = atoi(first + 6);
        char *msg = strchr(first + 6, ' ');
        const char *m = msg ? trim(msg + 1) : first + 6;
        if (json_mode)
            jerr(code > 0 ? code : SV_EX_CONFIG, cmd, m);
        else
            fprintf(stderr, "%s\n", m);
        if (!json_mode)
            fputs(rest, stderr);
        free(resp);
        return code > 0 ? code : SV_EX_CONFIG;
    }
    if (strcmp(first, "NEED_CONFIRM") == 0) {
        if (json_mode)
            jerr(SV_EX_CANCEL, cmd, T("confirmation required, pass -y"));
        else
            fputs(rest, stderr);
        free(resp);
        return SV_EX_CANCEL;
    }
    if (json_mode)
        jerr(SV_EX_CONFIG, cmd, T("bad response from daemon"));
    else
        fprintf(stderr, T("bad response: %s\n"), first);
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

    fprintf(stderr, T("type y to confirm, anything else cancels: "));
    fflush(stderr);
    if (!fgets(line, sizeof line, stdin))
        return 0;
    t = trim(line);
    return *t == 'y' || *t == 'Y';
}

/* disable needs a confirmation when other enabled services depend on it */
static void jconfirm_needed(const char *name, const char *warn)
{
    jsonw w;
    const char *p = warn;

    jw_init(&w);
    jw_obj(&w);
    jw_key(&w, "ok"); jw_bool(&w, 0);
    jw_key(&w, "command"); jw_str(&w, "disable");
    jw_key(&w, "program"); jw_str(&w, name);
    jw_key(&w, "error"); jw_obj(&w);
    jw_key(&w, "code"); jw_int(&w, SV_EX_CANCEL);
    jw_key(&w, "message"); jw_str(&w, T("confirmation required, pass -y"));
    jw_obj_end(&w);
    jw_key(&w, "required_by"); jw_arr(&w);
    while (p && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > 0) {
            char *tmp = xmalloc(len + 1);
            memcpy(tmp, p, len);
            tmp[len] = '\0';
            jw_str(&w, trim(tmp));
            free(tmp);
        }
        p = nl ? nl + 1 : NULL;
    }
    jw_arr_end(&w);
    jw_obj_end(&w);
    fprintf(stderr, "%s\n", jw_ok(&w) ? jw_cstr(&w) : "{\"ok\":false}");
    jw_free(&w);
}

static void usage(void)
{
    fprintf(stderr,
        T("usage: svcmanctl [--config FILE] [--socket DESC] [-y] [--json] "
        "<command> [args]\n"
        "commands:\n"
        "  status [name]   start <name>   stop <name>   restart <name>\n"
        "  pid [name]      reread         update         reload\n"
        "  enable <name>   disable <name> is-enabled <name>   ping   shutdown\n"
        "  logcat [-d] [-f] [-b TAG] [-t FROM,TO] [-n N] [--json] [--status]\n"
        "  logd-status\n"));
}

int main(int argc, char **argv)
{
    const char *conf = SV_CONF_PATH;
    const char *sock_opt = NULL;
    const char *sock_desc = NULL;
    const char *log_sock_opt = NULL;
    const char *log_desc = NULL;
    const char *cmd = NULL;
    const char *name = NULL;
    char *args[16];
    int nargs = 0;
    int json_mode = 0;
    int assume_yes = 0;
    int in_args = 0;

    sv_i18n_init(NULL);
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
        else if (strcmp(argv[i], "--log-socket") == 0 && i + 1 < argc)
            log_sock_opt = argv[++i];
        else if (strncmp(argv[i], "--log-socket=", 13) == 0)
            log_sock_opt = argv[i] + 13;
        else if (strcmp(argv[i], "-y") == 0 || strcmp(argv[i], "--yes") == 0)
            assume_yes = 1;
        else if (strcmp(argv[i], "--json") == 0)
            json_mode = 1;
        else if (strcmp(argv[i], "--non-root") == 0)
            ;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else if (!cmd) {
            cmd = argv[i];
            in_args = 1;
        } else if (in_args && nargs < 16) {
            args[nargs++] = argv[i];
        }
    }
    if (nargs > 0)
        name = args[0];
    if (json_mode && cmd && strcmp(cmd, "logcat") == 0 && nargs < 16)
        args[nargs++] = "--json";

    if (!cmd || strcmp(cmd, "help") == 0) {
        usage();
        return cmd ? 0 : SV_EX_USAGE;
    }

    /* socket resolution: --socket > SVCMAN_SOCK > conf [svcman] > default */
    {
        cfg light;
        int loaded = 0;

        rc = cfg_load_light(&light, conf, err, sizeof err);
        if (rc == 0) {
            sv_i18n_init(light.lang);
            loaded = 1;
        }
        else if (rc == -1) {
            if (json_mode)
                jerr(SV_EX_CONFIG, cmd, err);
            else
                fprintf(stderr, T("svcmanctl: %s\n"), err);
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

        if (log_sock_opt)
            log_desc = log_sock_opt;
        else if ((log_desc = getenv("SVCMAN_LOG_SOCK")) && *log_desc)
            ;
        else if (loaded)
            log_desc = light.log_socket;
        else
            log_desc = SV_DEFAULT_LOG_SOCK;
    }

    /* logcat and logd-status talk to svcmanlogd, not to the supervisor */
    if (strcmp(cmd, "logcat") == 0)
        return logcat_run(log_desc, nargs, args);
    if (strcmp(cmd, "logd-status") == 0) {
        char *a[1];

        a[0] = "--status";
        return logcat_run(log_desc, 1, a);
    }

    /* enable / disable / is-enabled work on the filesystem, not the daemon */
    if (strcmp(cmd, "enable") == 0 || strcmp(cmd, "disable") == 0 ||
        strcmp(cmd, "is-enabled") == 0) {
        char out[2048] = "", err2[512], warn[2048] = "";
        char link[SV_PATHMAX];
        struct stat st;
        int d;

        if (!name) {
            if (json_mode)
                jerr(SV_EX_USAGE, cmd, T("missing program name"));
            else
                fprintf(stderr, T("svcmanctl: missing program name\n"));
            return SV_EX_USAGE;
        }
        c = xmalloc(sizeof *c);
        if (cfg_load_full(c, conf, err2, sizeof err2) != 0) {
            if (json_mode)
                jerr(SV_EX_CONFIG, cmd, err2);
            else
                fprintf(stderr, T("svcmanctl: %s\n"), err2);
            return SV_EX_CONFIG;
        }
        if (strcmp(cmd, "is-enabled") == 0) {
            program *p = cfg_find(c, name);
            int on = 0;
            if (!p) {
                char msg[256];
                snprintf(msg, sizeof msg, T("unknown program: %s"), name);
                if (json_mode)
                    jerr(SV_EX_CONFIG, cmd, msg);
                else
                    fprintf(stderr, "%s\n", msg);
                return SV_EX_CONFIG;
            }
            if (p->is_static) {
                on = 1;
            } else if (c->nenable_dirs < 1 ||
                       path_join(link, sizeof link, c->enable_dirs[0], name) != 0 ||
                       strlen(link) + 4 >= sizeof link) {
                if (json_mode)
                    jerr(SV_EX_CONFIG, cmd, T("path too long"));
                else
                    fprintf(stderr, T("svcmanctl: path too long\n"));
                return SV_EX_CONFIG;
            } else {
                strcat(link, ".ini");
                for (d = 0; d < c->nenable_dirs && !on; d++) {
                    if (path_join(link, sizeof link, c->enable_dirs[d], name) != 0)
                        continue;
                    strcat(link, ".ini");
                    on = (lstat(link, &st) == 0 &&
                          (S_ISLNK(st.st_mode) || S_ISREG(st.st_mode)));
                }
            }
            if (json_mode) {
                jsonw w;
                jw_init(&w);
                jw_obj(&w);
                jw_key(&w, "ok"); jw_bool(&w, 1);
                jw_key(&w, "command"); jw_str(&w, "is-enabled");
                jw_key(&w, "program"); jw_str(&w, name);
                jw_key(&w, "enabled"); jw_bool(&w, on);
                jw_obj_end(&w);
                printf("%s\n", jw_ok(&w) ? jw_cstr(&w) : "{\"ok\":true}");
                jw_free(&w);
            } else {
                puts(on ? "enabled" : "disabled");
            }
            return on ? SV_EX_OK : 1;
        }
        if (strcmp(cmd, "enable") == 0) {
            rc = cmd_enable(c, name, out, sizeof out, err2, sizeof err2);
            if (rc != 0) {
                if (json_mode)
                    jerr(rc, cmd, err2);
                else
                    fprintf(stderr, "%s\n", err2);
                return rc;
            }
            if (json_mode)
                jmessages("enable", name, out);
            else
                fputs(out, stdout);
            notify_reload(sock_desc);
            return SV_EX_OK;
        }
        {
            int count = cmd_disable_warn(c, name, warn, sizeof warn);
            if (count > 0) {
                if (json_mode) {
                    if (!assume_yes) {
                        jconfirm_needed(name, warn);
                        return SV_EX_CANCEL;
                    }
                } else {
                    fprintf(stderr,
                            T("warning: %s is required by enabled service(s):\n%s"),
                            name, warn);
                    fprintf(stderr,
                            T("these services will not start after disable.\n"));
                    if (!assume_yes && !ask_yes()) {
                        fprintf(stderr, T("canceled\n"));
                        return SV_EX_CANCEL;
                    }
                }
            }
            rc = cmd_disable(c, name, out, sizeof out, err2, sizeof err2);
            if (rc != SV_EX_OK) {
                if (json_mode)
                    jerr(rc, cmd, err2);
                else
                    fprintf(stderr, "%s\n", err2);
                return rc;
            }
            if (json_mode)
                jmessages("disable", name, out);
            else
                fputs(out, stdout);
            notify_reload(sock_desc);
            return SV_EX_OK;
        }
    }

    {
        char request[1024];
        int pid_mode = (strcmp(cmd, "pid") == 0);
        size_t used = 0;
        int k;

        used += (size_t)snprintf(request, sizeof request, "%s",
                                 (json_mode && strcmp(cmd, "status") == 0)
                                     ? "status-json" : cmd);
        for (k = 0; k < nargs; k++) {
            if (used >= sizeof request - 1)
                break;
            used += (size_t)snprintf(request + used, sizeof request - used,
                                     " %s", args[k]);
        }
        snprintf(request + used, sizeof request - used, "\n");
        return talk(sock_desc, request, pid_mode, json_mode, cmd, name);
    }
}
