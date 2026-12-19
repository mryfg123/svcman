#include "svcman.h"

int sv_shutdown_request = 0;

static size_t ap(char *resp, size_t cap, size_t used, const char *fmt, ...)
{
    va_list args;
    int n;

    if (used >= cap - 1)
        return cap - 1;
    va_start(args, fmt);
    n = vsnprintf(resp + used, cap - used, fmt, args);
    va_end(args);
    if (n < 0)
        return used;
    if ((size_t)n >= cap - used)
        return cap - 1;
    return used + (size_t)n;
}

static size_t err_resp(char *resp, size_t cap, int code, const char *msg)
{
    return (size_t)snprintf(resp, cap, T("ERROR %d %s\n"), code, msg);
}

static program *lookup(cfg *c, const char *name, char *resp, size_t cap)
{
    program *p = cfg_find(c, name);

    if (!p) {
        char msg[128];
        snprintf(msg, sizeof msg, T("unknown program: %s"), name);
        err_resp(resp, cap, SV_EX_CONFIG, msg);
    }
    return p;
}

static void fmt_deps(const program *p, char *buf, size_t n)
{
    int i;
    size_t used = 0;

    buf[0] = '\0';
    for (i = 0; i < p->ndeps; i++)
        used += (size_t)snprintf(buf + used, n - used, "%s%s",
                                 i ? "," : "", p->deps[i]);
    if (!p->ndeps)
        snprintf(buf, n, "-");
}

static void fmt_uptime(const program *p, char *buf, size_t n)
{
    long s;

    if (p->pid <= 0 || p->started_at <= 0) {
        snprintf(buf, n, "-");
        return;
    }
    s = now_sec() - p->started_at;
    if (s < 0)
        s = 0;
    if (s >= 3600)
        snprintf(buf, n, "%ldh%ldm", s / 3600, (s % 3600) / 60);
    else if (s >= 60)
        snprintf(buf, n, "%ldm", s / 60);
    else
        snprintf(buf, n, "%lds", s);
}

static int listen_list_equal(const program *a, const program *b)
{
    int i;

    if (a->nlistens != b->nlistens)
        return 0;
    for (i = 0; i < a->nlistens; i++) {
        if (a->listens[i].kind != b->listens[i].kind ||
            a->listens[i].port != b->listens[i].port ||
            strcmp(a->listens[i].path, b->listens[i].path) != 0)
            return 0;
    }
    return 1;
}

static int prog_equal(const program *a, const program *b)
{
    return strcmp(a->command, b->command) == 0 &&
           strcmp(a->environment, b->environment) == 0 &&
           strcmp(a->user, b->user) == 0 &&
           strcmp(a->depsrc, b->depsrc) == 0 &&
           a->stopsignal == b->stopsignal &&
           a->stopwaitsecs == b->stopwaitsecs &&
           a->autorestart == b->autorestart &&
           a->startsecs == b->startsecs &&
           a->startretries == b->startretries &&
           a->listen_timeout == b->listen_timeout &&
           listen_list_equal(a, b);
}

static int cmd_status(cfg *c, int argc, char **argv,
                      char *resp, size_t cap)
{
    size_t used = 0;

    if (argc == 2) {                     /* status <name> */
        program *p = lookup(c, argv[1], resp, cap);
        char d[512], up[32];
        if (!p)
            return -1;
        fmt_deps(p, d, sizeof d);
        fmt_uptime(p, up, sizeof up);
        used = ap(resp, cap, 0,
                  "OK\nname=%s\nstate=%s\nenabled=%s\npid=%d\nuptime=%s\n"
                  "depends_on=%s\nstartsecs=%d\nstartretries=%d\n"
                  "start_failures=%d\ncommand=%s\nlogs=svcmanlogd\nlog_state=%s\n",
                  p->name, T(state_name(p->state)), p->enabled ? T("yes") : T("no"),
                  (int)p->pid, up, d, p->startsecs, p->startretries,
                  p->start_failures, p->command,
                  sv_log_state() == SV_LOG_DIRECT ? T("direct") :
                  sv_log_state() == SV_LOG_BOOT ? T("bootstrap") :
                  T("degraded"));
        if (p->err[0])
            used = ap(resp, cap, used, "error=%s\n", p->err);
        return 0;
    }

    used = ap(resp, cap, used,
              T("OK\n%-16s %-10s %-8s %-7s %-9s %s\n"),
              T("NAME"), T("STATE"), T("ENABLED"), T("PID"), T("UPTIME"),
              T("DEPENDS"));
    for (int i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        char d[512], up[32];
        fmt_deps(p, d, sizeof d);
        fmt_uptime(p, up, sizeof up);
        if (p->pid > 0)
            used = ap(resp, cap, used, "%-16s %-10s %-8s %-7d %-9s %s\n",
                      p->name, T(state_name(p->state)), p->enabled ? T("yes") : T("no"),
                      (int)p->pid, up, d);
        else
            used = ap(resp, cap, used, "%-16s %-10s %-8s %-7s %-9s %s\n",
                      p->name, T(state_name(p->state)), p->enabled ? T("yes") : T("no"),
                      "-", "-", d);
    }
    return 0;
}

static void json_program(jsonw *w, const program *p)
{
    int i;
    long up = 0;
    int has_up = (p->pid > 0 && p->started_at > 0);

    if (has_up) {
        up = now_sec() - p->started_at;
        if (up < 0)
            up = 0;
    }
    jw_obj(w);
    jw_key(w, "name");    jw_str(w, p->name);
    jw_key(w, "state");   jw_str(w, state_name(p->state));
    jw_key(w, "enabled"); jw_bool(w, p->enabled);
    jw_key(w, "pid");
    if (p->pid > 0)
        jw_int(w, (long)p->pid);
    else
        jw_null(w);
    jw_key(w, "uptime_seconds");
    if (has_up)
        jw_int(w, up);
    else
        jw_null(w);
    jw_key(w, "depends_on"); jw_arr(w);
    for (i = 0; i < p->ndeps; i++)
        jw_str(w, p->deps[i]);
    jw_arr_end(w);
    jw_key(w, "startsecs");       jw_int(w, p->startsecs);
    jw_key(w, "startretries");    jw_int(w, p->startretries);
    jw_key(w, "start_failures");  jw_int(w, p->start_failures);
    jw_key(w, "stopsignal");      jw_str(w, signal_name(p->stopsignal));
    jw_key(w, "stopwaitsecs");    jw_int(w, p->stopwaitsecs);
    jw_key(w, "autorestart");     jw_bool(w, p->autorestart);
    jw_key(w, "command");         jw_str(w, p->command);
    jw_key(w, "log_target");      jw_str(w, "svcmanlogd");
    jw_key(w, "log_state");
    jw_str(w, sv_log_state() == SV_LOG_DIRECT ? "direct" :
              sv_log_state() == SV_LOG_BOOT ? "bootstrap" : "degraded");
    jw_key(w, "error");
    if (p->err[0])
        jw_str(w, p->err);
    else
        jw_null(w);
    jw_obj_end(w);
}

static int cmd_status_json(cfg *c, int argc, char **argv,
                           char *resp, size_t cap)
{
    jsonw w;
    int i;

    jw_init(&w);
    jw_obj(&w);
    jw_key(&w, "ok"); jw_bool(&w, 1);

    if (argc == 2) {
        program *p = lookup(c, argv[1], resp, cap);
        if (!p) {
            jw_free(&w);
            return -1;
        }
        jw_key(&w, "program");
        json_program(&w, p);
    } else {
        jw_key(&w, "daemon"); jw_obj(&w);
        jw_key(&w, "version");  jw_str(&w, SVCMAN_VERSION);
        jw_key(&w, "pid");      jw_int(&w, (long)getpid());
        jw_key(&w, "socket");   jw_str(&w, c->sockfile);
        jw_key(&w, "programs"); jw_int(&w, c->nprogs);
        jw_obj_end(&w);
        jw_key(&w, "programs"); jw_arr(&w);
        for (i = 0; i < c->nprogs; i++)
            json_program(&w, &c->progs[i]);
        jw_arr_end(&w);
    }
    jw_obj_end(&w);

    if (!jw_ok(&w)) {
        jw_free(&w);
        return (int)err_resp(resp, cap, SV_EX_CONFIG, "json encode failed");
    }
    snprintf(resp, cap, "OK\n%s\n", jw_cstr(&w));
    jw_free(&w);
    return 0;
}

static int cmd_start(cfg *c, const char *name, char *resp, size_t cap)
{
    program *p = lookup(c, name, resp, cap);
    char out[1024] = "";
    char err[512];

    if (!p)
        return -1;
    if (proc_start_tree(c, p, out, sizeof out, err, sizeof err) != 0) {
        size_t used = err_resp(resp, cap, SV_EX_CONFIG, err);
        return (int)used;
    }
    return (int)ap(resp, cap, (size_t)snprintf(resp, cap, "OK\n"), "%s", out);
}

static int cmd_stop(cfg *c, const char *name, char *resp, size_t cap)
{
    program *p = lookup(c, name, resp, cap);
    char out[1024] = "";
    char err[512];

    if (!p)
        return -1;
    if (proc_stop_tree(c, p, out, sizeof out, err, sizeof err) != 0)
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    if (!out[0])
        snprintf(out, sizeof out, T("%s: already stopped\n"), p->name);
    return (int)ap(resp, cap, (size_t)snprintf(resp, cap, "OK\n"), "%s", out);
}

static int cmd_restart(cfg *c, const char *name, char *resp, size_t cap)
{
    program *p = lookup(c, name, resp, cap);
    char out[2048] = "";
    char err[512];

    if (!p)
        return -1;
    if (proc_stop_tree(c, p, out, sizeof out, err, sizeof err) != 0)
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    if (proc_start_tree(c, p, out + strlen(out), sizeof out - strlen(out),
                        err, sizeof err) != 0)
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    return (int)ap(resp, cap, (size_t)snprintf(resp, cap, "OK\n"), "%s", out);
}

static int cmd_pid(cfg *c, const char *name, char *resp, size_t cap)
{
    if (!name || !*name)
        return (int)snprintf(resp, cap, "OK %d\n", (int)getpid());

    program *p = lookup(c, name, resp, cap);
    char msg[160];
    if (!p)
        return -1;
    if (p->pid <= 0) {
        snprintf(msg, sizeof msg, T("service not running: %s"), name);
        return (int)err_resp(resp, cap, SV_EX_NOT_RUNNING, msg);
    }
    return (int)snprintf(resp, cap, "OK %d\n", (int)p->pid);
}

static int cmd_reread(cfg *c, char *resp, size_t cap)
{
    cfg *neu = xmalloc(sizeof *neu);
    char err[256];
    size_t used;
    int i, j, changes = 0;

    if (cfg_load_full(neu, c->confpath, err, sizeof err) != 0) {
        free(neu);
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    }
    used = (size_t)snprintf(resp, cap, "OK\n");
    for (i = 0; i < neu->nprogs; i++) {
        program *np = &neu->progs[i];
        program *op = cfg_find(c, np->name);
        if (!op) {
            used = ap(resp, cap, used, "+ %s%s\n", np->name,
                      np->enabled ? "" : " (disabled)");
            changes++;
        } else if (!prog_equal(op, np)) {
            used = ap(resp, cap, used, "~ %s\n", np->name);
            changes++;
        }
    }
    for (j = 0; j < c->nprogs; j++) {
        if (!cfg_find(neu, c->progs[j].name)) {
            used = ap(resp, cap, used, "- %s\n", c->progs[j].name);
            changes++;
        }
    }
    if (!changes)
        used = ap(resp, cap, used, "no changes\n");
    free(neu);
    return (int)used;
}

static void prog_take_over(program *dst, const program *src)
{
    program tmp = *src;

    tmp.pid = 0;
    tmp.state = ST_STOPPED;
    tmp.log_fd = -1;
    tmp.start_attempts = 0;
    tmp.backoff_delay = 0;
    tmp.start_failures = 0;
    tmp.restart_at = 0;
    tmp.launched_at = 0;
    tmp.started_at = 0;
    tmp.exit_status = 0;
    tmp.err[0] = '\0';
    *dst = tmp;
    prog_build_argv(dst);
    prog_build_deps(dst);
}

static int cmd_update(cfg *c, char *resp, size_t cap)
{
    cfg *neu = xmalloc(sizeof *neu);
    char err[512];
    size_t used;
    int i, changes = 0;
    char start_list[SV_MAX_PROGS][SV_NAME_MAX];
    int nstart = 0;

    if (cfg_load_full(neu, c->confpath, err, sizeof err) != 0) {
        free(neu);
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    }

    /* remove programs that disappeared */
    for (i = c->nprogs - 1; i >= 0; i--) {
        if (!cfg_find(neu, c->progs[i].name)) {
            proc_stop(c, &c->progs[i], err, sizeof err);
            c->progs[i] = c->progs[c->nprogs - 1];
            c->nprogs--;
            /* moved by value: argv[]/deps[] point inside the struct, so the
             * self references must be rebuilt at the new address */
            prog_build_argv(&c->progs[i]);
            prog_build_deps(&c->progs[i]);
            changes++;
        }
    }
    /* update changed ones in place, add new ones */
    for (i = 0; i < neu->nprogs; i++) {
        program *np = &neu->progs[i];
        program *op = cfg_find(c, np->name);
        if (!op) {
            if (c->nprogs >= SV_MAX_PROGS) {
                free(neu);
                return (int)err_resp(resp, cap, SV_EX_CONFIG, "too many programs");
            }
            op = &c->progs[c->nprogs++];
            prog_take_over(op, np);
            changes++;
            snprintf(start_list[nstart++], SV_NAME_MAX, "%s", op->name);
        } else if (!prog_equal(op, np)) {
            if (op->pid > 0)
                proc_stop(c, op, err, sizeof err);
            prog_take_over(op, np);
            changes++;
            if (np->enabled)
                snprintf(start_list[nstart++], SV_NAME_MAX, "%s", op->name);
        } else {
            if (!op->enabled && np->enabled)
                snprintf(start_list[nstart++], SV_NAME_MAX, "%s", op->name);
            op->enabled = np->enabled;
        }
    }
    if (graph_validate(c, err, sizeof err) != 0) {
        free(neu);
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    }
    free(neu);

    used = (size_t)snprintf(resp, cap, "OK\n");
    if (!changes)
        used = ap(resp, cap, used, "no changes\n");
    else
        used = ap(resp, cap, used, "applied %d change(s)\n", changes);
    /* start newly added / changed / newly enabled programs only */
    for (i = 0; i < nstart; i++) {
        program *p = cfg_find(c, start_list[i]);
        char out[512] = "";

        if (!p || p->pid > 0 || !p->enabled)
            continue;
        if (proc_start_tree(c, p, out, sizeof out, err, sizeof err) == 0)
            used = ap(resp, cap, used, T("spawned: '%s'\n"), p->name);
        else
            used = ap(resp, cap, used, "failed %s: %s\n", p->name, err);
    }
    return (int)used;
}

static int cmd_reload(cfg *c, char *resp, size_t cap)
{
    cfg *neu = xmalloc(sizeof *neu);
    char err[256];
    int i;
    size_t used;

    if (cfg_load_full(neu, c->confpath, err, sizeof err) != 0) {
        free(neu);
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    }
    for (i = 0; i < c->nprogs; i++) {
        program *np = cfg_find(neu, c->progs[i].name);
        if (np)
            c->progs[i].enabled = np->enabled;
    }
    free(neu);
    used = (size_t)snprintf(resp, cap, T("OK\nenabled state reloaded\n"));
    return (int)used;
}

static int cmd_enable_sock(cfg *c, const char *name, char *resp, size_t cap)
{
    char out[1024] = "", err[512];
    int rc;

    if (!cfg_find(c, name))
        return (int)err_resp(resp, cap, SV_EX_CONFIG, "unknown program");
    rc = cmd_enable(c, name, out, sizeof out, err, sizeof err);
    if (rc != 0)
        return (int)err_resp(resp, cap, rc, err);
    /* refresh daemon-side enabled flags */
    cmd_reload(c, resp, cap);
    return (int)ap(resp, cap, strlen(resp), "%s", out);
}

static int cmd_disable_sock(cfg *c, const char *name, int yes,
                            char *resp, size_t cap)
{
    char warn[1024] = "", out[1024] = "", err[512];
    int count;

    if (!cfg_find(c, name))
        return (int)err_resp(resp, cap, SV_EX_CONFIG, "unknown program");
    count = cmd_disable_warn(c, name, warn, sizeof warn);
    if (count > 0 && !yes) {
        size_t used = (size_t)snprintf(resp, cap, "NEED_CONFIRM\n");
        used = ap(resp, cap, used, "%s", warn);
        used = ap(resp, cap, used,
                  "service is required by %d enabled service(s)\n", count);
        return (int)used;
    }
    if (cmd_disable(c, name, out, sizeof out, err, sizeof err) != SV_EX_OK)
        return (int)err_resp(resp, cap, SV_EX_CONFIG, err);
    cmd_reload(c, resp, cap);
    return (int)ap(resp, cap, strlen(resp), "%s", out);
}

int ctl_dispatch(cfg *c, const char *line, char *resp, size_t resplen)
{
    char buf[1024];
    char *argv[8];
    int argc;

    snprintf(buf, sizeof buf, "%s", line);
    argc = split_args(buf, argv, 8);
    if (argc <= 0)
        return (int)err_resp(resp, resplen, SV_EX_USAGE, "empty request");

    if (strcmp(argv[0], "status") == 0)
        return cmd_status(c, argc, argv, resp, resplen);
    if (strcmp(argv[0], "status-json") == 0)
        return cmd_status_json(c, argc, argv, resp, resplen);
    if (strcmp(argv[0], "start") == 0) {
        if (argc != 2)
            return (int)err_resp(resp, resplen, SV_EX_USAGE, "usage: start <name>");
        return cmd_start(c, argv[1], resp, resplen);
    }
    if (strcmp(argv[0], "stop") == 0) {
        if (argc != 2)
            return (int)err_resp(resp, resplen, SV_EX_USAGE, "usage: stop <name>");
        return cmd_stop(c, argv[1], resp, resplen);
    }
    if (strcmp(argv[0], "restart") == 0) {
        if (argc != 2)
            return (int)err_resp(resp, resplen, SV_EX_USAGE, "usage: restart <name>");
        return cmd_restart(c, argv[1], resp, resplen);
    }
    if (strcmp(argv[0], "pid") == 0)
        return cmd_pid(c, argc >= 2 ? argv[1] : NULL, resp, resplen);
    if (strcmp(argv[0], "reread") == 0)
        return cmd_reread(c, resp, resplen);
    if (strcmp(argv[0], "update") == 0)
        return cmd_update(c, resp, resplen);
    if (strcmp(argv[0], "reload") == 0)
        return cmd_reload(c, resp, resplen);
    if (strcmp(argv[0], "enable") == 0) {
        if (argc != 2)
            return (int)err_resp(resp, resplen, SV_EX_USAGE, "usage: enable <name>");
        return cmd_enable_sock(c, argv[1], resp, resplen);
    }
    if (strcmp(argv[0], "disable") == 0) {
        int yes = argc >= 3 && (strcmp(argv[2], "yes") == 0 ||
                                strcmp(argv[2], "y") == 0);
        if (argc < 2)
            return (int)err_resp(resp, resplen, SV_EX_USAGE, "usage: disable <name> [yes]");
        return cmd_disable_sock(c, argv[1], yes, resp, resplen);
    }
    if (strcmp(argv[0], "shutdown") == 0) {
        sv_shutdown_request = 1;
        return (int)snprintf(resp, resplen, T("OK\nshutting down\n"));
    }
    if (strcmp(argv[0], "ping") == 0)
        return (int)snprintf(resp, resplen, T("OK\npong\n"));
    if (strcmp(argv[0], "help") == 0) {
        return (int)snprintf(resp, resplen,
            T("OK\ncommands: status [name] | start <name> | stop <name> | "
            "restart <name> | pid [name] | reread | update | reload | "
            "enable <name> | disable <name> [yes] | ping | shutdown\n"));
    }
    return (int)err_resp(resp, resplen, SV_EX_USAGE, "unknown command");
}
