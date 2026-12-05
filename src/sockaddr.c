#include "svcman.h"
#include <grp.h>

/*
 * Shared by svcman and svcmanctl so both sides always agree on how a
 * socket descriptor string maps to a sockaddr_un.
 *
 *   unix:///var/run/svcman.sock   -> filesystem socket
 *   unix_abstract:svcman          -> Linux abstract namespace (no file)
 *   /var/run/svcman.sock          -> filesystem socket (bare path)
 */
int sock_parse(const char *desc, struct sockaddr_un *sa, size_t *salen,
               int *is_abstract, char *err, size_t errlen)
{
    const char *name;
    size_t name_len;

    memset(sa, 0, sizeof *sa);
    sa->sun_family = AF_UNIX;
    *is_abstract = 0;

    if (!desc || !*desc) {
        snprintf(err, errlen, T("empty socket descriptor"));
        return -1;
    }

    name = desc;
    if (strncmp(name, "unix_abstract:", 14) == 0) {
        name += 14;
        *is_abstract = 1;
        if (!*name) {
            snprintf(err, errlen, T("empty abstract socket name"));
            return -1;
        }
        name_len = strlen(name);
        if (name_len + 1 > sizeof sa->sun_path) {
            snprintf(err, errlen,
                     T("abstract socket name too long (%zu > %zu)"),
                     name_len, sizeof sa->sun_path - 1);
            return -1;
        }
        /* sun_path[0] = '\0' marks the abstract namespace, the name
         * follows immediately (may itself contain slashes). */
        memcpy(sa->sun_path + 1, name, name_len);
        *salen = offsetof(struct sockaddr_un, sun_path) + 1 + name_len;
        return 0;
    }

    if (strncmp(name, "unix://", 7) == 0)
        name += 7;
    else if (strncmp(name, "unix:", 5) == 0)
        name += 5;

    if (!*name) {
        snprintf(err, errlen, T("empty socket path"));
        return -1;
    }
    name_len = strlen(name);
    if (name_len >= sizeof sa->sun_path) {
        snprintf(err, errlen, T("socket path too long (%zu > %zu)"),
                 name_len, sizeof sa->sun_path - 1);
        return -1;
    }
    memcpy(sa->sun_path, name, name_len);
    *salen = sizeof *sa;
    return 0;
}

/*
 * Apply permissions and group to a freshly bound filesystem socket.
 * Failure is not fatal for the daemon: the socket still works for the
 * user that created it, so callers report it as a warning.
 */
int sv_sock_meta(const char *path, int perm, const char *group,
                 char *err, size_t errlen)
{
    struct group *gr = NULL;

    if (perm >= 0 && chmod(path, (mode_t)perm) != 0) {
        snprintf(err, errlen, T("chmod %s to %04o: %s"), path, perm,
                 errno_hint(errno));
        return -1;
    }
    if (group && *group) {
        gr = getgrnam(group);
        if (!gr) {
            snprintf(err, errlen, T("unknown group '%s'"), group);
            return -1;
        }
        if (chown(path, (uid_t)-1, gr->gr_gid) != 0) {
            snprintf(err, errlen, T("chgrp %s to '%s': %s"), path, group,
                     errno_hint(errno));
            return -1;
        }
    }
    return 0;
}
