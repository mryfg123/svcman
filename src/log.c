#include "svcman.h"

/*
 * Logging used to be one file per program. Now every line travels through a
 * shared memory ring to svcmanlogd; the file under var/log/svcman.log only
 * receives lines while the ring cannot be used at all (bootstrap) or while
 * nobody is draining it (degraded). It is appended forever on purpose: the
 * volume is tiny because normal operation never touches it.
 */

static sv_ring g_ring;
static int g_have_ring;
static int g_state = SV_LOG_BOOT;
static int g_fallback_fd = -1;
static int g_fallback_dead;
static uint64_t g_last_tail;
static int64_t g_last_progress;
static char g_shm[128];
static char g_fallback_path[SV_PATHMAX];

int64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* supervisord's short tokens; several syslog levels share one token */
static const char *level_names[] = {
    "CRIT", "CRIT", "CRIT", "ERRO", "WARN", "INFO", "INFO", "DEBG"
};

const char *log_level_name(int level)
{
    if (level < 0 || level > 7)
        return "INFO";
    return level_names[level];
}

int log_level_parse(const char *name)
{
    static const struct {
        const char *name;
        int level;
    } tab[] = {
        { "EMERG", 0 }, { "ALERT", 1 }, { "CRIT", 2 }, { "CRITICAL", 2 },
        { "ERR", 3 }, { "ERRO", 3 }, { "ERROR", 3 },
        { "WARNING", 4 }, { "WARN", 4 },
        { "NOTICE", 5 }, { "INFO", 6 },
        { "DEBUG", 7 }, { "DEBG", 7 }
    };
    int i;

    for (i = 0; i < (int)(sizeof tab / sizeof tab[0]); i++)
        if (strcasecmp(name, tab[i].name) == 0)
            return tab[i].level;
    return -1;
}

/* "2026-12-05 15:18:32,145", the comma separator supervisord uses */
void log_stamp_ms(char *buf, size_t n, int64_t wall_ms)
{
    struct tm tm;
    time_t sec = (time_t)(wall_ms / 1000);

    localtime_r(&sec, &tm);
    snprintf(buf, n, "%04d-%02d-%02d %02d:%02d:%02d,%03d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(wall_ms % 1000));
}

/* ---- rotation, shared with svcmanlogd -------------------------------- */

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
            rename(from, to);
        }
        snprintf(to, sizeof to, "%s.1", path);
        if (rename(path, to) != 0 && errno != ENOENT)
            (void)!truncate(path, 0);
    } else {
        (void)!truncate(path, 0);
    }
}

void log_rotate_now(const char *path, int backups)
{
    rotate_path(path, backups);
}

static int open_log(const char *path, int *fdp, off_t *sizep)
{
    struct stat st;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (fd < 0)
        return -1;
    *sizep = (fstat(fd, &st) == 0) ? st.st_size : 0;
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
    if (write(*fdp, buf, (size_t)len) != len)
        return -1;
    *sizep += len;
    return 0;
}

/* ---- fallback file --------------------------------------------------- */

static void fallback_write(int level, const char *tag, uint32_t pid,
                          const char *line, size_t len)
{
    char stamp[40];
    char buf[4600];
    int n;

    if (g_fallback_dead)
        return;
    if (g_fallback_fd < 0) {
        g_fallback_fd = open(g_fallback_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (g_fallback_fd < 0) {
            g_fallback_dead = 1;    /* ENOSPC/EROFS: do not retry every line */
            return;
        }
    }
    log_stamp_ms(stamp, sizeof stamp, now_ms());
    n = snprintf(buf, sizeof buf, "%s %-4s %s[%u]: %.*s\n", stamp,
                 log_level_name(level), tag, pid, (int)len, line);
    if (n < 0)
        return;
    if (n >= (int)sizeof buf)
        n = (int)sizeof buf - 1;
    if (write(g_fallback_fd, buf, (size_t)n) < 0)
        g_fallback_dead = 1;
}

/* Replay what the ring already holds, for the case where nothing drains it. */
static void fallback_dump_ring(void)
{
    uint64_t cur;
    sv_rec_view v;
    char buf[4600];
    char stamp[40];
    int n;

    ring_scan_init(&g_ring, &cur);
    while (ring_scan_next(&g_ring, &cur, &v) == 1) {
        log_stamp_ms(stamp, sizeof stamp, v.wall_ms);
        n = snprintf(buf, sizeof buf, "%s %-4s %.*s[%u]: %.*s\n", stamp,
                     log_level_name((int)v.level),
                     (int)v.tag_len, v.tag, v.pid,
                     (int)v.msg_len, v.msg);
        if (n < 0)
            continue;
        if (n >= (int)sizeof buf)
            n = (int)sizeof buf - 1;
        if (g_fallback_dead)
            return;
        if (g_fallback_fd < 0) {
            g_fallback_fd = open(g_fallback_path,
                                 O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (g_fallback_fd < 0) {
                g_fallback_dead = 1;
                return;
            }
        }
        if (write(g_fallback_fd, buf, (size_t)n) < 0) {
            g_fallback_dead = 1;
            return;
        }
    }
}

/* ---- sink ------------------------------------------------------------ */

void sv_log_init(cfg *c)
{
    char err[256];

    /* [svcman] logfile names the fallback file, never the program capture */
    snprintf(g_fallback_path, sizeof g_fallback_path, "%s",
             c->logfile[0] ? c->logfile : SV_DEFAULT_LOG);
    ring_shm_name(g_shm, sizeof g_shm, c->confpath);
    snprintf(c->shm_name, sizeof c->shm_name, "%s", g_shm);

    /*
     * The supervisor creates the ring when it is not there yet, so services
     * started before svcmanlogd are already captured instead of waiting for a
     * handshake. The log daemon attaches to the same segment.
     */
    if (ring_open_shm(&g_ring, g_shm, err, sizeof err) != 0 &&
        ring_create_shm(&g_ring, g_shm, 5u * 1024u * 1024u,
                        err, sizeof err) != 0) {
        g_have_ring = 0;
        g_state = SV_LOG_BOOT;
        return;
    }
    g_have_ring = 1;
    g_state = SV_LOG_DIRECT;
    g_last_tail = g_ring.hdr->tail;
    g_last_progress = now_ms();
}

int sv_log_state(void)
{
    return g_state;
}

void sv_log_tick(cfg *c)
{
    uint64_t head, tail;
    int64_t now;

    (void)c;
    if (!g_have_ring)
        return;
    head = g_ring.hdr->head;
    tail = g_ring.hdr->tail;
    now = now_ms();
    if (tail != g_last_tail) {
        g_last_tail = tail;
        g_last_progress = now;
        if (g_state == SV_LOG_DEGRADED)
            g_state = SV_LOG_DIRECT;
        return;
    }
    /*
     * Records are waiting but nothing came out of the ring for a while: no
     * log daemon is draining it, so keep a copy on disk as well.
     */
    if (head != tail && g_last_progress && now - g_last_progress > 3000 &&
        g_state == SV_LOG_DIRECT) {
        g_state = SV_LOG_DEGRADED;
        fallback_dump_ring();
        {
            const char *note = T("log ring is not drained, copying to this file");
            fallback_write(4, "svcman", (uint32_t)getpid(),
                           note, strlen(note));
        }
    }
}

void sv_log_close(void)
{
    if (g_have_ring)
        ring_detach(&g_ring);
    g_have_ring = 0;
    if (g_fallback_fd >= 0) {
        close(g_fallback_fd);
        g_fallback_fd = -1;
    }
}

void sv_log_line(cfg *c, uint16_t source, int level, const char *tag,
                 const char *msg, size_t len)
{
    sv_log_line_pid(c, source, level, (uint32_t)getpid(), tag, msg, len);
}

void sv_log_line_pid(cfg *c, uint16_t source, int level, uint32_t pid,
                     const char *tag, const char *msg, size_t len)
{
    int stored = 0;

    (void)c;
    if (g_have_ring &&
        ring_put(&g_ring, source, (uint16_t)level, pid,
                 tag, msg, len, now_ms()) == 0)
        stored = 1;
    else if (g_have_ring)
        g_state = SV_LOG_DEGRADED;
    if (stored && g_state == SV_LOG_DIRECT)
        return;
    fallback_write(level, tag, pid, msg, len);
}

/* ---- daemon messages ------------------------------------------------- */

void dlog(cfg *c, const char *fmt, ...)
{
    char buf[4096];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, T(fmt), ap);
    va_end(ap);
    sv_log_line(c, SV_SRC_SVCMAN, 6, "svcman", buf, strlen(buf));
    if (sv_foreground)
        fprintf(stderr, T("[svcman] %s\n"), buf);
}
