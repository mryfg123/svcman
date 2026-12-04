/*
 * svcman - a small C service manager with a UNIX-socket control plane.
 *
 * The install prefix is injected by the build system as
 *     -DPREFIX=\"/usr/local\"
 * so every path below is derived from one macro.
 */
#ifndef SVCMAN_H
#define SVCMAN_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/file.h>

#ifndef PREFIX
#define PREFIX "/usr/local"
#endif

#ifndef SVCMAN_VERSION
#define SVCMAN_VERSION "0.1.0"
#endif

/* ---- paths, all derived from PREFIX ---------------------------------- */
#define SV_CONF_PATH      PREFIX "/etc/svcman/svcman.conf"
#define SV_DEFAULT_SOCK   PREFIX "/var/run/svcman.sock"
#define SV_DEFAULT_PID    PREFIX "/var/run/svcman.pid"
#define SV_DEFAULT_LOG    PREFIX "/var/log/svcman.log"
#define SV_DEFAULT_PROGDIR PREFIX "/etc/svcman/services"
#define SV_DEFAULT_WANTS  PREFIX "/etc/svcman/enable-services"

#define SV_PATHMAX 4096
#define SV_NAME_MAX 64
#define SV_MAX_PROGS 128
#define SV_MAX_DEPS 16
#define SV_MAX_DIRS 8
#define SV_MAX_ARGS 64
#define SV_MAX_ENV 32

/* exit codes, shared by both binaries */
enum {
    SV_EX_OK = 0,
    SV_EX_USAGE = 1,
    SV_EX_CONFIG = 2,
    SV_EX_PERM = 3,
    SV_EX_FS = 4,
    SV_EX_CANCEL = 5,
    SV_EX_NO_DAEMON = 6,
    SV_EX_NOT_RUNNING = 7
};

/* program states */
enum {
    ST_STOPPED = 0,
    ST_STARTING,
    ST_RUNNING,
    ST_BACKOFF,
    ST_FATAL,
    ST_DEP_FAIL
};

const char *state_name(int state);

/* set once at startup: effective uid == 0 */
extern int sv_is_root;
/* foreground mode: mirror daemon log lines to stderr */
extern int sv_foreground;
/* cleared right before shutdown so a dying service is not restarted */
extern int sv_runtime_active;

typedef struct program {
    char name[SV_NAME_MAX];
    char source[SV_PATHMAX];    /* ini file this came from */
    int  is_static;             /* inline [program:x] in the main conf */

    char command[SV_PATHMAX];   /* raw command line */
    char argbuf[SV_PATHMAX];    /* mutable copy that argv[] points into */
    char *argv[SV_MAX_ARGS];
    int  argc;
    char environment[SV_PATHMAX];
    char user[SV_NAME_MAX];

    char logfile[SV_PATHMAX];
    long log_maxbytes;          /* 0 = unlimited */
    int  log_backups;
    int  log_fd;
    off_t log_size;

    char depstr[SV_PATHMAX];    /* working copy for strtok */
    char depsrc[SV_PATHMAX];    /* original depends_on text */
    char *deps[SV_MAX_DEPS];
    int  ndeps;

    int  stopsignal;
    int  stopwaitsecs;
    int  autorestart;            /* restart after non-zero exit once RUNNING */
    int  startsecs;              /* seconds alive before the program counts as RUNNING */
    int  startretries;           /* retries allowed when it dies during startup */
    int  start_failures;         /* consecutive failures during startup */
    int  backoff_delay;          /* seconds, grows on repeated failures */
    long restart_at;             /* when to retry, 0 = no pending retry */

    int  enabled;               /* wants/<name>.ini link present */
    int  refs;                  /* number of running programs depending on it */

    pid_t pid;
    int   state;
    time_t started_at;
    time_t launched_at;
    int   exit_status;
    int   start_attempts;
    char  err[256];
} program;

typedef struct cfg {
    char confpath[SV_PATHMAX];
    char sockfile[SV_PATHMAX];  /* unix://... or unix_abstract:... */
    int  sock_perm;             /* octal bits applied to the socket file */
    char sock_group[64];        /* group name, empty = leave owner group */
    char pidfile[SV_PATHMAX];
    char logfile[SV_PATHMAX];
    long log_maxbytes;
    int  log_backups;
    char program_dirs[SV_MAX_DIRS][SV_PATHMAX];   /* first entry is the default */
    int  nprogram_dirs;
    char enable_dirs[SV_MAX_DIRS][SV_PATHMAX];
    int  nenable_dirs;
    char logdir[SV_PATHMAX];
    long minfds;
    long minprocs;

    program progs[SV_MAX_PROGS];
    int nprogs;

    char err[256];
} cfg;

/* ---- util.c ---------------------------------------------------------- */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
char *xstrdup(const char *s);
char *trim(char *s);
int   copy_trim(char *dst, size_t n, const char *src);
int   parse_bytes(const char *text, long *out);
int   parse_bool(const char *text);   /* -1 = invalid */
int   signal_from_name(const char *name);
const char *signal_name(int sig);
int   split_args(char *text, char **argv, int max);
int   path_join(char *dst, size_t n, const char *a, const char *b);
const char *errno_hint(int e);
int   errno_exitcode(int e);
long  now_sec(void);

/* ---- json.c ---------------------------------------------------------- */
#define JW_MAX_DEPTH 24
typedef struct jsonw {
    char  *buf;
    size_t len;
    size_t cap;
    int    depth;
    int    first[JW_MAX_DEPTH];
    int    pending_key;
    int    failed;
} jsonw;

void jw_init(jsonw *w);
void jw_free(jsonw *w);
int  jw_ok(const jsonw *w);
const char *jw_cstr(const jsonw *w);
void jw_obj(jsonw *w);
void jw_obj_end(jsonw *w);
void jw_arr(jsonw *w);
void jw_arr_end(jsonw *w);
void jw_key(jsonw *w, const char *k);
void jw_str(jsonw *w, const char *s);
void jw_int(jsonw *w, long v);
void jw_bool(jsonw *w, int v);
void jw_null(jsonw *w);

/* ---- sockaddr.c ------------------------------------------------------ */
/* chmod/chgrp the socket file; returns -1 with err set, never fatal. */
int  sv_sock_meta(const char *path, int perm, const char *group,
                  char *err, size_t errlen);
/* Accepts "unix:///path", "unix_abstract:name" and a bare path. */
int sock_parse(const char *desc, struct sockaddr_un *sa, size_t *salen,
               int *is_abstract, char *err, size_t errlen);

/* ---- ini_backend.h --------------------------------------------------- */
typedef struct ini_pair { char *sec, *key, *val; } ini_pair;
typedef struct ini_doc { ini_pair *it; int n, cap; } ini_doc;

ini_doc *ini_load_file(const char *path, char *err, size_t errlen);
const char *ini_get(const ini_doc *d, const char *sec, const char *key);
int ini_count_prefix(const ini_doc *d, const char *prefix);
const char *ini_section_by_prefix(const ini_doc *d, const char *prefix, int index);
void ini_free(ini_doc *d);

/* ---- ev_backend.h ---------------------------------------------------- */
typedef void (*sv_conn_cb)(int fd, void *ud);
typedef void (*sv_tick_cb)(void *ud);

int  ev_init(char *err, size_t errlen);
int  ev_add_listener(const struct sockaddr_un *sa, size_t salen, int is_abstract,
                     int sock_perm, const char *sock_group,
                     sv_conn_cb cb, void *ud, char *err, size_t errlen);
int  ev_add_tick(long ms, sv_tick_cb cb, void *ud);
int  ev_run(void);
void ev_break(void);
void ev_shutdown(void);

/* ---- cfg.c ----------------------------------------------------------- */
void cfg_defaults(cfg *c);
int  cfg_load_light(cfg *c, const char *path, char *err, size_t errlen);
int  cfg_load_full(cfg *c, const char *path, char *err, size_t errlen);
program *cfg_find(cfg *c, const char *name);
int  cfg_prog_parse(ini_doc *d, const char *section, program *p,
                    char *err, size_t errlen);
void prog_build_argv(program *p);
void prog_build_deps(program *p);

/* ---- graph.c --------------------------------------------------------- */
int graph_validate(cfg *c, char *err, size_t errlen);
int graph_collect_start(cfg *c, program *root, program **out, int max,
                        char *err, size_t errlen);
int graph_collect_dependents(cfg *c, const program *target, program **out, int max);
int graph_start_all_enabled(cfg *c, char *out, size_t outlen);

/* ---- proc.c ---------------------------------------------------------- */
int  proc_start(cfg *c, program *p, char *err, size_t errlen);
int  proc_stop(cfg *c, program *p, char *err, size_t errlen);
void proc_poll(cfg *c);
int  proc_start_tree(cfg *c, program *root, char *out, size_t outlen,
                     char *err, size_t errlen);
int  proc_stop_tree(cfg *c, program *root, char *out, size_t outlen,
                    char *err, size_t errlen);
void proc_stop_all(cfg *c);

/* ---- log.c ----------------------------------------------------------- */
int  log_open(program *p);
void log_close(program *p);
int  log_write(program *p, const char *fmt, ...);
int  log_write_raw(const char *path, long maxbytes, int backups, int *fd,
                   off_t *size, const char *fmt, ...);
void dlog(cfg *c, const char *fmt, ...);

/* ---- ctl.c ----------------------------------------------------------- */
extern int sv_shutdown_request;
int ctl_dispatch(cfg *c, const char *line, char *resp, size_t resplen);

/* ---- cmd_enable.c ---------------------------------------------------- */
int cmd_enable(cfg *c, const char *name, char *out, size_t outlen,
               char *err, size_t errlen);
int cmd_disable_warn(cfg *c, const char *name, char *warn, size_t warnlen);
int cmd_disable(cfg *c, const char *name, char *out, size_t outlen,
                char *err, size_t errlen);

#endif /* SVCMAN_H */
