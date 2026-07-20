/*
 * common.h — Shared wire-protocol constants for sender & receiver.
 *
 * Wire packet types (first byte of every UDP packet on the media lane):
 *
 *  PKT_DATA  (167 bytes)  sender → relay → receiver
 *    [0]      0x01
 *    [1..4]   seq         uint32 big-endian (= harness frame index)
 *    [5]      fec_grp_id  (seq / FEC_GROUP_SIZE) & 0xFF
 *    [6]      fec_idx     seq % FEC_GROUP_SIZE   (0..FEC_GROUP_SIZE-1)
 *    [7..166] payload     160 bytes (verbatim from harness)
 *
 *  PKT_FEC   (166 bytes)  sender → relay → receiver  (one per group)
 *    [0]      0x02
 *    [1..4]   base_seq    uint32 BE = first seq of the group
 *    [5]      group_size  FEC_GROUP_SIZE (usually 4)
 *    [6..165] xor_payload XOR of all PAYLOAD_BYTES in the group
 *
 *  PKT_NACK  (5 bytes)    receiver → relay → sender  (feedback only)
 *    [0]      0x03
 *    [1..4]   missing_seq uint32 BE
 */
#pragma once
#include <stdint.h>

#define PKT_DATA        0x01
#define PKT_FEC         0x02
#define PKT_NACK        0x03

#define PAYLOAD_BYTES   160
#define FRAME_MS        20          /* harness frame period, milliseconds */
#define FEC_GROUP_SIZE  2           /* DATA frames per XOR parity packet  */

/* Derived sizes */
#define DATA_PKT_SIZE   (1 + 4 + 1 + 1 + PAYLOAD_BYTES)   /* 167 */
#define FEC_PKT_SIZE    (1 + 4 + 1     + PAYLOAD_BYTES)   /* 166 */
#define NACK_PKT_SIZE   5
