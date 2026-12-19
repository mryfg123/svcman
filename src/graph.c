#include "svcman.h"

static int idx_of(cfg *c, const char *name)
{
    int i;
    for (i = 0; i < c->nprogs; i++)
        if (strcmp(c->progs[i].name, name) == 0)
            return i;
    return -1;
}

static int dfs_cycle(cfg *c, int idx, int *color, int *path, int depth,
                     char *err, size_t errlen)
{
    program *p = &c->progs[idx];
    int i;

    color[idx] = 1;         /* gray: on stack */
    path[depth] = idx;

    for (i = 0; i < p->ndeps; i++) {
        int di = idx_of(c, p->deps[i]);

        if (di < 0) {
            snprintf(err, errlen, T("%s: depends on unknown program '%s'"),
                     p->name, p->deps[i]);
            return -1;
        }
        if (color[di] == 1) {
            char chain[512] = "";
            int k;
            for (k = 0; k <= depth; k++) {
                strncat(chain, c->progs[path[k]].name,
                        sizeof chain - strlen(chain) - 1);
                strncat(chain, " -> ", sizeof chain - strlen(chain) - 1);
            }
            strncat(chain, c->progs[di].name,
                    sizeof chain - strlen(chain) - 1);
            snprintf(err, errlen, T("dependency cycle: %s"), chain);
            return -1;
        }
        if (color[di] == 0 &&
            dfs_cycle(c, di, color, path, depth + 1, err, errlen) != 0)
            return -1;
    }
    color[idx] = 2;         /* black: done */
    return 0;
}

int graph_validate(cfg *c, char *err, size_t errlen)
{
    int color[SV_MAX_PROGS];
    int path[SV_MAX_PROGS];
    int i;

    for (i = 0; i < c->nprogs; i++) {
        color[i] = 0;
        path[i] = 0;
    }
    for (i = 0; i < c->nprogs; i++)
        if (color[i] == 0 &&
            dfs_cycle(c, i, color, path, 0, err, errlen) != 0)
            return -1;
    return 0;
}

static int collect_dfs(cfg *c, int idx, int *visited, program **out,
                       int count, int max, char *err, size_t errlen)
{
    program *p = &c->progs[idx];
    int i;

    if (visited[idx])
        return count;
    visited[idx] = 1;
    for (i = 0; i < p->ndeps; i++) {
        int di = idx_of(c, p->deps[i]);
        if (di < 0) {
            snprintf(err, errlen, T("%s: depends on unknown program '%s'"),
                     p->name, p->deps[i]);
            return -1;
        }
        count = collect_dfs(c, di, visited, out, count, max, err, errlen);
        if (count < 0)
            return -1;
    }
    if (count >= max) {
        snprintf(err, errlen, T("dependency graph too large"));
        return -1;
    }
    out[count++] = p;      /* dependencies first, then self */
    return count;
}

int graph_collect_start(cfg *c, program *root, program **out, int max,
                        char *err, size_t errlen)
{
    int visited[SV_MAX_PROGS];
    int i, idx;

    for (i = 0; i < c->nprogs; i++)
        visited[i] = 0;
    idx = (int)(root - c->progs);
    if (idx < 0 || idx >= c->nprogs) {
        snprintf(err, errlen, T("internal: program out of range"));
        return -1;
    }
    return collect_dfs(c, idx, visited, out, 0, max, err, errlen);
}

/* transitive reverse closure, BFS order (closest first) */
int graph_collect_dependents(cfg *c, const program *target, program **out, int max)
{
    int t = (int)(target - c->progs);
    int seen[SV_MAX_PROGS];
    int queue[SV_MAX_PROGS];
    int head = 0, tail = 0, count = 0, i, j;

    for (i = 0; i < c->nprogs; i++)
        seen[i] = 0;
    seen[t] = 1;
    queue[tail++] = t;

    while (head < tail) {
        int cur = queue[head++];
        for (i = 0; i < c->nprogs; i++) {
            program *p = &c->progs[i];
            if (seen[i])
                continue;
            for (j = 0; j < p->ndeps; j++) {
                int di = idx_of(c, p->deps[j]);
                if (di == cur) {
                    seen[i] = 1;
                    queue[tail++] = i;
                    if (count < max)
                        out[count++] = p;
                    break;
                }
            }
        }
    }
    return count;
}

int graph_start_all_enabled(cfg *c, char *out, size_t outlen)
{
    int i, started = 0;
    char line[512];

    for (i = 0; i < c->nprogs; i++) {
        program *p = &c->progs[i];
        char err[256];

        if (!p->enabled || p->pid > 0)
            continue;
        if (proc_start_tree(c, p, line, sizeof line, err, sizeof err) != 0) {
            snprintf(p->err, sizeof p->err, "%s", err);
            if (p->state != ST_BLOCKED)
                p->state = ST_DEP_FAIL;
            dlog(c, T("spawnerr: %s"), err);
            if (outlen) {
                snprintf(out + strlen(out), outlen - strlen(out),
                         "%s: %s\n", p->name, err);
            }
        } else {
            started++;
        }
    }
    return started;
}
