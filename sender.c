/*
 * sender.c — Robust sender: XOR FEC(2) + NACK-driven retransmission.
 *
 * Ports (all 127.0.0.1):
 *   bind 47010  <- harness source: frame i at t0 + i*20ms
 *                  format: 4B big-endian seq + 160B payload (164 bytes)
 *   send 47001  -> relay uplink (our custom wire format)
 *   bind 47004  <- NACK feedback from receiver, via relay
 *
 * Strategy:
 *   1. Receive each 164-byte harness frame (blocking – harness drives timing).
 *   2. Build a 167-byte DATA packet and send to relay.
 *   3. Store DATA packet in ring-buffer history for potential retransmit.
 *   4. XOR payload into group accumulator; after every FEC_GROUP_SIZE frames
 *      send a 166-byte FEC parity packet.
 *   5. After each frame, drain the non-blocking NACK socket.
 *      Retransmit requested frames, but only once per REXMIT_COOLDOWN_S
 *      per frame (prevents duplicate NACKs from inflating bandwidth).
 *
 * With FEC_GROUP_SIZE=2 the parity is sent 20ms after the first frame in
 * each group, giving the receiver enough lead time to recover single losses
 * even at playout delays as low as 60ms.
 *
 * Bandwidth estimate (50fps, 5% loss, profile B worst case):
 *   DATA  up: 167B × 50     = 8 350 B/s
 *   FEC   up: 166B × 25     = 4 150 B/s   (one parity per 2 DATA frames)
 *   Rexmit up: 167B × 0.05 × 1 × 50 = 418 B/s  (rate-limited to 1 per 30ms)
 *   NACK  dn:   5B × 0.05 × 3 × 50 =   37 B/s
 *   Raw payload: 160B × 50  = 8 000 B/s
 *   Overhead: (8350+4150+418+37)/8000 ≈ 1.62×  ✓ < 2.0×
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

/* ── History ring buffer ──────────────────────────────────────────────────── */
/* Stores sent DATA packets for retransmission on NACK.
 * Power-of-2 size enables fast bitmask indexing.
 * 512 slots @ 50fps = 10.24 s — longer than any expected DELAY_MS.          */
#define HIST_SZ           512u
#define REXMIT_COOLDOWN_S 0.030   /* min seconds between retransmits per frame */

static uint8_t hist_pkt    [HIST_SZ][DATA_PKT_SIZE];
static uint8_t hist_valid  [HIST_SZ];
static double  hist_rexmit [HIST_SZ];   /* timestamp of last retransmit */

/* ── Helpers ─────────────────────────────────────────────────────────────── */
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

/* ── main ────────────────────────────────────────────────────────────────── */
int main(void) {
    /* Three sockets */
    int in_fd  = udp_sock();   /* receive harness frames   (47010) */
    int out_fd = udp_sock();   /* send to relay uplink     (47001) */
    int fb_fd  = udp_sock();   /* receive NACK feedback    (47004) */

    struct sockaddr_in in_a  = addr4("127.0.0.1", 47010);
    struct sockaddr_in fb_a  = addr4("127.0.0.1", 47004);
    struct sockaddr_in relay = addr4("127.0.0.1", 47001);

    if (bind(in_fd, (struct sockaddr *)&in_a, sizeof in_a) < 0) {
        perror("bind 47010"); return 1;
    }
    if (bind(fb_fd, (struct sockaddr *)&fb_a, sizeof fb_a) < 0) {
        perror("bind 47004"); return 1;
    }

    /* fb_fd must be non-blocking so we never stall waiting for NACKs */
    {
        int f = fcntl(fb_fd, F_GETFL, 0);
        fcntl(fb_fd, F_SETFL, f | O_NONBLOCK);
    }

    /* FEC accumulator state */
    uint8_t  fec_xor [PAYLOAD_BYTES] = {0};
    uint32_t fec_base = 0;
    int      fec_cnt  = 0;

    memset(hist_rexmit, 0, sizeof hist_rexmit);

    /* Working buffers */
    uint8_t inbuf[2048];
    uint8_t dpkt [DATA_PKT_SIZE];
    uint8_t fpkt [FEC_PKT_SIZE];
    uint8_t nbuf [NACK_PKT_SIZE + 8];

    for (;;) {
        /* ── Step 1: Blocking receive from harness ──────────────────────── */
        ssize_t n = recvfrom(in_fd, inbuf, sizeof inbuf, 0, NULL, NULL);
        if (n < 164) continue;

        /* Parse harness format: 4-byte big-endian seq + 160-byte payload */
        uint32_t seq = ((uint32_t)inbuf[0] << 24) | ((uint32_t)inbuf[1] << 16) |
                       ((uint32_t)inbuf[2] <<  8) |  (uint32_t)inbuf[3];
        uint8_t *payload = inbuf + 4;

        /* ── Step 2: Build DATA packet ──────────────────────────────────── */
        dpkt[0] = PKT_DATA;
        dpkt[1] = (uint8_t)(seq >> 24);
        dpkt[2] = (uint8_t)(seq >> 16);
        dpkt[3] = (uint8_t)(seq >>  8);
        dpkt[4] = (uint8_t)(seq);
        dpkt[5] = (uint8_t)((seq / FEC_GROUP_SIZE) & 0xFF); /* group id */
        dpkt[6] = (uint8_t)(seq % FEC_GROUP_SIZE);           /* index in group */
        memcpy(dpkt + 7, payload, PAYLOAD_BYTES);

        /* ── Step 3: Store in history ring buffer ───────────────────────── */
        uint32_t slot = seq & (HIST_SZ - 1);
        memcpy(hist_pkt[slot], dpkt, DATA_PKT_SIZE);
        hist_valid[slot]  = 1;
        /* Reset retransmit cooldown only for newly stored slots */
        hist_rexmit[slot] = 0.0;

        /* ── Step 4: Send DATA to relay ─────────────────────────────────── */
        sendto(out_fd, dpkt, DATA_PKT_SIZE, 0,
               (struct sockaddr *)&relay, sizeof relay);

        /* ── Step 5: XOR into FEC group accumulator ─────────────────────── */
        if (fec_cnt == 0) {
            fec_base = seq;
            memset(fec_xor, 0, PAYLOAD_BYTES);
        }
        for (int i = 0; i < PAYLOAD_BYTES; i++)
            fec_xor[i] ^= payload[i];
        fec_cnt++;

        if (fec_cnt == FEC_GROUP_SIZE) {
            /* Build and send FEC parity packet */
            fpkt[0] = PKT_FEC;
            fpkt[1] = (uint8_t)(fec_base >> 24);
            fpkt[2] = (uint8_t)(fec_base >> 16);
            fpkt[3] = (uint8_t)(fec_base >>  8);
            fpkt[4] = (uint8_t)(fec_base);
            fpkt[5] = FEC_GROUP_SIZE;
            memcpy(fpkt + 6, fec_xor, PAYLOAD_BYTES);
            sendto(out_fd, fpkt, FEC_PKT_SIZE, 0,
                   (struct sockaddr *)&relay, sizeof relay);
            fec_cnt = 0;
        }

        /* ── Step 6: Drain NACK feedback socket (non-blocking) ─────────── */
        /* Process all pending NACKs in one burst after each frame send.
         * Rate-limit retransmissions per frame to avoid duplicate-NACK bloat. */
        double cur = now_s();
        while (recvfrom(fb_fd, nbuf, sizeof nbuf, 0, NULL, NULL)
               >= NACK_PKT_SIZE) {
            if (nbuf[0] != PKT_NACK) continue;

            uint32_t want = ((uint32_t)nbuf[1] << 24) | ((uint32_t)nbuf[2] << 16) |
                            ((uint32_t)nbuf[3] <<  8) |  (uint32_t)nbuf[4];
            uint32_t h    = want & (HIST_SZ - 1);

            if (!hist_valid[h]) continue;

            /* Guard against ring-buffer slot aliasing: verify seq matches */
            uint32_t stored = ((uint32_t)hist_pkt[h][1] << 24) |
                              ((uint32_t)hist_pkt[h][2] << 16) |
                              ((uint32_t)hist_pkt[h][3] <<  8) |
                               (uint32_t)hist_pkt[h][4];
            if (stored != want) continue;

            /* Cooldown: don't retransmit the same frame more than once per
             * REXMIT_COOLDOWN_S, even if multiple NACKs arrive.              */
            if (cur - hist_rexmit[h] < REXMIT_COOLDOWN_S) continue;

            sendto(out_fd, hist_pkt[h], DATA_PKT_SIZE, 0,
                   (struct sockaddr *)&relay, sizeof relay);
            hist_rexmit[h] = cur;
        }
    }
    return 0;
}
