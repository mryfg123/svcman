/*
 * i18n.c - message catalog support.
 *
 * Catalogues are plain .po files, read at runtime. No msgfmt, no libintl:
 * the lookup table is built once at start-up from the text file, so a
 * translator edits a file and the next run picks it up.
 *
 * Search order for a catalogue: $SVCMAN_LOCALE_DIR/<lang>.po, then
 * <prefix>/share/locale/<lang>/LC_MESSAGES/svcman.po.
 */
#include "svcman.h"

#define I18N_MAX_ENTRIES 4096

typedef struct {
    char *id;                   /* owned */
    char *str;                  /* points into g_buf */
    unsigned hash;
} i18n_ent;

static i18n_ent g_ent[I18N_MAX_ENTRIES];
static int g_nent;
static unsigned g_mask = 1;
static int g_ent_idx[I18N_MAX_ENTRIES * 2];
static char g_lang[32] = "en";

static unsigned fnv1a(const char *s)
{
    unsigned h = 2166136261u;

    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

static void unescape(char *dst, const char *src)
{
    while (*src) {
        if (*src == '\\' && src[1]) {
            src++;
            switch (*src) {
            case 'n': *dst++ = '\n'; break;
            case 't': *dst++ = '\t'; break;
            case 'r': *dst++ = '\r'; break;
            case '"': *dst++ = '"';  break;
            case '\\': *dst++ = '\\'; break;
            default: *dst++ = *src;  break;
            }
            src++;
        } else {
            *dst++ = *src++;
        }
    }
    *dst = '\0';
}

/* Reads "text" plus following "more" continuation lines into one buffer. */
static int read_quoted(const char **pp, char *out, size_t cap)
{
    const char *p = *pp;
    size_t used = 0;

    for (;;) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p != '"')
            break;
        p++;
        while (*p && *p != '"' && used + 2 < cap) {
            if (*p == '\\' && p[1]) {
                out[used++] = *p++;
                out[used++] = *p++;
            } else {
                out[used++] = *p++;
            }
        }
        if (*p == '"')
            p++;
        while (*p == '\r')
            p++;
        if (*p == '\n') {
            const char *q = p + 1;
            while (*q == ' ' || *q == '\t')
                q++;
            if (*q == '"') {
                p = q;
                continue;
            }
        }
        break;
    }
    out[used] = '\0';
    *pp = p;
    return (int)used;
}

static void index_insert(int i)
{
    unsigned h = g_ent[i].hash & g_mask;

    while (g_ent_idx[h] >= 0)
        h = (h + 1) & g_mask;
    g_ent_idx[h] = i;
}

static void parse_po(const char *text, size_t len)
{
    char id[2048], str[8192];
    const char *p = text;
    const char *end = text + len;
    int have_id = 0;

    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t linelen = eol ? (size_t)(eol - p) : (size_t)(end - p);
        const char *ls = p;

        p = eol ? eol + 1 : end;
        while (linelen && (*ls == ' ' || *ls == '\t')) {
            ls++;
            linelen--;
        }
        if (linelen == 0 || *ls == '#')
            continue;
        if ((linelen > 5 && memcmp(ls, "msgid", 5) == 0) &&
            (ls[5] == ' ' || ls[5] == '\t' || ls[5] == '"')) {
            {
                const char *vp = ls + 5;
                have_id = 1;
                read_quoted(&vp, id, sizeof id);
            }
            unescape(id, id);
            str[0] = '\0';
            continue;
        }
        if (have_id && linelen > 6 && memcmp(ls, "msgstr", 6) == 0) {
            {
                const char *vp = ls + 6;
                read_quoted(&vp, str, sizeof str);
            }
            unescape(str, str);
            if (id[0] && str[0] && g_nent < I18N_MAX_ENTRIES) {
                i18n_ent *e = &g_ent[g_nent];
                e->id = strdup(id);
                if (!e->id)
                    return;
                e->str = strdup(str);
                if (!e->str)
                    return;
                e->hash = fnv1a(e->id);
                index_insert(g_nent);
                g_nent++;
            }
            have_id = 0;
        }
    }
}

static int load_file(const char *path)
{
    FILE *f = fopen(path, "r");
    long size;
    char *text;

    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > (16 << 20)) {
        fclose(f);
        return -1;
    }
    text = malloc((size_t)size + 1);
    if (!text) {
        fclose(f);
        return -1;
    }
    if (fread(text, 1, (size_t)size, f) != (size_t)size) {
        free(text);
        fclose(f);
        return -1;
    }
    text[size] = '\0';
    fclose(f);
    parse_po(text, (size_t)size);
    free(text);
    return 0;
}

/* "zh_CN.UTF-8" -> "zh_CN", "en_US" -> "en", "C.UTF-8" -> Chinese. */
static const char *from_env(void)
{
    static char buf[32];
    const char *env = getenv("LANG");
    size_t n = 0;

    if (!env || !*env || !strcmp(env, "C") || !strcmp(env, "POSIX") ||
        !strncmp(env, "C.", 2))
        return "zh_CN";
    if (!strncmp(env, "zh", 2))
        return "zh_CN";
    while (env[n] && env[n] != '.' && env[n] != '@' && n + 1 < sizeof buf) {
        buf[n] = env[n];
        n++;
    }
    buf[n] = '\0';
    if (!strcmp(buf, "en") || !strncmp(buf, "en", 2))
        return "en";
    return buf;                 /* "fr_FR", "de", whatever is installed */
}

/*
 * Order: the configuration wins, then LANG, then Chinese. The configuration
 * is out of reach while the CLI is still parsing arguments, so those early
 * messages use LANG, and main() re-initialises once the file is read.
 */
static const char *pick_lang(const char *pref)
{
    if (!pref || !*pref || !strcmp(pref, "auto"))
        return from_env();
    return pref;
}

void sv_i18n_init(const char *pref)
{
    char path[1024];
    const char *lang = pick_lang(pref);
    const char *dir;
    int i;

    snprintf(g_lang, sizeof g_lang, "%s", lang);
    for (i = 0; i < I18N_MAX_ENTRIES * 2; i++)
        g_ent_idx[i] = -1;
    for (i = 0; i < g_nent; i++) {
        free(g_ent[i].id);
        free(g_ent[i].str);
    }
    g_nent = 0;
    g_mask = 2 * I18N_MAX_ENTRIES - 1;

    dir = getenv("SVCMAN_LOCALE_DIR");
    if (dir && *dir) {
        snprintf(path, sizeof path, "%s/%s.po", dir, lang);
        load_file(path);
        return;
    }
    snprintf(path, sizeof path, "%s/share/locale/%s/LC_MESSAGES/svcman.po",
             PREFIX, lang);
    load_file(path);
}

const char *sv_i18n_lang(void)
{
    return g_lang;
}

const char *sv_tr(const char *msgid)
{
    unsigned h;

    if (!msgid || !g_nent)
        return msgid;
    h = fnv1a(msgid) & g_mask;
    while (g_ent_idx[h] >= 0) {
        i18n_ent *e = &g_ent[g_ent_idx[h]];
        if (e->hash == fnv1a(msgid) && !strcmp(e->id, msgid))
            return e->str;
        h = (h + 1) & g_mask;
    }
    return msgid;
}
