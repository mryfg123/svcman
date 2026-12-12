/*
 * Optional D-Bus front-end. Built only when --enable-dbus was given, and only
 * switched on when dbus=true appears in the configuration; without either the
 * whole file collapses into stubs so nothing links against libdbus.
 *
 * The Unix socket stays the primary channel: D-Bus can be unavailable, can
 * lose its bus, and can be refused a name without affecting supervision.
 */
#include "svcman.h"

#if SV_WITH_DBUS

#include <dbus/dbus.h>
#include <sys/stat.h>

#define SV_DBUS_IFACE   "org.svcman.Manager"
#define SV_DBUS_PATH    "/org/svcman/Manager"

static DBusConnection *g_conn;
static cfg *g_cfg_ptr;
static int g_state = SV_DBUS_OFF;
static int g_bus_kind = 0;              /* DBUS_BUS_SYSTEM / SESSION */
static char g_name[160];
static int g_fd = -1;
static int g_takeover;

/* ------------------------------------------------------------------ misc */

const char *sv_dbus_bus_str(void)
{
    if (g_bus_kind == DBUS_BUS_SYSTEM)
        return "system";
    if (g_bus_kind == DBUS_BUS_SESSION)
        return "session";
    return "-";
}

const char *sv_dbus_state_str(void)
{
    switch (g_state) {
    case SV_DBUS_OWNED:    return "owned";
    case SV_DBUS_DEGRADED: return "degraded";
    default:               return "off";
    }
}

int sv_dbus_state(void) { return g_state; }
int sv_dbus_fd(void) { return g_fd; }
void sv_dbus_set_takeover(int on) { g_takeover = on; }

static void name_for(cfg *c, int takeover, char *out, size_t n)
{
    if (c->dbus_name[0]) {
        snprintf(out, n, "%s", c->dbus_name);
        return;
    }
    /* a bus we started ourselves is ours to name normally */
    if (takeover || geteuid() == 0)
        snprintf(out, n, "%s", "org.svcman");
    else
        /* bus name elements must not start with a digit */
        snprintf(out, n, "org.svcman.local.u%u", (unsigned)getuid());
}

static void set_bus_env(cfg *c, int kind)
{
    const char *key = (kind == DBUS_BUS_SYSTEM) ? "DBUS_SYSTEM_BUS_ADDRESS"
                                                : "DBUS_SESSION_BUS_ADDRESS";
    if (c->dbus_address[0])
        setenv(key, c->dbus_address, 1);
}

/* --------------------------------------------------------------- replies */

static void send_text(DBusMessage *m, const char *text)
{
    DBusMessage *r = dbus_message_new_method_return(m);
    DBusMessageIter it;

    if (!r)
        return;
    dbus_message_iter_init_append(r, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &text);
    dbus_connection_send(g_conn, r, NULL);
    dbus_message_unref(r);
}

static void send_error(DBusMessage *m, const char *err)
{
    DBusMessage *r = dbus_message_new_error(m, err, err);
    if (r) {
        dbus_connection_send(g_conn, r, NULL);
        dbus_message_unref(r);
    }
}

static void send_bool_text(DBusMessage *m, int ok, const char *text)
{
    DBusMessage *r = dbus_message_new_method_return(m);
    DBusMessageIter it, sub;
    dbus_bool_t b = ok ? TRUE : FALSE;

    if (!r)
        return;
    dbus_message_iter_init_append(r, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_BOOLEAN, &b);
    dbus_message_iter_open_container(&it, DBUS_TYPE_STRUCT, NULL, &sub);
    dbus_message_iter_append_basic(&sub, DBUS_TYPE_STRING, &text);
    dbus_message_iter_close_container(&it, &sub);
    dbus_connection_send(g_conn, r, NULL);
    dbus_message_unref(r);
}

/* run a command through the socket protocol, then report ok + message */
static void send_command(cfg *c, DBusMessage *m, const char *cmd)
{
    char *resp = xmalloc(16384);
    int rc;

    rc = ctl_dispatch(c, cmd, resp, 16384);
    send_bool_text(m, rc == 0, resp);
    free(resp);
}

/* ------------------------------------------------------------------- list */

static void reply_list(cfg *c, DBusMessage *m)
{
    DBusMessage *r = dbus_message_new_method_return(m);
    DBusMessageIter it, arr, st;
    dbus_uint32_t zero = 0;
    int i;

    if (!r)
        return;
    dbus_message_iter_init_append(r, &it);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "(ssius)", &arr);
    for (i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        const char *name = p->name;
        const char *state = T(state_name(p->state));
        const char *en = T(p->enabled ? "yes" : "no");
        dbus_int32_t pid = (dbus_int32_t)p->pid;
        dbus_uint32_t up = zero;
        if (p->state == ST_RUNNING && p->started_at > 0) {
            long d = now_sec() - p->started_at;
            up = (dbus_uint32_t)(d > 0 ? d : 0);
        }
        dbus_message_iter_open_container(&arr, DBUS_TYPE_STRUCT, NULL, &st);
        dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &name);
        dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &state);
        dbus_message_iter_append_basic(&st, DBUS_TYPE_INT32, &pid);
        dbus_message_iter_append_basic(&st, DBUS_TYPE_UINT32, &up);
        dbus_message_iter_append_basic(&st, DBUS_TYPE_STRING, &en);
        dbus_message_iter_close_container(&arr, &st);
    }
    dbus_message_iter_close_container(&it, &arr);
    dbus_connection_send(g_conn, r, NULL);
    dbus_message_unref(r);
}

static void reply_pid(cfg *c, DBusMessage *m, const char *name)
{
    program *p = cfg_find(c, name);
    DBusMessage *r;
    DBusMessageIter it;
    dbus_uint32_t pid;

    if (!p) {
        send_error(m, "org.svcman.Error.UnknownProgram");
        return;
    }
    pid = (dbus_uint32_t)p->pid;
    r = dbus_message_new_method_return(m);
    if (!r)
        return;
    dbus_message_iter_init_append(r, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &pid);
    dbus_connection_send(g_conn, r, NULL);
    dbus_message_unref(r);
}

static void reply_features(cfg *c, DBusMessage *m)
{
    DBusMessage *r = dbus_message_new_method_return(m);
    DBusMessageIter it;
    const char *ver = SVCMAN_VERSION;
    dbus_bool_t yes = TRUE;
    const char *state = sv_dbus_state_str();

    (void)c;
    if (!r)
        return;
    dbus_message_iter_init_append(r, &it);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &ver);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_BOOLEAN, &yes);
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &state);
    dbus_connection_send(g_conn, r, NULL);
    dbus_message_unref(r);
}

/* ------------------------------------------------------------- identities */

static int caller_ok(cfg *c, DBusMessage *m)
{
    const char *sender = dbus_message_get_sender(m);
    unsigned uid = 0;
    DBusError e;

    if (geteuid() == 0)
        return 1;                   /* root instance: bus policy decides */
    if (!sender)
        return 0;
    dbus_error_init(&e);
    uid = dbus_bus_get_unix_user(g_conn, sender, &e);
    if (dbus_error_is_set(&e)) {
        dbus_error_free(&e);
        return 0;
    }
    return sv_caller_allowed(c, uid, -1);
}

/* ------------------------------------------------------------------ filter */

static void handle_message(cfg *c, DBusMessage *m)
{
    const char *member;
    const char *iface;
    const char *path;

    if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_METHOD_CALL)
        return;
    iface = dbus_message_get_interface(m);
    path = dbus_message_get_path(m);
    if (!((iface && strcmp(iface, SV_DBUS_IFACE) == 0) ||
          (path && strcmp(path, SV_DBUS_PATH) == 0)))
        return;

    if (!caller_ok(c, m)) {
        send_error(m, "org.svcman.Error.NotAuthorized");
        return;
    }

    member = dbus_message_get_member(m);
    if (!member)
        return;

    if (strcmp(member, "List") == 0) {
        reply_list(c, m);
    } else if (strcmp(member, "GetPid") == 0) {
        const char *name = NULL;
        if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &name,
                                  DBUS_TYPE_INVALID))
            reply_pid(c, m, name);
        else
            send_error(m, "org.svcman.Error.InvalidArgs");
    } else if (strcmp(member, "Status") == 0) {
        char *resp = xmalloc(16384);
        ctl_dispatch(c, "status", resp, 16384);
        send_text(m, resp);
        free(resp);
    } else if (strcmp(member, "GetFeatures") == 0) {
        reply_features(c, m);
    } else if (strcmp(member, "Start") == 0 ||
               strcmp(member, "Stop") == 0 ||
               strcmp(member, "Restart") == 0) {
        const char *name = NULL;
        char cmd[SV_NAME_MAX + 32];
        if (!dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &name,
                                   DBUS_TYPE_INVALID)) {
            send_error(m, "org.svcman.Error.InvalidArgs");
            return;
        }
        if (strcmp(member, "Stop") == 0)
            snprintf(cmd, sizeof cmd, "stop %s", name);
        else if (strcmp(member, "Restart") == 0)
            snprintf(cmd, sizeof cmd, "restart %s", name);
        else
            snprintf(cmd, sizeof cmd, "start %s", name);
        send_command(c, m, cmd);
    } else if (strcmp(member, "Enable") == 0 ||
               strcmp(member, "Disable") == 0) {
        const char *name = NULL;
        char cmd[SV_NAME_MAX + 32];
        if (!dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &name,
                                   DBUS_TYPE_INVALID)) {
            send_error(m, "org.svcman.Error.InvalidArgs");
            return;
        }
        snprintf(cmd, sizeof cmd, "%s %s",
                 member[0] == 'E' ? "enable" : "disable", name);
        send_command(c, m, cmd);
    } else if (strcmp(member, "Reread") == 0) {
        send_command(c, m, "reread");
    } else if (strcmp(member, "Update") == 0) {
        send_command(c, m, "update");
    } else if (strcmp(member, "Shutdown") == 0) {
        send_bool_text(m, 1, "shutdown requested");
        dbus_connection_flush(g_conn);
        ev_break();
    } else {
        send_error(m, "org.svcman.Error.UnknownMember");
    }
}

/* ------------------------------------------------------------------ attach */

static int attach(cfg *c, int kind, char *err, size_t errlen, int *why)
{
    DBusError e;
    int flags = DBUS_NAME_FLAG_DO_NOT_QUEUE;
    int rc;

    set_bus_env(c, kind);
    dbus_error_init(&e);
    g_cfg_ptr = c;
    g_conn = dbus_bus_get_private(kind, &e);
    if (!g_conn) {
        snprintf(err, errlen, T("%s bus: %s"),
                 kind == DBUS_BUS_SYSTEM ? "system" : "session",
                 dbus_error_is_set(&e) ? e.message : "unavailable");
        dbus_error_free(&e);
        *why = 1;
        return -1;
    }
    dbus_connection_set_exit_on_disconnect(g_conn, FALSE);

    name_for(c, g_takeover, g_name, sizeof g_name);
    if (c->dbus_policy == SV_DPOL_REPLACE)
        flags = DBUS_NAME_FLAG_DO_NOT_QUEUE | DBUS_NAME_FLAG_REPLACE_EXISTING;

    dbus_error_init(&e);
    rc = dbus_bus_request_name(g_conn, g_name, flags, &e);
    if (dbus_error_is_set(&e)) {
        snprintf(err, errlen, T("name %s: %s"), g_name, e.message);
        dbus_error_free(&e);
        *why = 2;                   /* policy denied */
        goto fail;
    }
    if (rc != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
        snprintf(err, errlen, T("name %s: already owned"), g_name);
        *why = 3;
        goto fail;
    }
    {
        int fd = -1;
        if (!dbus_connection_get_unix_fd(g_conn, &fd) || fd < 0) {
            snprintf(err, errlen, T("cannot get bus file descriptor"));
            *why = 5;
            goto fail;
        }
        g_fd = fd;
    }
    g_bus_kind = kind;
    g_state = SV_DBUS_OWNED;
    return 0;

fail:
    dbus_connection_close(g_conn);
    dbus_connection_unref(g_conn);
    g_conn = NULL;
    return -1;
}

int sv_dbus_start(cfg *c, char *err, size_t errlen)
{
    int why = 0;
    char e1[256] = "";
    int first;

    if (!c->dbus_on) {
        g_state = SV_DBUS_OFF;
        return 0;
    }
    if (c->dbus_bus == SV_BUS_SESSION)
        first = DBUS_BUS_SESSION;
    else
        first = DBUS_BUS_SYSTEM;

    if (attach(c, first, err, errlen, &why) == 0)
        return 0;
    snprintf(e1, sizeof e1, "%s", err);

    /* auto only: fall back to the other bus */
    if (c->dbus_bus == SV_BUS_AUTO && c->dbus_policy != SV_DPOL_FAIL) {
        int second = (first == DBUS_BUS_SYSTEM) ? DBUS_BUS_SESSION
                                                : DBUS_BUS_SYSTEM;
        char e2[256];
        int why2 = 0;

        if (attach(c, second, e2, sizeof e2, &why2) == 0)
            return 0;
        snprintf(err, errlen, T("%s; %s"), e1, e2);
        return -1;
    }
    return -1;
}

void sv_dbus_dispatch(void)
{
    DBusMessage *m;

    if (!g_conn || !g_cfg_ptr)
        return;
    dbus_connection_read_write(g_conn, 0);
    /* pop manually: calling the bus from inside libdbus dispatch is not safe */
    while ((m = dbus_connection_pop_message(g_conn)) != NULL) {
        handle_message(g_cfg_ptr, m);
        dbus_message_unref(m);
    }
    /* replies are queued by send; nothing else will push them out */
    dbus_connection_flush(g_conn);
}

void sv_dbus_stop(void)
{
    if (g_conn) {
        dbus_connection_flush(g_conn);
        dbus_connection_close(g_conn);
        dbus_connection_unref(g_conn);
        g_conn = NULL;
    }
    g_fd = -1;
    g_state = SV_DBUS_OFF;
}

#else /* !SV_WITH_DBUS */

int sv_dbus_start(cfg *c, char *err, size_t errlen)
{
    if (!c->dbus_on)
        return 0;
    snprintf(err, errlen, T("dbus=true but this build has no D-Bus support"));
    return -1;
}

void sv_dbus_stop(void) {}
int sv_dbus_state(void) { return SV_DBUS_OFF; }
int sv_dbus_fd(void) { return -1; }
void sv_dbus_dispatch(void) {}
void sv_dbus_set_takeover(int on) { (void)on; }
const char *sv_dbus_bus_str(void) { return "-"; }
const char *sv_dbus_state_str(void) { return "off"; }

#endif
