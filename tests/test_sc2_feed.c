/* test_sc2_feed.c — raw feed policy, client protocol, frame layout and a loopback session. */
#define _POSIX_C_SOURCE 200809L
#include "sc2_feed.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return u16(p) | (uint32_t)u16(p + 2) << 16; }

static void test_policy(void) {
    sc2_feed_client_t c;
    memset(&c, 0, sizeof(c));
    CHECK(sc2_feed_client_line(&c, "FOCUS 1", 0) == -1);          /* HELLO first */
    CHECK(sc2_feed_client_line(&c, "HELLO 2 FAKE78002", 0) == -1); /* unknown version */
    CHECK(sc2_feed_client_line(&c, "HELLO 1 ../etc", 0) == -1);
    CHECK(sc2_feed_client_line(&c, "HELLO 1 FAKE78002", 100) == 0);
    CHECK(c.connected && !strcmp(c.title, "FAKE78002"));
    CHECK(!sc2_feed_policy_active(&c, "FAKE78002", 100));         /* not focused yet */
    CHECK(sc2_feed_client_line(&c, "FOCUS 1", 200) == 0);
    CHECK(sc2_feed_policy_active(&c, "FAKE78002", 200));
    CHECK(sc2_feed_policy_active(&c, "fake78002_00", 200));      /* case and suffix */
    CHECK(!sc2_feed_policy_active(&c, "PPSA01880", 200));        /* another game runs */
    CHECK(!sc2_feed_policy_active(&c, "", 200));                 /* nothing runs */
    CHECK(!sc2_feed_policy_active(&c, "FAKE78002", 200 + SC2_FEED_SILENCE_MS + 1)); /* silent client */
    CHECK(sc2_feed_client_line(&c, "PING", 1500) == 0);
    CHECK(sc2_feed_policy_active(&c, "FAKE78002", 1500));
    c.ps_latched = 1;                                            /* PS pressed */
    CHECK(!sc2_feed_policy_active(&c, "FAKE78002", 1500));
    CHECK(sc2_feed_client_line(&c, "PING", 1600) == 0);
    CHECK(!sc2_feed_policy_active(&c, "FAKE78002", 1600));       /* a ping does not take it back */
    CHECK(sc2_feed_client_line(&c, "FOCUS 0", 1700) == 0);
    CHECK(sc2_feed_client_line(&c, "FOCUS 1", 1800) == 0);       /* focus again does */
    CHECK(sc2_feed_policy_active(&c, "FAKE78002", 1800));
    CHECK(sc2_feed_client_line(&c, "FOCUS 2", 1900) == -1);
    CHECK(sc2_feed_client_line(&c, "PING x", 1900) == -1);
    CHECK(sc2_feed_client_line(&c, "BOGUS", 1900) == -1);
}

static void test_encode(void) {
    steam_input_report_t r;
    memset(&r, 0, sizeof(r));
    r.controls = 0x00ABCDEFu;
    r.left_trigger_raw = 0x1234;
    r.left_x = -2;
    r.right_pad_y = -32768;
    r.right_pad_pressure_raw = 0xBEEF;
    r.left_pad_touched = 1;
    r.right_grip_touched = 1;
    r.has_imu = 1;
    r.imu_timestamp = 0x01020304u;
    r.accel[2] = -1;
    r.gyro[0] = 7;
    uint8_t f[SC2_FEED_FRAME_BYTES];
    sc2_feed_encode(f, 9, 1000, &r, SC2_FEED_FLAG_ACTIVE | SC2_FEED_FLAG_LINK);
    CHECK(u32(f) == SC2_FEED_MAGIC && !memcmp(f, "SCF1", 4));
    CHECK(u32(f + 4) == 9 && u32(f + 8) == 1000 && u32(f + 12) == 0x00ABCDEFu);
    CHECK(u16(f + 16) == 0x1234 && (int16_t)u16(f + 20) == -2 && (int16_t)u16(f + 34) == -32768);
    CHECK(u16(f + 38) == 0xBEEF);
    CHECK(f[40] == (SC2_FEED_FLAG_ACTIVE | SC2_FEED_FLAG_LINK | SC2_FEED_FLAG_IMU));
    CHECK(f[41] == (SC2_FEED_TOUCH_LPAD | SC2_FEED_TOUCH_RGRIP));
    CHECK(u32(f + 44) == 0x01020304u && (int16_t)u16(f + 52) == -1 && u16(f + 54) == 7);
}

static void running_title(char *out, size_t n) { snprintf(out, n, "FAKE78002"); }

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int wait_active(int want) {
    steam_input_report_t r;
    memset(&r, 0, sizeof(r));
    for (int i = 0; i < 100; i++) {
        if (sc2_feed_publish(&r, 1, 0, mono_ms()) == want) return 1;
        nanosleep(&(struct timespec){0, 10000000}, NULL);
    }
    return 0;
}

static void test_session(void) {
    if (sc2_feed_start(running_title) != 0) {
        fprintf(stderr, "skip: cannot listen on %d\n", SC2_FEED_PORT);
        return;
    }
    steam_input_report_t r;
    memset(&r, 0, sizeof(r));
    CHECK(sc2_feed_publish(&r, 1, 0, mono_ms()) == 0); /* nobody connected */

    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(SC2_FEED_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(connect(s, (struct sockaddr *)&a, sizeof(a)) == 0);
    struct timeval tv = {2, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    const char *hello = "HELLO 1 FAKE78002\nFOCUS 1\n";
    CHECK(write(s, hello, strlen(hello)) == (ssize_t)strlen(hello));
    char ok[16] = "";
    CHECK(recv(s, ok, 7, MSG_WAITALL) == 7 && !strncmp(ok, "OK 1 64", 7));
    CHECK(wait_active(1));
    uint8_t f[SC2_FEED_FRAME_BYTES];
    CHECK(recv(s, f, 1, 0) == 1); /* the trailing newline of OK */
    CHECK(recv(s, f, sizeof(f), MSG_WAITALL) == (ssize_t)sizeof(f) && u32(f) == SC2_FEED_MAGIC);
    /* No new report: the newest is resent, so a still controller never looks gone. */
    {
        uint32_t seq = u32(f + 4);
        int newer = 0;
        for (int i = 0; i < 20 && !newer; i++) {
            CHECK(recv(s, f, sizeof(f), MSG_WAITALL) == (ssize_t)sizeof(f));
            newer = u32(f + 4) > seq + 2;
        }
        CHECK(newer && (f[40] & SC2_FEED_FLAG_ACTIVE));
    }

    CHECK(sc2_feed_publish(&r, 1, 1, mono_ms()) == 0);          /* PS releases at once */
    CHECK(!sc2_feed_is_active());
    CHECK(write(s, "FOCUS 0\nFOCUS 1\n", 16) == 16);
    CHECK(wait_active(1));

    close(s);                                                  /* a crashed title releases */
    CHECK(wait_active(0));
    sc2_feed_stop();
}

int main(void) {
    test_policy();
    test_encode();
    test_session();
    if (failures) { fprintf(stderr, "test_sc2_feed: %d failure(s)\n", failures); return 1; }
    printf("test_sc2_feed: ok\n");
    return 0;
}
