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
#include <stdint.h>
#include <poll.h>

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
#define SV_DEFAULT_LOG_SOCK PREFIX "/var/run/svcmanlogd.sock"
#define SV_DEFAULT_LOGD_CONF PREFIX "/etc/svcman/svcmanlogd.conf"
#define SV_LOCALE_DIR     PREFIX "/share/locale"
#define SV_DEFAULT_LOGD_DIR  PREFIX "/var/log/svcman"
#define SV_DEFAULT_PROGDIR PREFIX "/etc/svcman/services"
#define SV_DEFAULT_WANTS  PREFIX "/etc/svcman/enable-services"

#define SV_PATHMAX 4096

#ifndef SV_WITH_DBUS
#define SV_WITH_DBUS 0
#endif
#define SV_MAX_ALLOW 16

/* which bus to attach to */
#define SV_BUS_AUTO    0
#define SV_BUS_SYSTEM  1
#define SV_BUS_SESSION 2

/* what to do when the name is already owned */
#define SV_DPOL_OWN     0
#define SV_DPOL_REPLACE 1
#define SV_DPOL_FAIL    2
#define SV_NAME_MAX 64
#define SV_MAX_PROGS 128
#define SV_MAX_DEPS 16
#define SV_MAX_DIRS 8
#define SV_MAX_ARGS 64
#define SV_MAX_ENV 32
#define SV_MAX_LISTEN 8

/* what a listen= entry names */
#define SV_LISTEN_UNIX 1
#define SV_LISTEN_TCP  2
#define SV_LISTEN_UDP  3

typedef struct sv_listen {
    int  kind;              /* SV_LISTEN_* */
    int  port;              /* tcp/udp: host order */
    char path[SV_PATHMAX];  /* unix: socket path */
} sv_listen;

/* exit codes, shared by both binaries */
enum {
    SV_EX_OK = 0,
    SV_EX_USAGE = 1,
    SV_EX_CONFIG = 2,
    SV_EX_PERM = 3,
    SV_EX_FS = 4,
    SV_EX_CANCEL = 5,
    SV_EX_NO_DAEMON = 6,
    SV_EX_NOT_RUNNING = 7,
    SV_EX_NO_BUS = 8        /* dbus=true but no bus could be bound */
};

/* program states */
enum {
    ST_STOPPED = 0,
    ST_STARTING,
    ST_RUNNING,
    ST_BACKOFF,
    ST_FATAL,
    ST_DEP_FAIL,
    ST_BLOCKED          /* a declared listen address is already in use */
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

    char logfile[SV_PATHMAX];   /* legacy: parsed but ignored */
    int  legacy_logfile;        /* set when the old key was present */
    int  legacy_warned;
    long log_maxbytes;          /* legacy */
    int  log_backups;           /* legacy */
    int  log_fd;                /* read end of the stdout/stderr pipe */
    char *linebuf;              /* partial line accumulator */
    size_t linelen;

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

    /* listen= readiness probes (listen, listen_timeout) */
    sv_listen listens[SV_MAX_LISTEN];
    int  nlistens;
    int  listen_timeout;        /* seconds to wait for the addresses, 0 = none */
    int  listen_killed;         /* timeout fired, waiting for the SIGKILL to land */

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
    char log_socket[SV_PATHMAX];  /* svcmanlogd control socket */
    char shm_name[128];           /* derived from confpath + uid */
    char pidfile[SV_PATHMAX];
    char logfile[SV_PATHMAX];
    long log_maxbytes;
    int  log_backups;
    char program_dirs[SV_MAX_DIRS][SV_PATHMAX];   /* first entry is the default */
    int  nprogram_dirs;
    char enable_dirs[SV_MAX_DIRS][SV_PATHMAX];
    int  nenable_dirs;
    char logdir[SV_PATHMAX];
    char lang[32];                /* "auto" (default), "zh_CN", "en" */
    long minfds;
    long minprocs;
    int  subreaper;             /* subreaper=true: adopt orphaned descendants */

    /* optional D-Bus control interface */
    int  dbus_on;                  /* dbus=true */
    int  dbus_bus;                 /* SV_BUS_* */
    char dbus_name[128];           /* empty = derive */
    char dbus_address[SV_PATHMAX]; /* bus address override (env also works) */
    char dbus_provider[64];        /* auto | dbus-system | dbus | none */
    int  dbus_provider_wait;       /* seconds, hard capped at 60 */
    int  dbus_policy;              /* SV_DPOL_* */
    int  dbus_uid_allow[SV_MAX_ALLOW];
    int  n_dbus_uid_allow;
    char dbus_group_allow[SV_MAX_ALLOW][64];
    int  n_dbus_group_allow;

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

/* ---- log ring / shared memory ---------------------------------------- */
#define SV_SRC_SVCMAN 0
#define SV_SRC_SYSLOG 1

#define SV_LOG_DIRECT  0   /* shm attached, syslog captured by logd */
#define SV_LOG_BOOT    1   /* logd not up yet, writing the fallback file */
#define SV_LOG_DEGRADED 2  /* shm lost, writing the fallback file */

typedef struct sv_ring_hdr {
    uint32_t magic;
    uint32_t hdr_size;
    uint64_t size;          /* payload bytes */
    uint64_t rec_max;
    uint64_t generation;
    uint64_t head;
    uint64_t tail;
    uint64_t dropped;
    uint64_t lost;
    uint64_t seq;
} sv_ring_hdr;

typedef struct sv_rec {
    uint32_t total;     /* padded bytes consumed in the ring */
    uint32_t len;       /* message bytes */
    uint64_t seq;
    int64_t  wall_ms;
    uint64_t mono_ms;
    uint32_t pid;
    uint16_t source;
    uint16_t level;
    uint8_t  tag_len;
    uint8_t  pad[3];
} sv_rec;

typedef struct sv_rec_view {
    uint64_t seq;
    int64_t  wall_ms;
    uint64_t mono_ms;
    uint32_t pid;
    uint16_t source;
    uint16_t level;
    const char *tag;
    const char *msg;
    size_t tag_len;
    size_t msg_len;
} sv_rec_view;

typedef struct sv_ring {
    void *map;
    size_t maplen;
    sv_ring_hdr *hdr;
    unsigned char *data;
    int fd;
    int owned;
    int is_shm;
    char name[128];
} sv_ring;

void ring_shm_name(char *buf, size_t n, const char *confpath);
int  ring_create_shm(sv_ring *r, const char *name, size_t payload,
                     char *err, size_t errlen);
int  ring_open_shm(sv_ring *r, const char *name, char *err, size_t errlen);
int  ring_init_mem(sv_ring *r, void *mem, size_t payload);
void ring_close(sv_ring *r);
void ring_detach(sv_ring *r);
int  ring_put(sv_ring *r, uint16_t source, uint16_t level, uint32_t pid,
              const char *tag, const char *msg, size_t msglen, int64_t wall_ms);
int  ring_next(sv_ring *r, sv_rec_view *out);
void ring_scan_init(sv_ring *r, uint64_t *cur);
int  ring_scan_next(sv_ring *r, uint64_t *cur, sv_rec_view *out);
const char *log_level_name(int level);
void        log_stamp_ms(char *buf, size_t n, int64_t wall_ms);

/* ---- i18n ------------------------------------------------------------ */

void        sv_i18n_init(const char *pref);
const char *sv_i18n_lang(void);
const char *sv_tr(const char *msgid);

#define T(s) sv_tr(s)
int  log_level_parse(const char *name);
int64_t now_ms(void);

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
typedef void (*sv_watch_cb)(int fd, void *ud);
int  ev_add_watch(int fd, sv_watch_cb cb, void *ud);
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

/* ---- listen.c -------------------------------------------------------- */
int  sv_listen_item_active(const sv_listen *l);
int  sv_listen_any_active(const program *p);   /* pre-start: would collide */
int  sv_listen_all_ready(const program *p);    /* every declared address is up */

/* ---- reap.c ---------------------------------------------------------- */
/* SIGCHLD self-pipe + child subreaper; the watch callback reaps every child */
int  sv_reap_init(cfg *c, char *err, size_t errlen);
int  sv_reap_fd(void);
void sv_reap_on_event(int fd, void *ud);   /* ev_add_watch cb, ud is cfg * */

/* ---- proc.c ---------------------------------------------------------- */
int  proc_start(cfg *c, program *p, char *err, size_t errlen);
int  proc_stop(cfg *c, program *p, char *err, size_t errlen);
void proc_poll(cfg *c);
int  proc_reap(cfg *c);      /* waitpid(-1, WNOHANG) until no child is left */
void proc_drain(cfg *c);
void proc_note(cfg *c, program *p, const char *fmt, ...);
void proc_note_level(cfg *c, program *p, int level, const char *fmt, ...);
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

/* ---- log.c ------------------------------------------------------------ */
void sv_log_init(cfg *c);
void sv_log_tick(cfg *c);
void sv_log_close(void);
int  sv_log_state(void);
void sv_log_line(cfg *c, uint16_t source, int level, const char *tag,
                 const char *msg, size_t len);
/* same, but the record carries the child pid instead of the caller's */
void sv_log_line_pid(cfg *c, uint16_t source, int level, uint32_t pid,
                     const char *tag, const char *msg, size_t len);
void log_rotate_now(const char *path, int backups);
int  logcat_run(const char *sock_desc, int argc, char **argv);

/* ---- peercred.c ------------------------------------------------------ */
/* 1 = caller may use the control interface, 0 = close the connection */
int  sv_peer_allowed(cfg *c, int fd);
/* same decision for an already known uid/pid (pid < 0 = unknown) */
int  sv_caller_allowed(cfg *c, unsigned uid, int pid);

/* ---- dbus.c (optional, only active when built with --enable-dbus) ---- */
#define SV_DBUS_OFF     0
#define SV_DBUS_OWNED   1
#define SV_DBUS_DEGRADED 2
int  sv_dbus_start(cfg *c, char *err, size_t errlen);  /* 0 ok, -1 fail */
void sv_dbus_stop(void);
int  sv_dbus_state(void);
int  sv_dbus_fd(void);
void sv_dbus_dispatch(void);       /* call when the fd is readable */
void sv_dbus_set_takeover(int on); /* name rules change, see docs/dbus.md */
const char *sv_dbus_bus_str(void); /* "system" / "session" / "-" */
const char *sv_dbus_state_str(void);

/* ---- cmd_enable.c ---------------------------------------------------- */
int cmd_enable(cfg *c, const char *name, char *out, size_t outlen,
               char *err, size_t errlen);
int cmd_disable_warn(cfg *c, const char *name, char *warn, size_t warnlen);
int cmd_disable(cfg *c, const char *name, char *out, size_t outlen,
                char *err, size_t errlen);

#endif /* SVCMAN_H */
