#include "svcman.h"
#include <fnmatch.h>
#include <paths.h>

/*
 * svcmanlogd - log sink for svcman.
 *
 * Three inputs: the POSIX syslog socket (_PATH_LOG, normally /dev/log), the
 * shared memory ring fed by the svcman daemon, and its own diagnostics. All of
 * them land in one memory ring (default 5MB, oldest records overwritten) and
 * are written to disk through per tag routes. "svcmanctl logcat" reads the
 * ring - filtered on the server side - over a separate control socket, so a
 * slow reader never touches the daemon's request/response protocol.
 */

#ifndef _PATH_LOG
#define _PATH_LOG "/dev/log"
#endif

#define LD_MAX_ROUTES   32
#define LD_MAX_CLIENTS  32
#define LD_OUTBUF       65536
#define LD_CLIENT_RBUF  512

enum { TAKEOVER_OFF = 0, TAKEOVER_AUTO = 1, TAKEOVER_FORCE = 2 };

typedef struct {
    char tagpat[128];
    char file[SV_PATHMAX];
    long maxbytes;
    int backups;
    int level;              /* minimum level, -1 = everything */
    int fd;
    int warned;
    off_t size;
    unsigned long last_use;
} ld_route;

typedef struct {
    char conf[SV_PATHMAX];
    char main_conf[SV_PATHMAX];
    char sock[SV_PATHMAX];
    char listen[SV_PATHMAX];
    int takeover;
    size_t buffer_size;
    size_t record_max;
    int retry_sec;
    char dir[SV_PATHMAX];
    char file[64];
    long maxbytes;
    int backups;
    int max_open;
    int sync_sec;
    ld_route routes[LD_MAX_ROUTES];
    int nroutes;
    int open_files;
    unsigned long use_clock;
    char lang[32];
} ld_cfg;

typedef struct {
    int fd;
    int state;              /* 0 = awaiting command, 1 = streaming, 2 = closed */
    int dumping;            /* replaying the ring, honoured with flow control */
    int closing;
    uint64_t cur;
    char rb[LD_CLIENT_RBUF];
    size_t rlen;
    char pat[128];
    int64_t from;
    int64_t to;
    char *out;
    size_t outlen;
    size_t outoff;
    unsigned long dropped;
} ld_client;

static ld_cfg g_cfg;
static sv_ring g_ring;
static int g_ring_ok;
static int g_listen_fd = -1;
static int g_devlog_fd = -1;
static int g_quit;
static ld_client g_clients[LD_MAX_CLIENTS];
static char g_devlog_path[SV_PATHMAX];
static int g_devlog_owned;
static uint64_t g_last_gen;
static unsigned long g_last_sync;

int sv_is_root = 0;
int sv_foreground = 1;

static void ld_note(int level, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, T(fmt), ap);
    va_end(ap);
    if (g_ring_ok)
        ring_put(&g_ring, SV_SRC_SVCMAN, (uint16_t)level, (uint32_t)getpid(),
                 "svcmanlogd", buf, strlen(buf), now_ms());
    /* stderr is the supervisor's pipe: echoing there would duplicate the
     * record in the ring, so only do it on a real terminal */
    if (sv_foreground && isatty(2))
        fprintf(stderr, T("[svcmanlogd] %s\n"), buf);
}

/* ---- configuration --------------------------------------------------- */

static int ld_bytes(const char *s, long *out)
{
    char *end;
    double n;

    errno = 0;
    n = strtod(s, &end);
    if (errno != 0 || end == s)
        return -1;
    end = (char *)trim(end);
    if (*end == '\0' || strcasecmp(end, "b") == 0)
        ;
    else if (strcasecmp(end, "k") == 0 || strcasecmp(end, "kb") == 0)
        n *= 1024.0;
    else if (strcasecmp(end, "m") == 0 || strcasecmp(end, "mb") == 0)
        n *= 1024.0 * 1024.0;
    else if (strcasecmp(end, "g") == 0 || strcasecmp(end, "gb") == 0)
        n *= 1024.0 * 1024.0 * 1024.0;
    else
        return -1;
    if (n < 0 || n > 1e12)
        return -1;
    *out = (long)n;
    return 0;
}

static int parse_secs(const char *s)
{
    char *end;
    long n;

    errno = 0;
    n = strtol(s, &end, 10);
    if (errno != 0 || end == s || n < 0)
        return -1;
    end = (char *)trim(end);
    if (*end == '\0' || strcmp(end, "s") == 0)
        return (int)n;
    if (strcmp(end, "m") == 0)
        return (int)(n * 60);
    return -1;
}

static void ld_defaults(ld_cfg *c)
{
    memset(c, 0, sizeof *c);
    snprintf(c->sock, sizeof c->sock, "%s", SV_DEFAULT_LOG_SOCK);
    snprintf(c->listen, sizeof c->listen, "%s", _PATH_LOG);
    c->takeover = TAKEOVER_AUTO;
    c->buffer_size = 5u * 1024u * 1024u;
    c->record_max = 4096;
    c->retry_sec = 0;
    snprintf(c->dir, sizeof c->dir, "%s", SV_DEFAULT_LOGD_DIR);
    snprintf(c->file, sizeof c->file, "all.log");
    snprintf(c->lang, sizeof c->lang, "auto");
    c->maxbytes = 10L * 1024 * 1024;
    c->backups = 5;
    c->max_open = 64;
    c->sync_sec = 1;
}

static ld_route *add_route(ld_cfg *c, const char *pat)
{
    ld_route *r;

    if (c->nroutes >= LD_MAX_ROUTES)
        return NULL;
    r = &c->routes[c->nroutes++];
    memset(r, 0, sizeof *r);
    snprintf(r->tagpat, sizeof r->tagpat, "%s", pat);
    r->fd = -1;
    r->level = -1;
    snprintf(r->file, sizeof r->file, "%s/%s", c->dir, c->file);
    r->maxbytes = c->maxbytes;
    r->backups = c->backups;
    return r;
}

static int ld_load(ld_cfg *c, const char *path, char *err, size_t errlen)
{
    ini_doc *d;
    const char *v;
    const char *sec;
    int i;

    snprintf(c->conf, sizeof c->conf, "%s", path);
    d = ini_load_file(path, err, errlen);
    if (!d)
        return -1;

    if ((v = ini_get(d, "logd", "socket")))
        snprintf(c->sock, sizeof c->sock, "%s", trim((char *)v));
    snprintf(c->listen, sizeof c->listen, "%s", _PATH_LOG);
    if ((v = ini_get(d, "logd", "listen"))) {
        v = trim((char *)v);
        if (strcasecmp(v, "none") == 0 || strcasecmp(v, "off") == 0)
            c->listen[0] = '\0';
        else
            snprintf(c->listen, sizeof c->listen, "%s", v);
    }
    if ((v = ini_get(d, "logd", "takeover"))) {
        v = trim((char *)v);
        if (strcasecmp(v, "off") == 0 || strcasecmp(v, "no") == 0)
            c->takeover = TAKEOVER_OFF;
        else if (strcasecmp(v, "force") == 0)
            c->takeover = TAKEOVER_FORCE;
        else if (strcasecmp(v, "auto") == 0)
            c->takeover = TAKEOVER_AUTO;
        else {
            snprintf(err, errlen, T("bad takeover '%s' (auto|off|force)"), v);
            ini_free(d);
            return -1;
        }
    }
    if ((v = ini_get(d, "logd", "buffer_size"))) {
        long n;
        if (ld_bytes(v, &n) != 0 || n < 64 * 1024) {
            snprintf(err, errlen, T("bad buffer_size '%s' (>= 64k)"), v);
            ini_free(d);
            return -1;
        }
        c->buffer_size = (size_t)n;
    }
    if ((v = ini_get(d, "logd", "lang")))
        copy_trim(c->lang, sizeof c->lang, v);
    if ((v = ini_get(d, "logd", "record_max"))) {
        long n;
        if (ld_bytes(v, &n) != 0 || n < 512 || n > 65535) {
            snprintf(err, errlen, T("bad record_max '%s' (512..65535)"), v);
            ini_free(d);
            return -1;
        }
        c->record_max = (size_t)n;
    }
    if ((v = ini_get(d, "logd", "takeover_retry"))) {
        int s = parse_secs(v);
        if (s < 0) {
            snprintf(err, errlen, T("bad takeover_retry '%s'"), v);
            ini_free(d);
            return -1;
        }
        c->retry_sec = s;
    }

    if ((v = ini_get(d, "disk", "dir")))
        snprintf(c->dir, sizeof c->dir, "%s", trim((char *)v));
    if ((v = ini_get(d, "disk", "file")))
        snprintf(c->file, sizeof c->file, "%s", trim((char *)v));
    if ((v = ini_get(d, "disk", "maxbytes"))) {
        long n;
        if (ld_bytes(v, &n) != 0) {
            snprintf(err, errlen, T("bad disk maxbytes '%s'"), v);
            ini_free(d);
            return -1;
        }
        c->maxbytes = n;
    }
    if ((v = ini_get(d, "disk", "backups"))) {
        int n = atoi(v);
        if (n < 0 || n > 1000) {
            snprintf(err, errlen, T("bad disk backups '%s'"), v);
            ini_free(d);
            return -1;
        }
        c->backups = n;
    }
    if ((v = ini_get(d, "disk", "max_open_files"))) {
        int n = atoi(v);
        if (n < 1 || n > 1024) {
            snprintf(err, errlen, T("bad max_open_files '%s'"), v);
            ini_free(d);
            return -1;
        }
        c->max_open = n;
    }
    if ((v = ini_get(d, "disk", "sync"))) {
        int s = parse_secs(v);
        if (s >= 0)
            c->sync_sec = s;
    }

    /* always keep a catch-all route, it may be overridden by [route:*] */
    add_route(c, "*");

    for (i = 0; i < d->n; i++) {
        ld_route *r;

        sec = d->it[i].sec;
        if (!sec || strncmp(sec, "route:", 6) != 0)
            continue;
        r = NULL;
        {
            int k;
            for (k = 0; k < c->nroutes; k++)
                if (strcmp(c->routes[k].tagpat, sec + 6) == 0)
                    r = &c->routes[k];
        }
        if (!r)
            r = add_route(c, sec + 6);
        if (!r) {
            snprintf(err, errlen, T("too many [route:] sections (max %d)"),
                     LD_MAX_ROUTES);
            ini_free(d);
            return -1;
        }
        if ((v = ini_get(d, sec, "file"))) {
            const char *f = trim((char *)v);
            if (f[0] == '/')
                snprintf(r->file, sizeof r->file, "%s", f);
            else
                snprintf(r->file, sizeof r->file, "%s/%s", c->dir, f);
        }
        if ((v = ini_get(d, sec, "maxbytes"))) {
            long n;
            if (ld_bytes(v, &n) == 0)
                r->maxbytes = n;
        }
        if ((v = ini_get(d, sec, "backups")))
            r->backups = atoi(v);
        if ((v = ini_get(d, sec, "level"))) {
            int lv = log_level_parse(trim((char *)v));
            if (lv >= 0)
                r->level = lv;
        }
    }
    ini_free(d);
    return 0;
}

/* exact tag wins over glob, glob over the "*" catch-all */
static ld_route *route_for(ld_cfg *c, const char *tag)
{
    int i, best = -1;
    int best_score = -1;

    for (i = 0; i < c->nroutes; i++) {
        ld_route *r = &c->routes[i];
        int score;

        if (strcmp(r->tagpat, "*") == 0)
            score = 0;
        else if (strcmp(r->tagpat, tag) == 0)
            score = 2;
        else if (fnmatch(r->tagpat, tag, 0) == 0)
            score = 1;
        else
            continue;
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    return best >= 0 ? &c->routes[best] : NULL;
}

/* ---- disk writer ----------------------------------------------------- */

static void close_route(ld_route *r)
{
    if (r->fd >= 0) {
        close(r->fd);
        r->fd = -1;
        g_cfg.open_files--;
    }
}

static void make_room_for(ld_cfg *c, ld_route *keep)
{
    while (c->open_files >= c->max_open) {
        ld_route *victim = NULL;
        int i;

        for (i = 0; i < c->nroutes; i++) {
            ld_route *r = &c->routes[i];
            if (r->fd < 0 || r == keep)
                continue;
            if (!victim || r->last_use < victim->last_use)
                victim = r;
        }
        if (!victim)
            return;
        close_route(victim);
    }
}

static void mkdir_parents(const char *path)
{
    char tmp[SV_PATHMAX];
    char *p;

    snprintf(tmp, sizeof tmp, "%s", path);
    for (p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        (void)mkdir(tmp, 0755);
        *p = '/';
    }
}

static void route_open(ld_cfg *c, ld_route *r)
{
    if (r->fd >= 0)
        return;
    make_room_for(c, r);
    r->fd = open(r->file, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (r->fd < 0 && errno == ENOENT) {
        char dir[SV_PATHMAX];
        char *slash;

        snprintf(dir, sizeof dir, "%s", r->file);
        slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            mkdir_parents(dir);
            r->fd = open(r->file, O_WRONLY | O_CREAT | O_APPEND, 0644);
        }
    }
    if (r->fd < 0) {
        /* complain once per route, a broken disk must not flood the ring */
        if (!r->warned) {
            r->warned = 1;
            ld_note(3, T("cannot open %s: %s"), r->file, errno_hint(errno));
        }
        return;
    }
    {
        struct stat st;
        r->size = (fstat(r->fd, &st) == 0) ? st.st_size : 0;
    }
    c->open_files++;
}

static void route_write(ld_cfg *c, ld_route *r, const char *line, size_t len)
{
    route_open(c, r);
    if (r->fd < 0)
        return;
    if (r->maxbytes > 0 && r->size + (off_t)len > r->maxbytes) {
        close_route(r);
        log_rotate_now(r->file, r->backups);
        r->size = 0;
        route_open(c, r);
        if (r->fd < 0)
            return;
    }
    if (write(r->fd, line, len) != (ssize_t)len) {
        ld_note(3, T("write %s: %s"), r->file, errno_hint(errno));
        close_route(r);
        return;
    }
    r->size += (off_t)len;
    r->last_use = ++c->use_clock;
}

/* ---- clients --------------------------------------------------------- */

static void client_close(ld_client *cl)
{
    if (cl->fd >= 0)
        close(cl->fd);
    cl->fd = -1;
    cl->state = 2;
    cl->rlen = 0;
    cl->outlen = cl->outoff = 0;
    cl->dumping = 0;
    cl->closing = 0;
}

static void feed_dump(ld_client *cl);

static size_t client_room(ld_client *cl)
{
    if (cl->outlen <= cl->outoff)
        return LD_OUTBUF;
    return LD_OUTBUF - (cl->outlen - cl->outoff);
}

static int client_flush(ld_client *cl)
{
    while (cl->outoff < cl->outlen) {
        ssize_t n = write(cl->fd, cl->out + cl->outoff, cl->outlen - cl->outoff);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return 0;
            client_close(cl);
            return -1;
        }
        cl->outoff += (size_t)n;
    }
    cl->outlen = cl->outoff = 0;
    return 0;
}

static void client_send(ld_client *cl, const char *buf, size_t len)
{
    if (cl->state == 2)
        return;
    if (cl->outoff == cl->outlen)
        cl->outoff = cl->outlen = 0;
    if (cl->outlen + len > LD_OUTBUF) {
        if (cl->outoff > 0) {
            memmove(cl->out, cl->out + cl->outoff, cl->outlen - cl->outoff);
            cl->outlen -= cl->outoff;
            cl->outoff = 0;
        }
        if (cl->outlen + len > LD_OUTBUF) {
            cl->dropped++;      /* slow reader: drop rather than block */
            return;
        }
    }
    memcpy(cl->out + cl->outlen, buf, len);
    cl->outlen += len;
    client_flush(cl);
}

static int tag_matches(ld_client *cl, const char *tag, size_t taglen)
{
    char tmp[256];

    if (!cl->pat[0])
        return 1;
    snprintf(tmp, sizeof tmp, "%.*s", (int)taglen, tag);
    return fnmatch(cl->pat, tmp, 0) == 0;
}

static void client_emit(ld_client *cl, const sv_rec_view *v)
{
    char hdr[320];
    int n;

    if (!tag_matches(cl, v->tag, v->tag_len))
        return;
    if (cl->from && v->wall_ms < cl->from)
        return;
    if (cl->to && v->wall_ms > cl->to)
        return;
    n = snprintf(hdr, sizeof hdr, "%lld %d %u %u %.*s\t",
                 (long long)v->wall_ms, (int)v->level, (unsigned)v->pid,
                 (unsigned)v->source, (int)v->tag_len, v->tag);
    if (n < 0)
        return;
    client_send(cl, hdr, (size_t)n);
    client_send(cl, v->msg, v->msg_len);
    client_send(cl, "\n", 1);
}

/*
 * Replay buffered records into one client, but only while its output buffer
 * has room: a dump of a full ring must never be truncated, it has to pause
 * and continue on the next loop iteration.
 */
static void feed_dump(ld_client *cl)
{
    sv_rec_view v;

    while (client_room(cl) > 8192) {
        if (!ring_scan_next(&g_ring, &cl->cur, &v)) {
            client_send(cl, "END\n", 4);
            cl->dumping = 0;
            cl->closing = 1;
            break;
        }
        client_emit(cl, &v);
    }
    client_flush(cl);
    if (cl->closing && cl->outlen == cl->outoff)
        client_close(cl);
}

static void drain_ring(void)
{
    sv_rec_view v;
    char stamp[32];
    struct tm tm;
    char line[8192];
    char tag[256];
    int guard = 0;

    while (ring_next(&g_ring, &v) && guard++ < 100000) {
        ld_route *r;
        time_t sec = (time_t)(v.wall_ms / 1000);
        int n;

        /* live clients first: they must never wait for the disk */
        {
            int i;
            for (i = 0; i < LD_MAX_CLIENTS; i++)
                if (g_clients[i].fd >= 0 && g_clients[i].state == 1)
                    client_emit(&g_clients[i], &v);
        }

        snprintf(tag, sizeof tag, "%.*s", (int)v.tag_len, v.tag);
        r = route_for(&g_cfg, tag);
        if (!r)
            continue;
        if (r->level >= 0 && (int)v.level > r->level)
            continue;
        localtime_r(&sec, &tm);
        strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
        n = snprintf(line, sizeof line, "%s %s %.*s[%u]: %.*s\n",
                     stamp, T(log_level_name(v.level)),
                     (int)v.tag_len, v.tag, (unsigned)v.pid,
                     (int)v.msg_len, v.msg);
        if (n > 0)
            route_write(&g_cfg, r, line, (size_t)n);
    }
}

/* ---- /dev/log -------------------------------------------------------- */

static void devlog_unlink_self(void)
{
    if (g_devlog_owned && g_devlog_path[0] && g_devlog_path[0] != '@')
        unlink(g_devlog_path);
    g_devlog_owned = 0;
}

static int is_month(const char *s)
{
    static const char *m[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int i;

    for (i = 0; i < 12; i++)
        if (strncmp(s, m[i], 3) == 0 && s[3] == ' ')
            return 1;
    return 0;
}

static int devlog_bind(const char *path, char *err, size_t errlen)
{
    struct sockaddr_un sa;
    int fd, rc, saved;
    size_t len;

    if (!path[0])
        return 1;               /* disabled */

    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    if (path[0] == '@') {
        len = strlen(path);
        if (len > sizeof sa.sun_path - 2) {
            snprintf(err, errlen, T("%s: path too long"), path);
            return -1;
        }
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, path + 1, len - 1);
        len = offsetof(struct sockaddr_un, sun_path) + len;
    } else {
        len = strlen(path);
        if (len > sizeof sa.sun_path - 1) {
            snprintf(err, errlen, T("%s: path too long"), path);
            return -1;
        }
        memcpy(sa.sun_path, path, len + 1);
        len = offsetof(struct sockaddr_un, sun_path) + len;
    }

    if (path[0] != '@') {
        struct stat st;

        if (stat(path, &st) == 0) {
            if (!S_ISSOCK(st.st_mode)) {
                snprintf(err, errlen, T("%s exists and is not a socket, leaving it"),
                         path);
                return -1;
            }
            if (st.st_uid != geteuid()) {
                snprintf(err, errlen, T("%s belongs to uid %u, not ours"),
                         path, (unsigned)st.st_uid);
                return -1;
            }
            if (g_cfg.takeover == TAKEOVER_OFF) {
                snprintf(err, errlen, T("%s already exists (takeover=off)"), path);
                return -1;
            }
            {
                int probe = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
                int alive = 0;

                if (probe >= 0) {
                    if (connect(probe, (struct sockaddr *)&sa, len) == 0)
                        alive = 1;
                    else if (errno == ECONNREFUSED)
                        alive = 0;
                    else
                        alive = 1;
                    close(probe);
                }
                if (alive) {
                    snprintf(err, errlen, T("%s is held by another syslog daemon"),
                             path);
                    return -1;
                }
                /* stale socket from a previous run of ours */
                unlink(path);
            }
        } else if (errno != ENOENT) {
            snprintf(err, errlen, T("stat %s: %s"), path, errno_hint(errno));
            return -1;
        }
    }

    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        snprintf(err, errlen, T("socket: %s"), errno_hint(errno));
        return -1;
    }
    rc = bind(fd, (struct sockaddr *)&sa, len);
    saved = errno;
    if (rc != 0) {
        close(fd);
        errno = saved;
        if (path[0] != '@' && errno == EADDRINUSE && g_cfg.takeover == TAKEOVER_FORCE) {
            unlink(path);
            fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (fd >= 0 && bind(fd, (struct sockaddr *)&sa, len) == 0) {
                g_devlog_path[0] = '\0';
                snprintf(g_devlog_path, sizeof g_devlog_path, "%s", path);
                g_devlog_owned = 1;
                return fd;
            }
            if (fd >= 0)
                close(fd);
            errno = saved;
        }
        snprintf(err, errlen, T("bind %s: %s"), path, errno_hint(errno));
        return -1;
    }
    if (path[0] != '@') {
        chmod(path, 0666);      /* syslog(3) users are not all root */
        snprintf(g_devlog_path, sizeof g_devlog_path, "%s", path);
        g_devlog_owned = 1;
    }
    return fd;
}

static void devlog_ingest(void)
{
    char buf[8192];
    ssize_t n;

    for (;;) {
        n = recv(g_devlog_fd, buf, sizeof buf - 1, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        if (n == 0)
            return;
        buf[n] = '\0';
        {
            char *msg = buf;
            char *tag = "syslog";
            int level = 6;
            unsigned pid = 0;

            if (msg[0] == '<') {
                char *end = strchr(msg, '>');
                if (end) {
                    int pri = atoi(msg + 1);
                    level = pri & 7;
                    msg = end + 1;
                }
            }
            /* "Mmm dd hh:mm:ss host tag[pid]: text", as syslog(3) sends it */
            if (is_month(msg)) {
                char *p = msg + 15;
                while (*p == ' ')
                    p++;
                while (*p && *p != ' ')      /* hostname */
                    p++;
                while (*p == ' ')
                    p++;
                msg = p;
            }
            {
                char *p = msg;
                char *name = p;
                char term;
                size_t nlen;

                while (*p && *p != ':' && *p != '[' && *p != ' ')
                    p++;
                term = *p;
                nlen = (size_t)(p - name);
                if (nlen > 0 && nlen < 64 && (term == '[' || term == ':')) {
                    *p = '\0';
                    tag = name;
                    p++;
                    if (term == '[') {
                        pid = (unsigned)strtoul(p, NULL, 10);
                        p = strchr(p, ']');
                        p = p ? p + 1 : NULL;
                        if (p && *p != ':')
                            p = NULL;
                    }
                    if (p) {
                        while (*p == ' ')
                            p++;
                        if (*p == ':')
                            p++;
                        while (*p == ' ')
                            p++;
                        msg = p;
                    }
                }
            }
            while (*msg == ' ')
                msg++;
            ring_put(&g_ring, SV_SRC_SYSLOG, (uint16_t)level, pid, tag,
                     msg, strlen(msg), now_ms());
        }
    }
}

/* ---- control socket -------------------------------------------------- */

static int listen_open(const char *desc, char *err, size_t errlen)
{
    struct sockaddr_un sa;
    size_t salen;
    int is_abstract, fd;

    if (sock_parse(desc, &sa, &salen, &is_abstract, err, errlen) != 0)
        return -1;
    if (!is_abstract)
        unlink(sa.sun_path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        snprintf(err, errlen, T("socket: %s"), errno_hint(errno));
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&sa, salen) != 0 ||
        listen(fd, 16) != 0) {
        snprintf(err, errlen, T("bind %s: %s"), desc, errno_hint(errno));
        close(fd);
        return -1;
    }
    if (!is_abstract)
        chmod(sa.sun_path, 0600);
    return fd;
}

static int parse_arg(const char *line, const char *key, char *out, size_t n)
{
    const char *p = line;
    size_t klen = strlen(key);

    while ((p = strstr(p, key)) != NULL) {
        if ((p == line || p[-1] == ' ') && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t len = strcspn(v, " ");
            if (len >= n)
                len = n - 1;
            memcpy(out, v, len);
            out[len] = '\0';
            return 1;
        }
        p += klen;
    }
    return 0;
}

static void client_command(ld_client *cl, char *line)
{
    char tmp[512];

    if (strncmp(line, "status", 6) == 0) {
        char buf[1024];
        int n = snprintf(buf, sizeof buf,
                         T("ok state=%s listen=%s listen_fd=%d ring=%llu "
                         "used=%llu dropped=%llu lost=%llu clients=%d\n"),
                         g_devlog_fd >= 0 ? "listening" : "degraded",
                         g_cfg.listen[0] ? g_cfg.listen : "off",
                         g_devlog_fd,
                         (unsigned long long)g_ring.hdr->size,
                         (unsigned long long)(g_ring.hdr->head - g_ring.hdr->tail),
                         (unsigned long long)g_ring.hdr->dropped,
                         (unsigned long long)g_ring.hdr->lost,
                         0);
        client_send(cl, buf, (size_t)n);
        client_flush(cl);
        client_close(cl);
        return;
    }

    cl->pat[0] = '\0';
    cl->from = cl->to = 0;
    if (parse_arg(line, "tag", tmp, sizeof tmp))
        snprintf(cl->pat, sizeof cl->pat, "%s", tmp);
    if (parse_arg(line, "from", tmp, sizeof tmp))
        cl->from = (int64_t)atoll(tmp);
    if (parse_arg(line, "to", tmp, sizeof tmp))
        cl->to = (int64_t)atoll(tmp);

    if (strncmp(line, "dump", 4) == 0) {
        cl->state = 1;
        cl->dumping = 1;
        ring_scan_init(&g_ring, &cl->cur);
        client_flush(cl);
        return;                 /* the main loop feeds it without blocking */
    }
    cl->state = 1;              /* follow */
    client_flush(cl);
}

static void accept_clients(void)
{
    for (;;) {
        int fd = accept(g_listen_fd, NULL, NULL);
        int i;

        if (fd < 0)
            return;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        for (i = 0; i < LD_MAX_CLIENTS; i++) {
            if (g_clients[i].fd < 0) {
                g_clients[i].fd = fd;
                g_clients[i].state = 0;
                g_clients[i].rlen = 0;
                g_clients[i].pat[0] = '\0';
                g_clients[i].from = g_clients[i].to = 0;
                g_clients[i].outlen = g_clients[i].outoff = 0;
                g_clients[i].dumping = 0;
                g_clients[i].closing = 0;
                g_clients[i].cur = 0;
                if (!g_clients[i].out)
                    g_clients[i].out = xmalloc(LD_OUTBUF);
                break;
            }
        }
        if (i == LD_MAX_CLIENTS)
            close(fd);
    }
}

static void read_clients(void)
{
    int i;

    for (i = 0; i < LD_MAX_CLIENTS; i++) {
        ld_client *cl = &g_clients[i];
        ssize_t n;

        if (cl->fd < 0 || cl->state != 0)
            continue;
        n = read(cl->fd, cl->rb + cl->rlen, LD_CLIENT_RBUF - 1 - cl->rlen);
        if (n == 0) {
            client_close(cl);
            continue;
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                client_close(cl);
            continue;
        }
        cl->rlen += (size_t)n;
        cl->rb[cl->rlen] = '\0';
        {
            char *nl = strchr(cl->rb, '\n');
            if (nl) {
                *nl = '\0';
                client_command(cl, cl->rb);
            } else if (cl->rlen >= LD_CLIENT_RBUF - 1) {
                client_close(cl);
            }
        }
    }
}

static void reap_clients(void)
{
    int i;

    for (i = 0; i < LD_MAX_CLIENTS; i++) {
        ld_client *cl = &g_clients[i];
        if (cl->fd >= 0 && cl->state == 1 && cl->outlen == cl->outoff)
            ; /* keep streaming */
    }
}

/* ---- main ------------------------------------------------------------ */

static void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

static void usage(FILE *out)
{
    fprintf(out,
        T("usage: svcmanlogd [--config FILE] [--main-config FILE] [-f] [-d] [-h]\n"
          "  --config FILE       log daemon configuration (default %s)\n"
          "  --main-config FILE  svcman configuration, used to locate the log ring\n"),
        SV_DEFAULT_LOGD_CONF);
}

int main(int argc, char **argv)
{
    const char *conf = SV_DEFAULT_LOGD_CONF;
    const char *main_conf = SV_CONF_PATH;
    char shm[128];
    char err[512];
    int i, rc, daemon_flag = 0, created = 0;
    int non_root_flag = 0;
    uint64_t last_retry = 0;

    sv_i18n_init(NULL);
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
            conf = argv[++i];
        else if (strncmp(argv[i], "--config=", 9) == 0)
            conf = argv[i] + 9;
        else if (strcmp(argv[i], "--main-config") == 0 && i + 1 < argc)
            main_conf = argv[++i];
        else if (strncmp(argv[i], "--main-config=", 14) == 0)
            main_conf = argv[i] + 14;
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
        fprintf(stderr,
                T("svcmanlogd: warning: non-root: 'user' and resource limits "
                "are ignored (pass --non-root to silence)\n"));

    ld_defaults(&g_cfg);
    if (ld_load(&g_cfg, conf, err, sizeof err) != 0) {
        fprintf(stderr, T("svcmanlogd: %s\n"), err);
        return SV_EX_CONFIG;
    }
    sv_i18n_init(g_cfg.lang);
    snprintf(g_cfg.main_conf, sizeof g_cfg.main_conf, "%s", main_conf);
    ring_shm_name(shm, sizeof shm, main_conf);

    if (daemon_flag) {
        pid_t pid = fork();
        if (pid < 0) {
            fprintf(stderr, T("svcmanlogd: cannot fork\n"));
            return SV_EX_USAGE;
        }
        if (pid > 0)
            _exit(0);
        setsid();
        {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) {
                dup2(fd, 0);
                dup2(fd, 1);
                dup2(fd, 2);
                if (fd > 2)
                    close(fd);
            }
        }
        sv_foreground = 0;
    }

    for (i = 0; i < LD_MAX_CLIENTS; i++)
        g_clients[i].fd = -1;

    /*
     * The supervisor normally creates the segment first, with its own size.
     * Attach to that one: remapping a different size would fault for whoever
     * mapped it before us. buffer_size only applies when nobody else did.
     */
    created = ring_open_shm(&g_ring, shm, err, sizeof err) != 0;
    if (created) {
        if (ring_create_shm(&g_ring, shm, g_cfg.buffer_size,
                            err, sizeof err) != 0) {
            fprintf(stderr, T("svcmanlogd: %s\n"), err);
            return SV_EX_CONFIG;
        }
    } else {
        ld_note(5, T("attached to existing ring of %llu bytes"),
                (unsigned long long)g_ring.hdr->size);
    }
    g_ring.hdr->rec_max = g_cfg.record_max;
    g_ring_ok = 1;
    g_last_gen = g_ring.hdr->generation;

    mkdir_parents(g_cfg.dir);
    (void)mkdir(g_cfg.dir, 0755);

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (g_cfg.listen[0]) {
        rc = devlog_bind(g_cfg.listen, err, sizeof err);
        if (rc >= 0) {
            g_devlog_fd = rc;
            if (rc > 0)
                ld_note(6, T("listening on %s"), g_cfg.listen);
        } else if (g_cfg.takeover == TAKEOVER_FORCE) {
            ld_note(3, T("cannot take over %s: %s"), g_cfg.listen, err);
            fprintf(stderr, T("svcmanlogd: %s\n"), err);
            return SV_EX_PERM;
        } else {
            ld_note(4, T("warning: %s; syslog capture disabled"), err);
        }
    }

    g_listen_fd = listen_open(g_cfg.sock, err, sizeof err);
    if (g_listen_fd < 0) {
        ld_note(3, T("control socket: %s"), err);
        fprintf(stderr, T("svcmanlogd: %s\n"), err);
        ring_close(&g_ring);
        return SV_EX_CONFIG;
    }

    if (created)
        ld_note(4, T("created ring %s; pass --main-config if the supervisor "
                "already runs"), shm);
    ld_note(6, T("started, ring=%luk, socket=%s, disk=%s/%s"),
            (unsigned long)(g_ring.hdr->size / 1024), g_cfg.sock,
            g_cfg.dir, g_cfg.file);

    while (!g_quit) {
        struct pollfd pfd[2 + LD_MAX_CLIENTS];
        int nf = 0, idx_listen = -1, timeout = 200;
        int j;

        if (g_listen_fd >= 0) {
            idx_listen = nf;
            pfd[nf].fd = g_listen_fd;
            pfd[nf].events = POLLIN;
            pfd[nf].revents = 0;
            nf++;
        }
        if (g_devlog_fd >= 0) {
            pfd[nf].fd = g_devlog_fd;
            pfd[nf].events = POLLIN | POLLERR;
            pfd[nf].revents = 0;
            nf++;
        }
        for (j = 0; j < LD_MAX_CLIENTS; j++) {
            if (g_clients[j].fd < 0)
                continue;
            pfd[nf].fd = g_clients[j].fd;
            pfd[nf].events = POLLIN | (g_clients[j].outlen > g_clients[j].outoff
                                       ? POLLOUT : 0);
            pfd[nf].revents = 0;
            nf++;
        }

        rc = poll(pfd, (nfds_t)nf, timeout);
        if (rc < 0 && errno != EINTR)
            break;

        if (rc > 0) {
            int k = (idx_listen >= 0) ? 1 : 0;

            if (idx_listen >= 0 && (pfd[idx_listen].revents & POLLIN))
                accept_clients();
            if (g_devlog_fd >= 0) {
                if (pfd[k].revents & (POLLIN | POLLERR))
                    devlog_ingest();
                k++;
            }
            read_clients();
            for (j = 0; j < LD_MAX_CLIENTS; j++)
                if (g_clients[j].fd >= 0 && g_clients[j].outlen > g_clients[j].outoff)
                    client_flush(&g_clients[j]);
        }

        drain_ring();
        for (j = 0; j < LD_MAX_CLIENTS; j++)
            if (g_clients[j].fd >= 0 && g_clients[j].dumping)
                feed_dump(&g_clients[j]);
        reap_clients();

        /* optional: keep trying to take over /dev/log */
        if (g_devlog_fd < 0 && g_cfg.retry_sec > 0 && g_cfg.takeover != TAKEOVER_OFF) {
            uint64_t now = (uint64_t)(now_ms() / 1000);
            if (now - last_retry >= (uint64_t)g_cfg.retry_sec) {
                last_retry = now;
                rc = devlog_bind(g_cfg.listen, err, sizeof err);
                if (rc >= 0 && rc > 0) {
                    g_devlog_fd = rc;
                    ld_note(6, T("listening on %s"), g_cfg.listen);
                }
            }
        }

        if (g_cfg.sync_sec > 0) {
            unsigned long now = (unsigned long)(now_ms() / 1000);
            if (now - g_last_sync >= (unsigned long)g_cfg.sync_sec) {
                g_last_sync = now;
                for (j = 0; j < g_cfg.nroutes; j++)
                    if (g_cfg.routes[j].fd >= 0)
                        fdatasync(g_cfg.routes[j].fd);
            }
        }

        if (g_ring.hdr->generation != g_last_gen) {
            /* the segment was recreated under us: re-attach */
            uint64_t gen = g_ring.hdr->generation;

            g_last_gen = gen;
            ld_note(5, T("log ring generation changed to %llu"),
                    (unsigned long long)gen);
        }
    }

    ld_note(6, T("shutting down"));
    drain_ring();
    for (i = 0; i < LD_MAX_CLIENTS; i++)
        if (g_clients[i].fd >= 0) {
            client_flush(&g_clients[i]);
            client_close(&g_clients[i]);
        }
    for (i = 0; i < g_cfg.nroutes; i++)
        if (g_cfg.routes[i].fd >= 0)
            close(g_cfg.routes[i].fd);
    devlog_unlink_self();
    if (g_listen_fd >= 0) {
        close(g_listen_fd);
        if (g_cfg.sock[0])
            unlink(g_cfg.sock);
    }
    ring_close(&g_ring);
    return 0;
}
