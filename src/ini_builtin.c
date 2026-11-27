/*
 * Self-contained INI reader used when no external inih is available
 * (auto mode fallback). Shares the ini_doc structure with the inih
 * backend so callers cannot tell them apart.
 */
#include "svcman.h"

static int doc_push(ini_doc *d, const char *sec, const char *key, const char *val)
{
    if (d->n == d->cap) {
        int ncap = d->cap ? d->cap * 2 : 64;
        ini_pair *ni = realloc(d->it, (size_t)ncap * sizeof *ni);
        if (!ni)
            return -1;
        d->it = ni;
        d->cap = ncap;
    }
    d->it[d->n].sec = xstrdup(sec);
    d->it[d->n].key = xstrdup(key);
    d->it[d->n].val = xstrdup(val);
    d->n++;
    return 0;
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
    FILE *fp;
    ini_doc *d;
    char section[256] = "";
    char *line = NULL;
    size_t cap = 0;
    ssize_t got;
    int lineno = 0;
    char *p, *eq, *key, *val;

    fp = fopen(path, "r");
    if (!fp) {
        snprintf(err, errlen, "%s: %s", path, strerror(errno));
        return NULL;
    }
    d = xcalloc(1, sizeof *d);
    while ((got = getline(&line, &cap, fp)) != -1) {
        lineno++;
        while (got > 0 && (line[got - 1] == '\n' || line[got - 1] == '\r'))
            line[--got] = '\0';
        p = trim(line);
        if (*p == '\0' || *p == '#' || *p == ';')
            continue;
        if (*p == '[') {
            char *end = strchr(p, ']');
            if (!end) {
                snprintf(err, errlen, "%s:%d: missing ']'", path, lineno);
                goto fail;
            }
            *end = '\0';
            if (copy_trim(section, sizeof section, p + 1) != 0 ||
                section[0] == '\0') {
                snprintf(err, errlen, "%s:%d: bad section header", path, lineno);
                goto fail;
            }
            continue;
        }
        eq = strchr(p, '=');
        if (!eq) {
            snprintf(err, errlen, "%s:%d: expected key=value", path, lineno);
            goto fail;
        }
        *eq = '\0';
        key = trim(p);
        val = trim(eq + 1);
        if (*key == '\0') {
            snprintf(err, errlen, "%s:%d: empty key", path, lineno);
            goto fail;
        }
        if (doc_push(d, section, key, val) != 0) {
            snprintf(err, errlen, "out of memory");
            goto fail;
        }
    }
    if (ferror(fp)) {
        snprintf(err, errlen, "%s: read error", path);
        goto fail;
    }
    free(line);
    fclose(fp);
    return d;

fail:
    free(line);
    fclose(fp);
    ini_free(d);
    return NULL;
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
