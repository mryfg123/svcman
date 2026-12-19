/*
 * listen= readiness probes.
 *
 * A program may declare the sockets it is expected to listen on:
 *   listen = tcp:8080          any local address, TCP, must be in LISTEN
 *   listen = udp:5353          any local address, UDP, must be bound
 *   listen = unix:/tmp/x.sock  must accept a connect()
 * The key is repeatable. Nothing here depends on D-Bus or any library.
 */
#include "svcman.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <fcntl.h>

/*
 * Scan /proc/net/<table> for a local port in the wanted state.
 * want_state: 0x0A = TCP LISTEN, 0x07 = UDP unconnected (bound), -1 = any.
 * The file layout is: sl local_address rem_address st ... and the port is the
 * hex part after the ':' of local_address, for IPv4 and IPv6 alike.
 */
static int proc_port_active(const char *table, int port, int want_state)
{
    FILE *f = fopen(table, "r");
    char line[512];
    int found = 0;

    if (!f)
        return 0;
    if (!fgets(line, sizeof line, f)) {   /* header */
        fclose(f);
        return 0;
    }
    while (fgets(line, sizeof line, f)) {
        char local[128];
        unsigned int st = 0;
        char *colon;
        unsigned long p;

        if (sscanf(line, " %*d: %127s %*s %x", local, &st) != 2)
            continue;
        colon = strrchr(local, ':');
        if (!colon)
            continue;
        p = strtoul(colon + 1, NULL, 16);
        if ((int)p != port)
            continue;
        if (want_state >= 0 && (int)st != want_state)
            continue;
        found = 1;
        break;
    }
    fclose(f);
    return found;
}

static int unix_active(const char *path)
{
    struct sockaddr_un sa;
    int fd, rc, e;

    if (!path || !*path || strlen(path) >= sizeof sa.sun_path)
        return 0;
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return 0;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, path);
    rc = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    e = errno;
    close(fd);
    if (rc == 0)
        return 1;
    /* a full backlog still means somebody is listening */
    if (e == EAGAIN || e == EINPROGRESS)
        return 1;
    /* ENOENT, ECONNREFUSED (stale file), ENOTSOCK: nobody is listening */
    return 0;
}

int sv_listen_item_active(const sv_listen *l)
{
    if (!l)
        return 0;
    switch (l->kind) {
    case SV_LISTEN_TCP:
        return proc_port_active("/proc/net/tcp", l->port, 0x0A) ||
               proc_port_active("/proc/net/tcp6", l->port, 0x0A);
    case SV_LISTEN_UDP:
        return proc_port_active("/proc/net/udp", l->port, 0x07) ||
               proc_port_active("/proc/net/udp6", l->port, 0x07);
    case SV_LISTEN_UNIX:
        return unix_active(l->path);
    }
    return 0;
}

int sv_listen_any_active(const program *p)
{
    int i;

    for (i = 0; i < p->nlistens; i++)
        if (sv_listen_item_active(&p->listens[i]))
            return 1;
    return 0;
}

int sv_listen_all_ready(const program *p)
{
    int i;

    if (p->nlistens <= 0)
        return 0;
    for (i = 0; i < p->nlistens; i++)
        if (!sv_listen_item_active(&p->listens[i]))
            return 0;
    return 1;
}