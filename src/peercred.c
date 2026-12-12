/*
 * Who is allowed to talk to the control interface.
 *
 * An instance running without root cannot prove it speaks for the machine, so
 * it only trusts its own uid. The single way to widen that is an explicit
 * allow_uid / allow_group entry in the configuration; there is no implicit
 * "it is root, let it through" rule.
 */
#include "svcman.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <ctype.h>
#include <pwd.h>
#include <grp.h>

static int in_group(const char *group, int pid)
{
    char path[64];
    char buf[4096];
    char *p;
    int fd;
    ssize_t n;
    struct group *gr;
    gid_t gid;

    if (!group || !*group || pid <= 0)
        return 0;
    gr = getgrnam(group);
    if (!gr)
        return 0;
    gid = gr->gr_gid;
    snprintf(path, sizeof path, "/proc/%d/status", pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;                   /* gone: not a member we can prove */
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    p = strstr(buf, "\nGroups:");
    if (!p)
        return 0;
    p += 8;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!isdigit((unsigned char)*p))
            break;
        if ((gid_t)strtoul(p, &p, 10) == gid)
            return 1;
    }
    return 0;
}

int sv_caller_allowed(cfg *c, unsigned uid, int pid)
{
    int i;

    if (!c)
        return 0;
    /* own uid always works; this is the whole point of the rule */
    if ((unsigned)getuid() == uid)
        return 1;
    for (i = 0; i < c->n_dbus_uid_allow; i++)
        if ((unsigned)c->dbus_uid_allow[i] == uid)
            return 1;
    for (i = 0; i < c->n_dbus_group_allow; i++)
        if (in_group(c->dbus_group_allow[i], pid))
            return 1;
    return 0;
}

int sv_peer_allowed(cfg *c, int fd)
{
    struct ucred cr;
    socklen_t len = sizeof cr;

    if (geteuid() == 0)
        return 1;                   /* root instance: policy is file perms */
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0)
        return 0;
    return sv_caller_allowed(c, (unsigned)cr.uid, (int)cr.pid);
}
