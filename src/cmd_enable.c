#include "svcman.h"

/*
 * enable/disable operate purely on the wants directory:
 *     <enable_dir>/<name>.ini  ->  ../<name>.ini
 * Nothing is pre-judged: we really try the syscall, then translate errno
 * (Android read-only partitions, SELinux, non-root, FAT storage).
 */

static int link_dst(cfg *c, const char *name, char *dst, size_t n)
{
    if (path_join(dst, n, c->enable_dir, name) != 0)
        return -1;
    if (strlen(dst) + 4 >= n)
        return -1;
    strcat(dst, ".ini");
    return 0;
}

static int fail_path(char *err, size_t errlen, const char *what,
                     const char *path, int e)
{
    snprintf(err, errlen, "%s: %s: %s", errno_hint(e), what, path);
    return -errno_exitcode(e);
}

static int make_link(cfg *c, program *p, char *err, size_t errlen)
{
    char dst[SV_PATHMAX], tmp[SV_PATHMAX + 128], rel[SV_NAME_MAX + 8];
    struct stat st;
    int e;

    if (link_dst(c, p->name, dst, sizeof dst) != 0) {
        snprintf(err, errlen, "%s: enable path too long", p->name);
        return -SV_EX_CONFIG;
    }
    if (lstat(dst, &st) == 0)
        return 0;                       /* already enabled */
    if (stat(c->enable_dir, &st) != 0) {
        snprintf(err, errlen, "%s: no such enable directory: %s",
                 errno_hint(errno), c->enable_dir);
        return -errno_exitcode(errno);
    }

    snprintf(rel, sizeof rel, "../%s.ini", p->name);
    if (strlen(c->enable_dir) + strlen(p->name) + 32 >= sizeof tmp) {
        snprintf(err, errlen, "%s: enable path too long", p->name);
        return -SV_EX_CONFIG;
    }
    snprintf(tmp, sizeof tmp, "%s/.%s.ini.tmp.%d", c->enable_dir, p->name,
             (int)getpid());
    unlink(tmp);

    if (symlink(rel, tmp) != 0)
        return fail_path(err, errlen, "symlink", tmp, errno);

    if (rename(tmp, dst) != 0) {
        e = errno;
        if (e == EINVAL || e == EXDEV || e == EOPNOTSUPP || e == ENOTSUP) {
            /* some filesystems refuse rename over a new name: retry direct */
            unlink(dst);
            unlink(tmp);
            if (symlink(rel, dst) != 0)
                return fail_path(err, errlen, "symlink", dst, errno);
            return 0;
        }
        unlink(tmp);
        return fail_path(err, errlen, "rename", dst, e);
    }
    return 0;
}

int cmd_enable(cfg *c, const char *name, char *out, size_t outlen,
               char *err, size_t errlen)
{
    program *p = cfg_find(c, name);
    program *order[SV_MAX_PROGS];
    program *created[SV_MAX_PROGS];
    int n, i, ncreated = 0, rc;
    size_t used = 0;

    if (!p) {
        snprintf(err, errlen, "unknown program: %s", name);
        return SV_EX_CONFIG;
    }
    if (p->is_static) {
        snprintf(out, outlen, "%s: inline section, always enabled\n", name);
        return SV_EX_OK;
    }
    n = graph_collect_start(c, p, order, SV_MAX_PROGS, err, errlen);
    if (n < 0)
        return SV_EX_CONFIG;

    if (outlen)
        used += (size_t)snprintf(out, outlen, "enable:");
    for (i = 0; i < n; i++) {
        if (order[i]->enabled || order[i]->is_static) {
            if (outlen && used < outlen)
                used += (size_t)snprintf(out + used, outlen - used, " %s", order[i]->name);
            continue;
        }
        rc = make_link(c, order[i], err, errlen);
        if (rc != 0) {
            int k;
            /* roll back everything we created in this run */
            for (k = ncreated - 1; k >= 0; k--) {
                char dst[SV_PATHMAX];
                if (link_dst(c, created[k]->name, dst, sizeof dst) == 0) {
                    unlink(dst);
                    created[k]->enabled = 0;
                }
            }
            snprintf(err + strlen(err), errlen - strlen(err),
                     "; rolled back %d link(s)", ncreated);
            return -rc;
        }
        order[i]->enabled = 1;
        created[ncreated++] = order[i];
        if (outlen && used < outlen)
            used += (size_t)snprintf(out + used, outlen - used, " %s", order[i]->name);
    }
    if (outlen && used < outlen)
        snprintf(out + used, outlen - used, "\n");
    return SV_EX_OK;
}

int cmd_disable_warn(cfg *c, const char *name, char *warn, size_t warnlen)
{
    program *p = cfg_find(c, name);
    program *deps[SV_MAX_PROGS];
    int n, i, count = 0;
    size_t used = 0;

    if (!p || warnlen == 0)
        return 0;
    n = graph_collect_dependents(c, p, deps, SV_MAX_PROGS);
    for (i = 0; i < n; i++) {
        if (!deps[i]->enabled || deps[i]->is_static)
            continue;
        used += (size_t)snprintf(warn + used, warnlen - used,
                                 "  %s depends on %s\n", deps[i]->name, name);
        count++;
        if (used >= warnlen)
            break;
    }
    return count;
}

int cmd_disable(cfg *c, const char *name, char *out, size_t outlen,
                char *err, size_t errlen)
{
    program *p = cfg_find(c, name);
    char dst[SV_PATHMAX];
    struct stat st;

    if (!p) {
        snprintf(err, errlen, "unknown program: %s", name);
        return SV_EX_CONFIG;
    }
    if (p->is_static) {
        snprintf(err, errlen,
                 "cannot disable inline program '%s'; move it to %s/%s.ini",
                 name, c->program_dir, name);
        return SV_EX_CONFIG;
    }
    if (link_dst(c, name, dst, sizeof dst) != 0) {
        snprintf(err, errlen, "%s: enable path too long", name);
        return SV_EX_CONFIG;
    }
    if (lstat(dst, &st) != 0) {
        if (errno == ENOENT) {
            snprintf(out, outlen, "%s: already disabled\n", name);
            p->enabled = 0;
            return SV_EX_OK;
        }
        return -fail_path(err, errlen, "lstat", dst, errno);
    }
    if (unlink(dst) != 0) {
        int e = errno;
        snprintf(err, errlen, "%s: unlink: %s", errno_hint(e), dst);
        return errno_exitcode(e);
    }
    p->enabled = 0;
    snprintf(out, outlen, "%s: disabled\n", name);
    return SV_EX_OK;
}
