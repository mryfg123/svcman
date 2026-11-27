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

int sv_runtime_active = 0;

int proc_start(cfg *c, program *p, char *err, size_t errlen)
{
    int fds[2];
    int child_err = 0;
    ssize_t got;
    pid_t pid;

    if (p->pid > 0) {
        snprintf(err, errlen, "%s: already running (pid %d)", p->name, (int)p->pid);
        return 1;
    }
    if (log_open(p) != 0) {
        snprintf(err, errlen, "%s: cannot open logfile %s: %s",
                 p->name, p->logfile, errno_hint(errno));
        return -1;
    }
    if (pipe(fds) != 0) {
        snprintf(err, errlen, "%s: pipe: %s", p->name, strerror(errno));
        return -1;
    }
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    pid = fork();
    if (pid < 0) {
        snprintf(err, errlen, "%s: fork: %s", p->name, strerror(errno));
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        child_setup(p, p->log_fd, fds[1]);
        _exit(127);
    }

    close(fds[1]);
    got = read(fds[0], &child_err, sizeof child_err);
    close(fds[0]);
    if (got == (ssize_t)sizeof child_err) {
        int st;
        waitpid(pid, &st, 0);
        p->start_attempts++;
        p->state = ST_FATAL;
        snprintf(err, errlen, "%s: exec failed: %s", p->name, errno_hint(child_err));
        return -1;
    }

    p->pid = pid;
    p->state = ST_STARTING;
    p->launched_at = now_sec();
    p->started_at = p->launched_at;
    p->exit_status = 0;
    p->start_attempts++;
    dlog(c, "started %s (pid %d): %s", p->name, (int)pid, p->command);
    log_write(p, "[svcman] started pid=%d cmd=%s\n", (int)pid, p->command);
    return 0;
}

int proc_stop(cfg *c, program *p, char *err, size_t errlen)
{
    int i, st = 0;
    long waited = 0;

    if (p->pid <= 0) {
        p->state = ST_STOPPED;
        return 0;
    }
    dlog(c, "stopping %s (pid %d) with SIG%s", p->name, (int)p->pid,
         signal_name(p->stopsignal));

    if (kill(-p->pid, p->stopsignal) != 0 && kill(p->pid, p->stopsignal) != 0) {
        if (errno == ESRCH) {
            waitpid(p->pid, &st, WNOHANG);
            p->pid = 0;
            p->state = ST_STOPPED;
            p->restart_at = 0;
            return 0;
        }
        snprintf(err, errlen, "%s: kill: %s", p->name,
                 errno_hint(errno));
        return -1;
    }

    for (waited = 0; waited < (long)p->stopwaitsecs * 1000; waited += 100) {
        pid_t r = waitpid(p->pid, &st, WNOHANG);
        if (r == p->pid) {
            p->pid = 0;
            p->state = ST_STOPPED;
            p->restart_at = 0;
            p->exit_status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            log_write(p, "[svcman] stopped status=%d\n", p->exit_status);
            return 0;
        }
        usleep(100000);
    }

    dlog(c, "%s did not exit within %ds, sending SIGKILL",
         p->name, p->stopwaitsecs);
    kill(-p->pid, SIGKILL);
    kill(p->pid, SIGKILL);
    for (i = 0; i < 50; i++) {
        if (waitpid(p->pid, &st, WNOHANG) == p->pid) {
            p->pid = 0;
            p->state = ST_STOPPED;
            p->restart_at = 0;
            p->exit_status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            log_write(p, "[svcman] killed after timeout\n");
            return 0;
        }
        usleep(100000);
    }
    snprintf(err, errlen, "%s: child did not reap after SIGKILL", p->name);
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
            if (p->state == ST_STARTING && now_sec() - p->launched_at >= 1)
                p->state = ST_RUNNING;
            continue;
        }
        p->backoff_delay = 0;
        p->start_failures = 0;
        p->restart_at = 0;
        rc = proc_start(c, p, sub, sizeof sub);
        if (rc != 0) {
            p->state = (p == root) ? ST_DEP_FAIL : ST_FATAL;
            snprintf(err, errlen, "%s", sub);
            if (p != root)
                snprintf(err, errlen, "dependency %s failed to start: %s",
                         p->name, sub);
            return -1;
        }
        if (outlen) {
            len = (int)strlen(out);
            if (len < (int)outlen)
                snprintf(out + len, outlen - (size_t)len, "started %s (pid %d)\n",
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
                snprintf(out + len, outlen - (size_t)len, "stopped %s\n", p->name);
        }
    }
    return 0;
}

static void schedule_restart(cfg *c, program *p, long now)
{
    p->state = ST_BACKOFF;
    p->backoff_delay = p->backoff_delay ? p->backoff_delay * 2 : 1;
    if (p->backoff_delay > 30)
        p->backoff_delay = 30;
    p->restart_at = now + p->backoff_delay;
    snprintf(p->err, sizeof p->err, "exited with status %d", p->exit_status);
    dlog(c, "%s exited with status %d, restarting in %ds",
         p->name, p->exit_status, p->backoff_delay);
    log_write(p, "[svcman] unexpected exit status=%d, restart in %ds\n",
              p->exit_status, p->backoff_delay);
}

void proc_poll(cfg *c)
{
    int i;
    long now = now_sec();

    for (i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        if (p->state == ST_STARTING && p->pid > 0 &&
            now - p->launched_at >= p->startsecs && kill(p->pid, 0) == 0) {
            p->state = ST_RUNNING;
            p->start_failures = 0;
        }
        if (p->state == ST_RUNNING && p->backoff_delay > 0 &&
            now - p->launched_at >= 10)
            p->backoff_delay = 0;      /* stable run: reset the backoff */
    }

    for (;;) {
        int st = 0;
        pid_t pid = waitpid(-1, &st, WNOHANG);
        program *p = NULL;
        int k, prev;

        if (pid <= 0)
            break;
        for (k = 0; k < c->nprogs; k++)
            if (c->progs[k].pid == pid) {
                p = &c->progs[k];
                break;
            }
        if (!p)
            continue;

        prev = p->state;
        p->pid = 0;
        p->exit_status = WIFEXITED(st) ? WEXITSTATUS(st)
                        : WIFSIGNALED(st) ? -WTERMSIG(st) : -1;

        if (p->exit_status == 0) {         /* clean exit: never restarted */
            p->state = ST_STOPPED;
            snprintf(p->err, sizeof p->err, "exited (status 0)");
            log_write(p, "[svcman] exited status=0\n");
            continue;
        }
        if (prev == ST_RUNNING && p->autorestart && sv_runtime_active) {
            schedule_restart(c, p, now);
            continue;
        }
        if (prev == ST_STARTING) {         /* died before reaching RUNNING */
            p->start_failures++;
            if (sv_runtime_active && p->startretries > 0 &&
                p->start_failures <= p->startretries) {
                p->state = ST_BACKOFF;
                p->backoff_delay = p->backoff_delay ? p->backoff_delay * 2 : 1;
                if (p->backoff_delay > 30)
                    p->backoff_delay = 30;
                p->restart_at = now + p->backoff_delay;
                snprintf(p->err, sizeof p->err,
                         "exited during startup (attempt %d/%d)",
                         p->start_failures, p->startretries + 1);
                dlog(c, "%s died during startup (attempt %d/%d, status %d), "
                     "retry in %ds", p->name, p->start_failures,
                     p->startretries + 1, p->exit_status, p->backoff_delay);
                log_write(p, "[svcman] startup attempt %d/%d failed status=%d, "
                          "retry in %ds\n", p->start_failures,
                          p->startretries + 1, p->exit_status, p->backoff_delay);
                continue;
            }
            p->state = ST_FATAL;
            snprintf(p->err, sizeof p->err,
                     "exited during startup (attempt %d/%d)",
                     p->start_failures, p->startretries + 1);
            dlog(c, "%s gave up after %d startup attempt(s), status=%d",
                 p->name, p->start_failures, p->exit_status);
            log_write(p, "[svcman] startup failed permanently after %d attempt(s)\n",
                      p->start_failures);
            continue;
        }
        p->state = ST_FATAL;
        snprintf(p->err, sizeof p->err, "exited unexpectedly (status %d)",
                 p->exit_status);
        dlog(c, "%s exited unexpectedly, status=%d, autorestart=%s",
             p->name, p->exit_status, p->autorestart ? "yes" : "no");
        log_write(p, "[svcman] exited unexpectedly status=%d\n", p->exit_status);
    }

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
        if (proc_start(c, p, err, sizeof err) == 0) {
            dlog(c, "restarted %s (pid %d)", p->name, (int)p->pid);
            log_write(p, "[svcman] restarted pid=%d\n", (int)p->pid);
        } else {
            p->state = ST_BACKOFF;
            p->backoff_delay = p->backoff_delay ? p->backoff_delay * 2 : 1;
            if (p->backoff_delay > 30)
                p->backoff_delay = 30;
            p->restart_at = now + p->backoff_delay;
            dlog(c, "restart of %s failed: %s", p->name, err);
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
