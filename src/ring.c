#include "svcman.h"
#include <sys/mman.h>

/*
 * Single producer / single consumer byte ring.
 *
 * One header at the start of the mapping, then a flat payload area. Records
 * never straddle the end of the payload: a wrap marker is written instead.
 * The producer only advances head after the record is fully written, and it
 * never writes into the region [tail, head), so the consumer can read a record
 * in place without copying or locking.
 */

#define SV_RING_MAGIC 0x534c4f47u       /* "SLOG" */
#define SV_REC_WRAP   0xFFFFFFFFu
#define SV_ALIGN8(x)  (((x) + 7u) & ~7u)

static uint64_t fnv1a(const char *s)
{
    uint64_t h = 1469598103934665603ULL;

    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

void ring_shm_name(char *buf, size_t n, const char *confpath)
{
    char real[SV_PATHMAX];

    /* the same file reached by different paths must land on one segment */
    if (!confpath)
        confpath = "";
    if (!realpath(confpath, real))
        snprintf(real, sizeof real, "%s", confpath);
    snprintf(buf, n, T("/svcman.log.%u.%016llx"), (unsigned)getuid(),
             (unsigned long long)fnv1a(real));
}

static int ring_setup(sv_ring *r, void *base, size_t total, int owned)
{
    memset(r, 0, sizeof *r);
    r->map = base;
    r->maplen = total;
    r->owned = owned;
    r->hdr = (sv_ring_hdr *)base;
    r->data = (unsigned char *)base + sizeof(sv_ring_hdr);
    return 0;
}

int ring_create_shm(sv_ring *r, const char *name, size_t payload,
                    char *err, size_t errlen)
{
    sv_ring_hdr *h;
    size_t total = sizeof(sv_ring_hdr) + payload;
    void *base;
    int fd, fresh = 0;

    payload = (payload / 4096u) * 4096u;
    if (payload < 64 * 1024)
        payload = 64 * 1024;
    total = sizeof(sv_ring_hdr) + payload;

    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) {
        fresh = 1;
    } else if (errno == EEXIST) {
        fd = shm_open(name, O_RDWR, 0600);
        if (fd < 0) {
            snprintf(err, errlen, T("shm_open %s: %s"), name, errno_hint(errno));
            return -1;
        }
    } else {
        snprintf(err, errlen, T("shm_open %s: %s"), name, errno_hint(errno));
        return -1;
    }

    if (fresh && ftruncate(fd, (off_t)total) != 0) {
        snprintf(err, errlen, T("ftruncate %s: %s"), name, errno_hint(errno));
        close(fd);
        shm_unlink(name);
        return -1;
    }

    base = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        snprintf(err, errlen, T("mmap %s: %s"), name, errno_hint(errno));
        close(fd);
        return -1;
    }

    h = (sv_ring_hdr *)base;
    if (!fresh && h->magic == SV_RING_MAGIC &&
        h->hdr_size == sizeof(sv_ring_hdr) && h->size + sizeof(*h) == total) {
        /*
         * Reuse the segment and keep its contents: a restarted log daemon
         * must still be able to serve the records written while it was
         * absent. Only the generation marker changes.
         */
        h->generation++;
        if (h->tail > h->head) {
            h->head = 0;
            h->tail = 0;
        }
    } else {
        memset(base, 0, sizeof(sv_ring_hdr));
        h->magic = SV_RING_MAGIC;
        h->hdr_size = sizeof(sv_ring_hdr);
        h->size = payload;
        h->rec_max = 4096;
        h->generation = 1;
    }
    if (h->rec_max < 4096)
        h->rec_max = 4096;

    ring_setup(r, base, total, 1);
    r->fd = fd;
    r->is_shm = 1;
    snprintf(r->name, sizeof r->name, "%s", name);
    return 0;
}

int ring_open_shm(sv_ring *r, const char *name, char *err, size_t errlen)
{
    struct stat st;
    sv_ring_hdr *h;
    void *base;
    int fd;

    fd = shm_open(name, O_RDWR, 0600);
    if (fd < 0) {
        snprintf(err, errlen, T("shm_open %s: %s"), name, errno_hint(errno));
        return -1;
    }
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(sv_ring_hdr)) {
        snprintf(err, errlen, T("%s: not a log segment"), name);
        close(fd);
        return -1;
    }
    base = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        snprintf(err, errlen, T("mmap %s: %s"), name, errno_hint(errno));
        close(fd);
        return -1;
    }
    h = (sv_ring_hdr *)base;
    if (h->magic != SV_RING_MAGIC || h->hdr_size != sizeof(sv_ring_hdr)) {
        snprintf(err, errlen, T("%s: bad magic"), name);
        munmap(base, (size_t)st.st_size);
        close(fd);
        return -1;
    }
    ring_setup(r, base, (size_t)st.st_size, 0);
    r->fd = fd;
    r->is_shm = 1;
    snprintf(r->name, sizeof r->name, "%s", name);
    return 0;
}

int ring_init_mem(sv_ring *r, void *mem, size_t payload)
{
    sv_ring_hdr *h = (sv_ring_hdr *)mem;

    memset(mem, 0, sizeof(sv_ring_hdr) + payload);
    h->magic = SV_RING_MAGIC;
    h->hdr_size = sizeof(sv_ring_hdr);
    h->size = payload;
    h->rec_max = 4096;
    h->generation = 1;
    return ring_setup(r, mem, sizeof(sv_ring_hdr) + payload, 0);
}

void ring_close(sv_ring *r)
{
    if (!r->map)
        return;
    if (r->is_shm)
        munmap(r->map, r->maplen);
    if (r->fd >= 0)
        close(r->fd);
    if (r->owned && r->name[0])
        shm_unlink(r->name);
    memset(r, 0, sizeof *r);
}

void ring_detach(sv_ring *r)
{
    if (!r->map)
        return;
    if (r->is_shm)
        munmap(r->map, r->maplen);
    if (r->fd >= 0)
        close(r->fd);
    memset(r, 0, sizeof *r);
    r->fd = -1;
}

int ring_put(sv_ring *r, uint16_t source, uint16_t level, uint32_t pid,
             const char *tag, const char *msg, size_t msglen, int64_t wall_ms)
{
    sv_ring_hdr *h = r->hdr;
    sv_rec *rec;
    size_t tag_len, need, off, pad;
    uint64_t head, tail, free_bytes;

    if (!r->map || !h)
        return -1;
    tag_len = strlen(tag);
    if (tag_len > 200)
        tag_len = 200;
    if (msglen > h->rec_max || msglen + tag_len + sizeof(sv_rec) > h->size / 2)
        msglen = 1024;

    for (;;) {
        int64_t now;
        struct timespec ts;

        need = SV_ALIGN8(sizeof(sv_rec) + tag_len + msglen);
        head = h->head;
        tail = h->tail;
        off = (size_t)(head % h->size);
        pad = (off + need > h->size) ? (h->size - off) : 0;
        free_bytes = h->size - (head - tail);
        if (free_bytes < need + pad) {
            h->dropped++;
            return -1;
        }
        if (pad) {
            /* wrap marker: a record with no payload telling the reader to jump */
            rec = (sv_rec *)(r->data + off);
            rec->total = (uint32_t)pad;
            rec->len = SV_REC_WRAP;
            __sync_synchronize();
            head += pad;
            off = 0;
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        rec = (sv_rec *)(r->data + off);
        rec->total = (uint32_t)need;
        rec->len = (uint32_t)msglen;
        rec->seq = ++h->seq;
        rec->wall_ms = wall_ms;
        rec->mono_ms = (uint64_t)now;
        rec->pid = pid;
        rec->source = source;
        rec->level = level;
        rec->tag_len = (uint8_t)tag_len;
        memcpy((char *)rec + sizeof(sv_rec), tag, tag_len);
        memcpy((char *)rec + sizeof(sv_rec) + tag_len, msg, msglen);
        __sync_synchronize();
        h->head = head + need;
        return 0;
    }
}

int ring_next(sv_ring *r, sv_rec_view *out)
{
    sv_ring_hdr *h = r->hdr;
    sv_rec *rec;
    uint64_t head, tail;
    size_t off;
    uint32_t total;

    for (;;) {
        if (!r->map || !h)
            return 0;
        head = h->head;
        tail = h->tail;
        if (tail >= head)
            return 0;
        off = (size_t)(tail % h->size);
        rec = (sv_rec *)(r->data + off);
        total = rec->total;
        if (rec->len == SV_REC_WRAP) {
            if (total == 0 || total > h->size) {
                h->lost++;
                h->tail = head;
                return 0;
            }
            h->tail = tail + total;
            continue;
        }
        if (total < sizeof(sv_rec) || total > h->size ||
            rec->tag_len > total - sizeof(sv_rec) ||
            rec->len > total - sizeof(sv_rec) - rec->tag_len) {
            h->lost++;
            h->tail = head;
            return 0;
        }
        out->seq = rec->seq;
        out->wall_ms = rec->wall_ms;
        out->mono_ms = rec->mono_ms;
        out->pid = rec->pid;
        out->source = rec->source;
        out->level = rec->level;
        out->tag = (const char *)rec + sizeof(sv_rec);
        out->msg = out->tag + rec->tag_len;
        out->tag_len = rec->tag_len;
        out->msg_len = rec->len;
        __sync_synchronize();
        h->tail = tail + total;
        return 1;
    }
}

/* ---- replay without moving the consumer cursor ----------------------- */

void ring_scan_init(sv_ring *r, uint64_t *cur)
{
    uint64_t head;

    if (!r->map) {
        *cur = 0;
        return;
    }
    head = r->hdr->head;
    *cur = (head > r->hdr->size) ? head - r->hdr->size : 0;
}

int ring_scan_next(sv_ring *r, uint64_t *cur, sv_rec_view *out)
{
    for (;;) {
        sv_rec *rec;
        size_t off;
        uint32_t total;
        uint64_t head;

        if (!r->map)
            return 0;
        head = r->hdr->head;
        if (*cur >= head)
            return 0;
        off = (size_t)(*cur % r->hdr->size);
        rec = (sv_rec *)(r->data + off);
        total = rec->total;
        if (rec->len == SV_REC_WRAP) {
            if (total == 0 || total > r->hdr->size)
                return 0;
            *cur += total;
            continue;
        }
        if (total < sizeof(sv_rec) || total > r->hdr->size ||
            rec->tag_len > total - sizeof(sv_rec) ||
            rec->len > total - sizeof(sv_rec) - rec->tag_len ||
            *cur + total > head)
            return 0;
        out->seq = rec->seq;
        out->wall_ms = rec->wall_ms;
        out->mono_ms = rec->mono_ms;
        out->pid = rec->pid;
        out->source = rec->source;
        out->level = rec->level;
        out->tag = (const char *)rec + sizeof(sv_rec);
        out->msg = out->tag + rec->tag_len;
        out->tag_len = rec->tag_len;
        out->msg_len = rec->len;
        *cur += total;
        return 1;
    }
}
