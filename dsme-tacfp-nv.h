/*
 * Copyright (c) 2026, Contiki-NG contributors.
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/**
 * \file
 *         Crash-Safe Persistent Epoch Storage for Two-Hop DSME TaCFPext.
 *         Supports CC26x2R1 TI NVS flash storage and platform emulation.
 */

#ifndef DSME_TACFP_NV_H_
#define DSME_TACFP_NV_H_

#include "contiki.h"
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#if defined(DeviceFamily_CC26X2) || defined(CONTIKI_TARGET_SIMPLELINK)
#include <ti/drivers/NVS.h>
#endif

#define TACFP_NV_MAGIC           0x54434550U /* "TCEP" */
#define TACFP_NV_VERSION         1U
#define TACFP_NV_STATE_COMMITTED 0xA5A5U
#define TACFP_NV_STATE_INVALID   0x0000U
#define TACFP_BOOT_GEN_MAX       0xFFFEU     /* 65534 max, 0xFFFF is exhausted */
#define TACFP_BOOT_GEN_EXHAUSTED 0xFFFFU

#define TACFP_NV_SLOT_A_OFFSET   0x0000U
#define TACFP_NV_SLOT_B_OFFSET   0x2000U     /* Independent 8 KB flash sector */

/**
 * \brief 16-Byte Canonical Crash-Safe NV Record
 */
typedef struct __attribute__((packed)) {
  uint32_t magic;           /**< 0x54434550 ("TCEP") */
  uint16_t version;         /**< 1 */
  uint16_t state;           /**< 0xA5A5 = Committed/Valid */
  uint16_t boot_generation; /**< 1 .. 65534 */
  uint32_t write_counter;   /**< Monotonic sequence counter */
  uint16_t crc16;           /**< CRC-16 over bytes 0..13 */
} tacfp_nv_epoch_record_t;

_Static_assert(sizeof(tacfp_nv_epoch_record_t) == 16, "tacfp_nv_epoch_record_t must be 16 bytes");
_Static_assert(offsetof(tacfp_nv_epoch_record_t, magic) == 0, "magic offset must be 0");
_Static_assert(offsetof(tacfp_nv_epoch_record_t, version) == 4, "version offset must be 4");
_Static_assert(offsetof(tacfp_nv_epoch_record_t, state) == 6, "state offset must be 6");
_Static_assert(offsetof(tacfp_nv_epoch_record_t, boot_generation) == 8, "boot_generation offset must be 8");
_Static_assert(offsetof(tacfp_nv_epoch_record_t, write_counter) == 10, "write_counter offset must be 10");
_Static_assert(offsetof(tacfp_nv_epoch_record_t, crc16) == 14, "crc16 offset must be 14");

typedef enum {
  TACFP_NV_OK             = 0,
  TACFP_NV_ERR_CORRUPT    = 1,
  TACFP_NV_ERR_EXHAUSTED  = 2,
  TACFP_NV_ERR_STORAGE    = 3,
  TACFP_NV_ERR_UNVERIFIED = 4
} tacfp_nv_status_t;

/**
 * \brief Standard CRC-16-CCITT (poly 0x1021, init 0xFFFF).
 */
static inline uint16_t
tacfp_nv_crc16(const uint8_t *data, size_t len)
{
  uint16_t crc = 0xFFFFU;
  size_t i;
  int j;
  for(i = 0; i < len; i++) {
    crc ^= (uint16_t)data[i] << 8;
    for(j = 0; j < 8; j++) {
      if(crc & 0x8000U) {
        crc = (crc << 1) ^ 0x1021U;
      } else {
        crc <<= 1;
      }
    }
  }
  return crc;
}

/**
 * \brief Validate a record's magic, version, state, and CRC.
 */
static inline bool
tacfp_nv_is_record_valid(const tacfp_nv_epoch_record_t *rec)
{
  if(rec == NULL) {
    return false;
  }
  if(rec->magic != TACFP_NV_MAGIC ||
     rec->version != TACFP_NV_VERSION ||
     rec->state != TACFP_NV_STATE_COMMITTED) {
    return false;
  }
  if(rec->boot_generation == 0 || rec->boot_generation >= TACFP_BOOT_GEN_EXHAUSTED) {
    return false;
  }
  uint16_t expected_crc = tacfp_nv_crc16((const uint8_t *)rec, 14);
  return (rec->crc16 == expected_crc);
}

#endif /* DSME_TACFP_NV_H_ */

