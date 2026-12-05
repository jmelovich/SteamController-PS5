/* sc2_feed.c — raw Steam Controller feed for a cooperating title. See sc2_feed.h and docs/RAW_FEED.md.
 *
 * One client at a time, IPv4 loopback only. The accept/read thread owns the listening socket and parses the client's
 * lines; the USB reader writes frames. Both go through g_lock. A frame that would block is dropped, never queued: the
 * next report replaces it within milliseconds, and the USB reader must not wait on a title. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "sc2_feed.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>

#ifdef __PROSPERO__
void ghostpad_status_log(const char *fmt, ...);
#define LOG(...) ghostpad_status_log("[GC] " __VA_ARGS__)
#else
#define LOG(...) fprintf(stderr, __VA_ARGS__)
#endif

/* ── pure policy ──────────────────────────────────────────────────────── */

int sc2_feed_title_match(const char *a, const char *b) {
    if (!a || !b || !a[0] || !b[0]) return 0;
    size_t la = strlen(a), lb = strlen(b);
    if (la >= 9 && lb >= 9) return strncasecmp(a, b, 9) == 0;
    return strcasecmp(a, b) == 0;
}

int sc2_feed_policy_active(const sc2_feed_client_t *c, const char *running_title, int64_t now_ms) {
    if (!c || !c->connected || !c->focused || c->ps_latched) return 0;
    if (now_ms - c->last_rx_ms > SC2_FEED_SILENCE_MS || now_ms < c->last_rx_ms) return 0;
    return sc2_feed_title_match(c->title, running_title);
}

static int valid_title(const char *t) {
    size_t n = strlen(t);
    if (n == 0 || n > SC2_FEED_TITLE_MAX) return 0;
    for (size_t i = 0; i < n; i++) {
        char ch = t[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_'))
            return 0;
    }
    return 1;
}

int sc2_feed_client_line(sc2_feed_client_t *c, const char *line, int64_t now_ms) {
    char word[8] = "", arg1[24] = "", arg2[24] = "", extra[2] = "";
    if (!c || !line) return -1;
    int n = sscanf(line, "%7s %23s %23s %1s", word, arg1, arg2, extra);
    if (n < 1 || n == 4) return -1;
    if (!c->connected) {
        /* The first line must be HELLO <version> <title>. */
        if (n != 3 || strcmp(word, "HELLO") != 0 || strcmp(arg1, "1") != 0 || !valid_title(arg2)) return -1;
        memset(c, 0, sizeof(*c));
        c->connected = 1;
        snprintf(c->title, sizeof(c->title), "%s", arg2);
        c->last_rx_ms = now_ms;
        return 0;
    }
    if (strcmp(word, "FOCUS") == 0 && n == 2 && (!strcmp(arg1, "0") || !strcmp(arg1, "1"))) {
        c->focused = arg1[0] == '1';
        if (c->focused) c->ps_latched = 0;
    } else if (!(strcmp(word, "PING") == 0 && n == 1)) {
        return -1;
    }
    c->last_rx_ms = now_ms;
    return 0;
}

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }

void sc2_feed_encode(uint8_t out[SC2_FEED_FRAME_BYTES], uint32_t seq, uint32_t t_ms,
                     const steam_input_report_t *r, unsigned flags) {
    memset(out, 0, SC2_FEED_FRAME_BYTES);
    put32(out + 0, SC2_FEED_MAGIC);
    put32(out + 4, seq);
    put32(out + 8, t_ms);
    put32(out + 12, r->controls);
    put16(out + 16, (uint16_t)r->left_trigger_raw);
    put16(out + 18, (uint16_t)r->right_trigger_raw);
    put16(out + 20, (uint16_t)r->left_x);
    put16(out + 22, (uint16_t)r->left_y);
    put16(out + 24, (uint16_t)r->right_x);
    put16(out + 26, (uint16_t)r->right_y);
    put16(out + 28, (uint16_t)r->left_pad_x);
    put16(out + 30, (uint16_t)r->left_pad_y);
    put16(out + 32, (uint16_t)r->right_pad_x);
    put16(out + 34, (uint16_t)r->right_pad_y);
    put16(out + 36, r->left_pad_pressure_raw);
    put16(out + 38, r->right_pad_pressure_raw);
    out[40] = (uint8_t)((flags & (SC2_FEED_FLAG_ACTIVE | SC2_FEED_FLAG_LINK)) | (r->has_imu ? SC2_FEED_FLAG_IMU : 0));
    out[41] = (uint8_t)((r->left_pad_touched ? SC2_FEED_TOUCH_LPAD : 0) | (r->right_pad_touched ? SC2_FEED_TOUCH_RPAD : 0) |
                        (r->left_stick_touched ? SC2_FEED_TOUCH_LSTICK : 0) |
                        (r->right_stick_touched ? SC2_FEED_TOUCH_RSTICK : 0) |
                        (r->left_grip_touched ? SC2_FEED_TOUCH_LGRIP : 0) |
                        (r->right_grip_touched ? SC2_FEED_TOUCH_RGRIP : 0));
    put32(out + 44, r->imu_timestamp);
    for (int i = 0; i < 3; i++) {
        put16(out + 48 + 2 * i, (uint16_t)r->accel[i]);
        put16(out + 54 + 2 * i, (uint16_t)r->gyro[i]);
    }
}

/* ── runtime ──────────────────────────────────────────────────────────── */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static sc2_feed_client_t g_client;
static int g_client_fd = -1;
static int g_listen_fd = -1;
static int g_active;
static uint32_t g_seq;
static volatile int g_stop;
static int g_started;
static pthread_t g_thread;
static sc2_feed_title_fn g_title_fn;
/* The newest report, resent every SC2_FEED_KEEPALIVE_MS while nothing new comes: a still controller sends few
 * reports, and the title must not mistake that for a payload that went away. */
#define SC2_FEED_KEEPALIVE_MS 20
static steam_input_report_t g_last_report;
static int g_last_link, g_have_report;
static int64_t g_last_sent_ms;

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static ssize_t send_all_nb(int fd, const void *buf, size_t len) {
#ifdef MSG_NOSIGNAL
    return send(fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
#else
    return send(fd, buf, len, MSG_DONTWAIT);
#endif
}

/* Caller holds g_lock. */
static void drop_client_locked(const char *why) {
    if (g_client_fd >= 0) {
        close(g_client_fd);
        LOG("feed: client %s left (%s)\n", g_client.title[0] ? g_client.title : "?", why);
    }
    g_client_fd = -1;
    memset(&g_client, 0, sizeof(g_client));
    g_active = 0;
}

static void *feed_thread(void *arg) {
    (void)arg;
    char line[64];
    size_t used = 0;
    while (!g_stop) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(g_listen_fd, &rd);
        int maxfd = g_listen_fd;
        pthread_mutex_lock(&g_lock);
        int cfd = g_client_fd;
        pthread_mutex_unlock(&g_lock);
        if (cfd >= 0) { FD_SET(cfd, &rd); if (cfd > maxfd) maxfd = cfd; }
        struct timeval tv = {0, 10000};
        int r = select(maxfd + 1, &rd, NULL, NULL, &tv);
        if (r < 0) { if (errno == EINTR) continue; break; }
        {
            pthread_mutex_lock(&g_lock);
            int due = g_have_report && g_client_fd >= 0 && mono_ms() - g_last_sent_ms >= SC2_FEED_KEEPALIVE_MS;
            steam_input_report_t last = g_last_report;
            int link = g_last_link;
            pthread_mutex_unlock(&g_lock);
            if (due) (void)sc2_feed_publish(&last, link, 0, mono_ms());
        }
        if (r == 0) continue;

        if (FD_ISSET(g_listen_fd, &rd)) {
            struct sockaddr_in peer;
            socklen_t plen = sizeof(peer);
            int nfd = accept(g_listen_fd, (struct sockaddr *)&peer, &plen);
            if (nfd >= 0) {
                if (peer.sin_family != AF_INET || ntohl(peer.sin_addr.s_addr) >> 24 != 127) {
                    close(nfd);
                } else {
                    int one = 1;
#ifdef SO_NOSIGPIPE
                    (void)setsockopt(nfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
                    /* One small frame per report: without this, Nagle holds them for the client's delayed ACK and
                     * they arrive in bursts about every 100 ms. */
                    (void)setsockopt(nfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                    pthread_mutex_lock(&g_lock);
                    drop_client_locked("replaced"); /* the newest title wins */
                    g_client_fd = nfd;
                    pthread_mutex_unlock(&g_lock);
                    used = 0;
                    cfd = nfd;
                }
            }
        }
        if (cfd >= 0 && FD_ISSET(cfd, &rd)) {
            ssize_t got = recv(cfd, line + used, sizeof(line) - 1 - used, 0);
            pthread_mutex_lock(&g_lock);
            if (cfd != g_client_fd) { pthread_mutex_unlock(&g_lock); continue; }
            if (got <= 0) { drop_client_locked("closed"); pthread_mutex_unlock(&g_lock); used = 0; continue; }
            used += (size_t)got;
            line[used] = 0;
            char *nl;
            int bad = 0;
            while (!bad && (nl = memchr(line, '\n', used)) != NULL) {
                *nl = 0;
                if (nl > line && nl[-1] == '\r') nl[-1] = 0;
                int was_connected = g_client.connected;
                bad = sc2_feed_client_line(&g_client, line, mono_ms()) != 0;
                if (!bad && !was_connected) {
                    char ok[48];
                    int n = snprintf(ok, sizeof(ok), "OK %d %d\n", SC2_FEED_VERSION, SC2_FEED_FRAME_BYTES);
                    if (send_all_nb(cfd, ok, (size_t)n) != n) bad = 1;
                    else LOG("feed: client %s connected\n", g_client.title);
                }
                size_t rest = used - (size_t)(nl + 1 - line);
                memmove(line, nl + 1, rest);
                used = rest;
            }
            if (!bad && used >= sizeof(line) - 1) bad = 1; /* a line too long */
            if (bad) { drop_client_locked("protocol"); used = 0; }
            pthread_mutex_unlock(&g_lock);
        }
    }
    return NULL;
}

int sc2_feed_start(sc2_feed_title_fn title_fn) {
    if (g_started) return 0;
    g_title_fn = title_fn;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -errno;
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(SC2_FEED_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 2) != 0) {
        int e = errno;
        close(s);
        LOG("feed: cannot listen on 127.0.0.1:%d (errno %d)\n", SC2_FEED_PORT, e);
        return -e;
    }
    g_listen_fd = s;
    g_stop = 0;
    if (pthread_create(&g_thread, NULL, feed_thread, NULL) != 0) {
        close(s);
        g_listen_fd = -1;
        return -EAGAIN;
    }
    g_started = 1;
    LOG("feed: listening on 127.0.0.1:%d\n", SC2_FEED_PORT);
    return 0;
}

void sc2_feed_stop(void) {
    if (!g_started) return;
    g_stop = 1;
    pthread_join(g_thread, NULL);
    pthread_mutex_lock(&g_lock);
    drop_client_locked("stopping");
    pthread_mutex_unlock(&g_lock);
    close(g_listen_fd);
    g_listen_fd = -1;
    g_started = 0;
}

int sc2_feed_publish(const steam_input_report_t *report, int link, int ps_pressed, int64_t now_ms) {
    char running[32] = "";
    pthread_mutex_lock(&g_lock);
    g_last_report = *report;
    g_last_link = link;
    g_have_report = 1;
    if (g_client_fd < 0 || !g_client.connected) {
        g_active = 0;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    pthread_mutex_unlock(&g_lock);

    if (g_title_fn) g_title_fn(running, sizeof(running)); /* outside g_lock: it takes the selection lock */

    pthread_mutex_lock(&g_lock);
    int active = 0;
    if (g_client_fd >= 0) {
        active = sc2_feed_policy_active(&g_client, running, now_ms);
        if (active && ps_pressed) {
            /* PS goes to the system; the title gets the controller back when it reports focus again. */
            g_client.ps_latched = 1;
            active = 0;
        }
        if (active != g_active) LOG("feed: %s %s\n", g_client.title, active ? "owns the controller" : "released");
        g_active = active;
        uint8_t frame[SC2_FEED_FRAME_BYTES];
        sc2_feed_encode(frame, ++g_seq, (uint32_t)now_ms, report,
                        (active ? SC2_FEED_FLAG_ACTIVE : 0) | (link ? SC2_FEED_FLAG_LINK : 0));
        ssize_t sent = send_all_nb(g_client_fd, frame, sizeof(frame));
        g_last_sent_ms = now_ms;
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            drop_client_locked("send failed");
            active = 0;
        }
        /* A partial frame would desynchronise the stream: the client resyncs on the magic. */
    }
    pthread_mutex_unlock(&g_lock);
    return active;
}

int sc2_feed_is_active(void) {
    pthread_mutex_lock(&g_lock);
    int a = g_active;
    pthread_mutex_unlock(&g_lock);
    return a;
}
