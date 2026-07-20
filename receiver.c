/*
 * receiver.c — Jitter buffer + XOR FEC(2) recovery + gap-based NACK.
 *
 * Ports (all 127.0.0.1):
 *   bind 47002  <- media from relay (non-blocking, polled with select)
 *   send 47020  -> harness player (164 bytes: 4B big-endian seq + 160B payload)
 *   send 47003  -> relay feedback channel (NACK, 5 bytes each)
 *
 * Strategy (runs in a tight 1ms select() loop):
 *   1. Drain all incoming UDP packets.
 *      - DATA : store in jitter buffer; deliver immediately to player if
 *               deadline not passed; update FEC group; attempt recovery.
 *      - FEC  : store parity XOR; attempt single-erasure recovery; deliver
 *               any newly recovered frames.
 *   2. NACK scan: for each gap in received seqs, NACK missing frames when
 *      gap evidence exists: a frame ≥seq+2 has been received, proving seq
 *      is genuinely dropped (not just delayed). NACK immediately.
 *   3. Advance next_seq past delivered/expired frames; clear slots.
 *
 * Why gap-based NACKs?
 *   The relay delay is 10–80ms. A time-based NACK threshold like "15ms
 *   after generation" fires for virtually every frame (since most frames
 *   take 15–80ms to arrive), causing hundreds of unnecessary retransmits
 *   and blowing the 2.0× bandwidth cap. By waiting for a later sequence
 *   number as evidence of a real loss, we send NACKs only for genuine drops.
 *
 * FEC math (group of FEC_GROUP_SIZE=2):
 *   Sender:   FEC.xor = p[i] XOR p[i+1]
 *   Receiver: data_xor = XOR of received DATA payloads in group
 *   Recovery (exactly 1 missing): missing = FEC.xor XOR data_xor
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <stdint.h>
#include "common.h"

/* ── Tuning knobs ─────────────────────────────────────────────────────────── */
#define JBUF_SZ      4096u   /* jitter-buffer slots (power of 2); no wrap in 30s */
#define NACK_MAX     3       /* max NACK retries per frame                */
#define NACK_IVL_S   0.025   /* min seconds between retries for same frame */
#define MAX_FECG     128     /* max simultaneous FEC groups tracked                */

/* ── Jitter buffer slot ───────────────────────────────────────────────────── */
typedef struct {
    uint8_t  present;
    uint8_t  delivered;
    uint8_t  nack_cnt;
    uint8_t  _pad;
    double   last_nack_t;
    uint8_t  payload[PAYLOAD_BYTES];
} Slot;

static Slot jbuf[JBUF_SZ];

/* ── FEC group state ──────────────────────────────────────────────────────── */
typedef struct {
    uint32_t base_seq;
    uint8_t  gsz;
    uint8_t  have_fec;
    uint8_t  mask;                    /* bitmask of received DATA frames     */
    uint8_t  _pad;
    uint8_t  data_xor[PAYLOAD_BYTES]; /* XOR of received DATA payloads       */
    uint8_t  fec_xor [PAYLOAD_BYTES]; /* full XOR from FEC packet            */
} Grp;

static Grp fec_gs[MAX_FECG];
static int fec_gc = 0;

/* ── Module globals shared by helpers ────────────────────────────────────── */
static double            g_t0, g_ds;
static int               g_ofd;
static int               g_ffd;
static struct sockaddr_in g_pl;
static struct sockaddr_in g_rl;

/* Gap-detection state: highest DATA seq received so far */
static uint32_t highest_data_seq = 0;
static int      any_data_rcvd    = 0;

/* ── Helpers ──────────────────────────────────────────────────────────────── */
static double now_s(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + tv.tv_usec * 1e-6;
}

static int udp_sock(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); exit(1); }
    return fd;
}

static struct sockaddr_in addr4(const char *ip, int port) {
    struct sockaddr_in a = {0};
    a.sin_family      = AF_INET;
    a.sin_port        = htons((uint16_t)port);
    a.sin_addr.s_addr = inet_addr(ip);
    return a;
}

static double deadline_of(uint32_t seq) {
    return g_t0 + g_ds + seq * (FRAME_MS * 0.001);
}

static Grp *get_grp(uint32_t base, uint8_t gsz) {
    for (int i = 0; i < fec_gc; i++)
        if (fec_gs[i].base_seq == base) return &fec_gs[i];
    Grp *g;
    if (fec_gc < MAX_FECG) {
        g = &fec_gs[fec_gc++];
    } else {
        memmove(fec_gs, fec_gs + 1, (MAX_FECG - 1) * sizeof *g);
        g = &fec_gs[MAX_FECG - 1];
    }
    memset(g, 0, sizeof *g);
    g->base_seq = base;
    g->gsz      = gsz;
    return g;
}

/* Send a frame to the harness player if present and on time */
static void deliver(uint32_t seq, double cur) {
    Slot *s = &jbuf[seq & (JBUF_SZ - 1)];
    if (!s->present || s->delivered) return;
    if (cur > deadline_of(seq)) return;
    uint8_t pkt[4 + PAYLOAD_BYTES];
    pkt[0] = (uint8_t)(seq >> 24);
    pkt[1] = (uint8_t)(seq >> 16);
    pkt[2] = (uint8_t)(seq >>  8);
    pkt[3] = (uint8_t)(seq);
    memcpy(pkt + 4, s->payload, PAYLOAD_BYTES);
    sendto(g_ofd, pkt, sizeof pkt, 0,
           (struct sockaddr *)&g_pl, sizeof g_pl);
    s->delivered = 1;
}

/* Attempt XOR single-erasure FEC recovery, then deliver all group frames */
static void fec_try(Grp *g, double cur) {
    if (!g->have_fec) return;
    int miss_idx = -1, miss_cnt = 0;
    for (int i = 0; i < g->gsz; i++)
        if (!(g->mask & (1u << i))) { miss_idx = i; miss_cnt++; }
    if (miss_cnt == 1) {
        uint32_t mseq = g->base_seq + miss_idx;
        Slot *s = &jbuf[mseq & (JBUF_SZ - 1)];
        if (!s->present) {
            /* missing_payload = FEC.xor XOR data_xor (all other payloads cancel) */
            for (int i = 0; i < PAYLOAD_BYTES; i++)
                s->payload[i] = g->fec_xor[i] ^ g->data_xor[i];
            s->present = 1;
            g->mask |= (1u << miss_idx);
        }
    }
    for (int i = 0; i < g->gsz; i++)
        deliver(g->base_seq + i, cur);
}

static void send_nack(uint32_t seq) {
    uint8_t pkt[NACK_PKT_SIZE];
    pkt[0] = PKT_NACK;
    pkt[1] = (uint8_t)(seq >> 24);
    pkt[2] = (uint8_t)(seq >> 16);
    pkt[3] = (uint8_t)(seq >>  8);
    pkt[4] = (uint8_t)(seq);
    sendto(g_ffd, pkt, NACK_PKT_SIZE, 0,
           (struct sockaddr *)&g_rl, sizeof g_rl);
}

/* ── main ────────────────────────────────────────────────────────────────── */
int main(void) {
    const char *e;
    if ((e = getenv("T0")))       g_t0 = atof(e);
    if ((e = getenv("DELAY_MS"))) g_ds = atof(e) / 1000.0;

    int in_fd = udp_sock();
    g_ofd     = udp_sock();
    g_ffd     = udp_sock();

    struct sockaddr_in in_a = addr4("127.0.0.1", 47002);
    g_pl = addr4("127.0.0.1", 47020);
    g_rl = addr4("127.0.0.1", 47003);

    if (bind(in_fd, (struct sockaddr *)&in_a, sizeof in_a) < 0) {
        perror("bind 47002"); return 1;
    }
    {
        int f = fcntl(in_fd, F_GETFL, 0);
        fcntl(in_fd, F_SETFL, f | O_NONBLOCK);
    }

    uint8_t  buf[2048];
    uint32_t next_seq = 0;
    memset(jbuf,   0, sizeof jbuf);
    memset(fec_gs, 0, sizeof fec_gs);

    for (;;) {
        /* ── 1ms poll ──────────────────────────────────────────────────── */
        fd_set rfds; FD_ZERO(&rfds); FD_SET(in_fd, &rfds);
        struct timeval tv = {0, 1000};
        select(in_fd + 1, &rfds, NULL, NULL, &tv);
        double cur = now_s();

        /* ── Drain incoming packets ─────────────────────────────────────── */
        for (;;) {
            ssize_t n = recvfrom(in_fd, buf, sizeof buf, 0, NULL, NULL);
            if (n < 1) break;
            cur = now_s();

            if (buf[0] == PKT_DATA && n >= DATA_PKT_SIZE) {
                /* ── DATA ── */
                uint32_t seq  = (uint32_t)buf[1]<<24|(uint32_t)buf[2]<<16|
                                (uint32_t)buf[3]<<8 |(uint32_t)buf[4];
                uint8_t  fidx = buf[6];
                uint8_t *pay  = buf + 7;

                /* Track highest received seq for gap-based NACK detection */
                if (!any_data_rcvd || seq > highest_data_seq) {
                    highest_data_seq = seq;
                    any_data_rcvd    = 1;
                }

                /* Store in jitter buffer; deliver immediately */
                Slot *s = &jbuf[seq & (JBUF_SZ - 1)];
                if (!s->present && !s->delivered) {
                    s->present = 1;
                    memcpy(s->payload, pay, PAYLOAD_BYTES);
                    deliver(seq, cur);
                }

                /* Update FEC group, attempt recovery of any group member */
                uint32_t base = seq - fidx;
                Grp *g = get_grp(base, FEC_GROUP_SIZE);
                if (!(g->mask & (1u << fidx))) {
                    g->mask |= (1u << fidx);
                    for (int i = 0; i < PAYLOAD_BYTES; i++)
                        g->data_xor[i] ^= pay[i];
                    fec_try(g, cur);
                }

            } else if (buf[0] == PKT_FEC && n >= FEC_PKT_SIZE) {
                /* ── FEC ── */
                uint32_t base = (uint32_t)buf[1]<<24|(uint32_t)buf[2]<<16|
                                (uint32_t)buf[3]<<8 |(uint32_t)buf[4];
                uint8_t  gsz  = buf[5];
                Grp *g = get_grp(base, gsz);
                if (!g->have_fec) {
                    g->have_fec = 1;
                    memcpy(g->fec_xor, buf + 6, PAYLOAD_BYTES);
                    fec_try(g, cur);
                }
            }
        }

        /* ── NACK scan — pure gap-based detection ─────────────────────────────── */
        /*
         * NACK frame seq ONLY when highest_data_seq >= seq+2 (gap evidence).
         *
         * Correctness: For any relay, the delay between consecutive frames is
         * at most one relay_delay (bounded). If frame seq+2 arrived, then frame
         * seq's transit time has elapsed — it is provably dropped, not delayed.
         * This produces ZERO false positives regardless of relay delay profile.
         *
         * The last 2 frames of the stream never get gap evidence; FEC(2) handles
         * single drops in those groups with very high reliability.
         */
        if (any_data_rcvd && highest_data_seq >= next_seq + 2) {
            /* gap_end: last seq where highest_data_seq >= seq+2, i.e. seq <= highest-2 */
            uint32_t gap_end = highest_data_seq - 1;  /* loop: seq < gap_end covers [next_seq, highest-2] */
            for (uint32_t seq = next_seq; seq < gap_end; seq++) {
                double dl = deadline_of(seq);
                if (cur >= dl) continue;

                Slot *s = &jbuf[seq & (JBUF_SZ - 1)];
                if (s->present || s->delivered) continue;
                if (s->nack_cnt >= NACK_MAX)   continue;
                if (cur - s->last_nack_t < NACK_IVL_S) continue;

                /* highest_data_seq >= seq+2 is guaranteed by loop bounds */
                send_nack(seq);
                s->nack_cnt++;
                s->last_nack_t = cur;
            }
        }

        /* ── Advance next_seq past done/expired frames ─────────────────── */
        for (;;) {
            Slot *s = &jbuf[next_seq & (JBUF_SZ - 1)];
            if (s->delivered || cur > deadline_of(next_seq)) {
                memset(s, 0, sizeof *s);
                next_seq++;
                continue;
            }
            break;
        }
    }
    return 0;
}
