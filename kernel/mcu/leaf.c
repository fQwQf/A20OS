/* Static-memory MCU leaf, interoperable with the hosted CL adapters.
 * v0 handles legacy single-frame calls; negotiated v1 shares session and
 * serial-window primitives with the host and replays one retained reply.
 * A full unacknowledged cache rejects admission instead of re-executing.
 * Board byte I/O is the only transport dependency. No heap allocation.
 * See docs/zh/cluster/02-wire-protocol.md and 04-transports.md. */
#include "leaf.h"
#include "uapi/a20/cluster_words.h"
#include "cluster/operator.h"
#include "cluster/transaction.h"
#include "cluster/session_control.h"
#include "uapi/a20/cluster_directory.h"

#include "core/string.h"
#include "core/timer.h"
#include "drivers/char/uart.h"

/* Constrained probe images may omit cluster protocol buffers when no peer
 * exists. A cluster or test profile can explicitly enable the leaf. */
#if defined(CONFIG_MCU_DISABLE_CLUSTER_LEAF) && !defined(CONFIG_MCU_CLUSTER_LEAF)
#define A20_MCU_LEAF_ENABLED 0
#else
#define A20_MCU_LEAF_ENABLED 1
#endif

#if A20_MCU_LEAF_ENABLED
_Static_assert(A20_CLX_HDR_LEN + A20_CLX_REPLY_PREFIX +
                       A20_DIRECTORY_RUNTIME_REPLY + A20_CLX_CRC_LEN <=
                   A20_CLX_UART_MTU,
               "CD/2 reliable reply must fit the static MCU UART frame");

/* Application-level status for a CALL whose operator rejected the payload.
 * Value is A20_ERR_INVALID_ARGUMENT (kernel/include/ipc/ipc.h, verified
 * 2026-10); it travels inside the CALL_REPLY payload, which is application
 * space -- the ERROR frame's errno is cluster-only (02 §8). */

/*
 * Static buffers, 04 §4: "单接收缓冲 512B 静态数组 + 单发送缓冲 320B".  The
 * RX buffer holds the DECODED frame (escape expansion never needs storage:
 * the decoder consumes the wire byte-by-byte, and escaping on TX streams
 * out through a20_clx_slip_emit()).  320 B = the 256 B frame limit plus the
 * spec's margin; frames are capped at MTU 256 by the screen anyway.
 */
static uint8_t leaf_rx_buf[512];
static uint8_t leaf_tx_buf[320];
static a20_runtime_info_t leaf_runtime;

static int leaf_console_send(void *ctx, uint8_t byte) {
    (void)ctx;
    uart_putc((char)byte);
    return 0;
}
static int leaf_console_receive(void *ctx) {
    (void)ctx;
    return uart_try_getc();
}
static int (*leaf_byte_send)(void *, uint8_t) = leaf_console_send;
static int (*leaf_byte_receive)(void *) = leaf_console_receive;
static void *leaf_io_ctx;

static a20_clx_slip_rx_t leaf_rx;
static int leaf_enabled = 1;
static uint32_t leaf_state = A20_MCU_LEAF_DISCONNECTED;
static uint16_t leaf_short_addr = A20_CLX_UART_SHORT_UNASSIGNED;
/* Default demo identity, installed byte-exactly (16 chars, no NUL) by
 * a20_mcu_leaf_init(); a string-literal array initializer would truncate
 * a terminator and warn on newer GCC. */
static uint8_t leaf_self_id[A20_CLX_NODE_ID_LEN];
static uint8_t leaf_peer_id[A20_CLX_NODE_ID_LEN];
static uint64_t leaf_last_ping_ticks;
static uint64_t leaf_nonce;
static uint64_t leaf_peer_nonce;
static uint8_t leaf_peer_version;
static uint32_t leaf_peer_caps;
/* Six hosted control planes can discover a leaf in the eight-node mixed
 * deployment. Keep their session/windows without evicting execution history. */
#define LEAF_ORIGINS 8u
typedef struct leaf_origin {
    int used;
    uint8_t id[16];
    a20_cs_session_t session;
    a20_clx_window_t window;
} leaf_origin_t;
static leaf_origin_t leaf_origins[LEAF_ORIGINS];
static uint64_t leaf_session_counter;
static uint64_t leaf_reply_origin_epoch;
static uint32_t leaf_hello_counter, leaf_hello_cookie, leaf_hello_retries;
static uint64_t leaf_hello_sent;
static uint16_t leaf_pending_addr;
static uint8_t leaf_pending_id[16];
static a20_clx_window_t leaf_window;
static int leaf_reply_acknowledged;
static uint64_t leaf_reply_expires;
static int leaf_reply_reliable;

/* One retained full-frame response, protected until receipt or expiry.
 * Resource admission precedes execution; an unacknowledged entry is never
 * evicted just to execute a different reliable request. */
static uint32_t leaf_inflight_src_hash;
static uint32_t leaf_inflight_txid;
static uint32_t leaf_inflight_slot;
static uint16_t leaf_inflight_len;
static uint8_t leaf_inflight_frame[A20_CLX_UART_MTU];

static uint64_t leaf_clock_ms(void *ctx) {
    (void)ctx;
    return timer_get_ticks() * 1000 / TICKS_PER_SEC;
}
static const a20_work_operator_t leaf_operators[] = {
    {A20_WORK_DOT, A20_WORK_REPLAY_SAFE, 140, 8, a20_work_dot, NULL},
    {A20_WORK_SUM64, A20_WORK_REPLAY_SAFE | A20_WORK_ASSOCIATIVE, 136, 8,
     a20_work_sum64, NULL},
    {A20_WORK_WORD_MAP, A20_WORK_REPLAY_SAFE, 140, A20_WORD_RESULT,
     a20_work_word_map, NULL},
    {A20_WORK_WORD_MERGE, A20_WORK_REPLAY_SAFE | A20_WORK_ASSOCIATIVE, 140,
     A20_WORD_RESULT, a20_work_word_merge, NULL},
    {A20_WORK_CONCAT, A20_WORK_REPLAY_SAFE | A20_WORK_ASSOCIATIVE, 140, 168,
     a20_work_concat, NULL},
};
static const a20_work_agent_t leaf_default_agent = {
    .operators = leaf_operators,
    .operator_count = sizeof(leaf_operators) / sizeof(leaf_operators[0]),
    .max_input = 140,
    .max_output = 168,
    .max_inflight = 1,
    .max_budget_ms = 30000,
    .clock_ms = leaf_clock_ms,
};
static const a20_work_agent_t *leaf_agent = &leaf_default_agent;
static uint32_t (*leaf_sink)(void *, const uint8_t *, uint32_t);
static void *leaf_sink_ctx;
static char leaf_sink_name[64];
static uint32_t leaf_sink_name_len;
static int leaf_reply_oneway;

static uint32_t leaf_caps(void) {
    return A20_CLX_CAP_LEAF | A20_CLX_CAP_RELIABLE |
           (leaf_sink ? A20_CLX_CAP_ONEWAY : 0);
}

static a20_clx_link_counters_t leaf_c;

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint64_t leaf_next_nonce(uint64_t prev) {
    /* Nonce is only ever compared for equality (02 §6 anti-loop); a
     * non-cryptographic never-repeating mix is sufficient. */
    return prev * 6364136223846793005ULL + 1442695040888963407ULL +
           timer_get_ticks();
}

static void leaf_disconnect(void) {
    leaf_state = A20_MCU_LEAF_DISCONNECTED;
    leaf_short_addr = A20_CLX_UART_SHORT_UNASSIGNED; /* "短地址作废", 04 §4 */
    if (leaf_inflight_src_hash == a20_clx_fnv1a32(leaf_peer_id))
        leaf_inflight_len = 0;
    for (uint32_t i = 0; i < LEAF_ORIGINS; i++) {
        leaf_origins[i].session.confirmed = 0;
        leaf_origins[i].session.cookie = 0;
    }
    leaf_hello_cookie = 0;
}

static int leaf_uart_sink(void *ctx, uint8_t b) {
    (void)ctx;
    return leaf_byte_send(leaf_io_ctx, b);
}

/* Emit one frame as a SLIP packet (head END, escaped body, tail END).
 * The 0xFFFF TX gate lives here: an unassigned leaf may only put
 * HELLO-family frames on the wire (04 §4). */
static int leaf_output_frame(const uint8_t *frame, uint32_t len) {
    uint32_t i;

    if (leaf_short_addr == A20_CLX_UART_SHORT_UNASSIGNED &&
        frame[A20_CLX_OFF_TYPE] != A20_CLX_TYPE_HELLO_ACK &&
        frame[A20_CLX_OFF_TYPE] != A20_CLX_TYPE_HELLO) {
        leaf_c.tx_drops++;
        return -1;
    }
    if (leaf_byte_send(leaf_io_ctx, A20_CLX_SLIP_END) != 0) {
        leaf_c.tx_drops++;
        return -1;
    }
    for (i = 0; i < len; i++) {
        if (a20_clx_slip_emit(frame[i], leaf_uart_sink, NULL) != 0) {
            leaf_c.tx_drops++;
            return -1;
        }
    }
    if (leaf_byte_send(leaf_io_ctx, A20_CLX_SLIP_END) != 0) {
        leaf_c.tx_drops++;
        return -1;
    }
    leaf_c.tx_frames++;
    return 0;
}

/* Build (header + payload + CRC) into the single 320 B TX buffer and send
 * it.  Returns 0 or -1 (counted by the caller or by leaf_output_frame). */
static int leaf_send(uint8_t type, uint32_t txid, uint32_t src_hash,
                     uint32_t dst_hash, uint32_t dst_slot,
                     const uint8_t *payload, uint16_t payload_len) {
    int len =
        a20_clx_build_frame(leaf_tx_buf, sizeof(leaf_tx_buf), type, 0, 0, txid,
                            src_hash, dst_hash, dst_slot, payload, payload_len);

    if (len < 0) {
        leaf_c.tx_drops++;
        return -1;
    }
    return leaf_output_frame(leaf_tx_buf, (uint32_t)len);
}

static int leaf_screen(const uint8_t *frame, uint32_t len) {
    int rc = a20_clx_screen_frame(frame, len);

    if (rc == A20_CLX_SCREEN_MALFORMED) {
        leaf_c.rx_malformed++;
        return -1;
    }
    if (rc == A20_CLX_SCREEN_DROP) { /* TTL exhausted, 02 §1 */
        leaf_c.rx_drops++;
        return -1;
    }
    return 0;
}

static int leaf_id_is_reserved(const uint8_t *id) {
    int all_zero = 1, all_ff = 1;
    int i;

    for (i = 0; i < (int)A20_CLX_NODE_ID_LEN; i++) {
        if (id[i] != 0x00)
            all_zero = 0;
        if (id[i] != 0xFF)
            all_ff = 0;
    }
    return all_zero || all_ff;
}

/* ------------------------------------------------------------------ */
/* Frame handlers                                                      */
/* ------------------------------------------------------------------ */

/*
 * 02 §6 HELLO validation, leaf side.  Returns 0 when the leaf may adopt
 * the assignment and answer; -1 counts hello_rejects and stays
 * DISCONNECTED.  While the leaf holds an assigned address a failed
 * validation also sends ERROR (02 §6: "任何失败 -> ERROR 帧 + 状态到
 * DOWN"); while unassigned the 0xFFFF TX gate forbids the ERROR -- the
 * drop itself is the refusal an unassigned leaf can express.
 */
static int leaf_validate_hello(const uint8_t *frame) {
    const uint8_t *payload = frame + A20_CLX_OFF_PAYLOAD;
    if (a20_clx_validate_hello(
            payload, a20_clx_get_le16(frame + A20_CLX_OFF_PAYLOAD_LEN),
            frame[A20_CLX_OFF_VER],
            a20_clx_get_le32(frame + A20_CLX_OFF_SRC_HASH), leaf_self_id,
            leaf_nonce, 2) < 0)
        return -1;
    return a20_clx_get_le16(payload + A20_CLX_HELLO_OFF_SHORT_ADDR) ==
                   A20_CLX_UART_SHORT_UNASSIGNED
               ? -1
               : 0;
}

static void leaf_adopt_hello(const uint8_t *payload) {
    uint64_t nonce = a20_clx_get_le64(payload + A20_CLX_HELLO_OFF_NONCE);
    if (leaf_peer_nonce != nonce || memcmp(leaf_peer_id, payload, 16)) {
        if (leaf_inflight_src_hash == a20_clx_fnv1a32(leaf_peer_id))
            leaf_inflight_len = 0;
        memset(&leaf_window, 0, sizeof(leaf_window));
        for (uint32_t i = 0; i < LEAF_ORIGINS; i++) {
            leaf_origins[i].session.confirmed = 0;
            leaf_origins[i].session.cookie = 0;
        }
    }
    leaf_peer_nonce = nonce;
    leaf_peer_caps = payload[A20_CLX_HELLO_OFF_CAPS];
    memcpy(leaf_peer_id, payload, 16);
    leaf_short_addr = a20_clx_get_le16(payload + A20_CLX_HELLO_OFF_SHORT_ADDR);
    leaf_state = A20_MCU_LEAF_UP;
    leaf_peer_version =
        payload[A20_CLX_HELLO_OFF_PROTO_MAX] >= A20_CLX_SESSION_VER
            ? A20_CLX_SESSION_VER
            : A20_CLX_WIRE_VER;
    leaf_last_ping_ticks = timer_get_ticks();
    leaf_hello_cookie = 0;
}

static void leaf_send_confirmation(void) {
    uint8_t payload[32];
    a20_clx_build_hello_payload(leaf_self_id, 0, 1, A20_CLX_TIER_MCU,
                                leaf_caps(), leaf_pending_addr, leaf_nonce,
                                payload);
    (void)leaf_send(A20_CLX_TYPE_HELLO, leaf_hello_cookie,
                    a20_clx_fnv1a32(leaf_self_id),
                    a20_clx_fnv1a32(leaf_pending_id), 0, payload, 32);
    leaf_hello_sent = timer_get_ticks();
}

static void leaf_on_hello_ack(const uint8_t *frame) {
    const uint8_t *p = frame + A20_CLX_OFF_PAYLOAD;
    if (!leaf_hello_cookie ||
        a20_clx_get_le32(frame + A20_CLX_OFF_TXID) != leaf_hello_cookie ||
        memcmp(p, leaf_pending_id, 16) || leaf_validate_hello(frame) < 0 ||
        p[A20_CLX_HELLO_OFF_PROTO_MAX] < A20_CLX_SESSION_VER) {
        leaf_c.rx_drops++;
        return;
    }
    leaf_adopt_hello(p);
    leaf_c.rx_frames++;
}

static void leaf_on_hello(const uint8_t *frame) {
    const uint8_t *payload = frame + A20_CLX_OFF_PAYLOAD;
    int session = payload[A20_CLX_HELLO_OFF_PROTO_MAX] >= A20_CLX_SESSION_VER;
    if (!session && leaf_state == A20_MCU_LEAF_UP &&
        leaf_peer_version == A20_CLX_SESSION_VER) {
        leaf_c.rx_drops++;
        return;
    }
    if (leaf_validate_hello(frame) != 0) {
        leaf_c.hello_rejects++;
        if (leaf_state == A20_MCU_LEAF_UP) {
            uint8_t error[8];
            a20_clx_put_le32(error, A20_CLX_WERR_CLUSTER_UNSUPPORTED);
            a20_clx_put_le32(error + 4,
                             a20_clx_get_le32(frame + A20_CLX_OFF_TXID));
            (void)leaf_send(A20_CLX_TYPE_ERROR, 0,
                            a20_clx_fnv1a32(leaf_self_id),
                            a20_clx_fnv1a32(leaf_peer_id), 0, error, 8);
            leaf_disconnect();
        }
        return;
    }
    uint16_t address = a20_clx_get_le16(payload + A20_CLX_HELLO_OFF_SHORT_ADDR);
    int same = leaf_state == A20_MCU_LEAF_UP &&
               leaf_peer_nonce ==
                   a20_clx_get_le64(payload + A20_CLX_HELLO_OFF_NONCE) &&
               !memcmp(leaf_peer_id, payload, 16) && leaf_short_addr == address;
    if (!session)
        leaf_adopt_hello(payload);
    uint8_t ack[32];
    a20_clx_build_hello_payload(leaf_self_id, 0, 1, A20_CLX_TIER_MCU,
                                leaf_caps(), address, leaf_nonce, ack);
    (void)leaf_send(
        A20_CLX_TYPE_HELLO_ACK, a20_clx_get_le32(frame + A20_CLX_OFF_TXID),
        a20_clx_fnv1a32(leaf_self_id), a20_clx_fnv1a32(payload), 0, ack, 32);
    if (session && !same && !leaf_hello_cookie) {
        if (!leaf_hello_counter)
            leaf_hello_counter =
                (uint32_t)(leaf_nonce ^ (leaf_nonce >> 32)) | 1u;
        if (leaf_hello_counter == UINT32_MAX) {
            leaf_c.tx_drops++;
            return;
        }
        leaf_hello_cookie = ++leaf_hello_counter;
        leaf_hello_retries = 0;
        leaf_pending_addr = address;
        memcpy(leaf_pending_id, payload, 16);
        leaf_send_confirmation();
    }
    leaf_c.rx_frames++;
}

static void leaf_on_ping(const uint8_t *frame) {
    const uint8_t *payload = frame + A20_CLX_OFF_PAYLOAD;
    uint16_t payload_len = a20_clx_get_le16(frame + A20_CLX_OFF_PAYLOAD_LEN);
    uint32_t src_hash = a20_clx_get_le32(frame + A20_CLX_OFF_SRC_HASH);
    int len;

    if (leaf_state != A20_MCU_LEAF_UP) {
        leaf_c.rx_drops++; /* 04 §4: PING is an UP-phase heartbeat */
        return;
    }
    if (payload_len != 8 || src_hash != a20_clx_fnv1a32(leaf_peer_id)) {
        leaf_c.rx_drops++;
        return;
    }
    leaf_last_ping_ticks = timer_get_ticks(); /* watchdog refresh, 04 §4 */
    len = leaf_send(A20_CLX_TYPE_PONG, 0, a20_clx_fnv1a32(leaf_self_id),
                    a20_clx_fnv1a32(leaf_peer_id), 0, payload, 8);
    if (len == 0)
        leaf_c.rx_frames++;
}

/* ------------------------------------------------------------------ */
/* The built-in demo operator: u32 vector dot product                  */
/* ------------------------------------------------------------------ */

static void leaf_inflight_store(uint32_t src_hash, uint32_t txid, uint32_t slot,
                                const uint8_t *frame, uint16_t len) {
    if (len > sizeof(leaf_inflight_frame))
        return; /* not a shape this leaf emits; see the cache comment */
    leaf_inflight_src_hash = src_hash;
    leaf_inflight_txid = txid;
    leaf_inflight_slot = slot;
    leaf_inflight_len = len;
    memcpy(leaf_inflight_frame, frame, len);
}

static void leaf_set_reliable_seq(uint8_t *frame, uint32_t len, uint32_t txid) {
    frame[A20_CLX_OFF_VER] = A20_CLX_SESSION_VER;
    a20_clx_put_le32(frame + A20_CLX_OFF_SEQ, txid);
    a20_clx_put_le16(frame + len - 2, a20_clx_crc16_ccitt(frame, len - 2));
}

static void leaf_admission_ack(uint32_t txid, uint32_t destination) {
    uint8_t payload[4];
    a20_clx_put_le32(payload, txid);
    int n =
        a20_clx_build_frame(leaf_tx_buf, sizeof(leaf_tx_buf), A20_CLX_TYPE_ACK,
                            0, 0, txid, a20_clx_fnv1a32(leaf_self_id),
                            destination, 0, payload, sizeof(payload));
    if (n > 0) {
        leaf_tx_buf[A20_CLX_OFF_VER] = A20_CLX_SESSION_VER;
        a20_clx_put_le16(leaf_tx_buf + n - 2,
                         a20_clx_crc16_ccitt(leaf_tx_buf, n - 2));
        leaf_output_frame(leaf_tx_buf, n);
    }
}

static int leaf_directory(const uint8_t *input, uint32_t len, uint8_t *output) {
    a20_directory_record_t r = {.profile = A20_CLX_PROFILE_MCU,
                                .caps = leaf_caps(),
                                .boot_epoch = leaf_nonce,
                                .generation = 1,
                                .status = A20_DIRECTORY_INVALID};
    memcpy(r.node_id, leaf_self_id, 16);
    uint32_t index;
    uint64_t generation;
    uint8_t version = 1;
    if (!a20_directory_decode_request_version(input, len, &index, &generation,
                                              &version)) {
        if (generation && generation != 1) {
            r.status = A20_DIRECTORY_CHANGED;
        } else if (index >= (leaf_sink ? 3u : 2u)) {
            r.status = A20_DIRECTORY_END;
        } else {
            r.status = A20_DIRECTORY_FOUND;
            r.next_index = index + 1;
            if (index == 2) {
                r.slot = A20_MCU_LEAF_SINK_SLOT;
                r.flags = A20_DIRECTORY_ONEWAY;
                r.name_len = leaf_sink_name_len;
                memcpy(r.name, leaf_sink_name, r.name_len);
            } else {
                r.slot =
                    index ? A20_MCU_LEAF_WORK_SLOT : A20_MCU_LEAF_OP_DOT_SLOT;
                r.flags = index ? A20_DIRECTORY_WORK : 0;
                r.name_len = index ? 4 : 3;
                memcpy(r.name, index ? "work" : "dot", r.name_len);
            }
        }
    }
    if (version == 2) {
        if (a20_directory_runtime_encode(output, A20_DIRECTORY_RUNTIME_REPLY,
                                         &r, &leaf_runtime))
            return 0;
        return A20_DIRECTORY_RUNTIME_REPLY;
    }
    a20_directory_encode(output, &r);
    return A20_DIRECTORY_REPLY;
}

/* Origin slots never evict a serial window during this leaf boot. A full
 * table refuses discovery, preserving at-most-once execution after link loss. */
static leaf_origin_t *leaf_origin_find(uint32_t hash, const uint8_t *id,
                                       int create) {
    leaf_origin_t *free = NULL;
    if (hash == a20_clx_fnv1a32(leaf_self_id) ||
        hash == a20_clx_fnv1a32(leaf_peer_id))
        return NULL;
    for (uint32_t i = 0; i < LEAF_ORIGINS; i++) {
        leaf_origin_t *o = &leaf_origins[i];
        if (!o->used) {
            if (!free)
                free = o;
        } else if (a20_clx_fnv1a32(o->id) == hash) {
            return !id || !memcmp(id, o->id, 16) ? o : NULL;
        }
    }
    if (!create || !free || !id)
        return NULL;
    memset(free, 0, sizeof(*free));
    free->used = 1;
    memcpy(free->id, id, 16);
    return free;
}
static void leaf_session_send(const leaf_origin_t *o, uint32_t kind,
                              uint64_t cookie, uint64_t target_epoch) {
    uint8_t payload[A20_CS_BYTES];
    a20_cs_record_t r = {.kind = kind,
                         .mtu = A20_CLX_UART_MTU,
                         .cookie = cookie,
                         .epoch = leaf_nonce,
                         .target_epoch = target_epoch,
                         .caps = leaf_caps(),
                         .profile = 1};
    memcpy(r.source, leaf_self_id, 16);
    memcpy(r.target, o->id, 16);
    a20_cs_encode(payload, &r);
    int n = a20_clx_build_frame(
        leaf_tx_buf, sizeof(leaf_tx_buf), A20_CLX_TYPE_SEND, 0, 0, 0,
        a20_clx_fnv1a32(leaf_self_id), a20_clx_fnv1a32(o->id), A20_CS_SLOT,
        payload, sizeof(payload));
    if (n > 0) {
        leaf_tx_buf[A20_CLX_OFF_VER] = 1;
        a20_clx_put_le16(leaf_tx_buf + n - 2,
                         a20_clx_crc16_ccitt(leaf_tx_buf, n - 2));
        leaf_output_frame(leaf_tx_buf, n);
    }
}
static void leaf_on_session(const uint8_t *frame) {
    a20_frame_hdr_t h = {
        .ver = frame[A20_CLX_OFF_VER],
        .type = frame[A20_CLX_OFF_TYPE],
        .flags = a20_clx_get_le16(frame + A20_CLX_OFF_FLAGS),
        .frag = a20_clx_get_le16(frame + A20_CLX_OFF_FRAG),
        .txid = a20_clx_get_le32(frame + A20_CLX_OFF_TXID),
        .src_hash = a20_clx_get_le32(frame + A20_CLX_OFF_SRC_HASH),
        .dst_hash = a20_clx_get_le32(frame + A20_CLX_OFF_DST_HASH),
        .dst_slot = a20_clx_get_le32(frame + A20_CLX_OFF_DST_SLOT),
        .seq = a20_clx_get_le32(frame + A20_CLX_OFF_SEQ),
        .payload_len = a20_clx_get_le16(frame + A20_CLX_OFF_PAYLOAD_LEN),
        .ttl = frame[A20_CLX_OFF_TTL],
        .csum_kind = frame[A20_CLX_OFF_CSUM_KIND]};
    a20_cs_record_t r;
    if (leaf_state != A20_MCU_LEAF_UP ||
        !(leaf_peer_caps & A20_CLX_CAP_RELAY) ||
        a20_cs_decode(&h, frame + A20_CLX_OFF_PAYLOAD, &r) < 0 ||
        memcmp(r.target, leaf_self_id, 16)) {
        leaf_c.rx_drops++;
        return;
    }
    leaf_origin_t *o =
        leaf_origin_find(h.src_hash, r.source, r.kind == A20_CS_PROBE);
    if (!o) {
        leaf_c.rx_drops++;
        return;
    }
    uint64_t now = leaf_clock_ms(NULL);
    if (r.kind == A20_CS_REPLY) {
        r.mtu = A20_CLX_UART_MTU;
        int changed = a20_cs_accept(&o->session, &r, leaf_nonce, now);
        if (changed > 0) {
            memset(&o->window, 0, sizeof(o->window));
            if (leaf_inflight_src_hash == h.src_hash)
                leaf_inflight_len = 0;
        }
        if (changed < 0)
            leaf_c.rx_drops++;
    } else {
        leaf_session_send(o, A20_CS_REPLY, r.cookie, r.epoch);
        if ((!a20_cs_live(&o->session, now) || o->session.epoch != r.epoch) &&
            !a20_cs_begin(&o->session, &leaf_session_counter, now))
            leaf_session_send(o, A20_CS_PROBE, o->session.cookie, 0);
    }
}
static void leaf_session_tick(void) {
    if (leaf_state != A20_MCU_LEAF_UP || !(leaf_peer_caps & A20_CLX_CAP_RELAY))
        return;
    uint64_t now = leaf_clock_ms(NULL);
    for (uint32_t i = 0; i < LEAF_ORIGINS; i++) {
        leaf_origin_t *o = &leaf_origins[i];
        if (!o->used)
            continue;
        if (o->session.cookie && now - o->session.sent_ms >= A20_CS_RETRY_MS) {
            if (++o->session.retries >= A20_CS_RETRIES) {
                o->session.cookie = 0;
            } else {
                o->session.sent_ms = now;
                leaf_session_send(o, A20_CS_PROBE, o->session.cookie, 0);
            }
        } else if ((!o->session.confirmed ||
                    now - o->session.confirmed_ms >= A20_CS_REFRESH_MS) &&
                   !a20_cs_begin(&o->session, &leaf_session_counter, now)) {
            leaf_session_send(o, A20_CS_PROBE, o->session.cookie, 0);
        }
    }
}

typedef struct leaf_call_ctx {
    uint32_t txid, seq, src_hash, self_hash, slot;
    const uint8_t *payload;
    uint16_t payload_len;
    int oneway, reliable;
    uint64_t origin_epoch;
    a20_clx_window_t *window;
} leaf_call_ctx_t;

static int leaf_call_check_session(const uint8_t *frame, leaf_call_ctx_t *c) {
    if (frame[A20_CLX_OFF_VER] != A20_CLX_SESSION_VER ||
        leaf_peer_version < A20_CLX_SESSION_VER ||
        !a20_clx_session_matches(c->payload, c->payload_len, c->origin_epoch, leaf_nonce) ||
        c->seq != c->txid)
        return -1;
    if (!c->slot) {
        if (c->payload_len == A20_CLX_SESSION_BYTES &&
            a20_clx_window_test(c->window, c->txid) == A20_CLX_TX_NEW)
            a20_clx_window_commit(c->window, c->txid);
        if (c->payload_len == A20_CLX_SESSION_BYTES && leaf_reply_reliable &&
            c->txid == leaf_inflight_txid && c->src_hash == leaf_inflight_src_hash &&
            c->origin_epoch == leaf_reply_origin_epoch)
            leaf_reply_acknowledged = 1;
        return 1;
    }
    c->payload += A20_CLX_SESSION_BYTES;
    c->payload_len -= A20_CLX_SESSION_BYTES;
    return 0;
}

static int leaf_call_parse_and_check(const uint8_t *frame, leaf_call_ctx_t *c) {
    c->txid = a20_clx_get_le32(frame + A20_CLX_OFF_TXID);
    c->oneway = frame[A20_CLX_OFF_TYPE] == A20_CLX_TYPE_SEND;
    c->seq = a20_clx_get_le32(frame + A20_CLX_OFF_SEQ);
    if (c->oneway) {
        if (c->txid || !c->seq || c->seq == A20_CLX_CLOSE_CALLER) return -1;
        c->txid = c->seq;
    }
    c->src_hash = a20_clx_get_le32(frame + A20_CLX_OFF_SRC_HASH);
    uint32_t dst_hash = a20_clx_get_le32(frame + A20_CLX_OFF_DST_HASH);
    c->slot = a20_clx_get_le32(frame + A20_CLX_OFF_DST_SLOT);
    c->payload = frame + A20_CLX_OFF_PAYLOAD;
    c->payload_len = a20_clx_get_le16(frame + A20_CLX_OFF_PAYLOAD_LEN);
    c->self_hash = a20_clx_fnv1a32(leaf_self_id);
    c->reliable = !!(a20_clx_get_le16(frame + A20_CLX_OFF_FLAGS) & A20_CLX_FLAG_RELIABLE);
    c->origin_epoch = leaf_peer_nonce;
    c->window = &leaf_window;
    int direct = c->src_hash == a20_clx_fnv1a32(leaf_peer_id);
    leaf_origin_t *origin = direct ? NULL : leaf_origin_find(c->src_hash, NULL, 0);
    if (!direct && origin) {
        c->origin_epoch = origin->session.epoch;
        c->window = &origin->window;
    }
    uint32_t caps = direct ? leaf_peer_caps : (origin ? origin->session.caps : 0);
    if (c->oneway && (!c->reliable || !leaf_sink || !c->slot || !(caps & A20_CLX_CAP_ONEWAY)))
        return -1;
    if (leaf_state != A20_MCU_LEAF_UP || dst_hash != c->self_hash ||
        (!direct && (!c->reliable || !(leaf_peer_caps & A20_CLX_CAP_RELAY) ||
                     !origin || !a20_cs_live(&origin->session, leaf_clock_ms(NULL)))))
        return -1;
    return c->reliable ? leaf_call_check_session(frame, c) : 0;
}

static int leaf_call_try_dedup(const leaf_call_ctx_t *c) {
    if (!leaf_inflight_len || (c->reliable && timer_get_ticks() >= leaf_reply_expires))
        return 0;
    if (leaf_inflight_src_hash != c->src_hash || leaf_inflight_txid != c->txid ||
        leaf_reply_oneway != c->oneway || leaf_inflight_slot != c->slot ||
        leaf_reply_reliable != c->reliable ||
        (c->reliable && leaf_reply_origin_epoch != c->origin_epoch))
        return 0;
    if (c->reliable) leaf_admission_ack(c->txid, c->src_hash);
    leaf_output_frame(leaf_inflight_frame, leaf_inflight_len);
    leaf_c.dedup_drops++;
    return 1;
}

static uint32_t leaf_call_execute(const leaf_call_ctx_t *c, int sink_admitted,
                                  uint8_t *dst, uint32_t cap, uint32_t *error) {
    if (sink_admitted) {
        *error = leaf_sink(leaf_sink_ctx, c->payload, c->payload_len);
        return 0;
    }
    if (c->slot == A20_DIRECTORY_SLOT)
        return leaf_directory(c->payload, c->payload_len, dst);
    if (c->slot == A20_MCU_LEAF_WORK_SLOT) {
        int result = a20_work_dispatch(leaf_agent, c->payload, c->payload_len, dst, cap);
        if (result < 0) { *error = 13; return 0; }
        return (uint32_t)result;
    }
    a20_clx_operator_dot(c->payload, c->payload_len, dst, cap);
    return A20_CLX_DOT_REPLY_BYTES;
}

static int leaf_call_build_reply(const leaf_call_ctx_t *c, uint8_t *reply,
                                 uint32_t reply_len, uint32_t error) {
    if (c->reliable) {
        a20_clx_session_encode(reply, leaf_nonce, c->origin_epoch);
        a20_clx_put_le32(reply + A20_CLX_SESSION_BYTES, error);
        int n = a20_clx_build_frame(leaf_tx_buf, sizeof(leaf_tx_buf),
                                    A20_CLX_TYPE_CALL_REPLY, A20_CLX_FLAG_RELIABLE,
                                    0, c->txid, c->self_hash, c->src_hash, c->slot,
                                    reply, A20_CLX_REPLY_PREFIX + reply_len);
        if (n > 0) leaf_set_reliable_seq(leaf_tx_buf, n, c->txid);
        return n;
    }
    if (error) {
        a20_clx_put_le32(reply, error);
        a20_clx_put_le32(reply + 4, c->txid);
        return a20_clx_build_frame(leaf_tx_buf, sizeof(leaf_tx_buf),
                                   A20_CLX_TYPE_ERROR, 0, 0, c->txid,
                                   c->self_hash, c->src_hash, 0, reply, 8);
    }
    return a20_clx_build_frame(leaf_tx_buf, sizeof(leaf_tx_buf),
                               A20_CLX_TYPE_CALL_REPLY, 0, 0, c->txid,
                               c->self_hash, c->src_hash, c->slot, reply, reply_len);
}

static void leaf_on_call(const uint8_t *frame) {
    leaf_call_ctx_t c;
    int rc = leaf_call_parse_and_check(frame, &c);
    if (rc < 0) { leaf_c.rx_drops++; return; }
    if (rc > 0 || leaf_call_try_dedup(&c)) return;

    int protected_reply = leaf_inflight_len && leaf_reply_reliable &&
                          !leaf_reply_acknowledged && timer_get_ticks() < leaf_reply_expires;
    uint32_t error = 0;
    if (c.reliable && a20_clx_window_test(c.window, c.txid) != A20_CLX_TX_NEW) error = 20;
    else if (protected_reply) error = 13;
    uint8_t reply[A20_CLX_UART_MTU - A20_CLX_HDR_LEN - A20_CLX_CRC_LEN];
    uint32_t prefix = c.reliable ? A20_CLX_REPLY_PREFIX : 0, reply_len = 0;
    int sink_admitted = !error && c.oneway && c.slot == A20_MCU_LEAF_SINK_SLOT;
    int valid_slot = c.oneway ? (c.slot == A20_MCU_LEAF_SINK_SLOT)
                              : (c.slot == A20_MCU_LEAF_OP_DOT_SLOT ||
                                 c.slot == A20_MCU_LEAF_WORK_SLOT ||
                                 c.slot == A20_DIRECTORY_SLOT);
    if (!error && !valid_slot) error = A20_CLX_WERR_NOT_FOUND;
    if (!error)
        reply_len = leaf_call_execute(&c, sink_admitted, reply + prefix,
                                      sizeof(reply) - prefix, &error);
    int n = leaf_call_build_reply(&c, reply, reply_len, error);
    if (n <= 0) { leaf_c.tx_drops++; return; }
    int admitted = c.reliable && (sink_admitted || !error || error == A20_CLX_WERR_NOT_FOUND);
    if ((!c.reliable && !protected_reply) || admitted) {
        leaf_inflight_store(c.src_hash, c.txid, c.slot, leaf_tx_buf, n);
        leaf_reply_reliable = c.reliable;
        leaf_reply_oneway = c.oneway;
        leaf_reply_origin_epoch = c.origin_epoch;
        leaf_reply_acknowledged = 0;
        leaf_reply_expires = timer_get_ticks() + MS_TO_TICKS(A20_CLX_RETAIN_MS);
        if (c.reliable) a20_clx_window_commit(c.window, c.txid);
    }
    if (admitted) {
        leaf_admission_ack(c.txid, c.src_hash);
        leaf_output_frame(leaf_inflight_frame, leaf_inflight_len);
    } else {
        leaf_output_frame(leaf_tx_buf, n);
    }
    leaf_c.rx_frames++;
}

static void leaf_on_close(const uint8_t *frame) {
    uint32_t src_hash = a20_clx_get_le32(frame + A20_CLX_OFF_SRC_HASH);
    uint32_t dst_hash = a20_clx_get_le32(frame + A20_CLX_OFF_DST_HASH);
    uint32_t slot = a20_clx_get_le32(frame + A20_CLX_OFF_DST_SLOT);

    if (leaf_state != A20_MCU_LEAF_UP) {
        leaf_c.rx_drops++;
        return;
    }
    if (src_hash != a20_clx_fnv1a32(leaf_peer_id) ||
        dst_hash != a20_clx_fnv1a32(leaf_self_id)) {
        leaf_c.rx_drops++;
        return;
    }
    /* 02 §8: CLOSE names the closed endpoint via dst_slot; the leaf only
     * holds the one in-flight cache entry, so invalidating a match is the
     * whole teardown.  No reply. */
    if (!leaf_reply_reliable && leaf_inflight_len != 0 &&
        leaf_inflight_slot == slot)
        leaf_inflight_len = 0;
    leaf_c.rx_frames++;
}

static void leaf_on_frame(const uint8_t *frame, uint32_t len) {
    uint8_t type;
    uint16_t flags;

    if (!leaf_enabled || leaf_screen(frame, len) != 0)
        return;
    type = frame[A20_CLX_OFF_TYPE];
    if (type != A20_CLX_TYPE_HELLO &&
        frame[A20_CLX_OFF_VER] > leaf_peer_version) {
        leaf_c.rx_drops++;
        return;
    }
    flags = a20_clx_get_le16(frame + A20_CLX_OFF_FLAGS);

    /* The MCU tier reserves no fragment or broadcast receive storage. */
    if (flags & (A20_CLX_FLAG_FRAGMENTED | A20_CLX_FLAG_BROADCAST)) {
        leaf_c.rx_drops++;
        return;
    }

    switch (type) {
        case A20_CLX_TYPE_HELLO:
            leaf_on_hello(frame);
            return;
        case A20_CLX_TYPE_PING:
            leaf_on_ping(frame);
            return;
        case A20_CLX_TYPE_CALL:
            leaf_on_call(frame);
            return;
        case A20_CLX_TYPE_CLOSE:
            leaf_on_close(frame);
            return;
        case A20_CLX_TYPE_HELLO_ACK:
            leaf_on_hello_ack(frame);
            return;
        case A20_CLX_TYPE_PONG:
        case A20_CLX_TYPE_CALL_REPLY:
        case A20_CLX_TYPE_ERROR:
            /* The leaf never dials, never pings and never calls, so these have
         * no local transaction to land on (02 §4: "迟到的 REPLY 按 txid 查
         * 无事务 -> 丢弃计数"). */
            leaf_c.rx_drops++;
            return;
        case A20_CLX_TYPE_SEND:
            if (a20_clx_get_le32(frame + A20_CLX_OFF_DST_SLOT) == A20_CS_SLOT)
                leaf_on_session(frame);
            else
                leaf_on_call(frame);
            return;
        case A20_CLX_TYPE_ACK:
        case A20_CLX_TYPE_NACK:
            /* 04 §4: "收到 SEND/ACK/NACK/分片帧：丢弃计数，不视为错误". */
            leaf_c.rx_drops++;
            return;
        default:
            leaf_c.rx_malformed++; /* 02 §1: unknown type */
            return;
    }
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void a20_mcu_leaf_disable(void) {
    leaf_enabled = 0;
    leaf_disconnect();
}

void a20_mcu_leaf_init(void) {
    leaf_runtime = (a20_runtime_info_t){.size = 64, .version = 1};
    leaf_enabled = 1;
    leaf_byte_send = leaf_console_send;
    leaf_byte_receive = leaf_console_receive;
    leaf_io_ctx = NULL;
    a20_clx_slip_rx_init(&leaf_rx, leaf_rx_buf, sizeof(leaf_rx_buf),
                         MS_TO_TICKS(A20_CLX_UART_INTERBYTE_MS));
    memcpy(leaf_self_id, "MCU-LEAF-DEMO-01", A20_CLX_NODE_ID_LEN);
    leaf_state = A20_MCU_LEAF_DISCONNECTED;
    leaf_short_addr = A20_CLX_UART_SHORT_UNASSIGNED;
    leaf_last_ping_ticks = 0;
    leaf_inflight_len = 0;
    leaf_peer_nonce = 0;
    leaf_hello_cookie = leaf_hello_counter = leaf_hello_retries = 0;
    leaf_peer_version = 0;
    leaf_peer_caps = 0;
    leaf_session_counter = 0;
    leaf_reply_origin_epoch = 0;
    memset(leaf_origins, 0, sizeof(leaf_origins));
    memset(leaf_peer_id, 0, sizeof(leaf_peer_id));
    leaf_reply_reliable = 0;
    memset(&leaf_window, 0, sizeof(leaf_window));
    memset(&leaf_c, 0, sizeof(leaf_c));
    /* Arm the anti-loop nonce with something per-boot so a zero nonce from
     * a peer is not misread as our own echo (02 §6). */
    leaf_nonce = leaf_next_nonce(timer_get_ticks() ^ 0xA20C1A55ULL);
    leaf_agent = &leaf_default_agent;
    leaf_sink = NULL;
    leaf_sink_ctx = NULL;
    leaf_sink_name_len = 0;
    leaf_reply_oneway = 0;
}

int a20_mcu_leaf_set_sink(const char *name, uint32_t name_len,
                          uint32_t (*receive)(void *, const uint8_t *,
                                              uint32_t),
                          void *ctx) {
    if (leaf_state != A20_MCU_LEAF_DISCONNECTED || leaf_hello_cookie || !name ||
        !name_len || name_len > sizeof(leaf_sink_name) || !receive ||
        (name_len == 3 && !memcmp(name, "dot", 3)) ||
        (name_len == 4 && !memcmp(name, "work", 4)))
        return -1;
    memcpy(leaf_sink_name, name, name_len);
    leaf_sink_name_len = name_len;
    leaf_sink_ctx = ctx;
    leaf_sink = receive;
    return 0;
}

int a20_mcu_leaf_set_io(int (*send)(void *, uint8_t), int (*receive)(void *),
                        void *ctx) {
    if (leaf_state != A20_MCU_LEAF_DISCONNECTED || leaf_hello_cookie || !send ||
        !receive)
        return -1;
    leaf_byte_send = send;
    leaf_byte_receive = receive;
    leaf_io_ctx = ctx;
    return 0;
}

int a20_mcu_leaf_set_agent(const a20_work_agent_t *agent) {
    if (leaf_state != A20_MCU_LEAF_DISCONNECTED || leaf_hello_cookie ||
        !a20_work_agent_valid(agent) || agent->process ||
        agent->max_input > 140 || agent->max_output > 168 ||
        agent->max_inflight != 1 || agent->operator_count > 8 ||
        agent->max_budget_ms > 30000)
        return -1;
    leaf_agent = agent;
    return 0;
}

int a20_mcu_leaf_publish_runtime(const a20_runtime_info_t *runtime) {
    if (!a20_runtime_info_valid(runtime) ||
        runtime->state != A20_RUNTIME_BOUND ||
        !a20_runtime_id_equal(runtime->domain_id, leaf_self_id))
        return -1;
    if (leaf_runtime.state == A20_RUNTIME_BOUND)
        return memcmp(&leaf_runtime, runtime, sizeof(*runtime)) ? -1 : 0;
    if (leaf_state != A20_MCU_LEAF_DISCONNECTED || leaf_hello_cookie)
        return -1;
    leaf_runtime = *runtime;
    return 0;
}

int a20_mcu_leaf_configure(const uint8_t node_id[16], uint64_t boot_epoch) {
    if (leaf_state != A20_MCU_LEAF_DISCONNECTED || leaf_hello_cookie ||
        !node_id || leaf_id_is_reserved(node_id) || !boot_epoch ||
        (leaf_runtime.state == A20_RUNTIME_BOUND &&
         !a20_runtime_id_equal(leaf_runtime.domain_id, node_id)))
        return -1;
    memcpy(leaf_self_id, node_id, 16);
    leaf_enabled = 1;
    leaf_nonce = boot_epoch;
    leaf_peer_nonce = 0;
    leaf_hello_cookie = leaf_hello_counter = leaf_hello_retries = 0;
    leaf_inflight_len = 0;
    memset(&leaf_window, 0, sizeof(leaf_window));
    memset(leaf_origins, 0, sizeof(leaf_origins));
    leaf_session_counter = 0;
    return 0;
}

void a20_mcu_leaf_set_identity(const uint8_t node_id[A20_CLX_NODE_ID_LEN]) {
    if (leaf_state != A20_MCU_LEAF_DISCONNECTED || leaf_hello_cookie ||
        !node_id || leaf_id_is_reserved(node_id))
        return; /* LOCAL/BROADCAST are not wire identities (01-abi) */
    memcpy(leaf_self_id, node_id, A20_CLX_NODE_ID_LEN);
}

void a20_mcu_leaf_poll(void) {
    if (!leaf_enabled)
        return;
    uint64_t now;
    int c;

    now = timer_get_ticks();
    uint32_t rx_budget = 64;
    while (rx_budget-- && (c = leaf_byte_receive(leaf_io_ctx)) >= 0) {
        int r = a20_clx_slip_rx_byte(&leaf_rx, (uint8_t)c, now);
        if (r == 1)
            leaf_on_frame(leaf_rx.buf, leaf_rx.len);
        else if (r < 0)
            leaf_c.rx_drops++; /* half frame dropped, decoder re-synced */
    }
    /* RX handlers can refresh heartbeat/handshake timestamps after the
     * poll's first clock read. Re-sample before subtracting those values. */
    now = timer_get_ticks();
    /* 04 §4: inter-byte silence > 50 ms kills the half frame. */
    if (a20_clx_slip_rx_timeout(&leaf_rx, now))
        leaf_c.rx_drops++;

    if (leaf_hello_cookie && now - leaf_hello_sent >= MS_TO_TICKS(250)) {
        if (++leaf_hello_retries >= 8)
            leaf_hello_cookie = 0;
        else
            leaf_send_confirmation();
    }
    leaf_session_tick();
    /* 04 §4: "50s 无 PING 回 DISCONNECTED，短地址作废". */
    if (leaf_state == A20_MCU_LEAF_UP &&
        now - leaf_last_ping_ticks > MS_TO_TICKS(A20_CLX_UART_LEAF_IDLE_MS))
        leaf_disconnect();
}

void a20_mcu_leaf_get_status(a20_mcu_leaf_status_t *out) {
    if (!out)
        return;
    out->state = leaf_state;
    out->short_addr = leaf_short_addr;
    out->counters = leaf_c;
}

void a20_mcu_leaf_on_frame(const uint8_t *frame, uint32_t len) {
    leaf_on_frame(frame, len);
}

#else /* !A20_MCU_LEAF_ENABLED */

int a20_mcu_leaf_set_io(int (*send)(void *, uint8_t), int (*receive)(void *),
                        void *ctx) {
    (void)send;
    (void)receive;
    (void)ctx;
    return -1;
}

int a20_mcu_leaf_set_agent(const a20_work_agent_t *agent) {
    (void)agent;
    return -1;
}
int a20_mcu_leaf_publish_runtime(const a20_runtime_info_t *runtime) {
    (void)runtime;
    return -1;
}
int a20_mcu_leaf_configure(const uint8_t node_id[16], uint64_t boot_epoch) {
    (void)node_id;
    (void)boot_epoch;
    return -1;
}

void a20_mcu_leaf_disable(void) {
}

/*
 * QEMU probe build: the leaf API exists, does nothing and costs no SRAM
 * (see the gating note at the top of this file).  One TU, no split file.
 */
void a20_mcu_leaf_init(void) {
}

void a20_mcu_leaf_set_identity(const uint8_t node_id[A20_CLX_NODE_ID_LEN]) {
    (void)node_id;
}

void a20_mcu_leaf_poll(void) {
}

void a20_mcu_leaf_get_status(a20_mcu_leaf_status_t *out) {
    if (!out)
        return;
    out->state = A20_MCU_LEAF_DISCONNECTED;
    out->short_addr = A20_CLX_UART_SHORT_UNASSIGNED;
    memset(&out->counters, 0, sizeof(out->counters));
}

void a20_mcu_leaf_on_frame(const uint8_t *frame, uint32_t len) {
    (void)frame;
    (void)len;
}

#endif /* A20_MCU_LEAF_ENABLED */
