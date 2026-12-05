#include "svcman.h"

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, T("out of memory\n"));
        exit(SV_EX_USAGE);
    }
    return p;
}

void *xcalloc(size_t n, size_t m)
{
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) {
        fprintf(stderr, T("out of memory\n"));
        exit(SV_EX_USAGE);
    }
    return p;
}

char *xstrdup(const char *s)
{
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

char *trim(char *s)
{
    char *e;
    while (*s && isspace((unsigned char)*s))
        s++;
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

int copy_trim(char *dst, size_t n, const char *src)
{
    char *copy, *t;
    size_t len;

    if (n == 0)
        return -1;
    copy = xstrdup(src ? src : "");
    t = trim(copy);
    /* strip one layer of matching quotes */
    len = strlen(t);
    if (len >= 2 && ((t[0] == '"' && t[len - 1] == '"') ||
                     (t[0] == '\'' && t[len - 1] == '\''))) {
        t[len - 1] = '\0';
        t++;
    }
    if (strlen(t) >= n) {
        free(copy);
        return -1;
    }
    strcpy(dst, t);
    free(copy);
    return 0;
}

/* 10MB / 4096KB / 512 / 1G */
int parse_bytes(const char *text, long *out)
{
    char buf[64];
    char *end = NULL;
    long long v;
    long long mul = 1;
    size_t len;

    if (!text || copy_trim(buf, sizeof buf, text) != 0)
        return -1;
    if (buf[0] == '\0')
        return -1;
    errno = 0;
    v = strtoll(buf, &end, 10);
    if (errno || end == buf || v < 0)
        return -1;
    while (*end && isspace((unsigned char)*end))
        end++;
    if (*end == '\0' || strcasecmp(end, "b") == 0) {
        mul = 1;
    } else if (strcasecmp(end, "k") == 0 || strcasecmp(end, "kb") == 0) {
        mul = 1024LL;
    } else if (strcasecmp(end, "m") == 0 || strcasecmp(end, "mb") == 0) {
        mul = 1024LL * 1024;
    } else if (strcasecmp(end, "g") == 0 || strcasecmp(end, "gb") == 0) {
        mul = 1024LL * 1024 * 1024;
    } else {
        return -1;
    }
    len = strlen(end);
    if (len > 2)
        return -1;
    if (v > (long long)(LONG_MAX / mul))
        return -1;
    *out = (long)(v * mul);
    return 0;
}

static const struct { const char *name; int sig; } sigtab[] = {
    { "HUP", SIGHUP },   { "INT", SIGINT },   { "QUIT", SIGQUIT },
    { "ILL", SIGILL },   { "TRAP", SIGTRAP }, { "ABRT", SIGABRT },
    { "BUS", SIGBUS },   { "FPE", SIGFPE },   { "KILL", SIGKILL },
    { "USR1", SIGUSR1 }, { "SEGV", SIGSEGV }, { "USR2", SIGUSR2 },
    { "PIPE", SIGPIPE }, { "ALRM", SIGALRM }, { "TERM", SIGTERM },
    { "CHLD", SIGCHLD }, { "CONT", SIGCONT }, { "STOP", SIGSTOP },
    { "TSTP", SIGTSTP }, { "TTIN", SIGTTIN }, { "TTOU", SIGTTOU },
};

int parse_bool(const char *text)
{
    char buf[32];

    if (!text || copy_trim(buf, sizeof buf, text) != 0)
        return -1;
    if (strcasecmp(buf, "yes") == 0 || strcasecmp(buf, "true") == 0 ||
        strcasecmp(buf, "on") == 0 || strcmp(buf, "1") == 0)
        return 1;
    if (strcasecmp(buf, "no") == 0 || strcasecmp(buf, "false") == 0 ||
        strcasecmp(buf, "off") == 0 || strcmp(buf, "0") == 0)
        return 0;
    return -1;
}

int signal_from_name(const char *name)
{
    char buf[32];
    int i;

    if (!name || copy_trim(buf, sizeof buf, name) != 0 || buf[0] == '\0')
        return -1;
    if (buf[0] == 'S' && buf[1] == 'I' && buf[2] == 'G')   /* SIGTERM */
        memmove(buf, buf + 3, strlen(buf + 3) + 1);
    for (i = 0; i < (int)(sizeof sigtab / sizeof sigtab[0]); i++)
        if (strcasecmp(buf, sigtab[i].name) == 0)
            return sigtab[i].sig;
    return -1;
}

const char *signal_name(int sig)
{
    int i;
    for (i = 0; i < (int)(sizeof sigtab / sizeof sigtab[0]); i++)
        if (sigtab[i].sig == sig)
            return sigtab[i].name;
    return "?";
}

/*
 * Split a command line on whitespace, honouring single/double quotes and
 * backslash inside double quotes. argv[] points into the mutated buffer.
 */
int split_args(char *text, char **argv, int max)
{
    int argc = 0;
    char *p = text;

    while (*p) {
        while (*p && isspace((unsigned char)*p))
            p++;
        if (!*p)
            break;
        if (argc >= max - 1)
            return -1;
        argv[argc++] = p;
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            argv[argc - 1] = p;
            while (*p && *p != q) {
                if (q == '"' && *p == '\\' && p[1])
                    p++;
                p++;
            }
            if (!*p)
                return -1;
            *p++ = '\0';
        } else {
            while (*p && !isspace((unsigned char)*p))
                p++;
            if (*p)
                *p++ = '\0';
        }
    }
    argv[argc] = NULL;
    return argc;
}

int path_join(char *dst, size_t n, const char *a, const char *b)
{
    size_t la = strlen(a);
    const char *sep = (la && a[la - 1] == '/') ? "" : "/";

    if (snprintf(dst, n, "%s%s%s", a, sep, b) >= (int)n)
        return -1;
    return 0;
}

const char *errno_hint(int e)
{
    switch (e) {
    case EACCES:
    case EPERM:
        return T("permission denied");
    case EROFS:
        return T("read-only file system");
    case EOPNOTSUPP:
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP:
#endif
    case ENOSYS:
        return T("filesystem does not support symlinks");
    case ENAMETOOLONG:
        return T("path too long");
    case ENOENT:
        return T("no such file or directory");
    case EEXIST:
        return T("already exists");
    case ENOSPC:
        return T("no space left on device");
    default:
        return strerror(e);
    }
}

int errno_exitcode(int e)
{
    switch (e) {
    case EACCES:
    case EPERM:
        return SV_EX_PERM;
    case EROFS:
    case EOPNOTSUPP:
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP:
#endif
    case ENOSYS:
        return SV_EX_FS;
    default:
        return SV_EX_CONFIG;
    }
}

long now_sec(void)
{
    return (long)time(NULL);
}
