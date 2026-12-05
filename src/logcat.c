#include "svcman.h"
#include <fnmatch.h>

/*
 * Client side of "svcmanctl logcat". Talks to svcmanlogd's own socket, not to
 * the supervisor: the supervisor answers one request per connection, log
 * streaming needs a long lived socket with server side filtering.
 */

static int64_t parse_time(const char *s)
{
    char *end;
    long long v;
    struct tm tm;
    time_t t;

    if (!s || !*s)
        return 0;
    if (s[0] == '-') {          /* relative: -5m, -1h, -30s */
        double mul = 1000.0;
        v = strtoll(s + 1, &end, 10);
        if (end == s + 1)
            return 0;
        if (*end == 's' || *end == 'S')
            mul = 1000.0;
        else if (*end == 'm' || *end == 'M')
            mul = 60.0 * 1000.0;
        else if (*end == 'h' || *end == 'H')
            mul = 3600.0 * 1000.0;
        else if (*end == 'd' || *end == 'D')
            mul = 86400.0 * 1000.0;
        else if (*end != '\0')
            return 0;
        return now_ms() - (int64_t)((double)v * mul);
    }
    /* epoch seconds or milliseconds */
    v = strtoll(s, &end, 10);
    if (end != s && *trim(end) == '\0') {
        if (v < 100000000000LL)
            return (int64_t)v * 1000;
        return (int64_t)v;
    }
    if (strptime(s, "%Y-%m-%dT%H:%M:%S", &tm) ||
        strptime(s, "%Y-%m-%d %H:%M:%S", &tm) ||
        strptime(s, "%Y-%m-%dT%H:%M", &tm) ||
        strptime(s, "%Y-%m-%d %H:%M", &tm) ||
        strptime(s, "%Y-%m-%d_%H:%M:%S", &tm) ||
        strptime(s, "%Y-%m-%d_%H:%M", &tm)) {
        t = mktime(&tm);
        if (t != (time_t)-1)
            return (int64_t)t * 1000;
    }
    memset(&tm, 0, sizeof tm);
    tm.tm_isdst = -1;
    if (strptime(s, "%Y-%m-%d", &tm)) {
        t = mktime(&tm);
        if (t != (time_t)-1)
            return (int64_t)t * 1000;
    }
    return 0;
}

static void fmt_stamp(int64_t ms, char *buf, size_t n)
{
    time_t sec = (time_t)(ms / 1000);
    struct tm tm;

    localtime_r(&sec, &tm);
    strftime(buf, n, "%Y-%m-%d %H:%M:%S", &tm);
}

static void print_record(const char *line, int json)
{
    /* "<wall_ms> <level> <pid> <source> <tag>\t<msg>" */
    const char *tab = strchr(line, '\t');
    char hdr[512];
    char stamp[32];
    long long wall = 0;
    int level = 6;
    unsigned pid = 0, source = 0;
    const char *tag = "";
    size_t len;

    if (!tab)
        return;
    len = (size_t)(tab - line);
    if (len >= sizeof hdr)
        len = sizeof hdr - 1;
    memcpy(hdr, line, len);
    hdr[len] = '\0';
    {
        char *p = hdr;
        char *sp;

        wall = strtoll(p, &sp, 10);
        p = sp;
        level = (int)strtol(p, &sp, 10);
        p = sp;
        pid = (unsigned)strtoul(p, &sp, 10);
        p = sp;
        source = (unsigned)strtoul(p, &sp, 10);
        p = sp;
        while (*p == ' ')
            p++;
        tag = p;
    }
    fmt_stamp(wall, stamp, sizeof stamp);
    if (json) {
        jsonw w;

        jw_init(&w);
        jw_obj(&w);
        jw_key(&w, "ts");       jw_str(&w, stamp);
        jw_key(&w, "epoch_ms"); jw_int(&w, wall);
        jw_key(&w, "level");    jw_str(&w, log_level_name(level));
        jw_key(&w, "tag");      jw_str(&w, tag);
        jw_key(&w, "pid");      jw_int(&w, (long)pid);
        jw_key(&w, "source");   jw_str(&w, source == SV_SRC_SYSLOG ? "syslog" : "svcman");
        jw_key(&w, "message");  jw_str(&w, tab + 1);
        jw_obj_end(&w);
        printf("%s\n", jw_ok(&w) ? jw_cstr(&w) : "{}");
        jw_free(&w);
    } else {
        printf("%s %-7s %s[%u]: %s\n", stamp, T(log_level_name(level)), tag,
               pid, tab + 1);
        fflush(stdout);
    }
}

static const char *g_sock_desc;

static int open_logd(void)
{
    struct sockaddr_un sa;
    size_t salen;
    int is_abstract, fd;
    char err[128];

    if (sock_parse(g_sock_desc, &sa, &salen, &is_abstract, err, sizeof err) != 0) {
        fprintf(stderr, T("svcmanctl: %s\n"), err);
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, T("svcmanctl: socket: %s\n"), strerror(errno));
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, salen) != 0) {
        fprintf(stderr, T("logd not running (socket: %s)\n"), g_sock_desc);
        close(fd);
        return -1;
    }
    return fd;
}

int logcat_run(const char *sock_desc, int argc, char **argv)
{
    char req[1024];
    char *line = NULL;
    size_t cap = 0;
    int fd, i, dump = 0, follow = 1, json = 0, status = 0;
    long tail_n = 0;
    const char *pat = "";
    int64_t from = 0, to = 0;
    char **keep = NULL;
    long kept = 0;
    g_sock_desc = sock_desc;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--dump") == 0) {
            dump = 1;
            follow = 0;
        } else if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--follow") == 0) {
            follow = 1;
        } else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
            pat = argv[++i];
        } else if (strncmp(argv[i], "-b", 2) == 0 && argv[i][2]) {
            pat = argv[i] + 2;
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            char *spec = argv[++i];
            char *comma = strchr(spec, ',');

            if (comma) {
                *comma = '\0';
                from = parse_time(trim(spec));
                to = parse_time(trim(comma + 1));
            } else {
                from = parse_time(trim(spec));
            }
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            tail_n = strtol(argv[++i], NULL, 10);
            dump = 1;
            follow = 0;
        } else if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "--status") == 0) {
            status = 1;
        } else {
            fprintf(stderr, T("svcmanctl: logcat: unknown option %s\n"), argv[i]);
            return SV_EX_USAGE;
        }
    }

    fd = open_logd();
    if (fd < 0)
        return SV_EX_NO_DAEMON;

    if (status)
        snprintf(req, sizeof req, "status\n");
    else
        snprintf(req, sizeof req, "%s tag=%s from=%lld to=%lld\n",
                 dump ? "dump" : "follow",
                 pat[0] ? pat : "*", (long long)from, (long long)to);
    if (write(fd, req, strlen(req)) != (ssize_t)strlen(req)) {
        fprintf(stderr, T("svcmanctl: write: %s\n"), strerror(errno));
        close(fd);
        return SV_EX_USAGE;
    }

    if (status) {
        ssize_t got;

        while ((got = read(fd, req, sizeof req - 1)) > 0) {
            req[got] = '\0';
            fputs(req, stdout);
        }
        close(fd);
        return SV_EX_OK;
    }

    if (tail_n > 0) {
        keep = xmalloc(sizeof(char *) * (size_t)tail_n);
        memset(keep, 0, sizeof(char *) * (size_t)tail_n);
    }

    {
        FILE *fp = fdopen(fd, "r");
        char buf[8192];

        if (!fp) {
            close(fd);
            return SV_EX_USAGE;
        }
        while (fgets(buf, sizeof buf, fp)) {
            char *nl = strchr(buf, '\n');

            if (nl)
                *nl = '\0';
            if (strcmp(buf, "END") == 0)
                break;
            if (!strncmp(buf, "ok ", 3)) {
                fputs(buf + 3, stdout);
                putchar('\n');
                break;
            }
            if (keep) {
                if (kept == tail_n) {
                    free(keep[0]);
                    memmove(keep, keep + 1, sizeof(char *) * (size_t)(tail_n - 1));
                    kept--;
                }
                keep[kept++] = strdup(buf);
                continue;
            }
            print_record(buf, json);
        }
        if (keep) {
            long k;
            for (k = 0; k < kept; k++) {
                print_record(keep[k], json);
                free(keep[k]);
            }
            free(keep);
        }
        fclose(fp);
    }
    free(line);
    (void)follow;
    return SV_EX_OK;
}
