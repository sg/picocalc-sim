#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "picocalc-sim/frontend.h"
#include "picocalc-sim/sim.h"
#include "sock.h"
#ifndef _WIN32
#include <netinet/tcp.h>
#endif

// A TCP server for each UART that has one, standing in for a USB-serial adapter on the UART's pins
// with a terminal program on its far end: what the firmware sends goes to the client, and what the
// client sends reaches the firmware at the UART's baud rate. The servers run on their own thread,
// outside the machine, so a client stays connected while the PicoCalc restarts or is switched off,
// as the adapter's cable would.

// How long output waits before it is sent on, and input that found the UART's queue full waits
// before it is tried again.
#define POLL_MS 5
#define OUT_SIZE 65536

typedef struct {
    sock_t listen_fd, fd;
    char where[64], client[64], error[160];
    // Firmware output not yet sent to the client, in a ring; what does not fit is lost, as it would
    // be on a wire whose far end stopped reading.
    uint8_t out[OUT_SIZE];
    size_t out_head, out_len;
    // Client input the UART's queue has not yet taken.
    uint8_t in[512];
    size_t in_off, in_len;
    // Changes whenever the sockets do, so that the thread drops what it learned about old ones.
    unsigned gen;
} bridge_t;

static bridge_t bridges[2] = {{.listen_fd = SOCK_NONE, .fd = SOCK_NONE},
                              {.listen_fd = SOCK_NONE, .fd = SOCK_NONE}};
static atomic_bool connected[2];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t opened = PTHREAD_COND_INITIALIZER;
static bool thread_started;

static void drop_client(int uart, const char *why)
{
    bridge_t *b = &bridges[uart];
    if (b->fd == SOCK_NONE)
        return;
    sock_close(b->fd);
    b->fd = SOCK_NONE;
    atomic_store(&connected[uart], false);
    b->out_len = b->in_len = b->in_off = 0;
    b->gen++;
    picocalc_sim_log("uart%d: %s %s", uart, b->client, why);
}

// Whether the client hung up, without taking any of its input.
static bool client_gone(bridge_t *b)
{
    char c;
    int n = (int)recv(b->fd, &c, 1, MSG_PEEK);
    return n == 0 || (n < 0 && !sock_again(sock_errno()));
}

static void take_client(int uart)
{
    bridge_t *b = &bridges[uart];
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    sock_t fd = accept(b->listen_fd, (struct sockaddr *)&sa, &sl);
    if (fd == SOCK_NONE)
        return;
    char who[64];
    snprintf(who, sizeof(who), "%s:%u", inet_ntoa(sa.sin_addr), ntohs(sa.sin_port));
    // A program that reconnects at once can be seen arriving before its old connection is seen to
    // close.
    if (b->fd != SOCK_NONE && client_gone(b))
        drop_client(uart, "disconnected");
    // One adapter is wired to the pins, so a second terminal program cannot share it.
    if (b->fd != SOCK_NONE) {
        picocalc_sim_log("uart%d: refused %s, as %s is connected", uart, who, b->client);
        sock_close(fd);
        return;
    }
    sock_set_nonblock(fd);
    // Each key typed goes on at once rather than waiting to fill a packet.
    sock_setopt(fd, IPPROTO_TCP, TCP_NODELAY, 1);
    b->fd = fd;
    snprintf(b->client, sizeof(b->client), "%s", who);
    b->gen++;
    atomic_store(&connected[uart], true);
    picocalc_sim_log("uart%d: %s connected", uart, who);
}

static void send_out(int uart)
{
    bridge_t *b = &bridges[uart];
    while (b->out_len && b->fd != SOCK_NONE) {
        size_t n = b->out_len < OUT_SIZE - b->out_head ? b->out_len : OUT_SIZE - b->out_head;
        ssize_t sent = sock_send(b->fd, b->out + b->out_head, n);
        if (sent <= 0) {
            if (sent < 0 && !sock_again(sock_errno()))
                drop_client(uart, "disconnected");
            return;
        }
        b->out_head = (b->out_head + (size_t)sent) % OUT_SIZE;
        b->out_len -= (size_t)sent;
    }
}

static void receive(int uart)
{
    bridge_t *b = &bridges[uart];
    ssize_t n = sock_recv(b->fd, b->in, sizeof(b->in));
    if (n > 0) {
        b->in_off = 0;
        b->in_len = (size_t)n;
    } else if (n == 0 || !sock_again(sock_errno()))
        drop_client(uart, "disconnected");
}

static void *run(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        struct pollfd fds[4];
        int uart_of[4], n = 0;
        unsigned gen[2];
        for (int u = 0; u < 2; u++) {
            bridge_t *b = &bridges[u];
            gen[u] = b->gen;
            if (b->listen_fd != SOCK_NONE)
                fds[n] = (struct pollfd){.fd = b->listen_fd, .events = POLLIN}, uart_of[n++] = u;
            // A client with input still waiting for the UART is left out, as a hang-up it reported
            // would end each poll at once until that input had gone.
            short events = (short)((b->in_len ? 0 : POLLIN) | (b->out_len ? POLLOUT : 0));
            if (b->fd != SOCK_NONE && events)
                fds[n] = (struct pollfd){.fd = b->fd, .events = events}, uart_of[n++] = u;
        }
        bool listening = bridges[0].listen_fd != SOCK_NONE || bridges[1].listen_fd != SOCK_NONE;
        if (!listening) {
            pthread_cond_wait(&opened, &lock);
            continue;
        }
        pthread_mutex_unlock(&lock);
        sock_poll(fds, (size_t)n, POLL_MS);
        pthread_mutex_lock(&lock);

        for (int i = 0; i < n; i++) {
            int u = uart_of[i];
            bridge_t *b = &bridges[u];
            if (b->gen != gen[u] || !fds[i].revents)
                continue;
            if (fds[i].fd == b->listen_fd)
                take_client(u);
            else if (fds[i].revents & (POLLIN | POLLHUP | POLLERR) && !b->in_len)
                receive(u);
        }
        for (int u = 0; u < 2; u++) {
            bridge_t *b = &bridges[u];
            send_out(u);
            if (b->in_off == b->in_len)
                continue;
            // The machine's lock is taken by its own thread before this one, while it reports
            // output, so it must not be taken while this one is held.
            uint8_t pending[sizeof(b->in)];
            size_t len = b->in_len - b->in_off;
            unsigned was = b->gen;
            memcpy(pending, b->in + b->in_off, len);
            pthread_mutex_unlock(&lock);
            size_t took = picocalc_sim_uart_send(u, pending, len);
            pthread_mutex_lock(&lock);
            if (b->gen == was) {
                b->in_off += took;
                if (b->in_off == b->in_len)
                    b->in_off = b->in_len = 0;
            }
        }
    }
    return NULL;
}

bool picocalc_sim_uart_tcp_parse(const char *spec, uint32_t *ip, uint16_t *port)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", spec);
    uint32_t bind_ip = INADDR_LOOPBACK;
    char *port_s = buf, *colon = strrchr(buf, ':');
    if (colon) {
        *colon = 0;
        port_s = colon + 1;
        struct in_addr a;
        if (!strcmp(buf, "*"))
            bind_ip = INADDR_ANY;
        else if (inet_pton(AF_INET, buf, &a) == 1)
            bind_ip = ntohl(a.s_addr);
        else
            return false;
    }
    char *end;
    long p = strtol(port_s, &end, 10);
    if (end == port_s || *end || p <= 0 || p > 65535)
        return false;
    if (ip)
        *ip = bind_ip;
    if (port)
        *port = (uint16_t)p;
    return true;
}

bool picocalc_sim_uart_tcp_open(int uart, const char *spec, char *why, size_t whylen)
{
    if (uart < 0 || uart > 1)
        return false;
    uint32_t ip = 0;
    uint16_t port = 0;
    bool off = !spec || !*spec;
    if (!off && !picocalc_sim_uart_tcp_parse(spec, &ip, &port)) {
        snprintf(why, whylen, "%s is not [ADDR:]PORT with an IPv4 ADDR or *", spec);
        return false;
    }

    // The old server goes first, so that the new one can have the same port.
    pthread_mutex_lock(&lock);
    bridge_t *b = &bridges[uart];
    drop_client(uart, "disconnected, as the UART's TCP server changed");
    if (b->listen_fd != SOCK_NONE)
        sock_close(b->listen_fd);
    b->listen_fd = SOCK_NONE;
    b->where[0] = b->error[0] = 0;
    b->gen++;
    pthread_mutex_unlock(&lock);
    if (off)
        return true;

    sock_startup();
    sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
#ifndef _WIN32
    if (fd != SOCK_NONE)
        sock_setopt(fd, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(ip)};
    bool ok = fd != SOCK_NONE && bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(fd, 2) == 0 &&
              sock_set_nonblock(fd);
    int err = sock_errno();

    pthread_mutex_lock(&lock);
    if (!ok) {
        snprintf(b->error, sizeof(b->error), "cannot listen on port %u: %s", port, sock_strerror(err));
        snprintf(why, whylen, "%s", b->error);
        if (fd != SOCK_NONE)
            sock_close(fd);
        picocalc_sim_log("uart%d: %s", uart, b->error);
    } else {
        b->listen_fd = fd;
        snprintf(b->where, sizeof(b->where), "%s:%u", ip == INADDR_ANY ? "*" : inet_ntoa(sa.sin_addr), port);
        picocalc_sim_log("uart%d: TCP server on %s for a terminal program", uart, b->where);
        if (!thread_started) {
            pthread_t t;
            thread_started = pthread_create(&t, NULL, run, NULL) == 0;
            if (thread_started)
                pthread_detach(t);
        }
        pthread_cond_signal(&opened);
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

void picocalc_sim_uart_tcp_status(int uart, char *text, size_t len)
{
    text[0] = 0;
    if (uart < 0 || uart > 1)
        return;
    pthread_mutex_lock(&lock);
    const bridge_t *b = &bridges[uart];
    if (b->fd != SOCK_NONE)
        snprintf(text, len, "On %s, with %s connected", b->where, b->client);
    else if (b->listen_fd != SOCK_NONE)
        snprintf(text, len, "On %s, waiting for a terminal program", b->where);
    else if (b->error[0])
        snprintf(text, len, "Off: %s", b->error);
    pthread_mutex_unlock(&lock);
}

void picocalc_sim_uart_tcp_out(int uart, const uint8_t *data, size_t len)
{
    if (uart < 0 || uart > 1 || !atomic_load(&connected[uart]))
        return;
    pthread_mutex_lock(&lock);
    bridge_t *b = &bridges[uart];
    if (b->fd != SOCK_NONE) {
        size_t room = OUT_SIZE - b->out_len;
        if (len > room)
            len = room;
        for (size_t i = 0; i < len; i++)
            b->out[(b->out_head + b->out_len + i) % OUT_SIZE] = data[i];
        b->out_len += len;
    }
    pthread_mutex_unlock(&lock);
}
