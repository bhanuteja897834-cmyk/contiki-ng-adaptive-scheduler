/*
 * Copyright (c) 2026, Contiki-NG contributors.
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/**
 * \file
 *         Two-Hop DSME TaCFPext extension interface and authentication header.
 */

#ifndef DSME_TACFP_H_
#define DSME_TACFP_H_

#include "contiki.h"
#include "net/linkaddr.h"
#include "sys/clock.h"
#if __has_include("net/mac/dsme/dsme-tacfp-nv.h")
#include "net/mac/dsme/dsme-tacfp-nv.h"
#elif __has_include("dsme-tacfp-nv.h")
#include "dsme-tacfp-nv.h"
#elif __has_include("dsme/dsme-tacfp-nv.h")
#include "dsme/dsme-tacfp-nv.h"
#endif
#if __has_include("net/mac/dsme/dsme-slot-operation.h")
#include "net/mac/dsme/dsme-slot-operation.h"
#else
typedef struct {
  uint16_t slot_id;
  uint16_t superframe_id;
  uint32_t multi_superframe_id;
  uint8_t channel;
  uint8_t slot_type;
  uint8_t synchronized;
} dsme_slot_operation_snapshot_t;
#endif
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define TACFP_PROTOCOL_ID 0x5443
#define TACFP_AUTH_HDR_LEN 16

#define TACFP_SLOT_TYPE_CAP    1
#define TACFP_SLOT_TYPE_CFP    2
#define TACFP_SLOT_TYPE_BEACON 3

#define TACFP_MSG_INTENT        1
#define TACFP_MSG_ALLOCATION    2
#define TACFP_MSG_DATA          4
#define TACFP_MSG_AGREE_PROPOSE 5
#define TACFP_MSG_AGREE_ACK     6
#define TACFP_MSG_AGREE_COMMIT  7
#define TACFP_MSG_AGREE_ABORT   8
#define TACFP_MSG_AGREE_CONFIRM 9
#define TACFP_MSG_AGREE_REVOKE_ACK 10

#define TACFP_MAX_COORDINATORS       16
#define TACFP_COORDINATOR_ID_INVALID 0

typedef struct {
  uint16_t   coordinator_id;
  linkaddr_t device_addr;
  bool       registered;
} tacfp_identity_entry_t;

#define TACFP_EPOCH_INVALID 0

/**
 * \brief The canonical 16-byte TaCFP Authorization Header.
 *
 * Multibyte fields are encoded in Network Byte Order (Big-Endian).
 * checksum covers bytes 0 to 14 using CRC-8 (poly 0x07, init 0x00).
 */
typedef struct __attribute__((packed)) {
  uint16_t protocol_id;    /**< Protocol identifier: 0x5443 ("TC") */
  uint32_t epoch_id;       /**< Full 32-bit epoch: (BootGen << 16) | LocalEpoch */
  uint16_t round_id;       /**< Active scheduling round */
  uint16_t coordinator_id; /**< Authoritative sender coordinator ID */
  uint16_t superframe_id;  /**< Destination / target superframe */
  uint8_t  slot_id;        /**< Target slot number (1..15) */
  uint8_t  channel_offset; /**< Assigned channel hopping offset */
  uint8_t  slot_type;      /**< Slot classification: 1=CAP, 2=CFP, 3=BEACON */
  uint8_t  checksum;       /**< CRC-8 checksum over bytes 0..14 */
} tacfp_auth_hdr_t;

_Static_assert(sizeof(tacfp_auth_hdr_t) == 16, "tacfp_auth_hdr_t must be exactly 16 bytes");

/**
 * \brief Compute CRC-8 checksum (poly 0x07, init 0x00).
 */
static inline uint8_t
tacfp_crc8(const uint8_t *data, size_t len)
{
  uint8_t crc = 0x00;
  size_t i, j;
  for(i = 0; i < len; i++) {
    crc ^= data[i];
    for(j = 0; j < 8; j++) {
      if(crc & 0x80) {
        crc = (crc << 1) ^ 0x07;
      } else {
        crc <<= 1;
      }
    }
  }
  return crc;
}

/**
 * \brief Decision action returned by the TaCFP admission hook.
 */
typedef enum {
  TACFP_GATE_DROP  = 0,
  TACFP_GATE_PASS  = 1,
  TACFP_GATE_DEFER = 2
} dsme_gate_action_t;

/**
 * \brief Admission decision container.
 */
typedef struct {
  dsme_gate_action_t action;
  clock_time_t retry_delay;
} dsme_admission_decision_t;

/**
 * \brief Round lease structure exported by Project B scheduler.
 */
typedef struct {
  bool is_active;
  clock_time_t round_end_tick;
  uint16_t current_round_id;
  uint16_t current_epoch_id;
  uint16_t current_boot_generation;
} tacfp_round_lease_t;

/**
 * \brief Pure admission hook signature (Project B provider).
 */
typedef void (*dsme_tacfp_hook_t)(const void *payload,
                                  uint16_t payload_len,
                                  const linkaddr_t *dst,
                                  const dsme_slot_operation_snapshot_t *snap,
                                  dsme_admission_decision_t *out_decision);

void dsme_set_tacfp_admission_hook(dsme_tacfp_hook_t hook);
dsme_tacfp_hook_t dsme_get_tacfp_admission_hook(void);
tacfp_round_lease_t dsme_tacfp_get_round_lease(void);

#endif /* DSME_TACFP_H_ */
