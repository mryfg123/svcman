#include "svcman.h"

/*
 * Size based rotation shared by per-program logs and the daemon's own log.
 * When maxbytes is exceeded, the current file becomes ".1" and older
 * backups shift up:  .1 -> .2 -> ... -> .N (oldest dropped).
 */
static void rotate_path(const char *path, int backups)
{
    char from[SV_PATHMAX], to[SV_PATHMAX];
    int i;

    if (backups > 0) {
        snprintf(to, sizeof to, "%s.%d", path, backups);
        unlink(to);
        for (i = backups - 1; i >= 1; i--) {
            snprintf(from, sizeof from, "%s.%d", path, i);
            snprintf(to, sizeof to, "%s.%d", path, i + 1);
            if (rename(from, to) != 0 && errno != ENOENT) {
                /* keep going: a stale backup should not block new logs */
            }
        }
        snprintf(to, sizeof to, "%s.1", path);
        if (rename(path, to) != 0 && errno != ENOENT)
            (void)!truncate(path, 0);
    } else {
        (void)!truncate(path, 0);
    }
}

static int open_log(const char *path, int *fdp, off_t *sizep)
{
    struct stat st;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (fd < 0)
        return -1;
    if (fstat(fd, &st) == 0)
        *sizep = st.st_size;
    else
        *sizep = 0;
    *fdp = fd;
    return 0;
}

int log_write_raw(const char *path, long maxbytes, int backups,
                  int *fdp, off_t *sizep, const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    int len;

    va_start(ap, fmt);
    len = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (len < 0)
        return -1;
    if (len >= (int)sizeof buf)
        len = (int)sizeof buf - 1;

    if (*fdp < 0 && open_log(path, fdp, sizep) != 0)
        return -1;

    if (maxbytes > 0 && *sizep + len > maxbytes) {
        close(*fdp);
        *fdp = -1;
        rotate_path(path, backups);
        if (open_log(path, fdp, sizep) != 0)
            return -1;
    }
    if (write(*fdp, buf, (size_t)len) != len) {
        /* fd may be a pipe/closed: reset so next call reopens */
        return -1;
    }
    *sizep += len;
    return 0;
}

int log_open(program *p)
{
    if (p->log_fd >= 0)
        return 0;
    return open_log(p->logfile, &p->log_fd, &p->log_size);
}

void log_close(program *p)
{
    if (p->log_fd >= 0) {
        close(p->log_fd);
        p->log_fd = -1;
    }
}

int log_write(program *p, const char *fmt, ...)
{
    char buf[4096];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return log_write_raw(p->logfile, p->log_maxbytes, p->log_backups,
                         &p->log_fd, &p->log_size, "%s", buf);
}

static int g_dlog_fd = -1;
static off_t g_dlog_size = 0;
static char g_dlog_path[SV_PATHMAX];

void dlog(cfg *c, const char *fmt, ...)
{
    char buf[4096];
    char stamp[32];
    struct tm tm;
    time_t t = time(NULL);
    va_list ap;

    localtime_r(&t, &tm);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    if (strcmp(g_dlog_path, c->logfile) != 0) {
        if (g_dlog_fd >= 0)
            close(g_dlog_fd);
        g_dlog_fd = -1;
        snprintf(g_dlog_path, sizeof g_dlog_path, "%s", c->logfile);
    }
    log_write_raw(c->logfile, c->log_maxbytes, c->log_backups,
                  &g_dlog_fd, &g_dlog_size, "%s [svcman] %s\n", stamp, buf);
    if (sv_foreground)
        fprintf(stderr, "[svcman] %s\n", buf);
}
