#include "svcman.h"

const char *state_name(int state)
{
    switch (state) {
    case ST_STOPPED:  return "STOPPED";
    case ST_STARTING: return "STARTING";
    case ST_RUNNING:  return "RUNNING";
    case ST_BACKOFF:  return "BACKOFF";
    case ST_FATAL:    return "FATAL";
    case ST_DEP_FAIL: return "DEP_FAIL";
    case ST_BLOCKED:  return "BLOCKED";
    }
    return "UNKNOWN";
}

void cfg_defaults(cfg *c)
{
    memset(c, 0, sizeof *c);
    snprintf(c->sockfile, sizeof c->sockfile, "%s", SV_DEFAULT_SOCK);
    snprintf(c->pidfile, sizeof c->pidfile, "%s", SV_DEFAULT_PID);
    snprintf(c->logfile, sizeof c->logfile, "%s", SV_DEFAULT_LOG);
    c->log_maxbytes = 10L * 1024 * 1024;
    c->log_backups = 5;
    c->sock_perm = 0600;
    snprintf(c->logdir, sizeof c->logdir, PREFIX "/var/log");
    snprintf(c->log_socket, sizeof c->log_socket, "%s", SV_DEFAULT_LOG_SOCK);
    snprintf(c->lang, sizeof c->lang, "auto");
    snprintf(c->program_dirs[0], sizeof c->program_dirs[0], "%s",
             SV_DEFAULT_PROGDIR);
    c->nprogram_dirs = 1;
    snprintf(c->enable_dirs[0], sizeof c->enable_dirs[0], "%s",
             SV_DEFAULT_WANTS);
    c->nenable_dirs = 1;
    c->minfds = 1024;
    c->minprocs = 200;
    c->dbus_on = 0;
    c->dbus_bus = SV_BUS_AUTO;
    snprintf(c->dbus_provider, sizeof c->dbus_provider, "%s", "auto");
    c->dbus_provider_wait = 10;
    c->dbus_policy = SV_DPOL_OWN;
}

program *cfg_find(cfg *c, const char *name)
{
    int i;
    for (i = 0; i < c->nprogs; i++)
        if (strcmp(c->progs[i].name, name) == 0)
            return &c->progs[i];
    return NULL;
}

static int valid_name(const char *name)
{
    const char *p;

    if (!*name || strlen(name) >= SV_NAME_MAX)
        return 0;
    for (p = name; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.')
            return 0;
    return 1;
}

static int add_prog(cfg *c, const char *name, const char *source, int is_static,
                    char *err, size_t errlen)
{
    program *p;

    if (!valid_name(name)) {
        snprintf(err, errlen, T("%s: invalid program name '%s'"), source, name);
        return -1;
    }
    if (cfg_find(c, name)) {
        snprintf(err, errlen, T("%s: duplicate program '%s'"), source, name);
        return -1;
    }
    if (c->nprogs >= SV_MAX_PROGS) {
        snprintf(err, errlen, T("too many programs (max %d)"), SV_MAX_PROGS);
        return -1;
    }
    p = &c->progs[c->nprogs++];
    memset(p, 0, sizeof *p);
    snprintf(p->name, sizeof p->name, "%s", name);
    snprintf(p->source, sizeof p->source, "%s", source);
    p->is_static = is_static;
    p->stopsignal = SIGTERM;
    p->stopwaitsecs = 10;
    p->startsecs = 1;
    p->startretries = 3;
    p->listen_timeout = 10;
    p->log_maxbytes = 10L * 1024 * 1024;
    p->log_backups = 5;
    p->log_fd = -1;
    p->state = ST_STOPPED;
    if (strlen(c->logdir) + strlen(name) + 6 < sizeof p->logfile) {
        strcpy(p->logfile, c->logdir);
        strcat(p->logfile, "/");
        strcat(p->logfile, name);
        strcat(p->logfile, ".log");
    } else {
        p->logfile[0] = '\0';
    }
    return 0;
}

void prog_build_argv(program *p)
{
    memcpy(p->argbuf, p->command, sizeof p->argbuf);
    p->argc = split_args(p->argbuf, p->argv, SV_MAX_ARGS);
}

void prog_build_deps(program *p)
{
    char *tok, *save;

    p->ndeps = 0;
    memcpy(p->depstr, p->depsrc, sizeof p->depstr);
    for (tok = strtok_r(p->depstr, ",", &save); tok;
         tok = strtok_r(NULL, ",", &save)) {
        tok = trim(tok);
        if (!*tok)
            continue;
        if (p->ndeps >= SV_MAX_DEPS || !valid_name(tok)) {
            p->ndeps = -1;
            return;
        }
        p->deps[p->ndeps++] = tok;
    }
}

/* tcp:PORT | udp:PORT | unix:/PATH, 0 on success */
static int parse_listen_item(const char *raw, sv_listen *out)
{
    char buf[SV_PATHMAX];
    char *v, *end;
    long port;

    if (!raw || copy_trim(buf, sizeof buf, raw) != 0)
        return -1;
    v = buf;
    if (strncasecmp(v, "tcp:", 4) == 0 || strncasecmp(v, "udp:", 4) == 0) {
        int is_tcp = (strncasecmp(v, "tcp:", 4) == 0);
        errno = 0;
        port = strtol(v + 4, &end, 10);
        if (errno != 0 || end == v + 4 || *trim(end) != '\0' ||
            port < 1 || port > 65535)
            return -1;
        out->kind = is_tcp ? SV_LISTEN_TCP : SV_LISTEN_UDP;
        out->port = (int)port;
        out->path[0] = '\0';
        return 0;
    }
    if (strncasecmp(v, "unix:", 5) == 0) {
        v = trim(v + 5);
        if (*v != '/' || strlen(v) > 107)     /* sizeof sun_path - 1 */
            return -1;
        out->kind = SV_LISTEN_UNIX;
        out->port = 0;
        snprintf(out->path, sizeof out->path, "%s", v);
        return 0;
    }
    return -1;
}

/*
 * Parse one [program:NAME] section into p. Missing keys keep whatever
 * add_prog() seeded.
 */
int cfg_prog_parse(ini_doc *d, const char *section, program *p,
                   char *err, size_t errlen)
{
    const char *v;
    char tmp[SV_PATHMAX];

    if ((v = ini_get(d, section, "command"))) {
        if (copy_trim(p->command, sizeof p->command, v) != 0) {
            snprintf(err, errlen, T("%s: command too long"), section);
            return -1;
        }
    }
    if (p->command[0] == '\0') {
        snprintf(err, errlen, T("%s: missing command"), section);
        return -1;
    }

    prog_build_argv(p);
    if (p->argc <= 0 || !p->argv[0]) {
        snprintf(err, errlen, T("%s: bad command line"), section);
        return -1;
    }

    /* listen= is repeatable: walk every pair of this section */
    p->nlistens = 0;
    {
        int i;
        for (i = 0; i < d->n; i++) {
            if (strcasecmp(d->it[i].sec, section) != 0 ||
                strcasecmp(d->it[i].key, "listen") != 0)
                continue;
            if (p->nlistens >= SV_MAX_LISTEN) {
                snprintf(err, errlen, T("%s: too many listen entries (max %d)"),
                         section, SV_MAX_LISTEN);
                return -1;
            }
            if (parse_listen_item(d->it[i].val, &p->listens[p->nlistens]) != 0) {
                copy_trim(tmp, sizeof tmp, d->it[i].val);
                snprintf(err, errlen,
                         T("%s: bad listen '%s' (expect tcp:PORT, udp:PORT or unix:/PATH)"),
                         section, tmp);
                return -1;
            }
            p->nlistens++;
        }
    }
    if ((v = ini_get(d, section, "listen_timeout"))) {
        char *end;
        long n;
        errno = 0;
        n = strtol(v, &end, 10);
        if (errno != 0 || end == v || *trim(end) != '\0' || n < 0 || n > 3600) {
            snprintf(err, errlen, T("%s: bad listen_timeout '%s' (0..3600)"),
                     section, v);
            return -1;
        }
        p->listen_timeout = (int)n;
    }

    if ((v = ini_get(d, section, "environment")))
        copy_trim(p->environment, sizeof p->environment, v);
    if ((v = ini_get(d, section, "user")))
        copy_trim(p->user, sizeof p->user, v);
    if ((v = ini_get(d, section, "logfile"))) {
        /* accepted for compatibility, but capture always goes to svcmanlogd */
        p->legacy_logfile = 1;
        (void)copy_trim(p->logfile, sizeof p->logfile, v);
    }
    if ((v = ini_get(d, section, "logfile_maxbytes"))) {
        long n;
        if (parse_bytes(v, &n) != 0) {
            snprintf(err, errlen, T("%s: bad logfile_maxbytes '%s'"), section, v);
            return -1;
        }
        p->log_maxbytes = n;
    }
    if ((v = ini_get(d, section, "logfile_backups"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0 || n > 1000) {
            snprintf(err, errlen, T("%s: bad logfile_backups '%s'"), section, v);
            return -1;
        }
        p->log_backups = (int)n;
    }
    if ((v = ini_get(d, section, "stopsignal"))) {
        int sig = signal_from_name(v);
        if (sig < 0) {
            snprintf(err, errlen, T("%s: unknown stopsignal '%s'"), section, v);
            return -1;
        }
        p->stopsignal = sig;
    }
    if ((v = ini_get(d, section, "stopwaitsecs"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0 || n > 3600) {
            snprintf(err, errlen, T("%s: bad stopwaitsecs '%s'"), section, v);
            return -1;
        }
        p->stopwaitsecs = (int)n;
    }
    if ((v = ini_get(d, section, "startsecs"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0 || n > 3600) {
            snprintf(err, errlen, T("%s: bad startsecs '%s'"), section, v);
            return -1;
        }
        p->startsecs = (int)n;
    }
    if ((v = ini_get(d, section, "startretries"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0 || n > 100) {
            snprintf(err, errlen, T("%s: bad startretries '%s'"), section, v);
            return -1;
        }
        p->startretries = (int)n;
    }
    if ((v = ini_get(d, section, "startsecs"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0 || n > 3600) {
            snprintf(err, errlen, T("%s: bad startsecs '%s'"), section, v);
            return -1;
        }
        p->startsecs = (int)n;
    }
    if ((v = ini_get(d, section, "startretries"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0 || n > 100) {
            snprintf(err, errlen, T("%s: bad startretries '%s'"), section, v);
            return -1;
        }
        p->startretries = (int)n;
    }
    if ((v = ini_get(d, section, "autorestart"))) {
        int b = parse_bool(v);
        if (b < 0) {
            snprintf(err, errlen, T("%s: bad autorestart '%s'"), section, v);
            return -1;
        }
        p->autorestart = b;
    }
    if ((v = ini_get(d, section, "depends_on"))) {
        if (copy_trim(tmp, sizeof tmp, v) != 0 ||
            snprintf(p->depsrc, sizeof p->depsrc, "%s", tmp) >= (int)sizeof p->depsrc) {
            snprintf(err, errlen, T("%s: depends_on too long"), section);
            return -1;
        }
        prog_build_deps(p);
        if (p->ndeps < 0) {
            snprintf(err, errlen, T("%s: invalid depends_on"), section);
            return -1;
        }
    }
    return 0;
}

/* Append a comma separated list of directories to an existing set. */
static int add_dirs(char dirs[][SV_PATHMAX], int *n, const char *spec)
{
    char buf[SV_PATHMAX];
    char *p, *save = NULL;

    if (copy_trim(buf, sizeof buf, spec) != 0)
        return -1;
    for (p = strtok_r(buf, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
        char *t = trim(p);
        if (!*t)
            continue;
        if (*n >= SV_MAX_DIRS)
            return -1;
        snprintf(dirs[*n], SV_PATHMAX, "%s", t);
        (*n)++;
    }
    return 0;
}

static int read_global(cfg *c, ini_doc *d, char *err, size_t errlen)
{
    const char *v;

    if ((v = ini_get(d, "svcman", "sockfile")))
        copy_trim(c->sockfile, sizeof c->sockfile, v);
    if ((v = ini_get(d, "svcman", "sockperm"))) {
        char *end;
        long n;
        errno = 0;
        n = strtol(v, &end, 8);
        if (errno != 0 || *trim(end) != '\0' || n < 0 || n > 0777) {
            snprintf(err, errlen, T("bad sockperm '%s' (expect octal, e.g. 0600)"), v);
            return -1;
        }
        c->sock_perm = (int)n;
    }
    if ((v = ini_get(d, "svcman", "sockgroup")))
        copy_trim(c->sock_group, sizeof c->sock_group, v);
    if ((v = ini_get(d, "svcman", "pidfile")))
        copy_trim(c->pidfile, sizeof c->pidfile, v);
    if ((v = ini_get(d, "svcman", "lang")))
        copy_trim(c->lang, sizeof c->lang, v);
    if ((v = ini_get(d, "svcman", "log_socket")))
        copy_trim(c->log_socket, sizeof c->log_socket, v);
    if ((v = ini_get(d, "svcman", "subreaper"))) {
        int b = parse_bool(v);
        if (b < 0) {
            snprintf(err, errlen, T("bad subreaper '%s' (expect yes/no)"), v);
            return -1;
        }
        c->subreaper = b;
    }
    if ((v = ini_get(d, "svcman", "dbus"))) {
        int b = parse_bool(v);
        if (b < 0) {
            snprintf(err, errlen, T("bad dbus '%s' (expect yes/no)"), v);
            return -1;
        }
        c->dbus_on = b;
    }
    if ((v = ini_get(d, "svcman", "dbus_bus"))) {
        if (strcasecmp(v, "auto") == 0)
            c->dbus_bus = SV_BUS_AUTO;
        else if (strcasecmp(v, "system") == 0)
            c->dbus_bus = SV_BUS_SYSTEM;
        else if (strcasecmp(v, "session") == 0)
            c->dbus_bus = SV_BUS_SESSION;
        else {
            snprintf(err, errlen, T("bad dbus_bus '%s' (auto|system|session)"), v);
            return -1;
        }
    }
    if ((v = ini_get(d, "svcman", "dbus_name")))
        copy_trim(c->dbus_name, sizeof c->dbus_name, v);
    if ((v = ini_get(d, "svcman", "dbus_address")))
        copy_trim(c->dbus_address, sizeof c->dbus_address, v);
    if ((v = ini_get(d, "svcman", "dbus_provider")))
        copy_trim(c->dbus_provider, sizeof c->dbus_provider, v);
    if ((v = ini_get(d, "svcman", "dbus_provider_wait"))) {
        long n = strtol(v, NULL, 10);
        if (n < 1 || n > 60) {
            snprintf(err, errlen, T("bad dbus_provider_wait '%s' (1..60)"), v);
            return -1;
        }
        c->dbus_provider_wait = (int)n;
    }
    if ((v = ini_get(d, "svcman", "dbus_policy"))) {
        if (strcasecmp(v, "own") == 0)
            c->dbus_policy = SV_DPOL_OWN;
        else if (strcasecmp(v, "replace") == 0)
            c->dbus_policy = SV_DPOL_REPLACE;
        else if (strcasecmp(v, "fail") == 0)
            c->dbus_policy = SV_DPOL_FAIL;
        else {
            snprintf(err, errlen, T("bad dbus_policy '%s' (own|replace|fail)"), v);
            return -1;
        }
    }
    /* allow_uid / allow_group are repeatable */
    if ((v = ini_get(d, "svcman", "allow_uid"))) {
        char tmp[512];
        char *tok, *save = NULL;
        if (copy_trim(tmp, sizeof tmp, v) != 0) {
            snprintf(err, errlen, T("allow_uid too long"));
            return -1;
        }
        for (tok = strtok_r(tmp, ", ", &save); tok;
             tok = strtok_r(NULL, ", ", &save)) {
            long uid = strtol(tok, NULL, 10);
            if (uid < 0 || uid > 0x7fffffffL) {
                snprintf(err, errlen, T("bad allow_uid '%s'"), tok);
                return -1;
            }
            if (c->n_dbus_uid_allow >= SV_MAX_ALLOW) {
                snprintf(err, errlen, T("too many allow_uid entries (max %d)"),
                         SV_MAX_ALLOW);
                return -1;
            }
            c->dbus_uid_allow[c->n_dbus_uid_allow++] = (int)uid;
        }
    }
    if ((v = ini_get(d, "svcman", "allow_group"))) {
        char tmp[512];
        char *tok, *save = NULL;
        if (copy_trim(tmp, sizeof tmp, v) != 0) {
            snprintf(err, errlen, T("allow_group too long"));
            return -1;
        }
        for (tok = strtok_r(tmp, ", ", &save); tok;
             tok = strtok_r(NULL, ", ", &save)) {
            if (c->n_dbus_group_allow >= SV_MAX_ALLOW) {
                snprintf(err, errlen, T("too many allow_group entries (max %d)"),
                         SV_MAX_ALLOW);
                return -1;
            }
            snprintf(c->dbus_group_allow[c->n_dbus_group_allow],
                     sizeof c->dbus_group_allow[0], "%s", tok);
            c->n_dbus_group_allow++;
        }
    }
    if ((v = ini_get(d, "svcman", "logfile")))
        copy_trim(c->logfile, sizeof c->logfile, v);
    if ((v = ini_get(d, "svcman", "program_dir")) &&
        add_dirs(c->program_dirs, &c->nprogram_dirs, v) != 0) {
        snprintf(err, errlen, T("too many program_dir entries (max %d)"), SV_MAX_DIRS);
        return -1;
    }
    if ((v = ini_get(d, "svcman", "enable_dir")) &&
        add_dirs(c->enable_dirs, &c->nenable_dirs, v) != 0) {
        snprintf(err, errlen, T("too many enable_dir entries (max %d)"), SV_MAX_DIRS);
        return -1;
    }
    if ((v = ini_get(d, "svcman", "logdir")))
        copy_trim(c->logdir, sizeof c->logdir, v);
    if ((v = ini_get(d, "svcman", "logfile_maxbytes"))) {
        if (parse_bytes(v, &c->log_maxbytes) != 0) {
            snprintf(err, errlen, T("bad logfile_maxbytes '%s'"), v);
            return -1;
        }
    }
    if ((v = ini_get(d, "svcman", "logfile_backups"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0 || n > 1000) {
            snprintf(err, errlen, T("bad logfile_backups '%s'"), v);
            return -1;
        }
        c->log_backups = (int)n;
    }
    if ((v = ini_get(d, "svcman", "minfds"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0) {
            snprintf(err, errlen, T("bad minfds '%s'"), v);
            return -1;
        }
        c->minfds = n;
    }
    if ((v = ini_get(d, "svcman", "minprocs"))) {
        char *end;
        long n = strtol(v, &end, 10);
        if (*trim(end) != '\0' || n < 0) {
            snprintf(err, errlen, T("bad minprocs '%s'"), v);
            return -1;
        }
        c->minprocs = n;
    }
    return 0;
}

static int read_inline(cfg *c, ini_doc *d, const char *source, int is_static,
                       char *err, size_t errlen)
{
    int i, n = ini_count_prefix(d, "program:");

    for (i = 0; i < n; i++) {
        const char *sec = ini_section_by_prefix(d, "program:", i);
        const char *name;
        program *p;

        if (!sec)
            continue;
        name = sec + strlen("program:");
        if (add_prog(c, name, source, is_static, err, errlen) != 0)
            return -1;
        p = &c->progs[c->nprogs - 1];
        if (cfg_prog_parse(d, sec, p, err, errlen) != 0)
            return -1;
        if (is_static)
            p->enabled = 1;     /* inline sections always start with the daemon */
    }
    return 0;
}

static int load_one_program_dir(cfg *c, const char *dir,
                                char *err, size_t errlen)
{
    char pattern[SV_PATHMAX];
    glob_t g;
    size_t i;
    int rc, ret = 0;

    if (path_join(pattern, sizeof pattern, dir, "*.ini") != 0) {
        snprintf(err, errlen, T("program_dir path too long"));
        return -1;
    }
    memset(&g, 0, sizeof g);
    rc = glob(pattern, 0, NULL, &g);
    if (rc == GLOB_NOMATCH) {
        globfree(&g);
        return 0;
    }
    if (rc != 0) {
        globfree(&g);
        snprintf(err, errlen, T("%s: cannot list program directory"), dir);
        return -1;
    }
    for (i = 0; i < g.gl_pathc && ret == 0; i++) {
        ini_doc *d = ini_load_file(g.gl_pathv[i], err, errlen);
        if (!d) {
            ret = -1;
            break;
        }
        if (ini_count_prefix(d, "program:") == 0) {
            snprintf(err, errlen, T("%s: no [program:NAME] section"), g.gl_pathv[i]);
            ret = -1;
        } else {
            ret = read_inline(c, d, g.gl_pathv[i], 0, err, errlen);
        }
        ini_free(d);
    }
    globfree(&g);
    return ret;
}

static int load_program_dir(cfg *c, char *err, size_t errlen)
{
    int i;

    for (i = 0; i < c->nprogram_dirs; i++)
        if (load_one_program_dir(c, c->program_dirs[i], err, errlen) != 0)
            return -1;
    return 0;
}

static void mark_enabled(cfg *c)
{
    int i;
    char link[SV_PATHMAX];
    struct stat st;

    for (i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        int d;
        if (p->is_static) {
            p->enabled = 1;
            continue;
        }
        p->enabled = 0;
        for (d = 0; d < c->nenable_dirs && !p->enabled; d++) {
            if (path_join(link, sizeof link, c->enable_dirs[d], p->name) != 0)
                continue;
            snprintf(link + strlen(link), sizeof link - strlen(link), T(".ini"));
            p->enabled = (lstat(link, &st) == 0 &&
                          (S_ISLNK(st.st_mode) || S_ISREG(st.st_mode)));
        }
    }
}

static int load_common(cfg *c, const char *path, ini_doc **out,
                       char *err, size_t errlen)
{
    struct stat st;
    ini_doc *d;

    cfg_defaults(c);
    snprintf(c->confpath, sizeof c->confpath, "%s", path);
    if (stat(path, &st) != 0) {
        if (errno == ENOENT)
            return -2;      /* caller may fall back to defaults */
        snprintf(err, errlen, "%s: %s", path, strerror(errno));
        return -1;
    }
    d = ini_load_file(path, err, errlen);
    if (!d)
        return -1;
    if (read_global(c, d, err, errlen) != 0) {
        ini_free(d);
        return -1;
    }
    *out = d;
    return 0;
}

int cfg_load_light(cfg *c, const char *path, char *err, size_t errlen)
{
    ini_doc *d = NULL;
    int rc = load_common(c, path, &d, err, errlen);

    if (rc == 0)
        ini_free(d);
    return rc;
}

int cfg_load_full(cfg *c, const char *path, char *err, size_t errlen)
{
    ini_doc *d = NULL;
    int rc = load_common(c, path, &d, err, errlen);

    if (rc == -2) {
        /* no main config: defaults still allow program_dir to work */
        if (load_program_dir(c, err, errlen) != 0 ||
            graph_validate(c, err, errlen) != 0)
            return -1;
        mark_enabled(c);
        return 0;
    }
    if (rc != 0)
        return -1;

    if (read_inline(c, d, path, 1, err, errlen) != 0) {
        ini_free(d);
        return -1;
    }
    ini_free(d);

    if (load_program_dir(c, err, errlen) != 0)
        return -1;
    if (graph_validate(c, err, errlen) != 0)
        return -1;
    mark_enabled(c);
    return 0;
}
