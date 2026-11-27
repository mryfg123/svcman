/*
 * inih backend (https://github.com/benhoyt/inih). Only this file may
 * include ini.h, keeping the dependency out of the rest of the tree.
 */
#include "svcman.h"
#include <ini.h>

typedef struct collector {
    ini_doc *d;
    char err[256];
    int failed;
} collector;

static int on_pair(void *user, const char *section, const char *name,
                   const char *value)
{
    collector *c = user;

    if (c->d->n == c->d->cap) {
        int ncap = c->d->cap ? c->d->cap * 2 : 64;
        ini_pair *ni = realloc(c->d->it, (size_t)ncap * sizeof *ni);
        if (!ni) {
            snprintf(c->err, sizeof c->err, "out of memory");
            c->failed = 1;
            return 0;   /* stop parsing */
        }
        c->d->it = ni;
        c->d->cap = ncap;
    }
    c->d->it[c->d->n].sec = xstrdup(section && *section ? section : "");
    c->d->it[c->d->n].key = xstrdup(name ? name : "");
    c->d->it[c->d->n].val = xstrdup(value ? value : "");
    c->d->n++;
    return 1;
}

void ini_free(ini_doc *d)
{
    int i;
    if (!d)
        return;
    for (i = 0; i < d->n; i++) {
        free(d->it[i].sec);
        free(d->it[i].key);
        free(d->it[i].val);
    }
    free(d->it);
    free(d);
}

ini_doc *ini_load_file(const char *path, char *err, size_t errlen)
{
    collector c;
    ini_doc *d;
    int rc;

    memset(&c, 0, sizeof c);
    d = xcalloc(1, sizeof *d);
    c.d = d;
    rc = ini_parse(path, on_pair, &c);
    if (rc < 0) {
        snprintf(err, errlen, "%s: cannot open", path);
        ini_free(d);
        return NULL;
    }
    if (c.failed) {
        snprintf(err, errlen, "%s", c.err);
        ini_free(d);
        return NULL;
    }
    if (rc > 0) {
        snprintf(err, errlen, "%s:%d: syntax error", path, rc);
        ini_free(d);
        return NULL;
    }
    return d;
}

const char *ini_get(const ini_doc *d, const char *sec, const char *key)
{
    int i;
    if (!d)
        return NULL;
    for (i = 0; i < d->n; i++)
        if (strcasecmp(d->it[i].sec, sec) == 0 &&
            strcasecmp(d->it[i].key, key) == 0)
            return d->it[i].val;
    return NULL;
}

static int seen_before(const ini_doc *d, int upto, const char *sec)
{
    int i;
    for (i = 0; i < upto; i++)
        if (strcmp(d->it[i].sec, sec) == 0)
            return 1;
    return 0;
}

int ini_count_prefix(const ini_doc *d, const char *prefix)
{
    int i, count = 0;
    size_t plen = strlen(prefix);

    if (!d)
        return 0;
    for (i = 0; i < d->n; i++) {
        if (strncasecmp(d->it[i].sec, prefix, plen) == 0 &&
            !seen_before(d, i, d->it[i].sec))
            count++;
    }
    return count;
}

const char *ini_section_by_prefix(const ini_doc *d, const char *prefix, int index)
{
    int i, seen = 0;
    size_t plen = strlen(prefix);

    if (!d)
        return NULL;
    for (i = 0; i < d->n; i++) {
        if (strncasecmp(d->it[i].sec, prefix, plen) != 0)
            continue;
        if (seen_before(d, i, d->it[i].sec))
            continue;
        if (seen == index)
            return d->it[i].sec;
        seen++;
    }
    return NULL;
}
