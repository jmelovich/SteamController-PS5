/* sc2_feed.h — raw Steam Controller feed for a cooperating title (docs/RAW_FEED.md).
 *
 * A title (Playden's Wine titles) connects to 127.0.0.1:SC2_FEED_PORT, says which title it is and whether it has focus,
 * and receives every decoded controller report. While the feed is *active* the title owns the controller: the virtual
 * DualSense sends only the PS button, so the PS5's Home menu still works and nothing else (Create included) reaches
 * the system. The feed drops back to normal on PS, on focus loss, on a silent client, or when another title runs. */
#ifndef SC2_FEED_H
#define SC2_FEED_H

#include <stddef.h>
#include <stdint.h>

#include "steam_protocol.h"

#define SC2_FEED_PORT 8091
#define SC2_FEED_VERSION 1
#define SC2_FEED_FRAME_BYTES 64
#define SC2_FEED_MAGIC 0x31464353u /* "SCF1" little-endian */
#define SC2_FEED_SILENCE_MS 1000   /* no line from the client for this long: not active */
#define SC2_FEED_TITLE_MAX 16

/* Frame flags (byte 40). */
#define SC2_FEED_FLAG_ACTIVE 0x01u /* the title owns the controller; use this frame, not the pad */
#define SC2_FEED_FLAG_LINK 0x02u
#define SC2_FEED_FLAG_IMU 0x04u

/* Touch bits (byte 41). */
#define SC2_FEED_TOUCH_LPAD 0x01u
#define SC2_FEED_TOUCH_RPAD 0x02u
#define SC2_FEED_TOUCH_LSTICK 0x04u
#define SC2_FEED_TOUCH_RSTICK 0x08u
#define SC2_FEED_TOUCH_LGRIP 0x10u
#define SC2_FEED_TOUCH_RGRIP 0x20u

/* What the policy needs, all owned by the feed's mutex. */
typedef struct {
    int connected;                         /* a client finished HELLO */
    char title[SC2_FEED_TITLE_MAX + 1];    /* the title the client says it is */
    int focused;                           /* last FOCUS the client sent */
    int64_t last_rx_ms;                    /* last line from the client */
    int ps_latched;                        /* PS pressed while active; cleared by the next FOCUS 1 */
} sc2_feed_client_t;

/* Pure: does the client own the controller now? running_title is the PS5's running big app ("" if none). */
int sc2_feed_policy_active(const sc2_feed_client_t *client, const char *running_title, int64_t now_ms);

/* Pure: same title, ignoring case and the "_00" style suffix (first 9 characters). */
int sc2_feed_title_match(const char *a, const char *b);

/* Pure: one client line ("HELLO 1 FAKE78002", "FOCUS 1", "PING"). Returns 0 if accepted, -1 if refused (the server
 * closes the connection). A FOCUS 1 clears the PS latch. */
int sc2_feed_client_line(sc2_feed_client_t *client, const char *line, int64_t now_ms);

/* Pure: encode a report as a 64-byte frame. */
void sc2_feed_encode(uint8_t out[SC2_FEED_FRAME_BYTES], uint32_t seq, uint32_t t_ms,
                     const steam_input_report_t *report, unsigned flags);

/* Runtime. The title callback returns the running big app's title id (may write ""). */
typedef void (*sc2_feed_title_fn)(char *out, size_t n);
int sc2_feed_start(sc2_feed_title_fn title_fn); /* 0 or -errno; safe to call once */
void sc2_feed_stop(void);

/* From the USB reader, once per decoded input report. Sends a frame if a client is connected and returns 1 when the
 * client owns the controller (the caller then sends only PS to the virtual pad). ps_pressed: the Steam button is
 * down in this report; pressing it while active latches the feed off until the title regains focus. */
int sc2_feed_publish(const steam_input_report_t *report, int link, int ps_pressed, int64_t now_ms);

/* For the WebUI/diagnostics. */
int sc2_feed_is_active(void);

#endif
