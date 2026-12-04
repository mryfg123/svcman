#include "svcman.h"
#include <ctype.h>

/*
 * Minimal JSON writer. No dependency, no allocation per value: strings are
 * appended straight into one growable buffer. Only what svcmanctl needs.
 */

static int jw_grow(jsonw *w, size_t extra)
{
    size_t want = w->len + extra + 1;
    char *nb;

    if (want <= w->cap)
        return 0;
    if (w->cap == 0)
        w->cap = 256;
    while (w->cap < want)
        w->cap *= 2;
    nb = realloc(w->buf, w->cap);
    if (!nb) {
        w->failed = 1;
        return -1;
    }
    w->buf = nb;
    return 0;
}

static void jw_putc(jsonw *w, char c)
{
    if (jw_grow(w, 1) != 0)
        return;
    w->buf[w->len++] = c;
    w->buf[w->len] = '\0';
}

static void jw_puts(jsonw *w, const char *s)
{
    size_t n = strlen(s);

    if (jw_grow(w, n) != 0)
        return;
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = '\0';
}

/* Emit the comma/colon bookkeeping for the next value or member. */
static void jw_pre(jsonw *w)
{
    if (w->pending_key) {
        w->pending_key = 0;
        return;
    }
    if (w->depth > 0) {
        if (!w->first[w->depth])
            jw_putc(w, ',');
        else
            w->first[w->depth] = 0;
    }
}

void jw_init(jsonw *w)
{
    memset(w, 0, sizeof *w);
}

void jw_free(jsonw *w)
{
    free(w->buf);
    memset(w, 0, sizeof *w);
}

int jw_ok(const jsonw *w)
{
    return !w->failed;
}

const char *jw_cstr(const jsonw *w)
{
    return w->buf ? w->buf : "";
}

static void jw_push(jsonw *w, char open)
{
    jw_pre(w);
    jw_putc(w, open);
    if (w->depth + 1 >= JW_MAX_DEPTH) {
        w->failed = 1;
        return;
    }
    w->depth++;
    w->first[w->depth] = 1;
    w->pending_key = 0;
}

static void jw_pop(jsonw *w, char close)
{
    if (w->depth <= 0) {
        w->failed = 1;
        return;
    }
    w->depth--;
    w->pending_key = 0;
    jw_putc(w, close);
}

void jw_obj(jsonw *w)
{
    jw_push(w, '{');
}

void jw_obj_end(jsonw *w)
{
    jw_pop(w, '}');
}

void jw_arr(jsonw *w)
{
    jw_push(w, '[');
}

void jw_arr_end(jsonw *w)
{
    jw_pop(w, ']');
}

static void jw_escaped(jsonw *w, const char *s)
{
    const unsigned char *p;

    jw_putc(w, '"');
    for (p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  jw_puts(w, "\\\""); break;
        case '\\': jw_puts(w, "\\\\"); break;
        case '\b': jw_puts(w, "\\b");  break;
        case '\f': jw_puts(w, "\\f");  break;
        case '\n': jw_puts(w, "\\n");  break;
        case '\r': jw_puts(w, "\\r");  break;
        case '\t': jw_puts(w, "\\t");  break;
        default:
            if (*p < 0x20) {
                char tmp[8];
                snprintf(tmp, sizeof tmp, "\\u%04x", *p);
                jw_puts(w, tmp);
            } else {
                jw_putc(w, (char)*p);
            }
        }
    }
    jw_putc(w, '"');
}

void jw_key(jsonw *w, const char *k)
{
    if (w->depth <= 0) {
        w->failed = 1;
        return;
    }
    if (!w->first[w->depth]) {
        jw_putc(w, ',');
    } else {
        w->first[w->depth] = 0;
    }
    jw_escaped(w, k);
    jw_putc(w, ':');
    w->pending_key = 1;
}

void jw_str(jsonw *w, const char *s)
{
    jw_pre(w);
    jw_escaped(w, s ? s : "");
}

void jw_int(jsonw *w, long v)
{
    char tmp[32];

    snprintf(tmp, sizeof tmp, "%ld", v);
    jw_pre(w);
    jw_puts(w, tmp);
}

void jw_bool(jsonw *w, int v)
{
    jw_pre(w);
    jw_puts(w, v ? "true" : "false");
}

void jw_null(jsonw *w)
{
    jw_pre(w);
    jw_puts(w, "null");
}
