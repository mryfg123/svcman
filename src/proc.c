#include "svcman.h"
#include <pwd.h>
#include <grp.h>

static int idx_of(cfg *c, const char *name)
{
    int i;
    for (i = 0; i < c->nprogs; i++)
        if (strcmp(c->progs[i].name, name) == 0)
            return i;
    return -1;
}

/* does program p (transitively) depend on program index target? */
static int prog_needs(cfg *c, program *p, int target, int *visited)
{
    int i;
    int self = (int)(p - c->progs);

    if (self == target)
        return 1;
    if (visited[self])
        return 0;
    visited[self] = 1;
    for (i = 0; i < p->ndeps; i++) {
        int di = idx_of(c, p->deps[i]);
        if (di < 0)
            continue;
        if (prog_needs(c, &c->progs[di], target, visited))
            return 1;
    }
    return 0;
}

static int still_needed(cfg *c, int target)
{
    int i;

    for (i = 0; i < c->nprogs; i++) {
        int visited[SV_MAX_PROGS];
        int j;

        if (c->progs[i].pid <= 0)
            continue;
        if (i == target)
            continue;
        for (j = 0; j < c->nprogs; j++)
            visited[j] = 0;
        if (prog_needs(c, &c->progs[i], target, visited))
            return 1;
    }
    return 0;
}

static void child_fail(int errfd, int e)
{
    ssize_t n = write(errfd, &e, sizeof e);
    (void)n;
    _exit(127);
}

static void child_setup(program *p, int logfd, int errfd)
{
    char env[SV_PATHMAX];
    char *tok, *save;
    char *eq;
    int devnull;

    setsid();   /* own process group so stop signals reach the tree */

    devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, 0);
        if (devnull > 2)
            close(devnull);
    }
    if (logfd >= 0) {
        dup2(logfd, 1);
        dup2(logfd, 2);
    }

    /* never leak the daemon's listener or control sockets into children */
    {
        int f;
        long max = sysconf(_SC_OPEN_MAX);
        if (max < 0 || max > 1024)
            max = 1024;
        for (f = 3; f < (int)max; f++)
            if (f != errfd && f != logfd)
                close(f);
    }

    snprintf(env, sizeof env, "%s", p->environment);
    for (tok = strtok_r(env, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        tok = trim(tok);
        if (!*tok)
            continue;
        eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = '\0';
        if (setenv(trim(tok), eq + 1, 1) != 0)
            child_fail(errfd, errno);
    }

    if (sv_is_root && p->user[0]) {
        struct passwd *pw = getpwnam(p->user);
        if (!pw)
            child_fail(errfd, ENOENT);
        if (initgroups(p->user, pw->pw_gid) != 0 ||
            setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0)
            child_fail(errfd, errno);
    }

    execvp(p->argv[0], p->argv);
    child_fail(errfd, errno);
}

#define SV_LINE_MAX 4096

static void note_pid(cfg *c, program *p, int level, uint32_t pid,
                     const char *fmt, ...)
{
    char buf[SV_LINE_MAX];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, T(fmt), ap);
    va_end(ap);
    sv_log_line_pid(c, SV_SRC_SVCMAN, level, pid, p->name, buf, strlen(buf));
}

void proc_note_level(cfg *c, program *p, int level, const char *fmt, ...)
{
    char buf[SV_LINE_MAX];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, T(fmt), ap);
    va_end(ap);
    sv_log_line_pid(c, SV_SRC_SVCMAN, level, (uint32_t)p->pid, p->name,
                    buf, strlen(buf));
}

void proc_note(cfg *c, program *p, const char *fmt, ...)
{
    char buf[SV_LINE_MAX];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, T(fmt), ap);
    va_end(ap);
    sv_log_line_pid(c, SV_SRC_SVCMAN, 6, (uint32_t)p->pid, p->name,
                    buf, strlen(buf));
}

/* "exit status 3" or "terminated by SIGKILL", as supervisord words it */
static const char *exit_desc(int status, char *buf, size_t n)
{
    if (status < 0)
        snprintf(buf, n, T("terminated by SIG%s"), signal_name(-status));
    else
        snprintf(buf, n, T("exit status %d"), status);
    return buf;
}

/* a line longer than the buffer is emitted in chunks, kept printable */
static long g_dbg_bytes, g_dbg_lines;

static void emit_line(cfg *c, program *p, const char *buf, size_t len)
{
    size_t i, printable = 0;

    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        len--;
    if (len == 0)
        return;
    for (i = 0; i < len; i++)
        if ((unsigned char)buf[i] >= 0x20 || buf[i] == '\t')
            printable++;
    if (printable * 2 < len)
        return;                     /* binary garbage: drop the line */
    g_dbg_lines++;
    sv_log_line_pid(c, SV_SRC_SVCMAN, 6, (uint32_t)p->pid, p->name, buf, len);
}

/* 200ms tick: drain every child pipe down to EAGAIN, never block */
void proc_drain(cfg *c)
{
    int i;

    for (i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        char buf[4096];
        ssize_t n;

        if (p->log_fd < 0)
            continue;
        if (!p->linebuf) {
            p->linebuf = xmalloc(SV_LINE_MAX);
            p->linelen = 0;
        }
        while ((n = read(p->log_fd, buf, sizeof buf)) > 0) {
            ssize_t k;
            g_dbg_bytes += n;

            for (k = 0; k < n; k++) {
                if (buf[k] == '\n') {
                    emit_line(c, p, p->linebuf, p->linelen);
                    p->linelen = 0;
                    continue;
                }
                if (p->linelen >= SV_LINE_MAX - 1) {
                    emit_line(c, p, p->linebuf, p->linelen);
                    p->linelen = 0;
                }
                p->linebuf[p->linelen++] = buf[k];
            }
        }
        if (getenv("SVCMAN_LOG_DEBUG"))
            fprintf(stderr, T("dbg drain %s: bytes=%ld lines=%ld linelen=%zu n=%zd\n"),
                    p->name, g_dbg_bytes, g_dbg_lines, p->linelen, n);
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            n = 0;
        if (n == 0) {               /* EOF: child gone, no more writers */
            if (p->linelen)
                emit_line(c, p, p->linebuf, p->linelen);
            p->linelen = 0;
            close(p->log_fd);
            p->log_fd = -1;
        }
    }
}

int sv_runtime_active = 0;

int proc_start(cfg *c, program *p, char *err, size_t errlen)
{
    int fds[2];
    int lp[2];
    int child_err = 0;
    ssize_t got;
    pid_t pid;

    if (p->pid > 0) {
        snprintf(err, errlen, T("%s: already running (pid %d)"), p->name, (int)p->pid);
        return 1;
    }
    if (p->nlistens > 0 && sv_listen_any_active(p)) {
        p->state = ST_BLOCKED;
        p->restart_at = 0;
        p->listen_killed = 0;
        snprintf(p->err, sizeof p->err, T("listen address already in use"));
        proc_note_level(c, p, 4, T("blocked: %s listen address is already in use"),
                        p->name);
        snprintf(err, errlen, T("%s: listen address already in use"), p->name);
        return -2;
    }
    if (pipe(lp) != 0) {
        snprintf(err, errlen, T("%s: pipe: %s"), p->name, strerror(errno));
        return -1;
    }
    fcntl(lp[1], F_SETFD, FD_CLOEXEC);
    {
        int fl = fcntl(lp[0], F_GETFL, 0);
        if (fl >= 0)
            fcntl(lp[0], F_SETFL, fl | O_NONBLOCK);
    }
    if (pipe(fds) != 0) {
        snprintf(err, errlen, T("%s: pipe: %s"), p->name, strerror(errno));
        close(lp[0]);
        close(lp[1]);
        return -1;
    }
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    pid = fork();
    if (pid < 0) {
        snprintf(err, errlen, T("%s: fork: %s"), p->name, strerror(errno));
        close(fds[0]);
        close(fds[1]);
        close(lp[0]);
        close(lp[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        close(lp[0]);
        child_setup(p, lp[1], fds[1]);
        _exit(127);
    }

    close(fds[1]);
    close(lp[1]);
    got = read(fds[0], &child_err, sizeof child_err);
    close(fds[0]);
    if (got == (ssize_t)sizeof child_err) {
        int st;
        close(lp[0]);
        waitpid(pid, &st, 0);
        p->start_attempts++;
        p->state = ST_FATAL;
        snprintf(err, errlen, T("%s: exec failed: %s"), p->name, errno_hint(child_err));
        return -1;
    }

    if (p->log_fd >= 0)
        close(p->log_fd);
    p->log_fd = lp[0];
    p->linelen = 0;
    if (p->legacy_logfile && !p->legacy_warned) {
        p->legacy_warned = 1;
        proc_note_level(c, p, 4, T("%s: logfile ignored, logs go to svcmanlogd"),
                        p->name);
    }
    p->pid = pid;
    p->state = ST_STARTING;
    p->launched_at = now_sec();
    p->started_at = p->launched_at;
    p->exit_status = 0;
    p->listen_killed = 0;
    p->err[0] = '\0';
    p->start_attempts++;
    proc_note(c, p, T("spawned: '%s' with pid %d"), p->name, (int)pid);
    return 0;
}

int proc_stop(cfg *c, program *p, char *err, size_t errlen)
{
    int i, st = 0;
    long waited = 0;
    uint32_t cpid;

    if (p->pid <= 0) {
        p->state = ST_STOPPED;
        return 0;
    }
    cpid = (uint32_t)p->pid;      /* remembered: p->pid is cleared on reap */
    proc_note(c, p, T("waiting for %s to stop"), p->name);

    if (kill(-p->pid, p->stopsignal) != 0 && kill(p->pid, p->stopsignal) != 0) {
        if (errno == ESRCH) {
            waitpid(p->pid, &st, WNOHANG);
            p->pid = 0;
            p->state = ST_STOPPED;
            p->restart_at = 0;
            return 0;
        }
        snprintf(err, errlen, T("%s: kill: %s"), p->name, errno_hint(errno));
        return -1;
    }

    for (waited = 0; waited < (long)p->stopwaitsecs * 1000; waited += 100) {
        if (waitpid(p->pid, &st, WNOHANG) != p->pid) {
            usleep(100000);
            continue;
        }
        p->pid = 0;
        p->state = ST_STOPPED;
        p->restart_at = 0;
        p->exit_status = WIFEXITED(st) ? WEXITSTATUS(st)
                        : WIFSIGNALED(st) ? -WTERMSIG(st) : -1;
        {
            char d[64];
            note_pid(c, p, 6, cpid, T("stopped: %s (%s; expected)"),
                     p->name, exit_desc(p->exit_status, d, sizeof d));
        }
        return 0;
    }

    proc_note_level(c, p, 4, T("killing %s (pid %d) with SIGKILL"),
                    p->name, (int)cpid);
    kill(-p->pid, SIGKILL);
    kill(p->pid, SIGKILL);
    for (i = 0; i < 50; i++) {
        if (waitpid(p->pid, &st, WNOHANG) != p->pid) {
            usleep(100000);
            continue;
        }
        p->pid = 0;
        p->state = ST_STOPPED;
        p->restart_at = 0;
        p->exit_status = WIFEXITED(st) ? WEXITSTATUS(st)
                        : WIFSIGNALED(st) ? -WTERMSIG(st) : -1;
        {
            char d[64];
            note_pid(c, p, 6, cpid, T("stopped: %s (%s; expected)"),
                     p->name, exit_desc(p->exit_status, d, sizeof d));
        }
        return 0;
    }
    snprintf(err, errlen, T("%s: child did not reap after SIGKILL"), p->name);
    return -1;
}

int proc_start_tree(cfg *c, program *root, char *out, size_t outlen,
                    char *err, size_t errlen)
{
    program *order[SV_MAX_PROGS];
    int n, i, len;

    n = graph_collect_start(c, root, order, SV_MAX_PROGS, err, errlen);
    if (n < 0)
        return -1;

    for (i = 0; i < n; i++) {
        program *p = order[i];
        char sub[256];
        int rc;

        if (p->pid > 0) {
            /* legacy fast-path for startsecs services only: a listen= service
             * must wait for its addresses (or the timeout kill), never be
             * forced to RUNNING just because someone called start again */
            if (p->nlistens == 0 && p->state == ST_STARTING &&
                now_sec() - p->launched_at >= 1)
                p->state = ST_RUNNING;
            continue;
        }
        p->backoff_delay = 0;
        p->start_failures = 0;
        p->restart_at = 0;
        rc = proc_start(c, p, sub, sizeof sub);
        if (rc == -2) {                 /* held in BLOCKED, do not overwrite */
            snprintf(err, errlen, "%s", sub);
            if (p != root)
                snprintf(err, errlen, T("dependency %s is blocked: %s"),
                         p->name, sub);
            return -1;
        }
        if (rc != 0) {
            p->state = (p == root) ? ST_DEP_FAIL : ST_FATAL;
            snprintf(err, errlen, "%s", sub);
            if (p != root)
                snprintf(err, errlen, T("dependency %s failed to start: %s"),
                         p->name, sub);
            return -1;
        }
        if (outlen) {
            len = (int)strlen(out);
            if (len < (int)outlen)
                snprintf(out + len, outlen - (size_t)len,
                         T("spawned: '%s' with pid %d\n"),
                         p->name, (int)p->pid);
        }
    }
    return 0;
}

int proc_stop_tree(cfg *c, program *root, char *out, size_t outlen,
                   char *err, size_t errlen)
{
    program *order[SV_MAX_PROGS];
    int n, i;

    n = graph_collect_start(c, root, order, SV_MAX_PROGS, err, errlen);
    if (n < 0)
        return -1;

    /* stop self first, then dependencies that nobody else still needs */
    for (i = n - 1; i >= 0; i--) {
        program *p = order[i];
        char sub[256];
        int len;

        if (i != n - 1 && still_needed(c, (int)(p - c->progs)))
            continue;
        if (p->pid <= 0) {
            p->state = ST_STOPPED;
            continue;
        }
        if (proc_stop(c, p, sub, sizeof sub) != 0) {
            snprintf(err, errlen, "%s", sub);
            return -1;
        }
        if (outlen) {
            len = (int)strlen(out);
            if (len < (int)outlen)
                snprintf(out + len, outlen - (size_t)len, T("stopped: %s\n"),
                         p->name);
        }
    }
    return 0;
}

static void schedule_restart(cfg *c, program *p, long now, uint32_t cpid)
{
    p->state = ST_BACKOFF;
    p->backoff_delay = p->backoff_delay ? p->backoff_delay * 2 : 1;
    if (p->backoff_delay > 30)
        p->backoff_delay = 30;
    p->restart_at = now + p->backoff_delay;
    {
        char d[64];
        snprintf(p->err, sizeof p->err, "%s",
                 exit_desc(p->exit_status, d, sizeof d));
        note_pid(c, p, 4, cpid, T("exited: %s (%s; not expected)"), p->name, d);
    }
}

/* Reap every exited child, whoever it is. The SIGCHLD self-pipe (reap.c)
 * calls this from the event loop and proc_poll() calls it again on every
 * tick as a safety net, so no child can stay a zombie: a pid that matches
 * no program (an orphaned grandchild adopted through the child subreaper,
 * or a process that was already written off) is collected here as well. */
int proc_reap(cfg *c)
{
    int reaped = 0;
    long now = now_sec();

    for (;;) {
        int st = 0;
        pid_t pid;
        program *p = NULL;
        int k, prev;

        pid = waitpid(-1, &st, WNOHANG);
        if (pid < 0 && errno == EINTR)
            continue;
        if (pid <= 0)
            break;
        reaped++;
        for (k = 0; k < c->nprogs; k++)
            if (c->progs[k].pid == pid) {
                p = &c->progs[k];
                break;
            }
        if (!p) {
            char d[64];
            int code = WIFEXITED(st) ? WEXITSTATUS(st)
                     : WIFSIGNALED(st) ? -WTERMSIG(st) : -1;
            dlog(c, T("reaped stray child pid %d (%s)"), (int)pid,
                 exit_desc(code, d, sizeof d));
            continue;
        }

        prev = p->state;
        {
        uint32_t cpid = (uint32_t)pid;
        p->pid = 0;
        proc_drain(c);
        p->exit_status = WIFEXITED(st) ? WEXITSTATUS(st)
                        : WIFSIGNALED(st) ? -WTERMSIG(st) : -1;

        if (p->exit_status == 0) {         /* clean exit: never restarted */
            p->state = ST_STOPPED;
            snprintf(p->err, sizeof p->err, T("exited (status 0)"));
            {
                char d[64];
                note_pid(c, p, 6, cpid, T("exited: %s (%s; expected)"),
                         p->name, exit_desc(0, d, sizeof d));
            }
            continue;
        }
        if (prev == ST_RUNNING && p->autorestart && sv_runtime_active) {
            schedule_restart(c, p, now, cpid);
            continue;
        }
        if (prev == ST_STARTING) {         /* died before reaching RUNNING */
            int listen_timeout = p->listen_killed;

            p->listen_killed = 0;
            p->start_failures++;
            if (sv_runtime_active && p->startretries > 0 &&
                p->start_failures <= p->startretries) {
                p->state = ST_BACKOFF;
                p->backoff_delay = p->backoff_delay ? p->backoff_delay * 2 : 1;
                if (p->backoff_delay > 30)
                    p->backoff_delay = 30;
                p->restart_at = now + p->backoff_delay;
                if (listen_timeout)
                    snprintf(p->err, sizeof p->err,
                             T("did not listen within %d seconds (attempt %d/%d)"),
                             p->listen_timeout, p->start_failures,
                             p->startretries + 1);
                else
                    snprintf(p->err, sizeof p->err,
                             T("exited during startup (attempt %d/%d)"),
                             p->start_failures, p->startretries + 1);
                if (!listen_timeout) {
                    char d[64];
                    note_pid(c, p, 4, cpid, T("exited: %s (%s; not expected)"),
                             p->name,
                             exit_desc(p->exit_status, d, sizeof d));
                }
                continue;
            }
            p->state = ST_FATAL;
            if (listen_timeout)
                snprintf(p->err, sizeof p->err,
                         T("did not listen within %d seconds (attempt %d/%d)"),
                         p->listen_timeout, p->start_failures,
                         p->startretries + 1);
            else
                snprintf(p->err, sizeof p->err,
                         T("exited during startup (attempt %d/%d)"),
                         p->start_failures, p->startretries + 1);
            note_pid(c, p, 3, cpid,
                     T("gave up: %s entered FATAL state, too many start "
                       "retries too quickly"), p->name);
            continue;
        }
        p->state = ST_FATAL;
        snprintf(p->err, sizeof p->err, T("exited unexpectedly (status %d)"),
                 p->exit_status);
        {
            char d[64];
            note_pid(c, p, 4, cpid, T("exited: %s (%s; not expected)"),
                     p->name, exit_desc(p->exit_status, d, sizeof d));
        }
        }
    }
    return reaped;
}

void proc_poll(cfg *c)
{
    int i;
    long now = now_sec();

    for (i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        if (p->state == ST_STARTING && p->pid > 0 && p->nlistens > 0) {
            /* with listen= declared, the addresses replace startsecs as the
             * readiness signal; missing them in time gets the process killed */
            if (sv_listen_all_ready(p)) {
                p->state = ST_RUNNING;
                p->start_failures = 0;
                p->listen_killed = 0;
                proc_note(c, p, T("success: %s entered RUNNING state, all "
                                  "listen addresses are ready"), p->name);
            } else if (!p->listen_killed && p->listen_timeout > 0 &&
                       now - p->launched_at >= p->listen_timeout) {
                snprintf(p->err, sizeof p->err,
                         T("did not listen within %d seconds"),
                         p->listen_timeout);
                proc_note_level(c, p, 4,
                                T("timeout: %s did not listen within %d "
                                  "seconds, killing it (attempt %d/%d)"),
                                p->name, p->listen_timeout,
                                p->start_failures + 1, p->startretries + 1);
                p->listen_killed = 1;
                kill(-p->pid, SIGKILL);
                kill(p->pid, SIGKILL);
            }
        } else if (p->state == ST_STARTING && p->pid > 0 &&
            now - p->launched_at >= p->startsecs && kill(p->pid, 0) == 0) {
            p->state = ST_RUNNING;
            p->start_failures = 0;
            proc_note(c, p, T("success: %s entered RUNNING state, process has "
                              "stayed up for > than %d seconds (startsecs)"),
                      p->name, (int)p->startsecs);
        }
        if (p->state == ST_RUNNING && p->backoff_delay > 0 &&
            now - p->launched_at >= 10)
            p->backoff_delay = 0;      /* stable run: reset the backoff */
    }

    proc_reap(c);

    if (!sv_runtime_active)
        return;
    for (i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        char err[256];

        if (p->state != ST_BACKOFF || p->pid > 0 ||
            p->restart_at == 0 || now < p->restart_at)
            continue;
        /* autorestart covers post-RUNNING exits; start_failures covers
         * a program that keeps dying before it ever reaches RUNNING */
        if (!p->autorestart &&
            !(p->start_failures > 0 && p->start_failures <= p->startretries))
            continue;
        p->restart_at = 0;
        {
            int rc = proc_start(c, p, err, sizeof err);
            if (rc == 0) {
                /* proc_start already logged "spawned:" */
            } else if (rc == -2) {
                /* the address was taken meanwhile: hold in BLOCKED, no retry */
            } else {
                p->state = ST_BACKOFF;
                p->backoff_delay = p->backoff_delay ? p->backoff_delay * 2 : 1;
                if (p->backoff_delay > 30)
                    p->backoff_delay = 30;
                p->restart_at = now + p->backoff_delay;
                proc_note_level(c, p, 3, T("spawnerr: %s"), err);
            }
        }
    }
}

void proc_stop_all(cfg *c)
{
    int i, running;

    do {
        running = 0;
        for (i = 0; i < c->nprogs; i++)
            if (c->progs[i].pid > 0)
                running++;
        if (!running)
            break;
        for (i = 0; i < c->nprogs; i++) {
            char err[256];
            if (c->progs[i].pid > 0 && !still_needed(c, i)) {
                proc_stop(c, &c->progs[i], err, sizeof err);
                break;
            }
        }
        if (i == c->nprogs) {   /* pure cycle safety net: force stop all */
            for (i = 0; i < c->nprogs; i++) {
                char err[256];
                if (c->progs[i].pid > 0)
                    proc_stop(c, &c->progs[i], err, sizeof err);
            }
            break;
        }
    } while (1);
}
