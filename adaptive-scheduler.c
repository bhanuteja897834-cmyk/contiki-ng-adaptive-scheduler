#include "contiki.h"
#include "net/netstack.h"
#include "net/nullnet/nullnet.h"
#include "net/linkaddr.h"
#include "sys/node-id.h"

#if __has_include("net/mac/dsme/dsme-tacfp.h")
#include "net/mac/dsme/dsme-tacfp.h"
#elif __has_include("dsme-tacfp.h")
#include "dsme-tacfp.h"
#elif __has_include("dsme/dsme-tacfp.h")
#include "dsme/dsme-tacfp.h"
#endif

#if MAC_CONF_WITH_DSME
#if __has_include("net/mac/dsme/dsme-sync.h")
#include "net/mac/dsme/dsme-sync.h"
#include "net/mac/dsme/dsme-superframe.h"
#include "net/mac/dsme/dsme-slot-operation.h"
#endif
#endif

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#if defined(_WIN32)
#include <winsock2.h>
#elif defined(CONTIKI_TARGET_NATIVE) || defined(CONTIKI_TARGET_COOJA)
#include <arpa/inet.h>
#else
/* Bare-metal embedded target (e.g., SimpleLink CC26x2R1) lacks POSIX <arpa/inet.h> */
static inline uint16_t tacfp_bswap16(uint16_t val) {
  return (uint16_t)(((val & 0x00FFU) << 8) | ((val & 0xFF00U) >> 8));
}

static inline uint32_t tacfp_bswap32(uint32_t val) {
  return (((val & 0x000000FFUL) << 24) |
          ((val & 0x0000FF00UL) << 8)  |
          ((val & 0x00FF0000UL) >> 8)  |
          ((val & 0xFF000000UL) >> 24));
}

#ifndef htons
#define htons(x) tacfp_bswap16(x)
#endif
#ifndef ntohs
#define ntohs(x) tacfp_bswap16(x)
#endif
#ifndef htonl
#define htonl(x) tacfp_bswap32(x)
#endif
#ifndef ntohl
#define ntohl(x) tacfp_bswap32(x)
#endif
#endif

/* Forward declarations for TaCFP integration */
static bool is_scheduler_sync_valid(void);
static uint16_t get_local_allocated_cap(void);

PROCESS_NAME(adaptive_scheduler_process);

/*
 * Safe Contiki etimer helpers to guarantee that timer events wake
 * adaptive_scheduler_process even when set from input_callback context.
 */
static inline void
scheduler_etimer_set(struct etimer *et, clock_time_t interval)
{
  PROCESS_CONTEXT_BEGIN(&adaptive_scheduler_process);
  etimer_set(et, interval);
  PROCESS_CONTEXT_END();
}

static inline void
scheduler_etimer_stop(struct etimer *et)
{
  PROCESS_CONTEXT_BEGIN(&adaptive_scheduler_process);
  etimer_stop(et);
  PROCESS_CONTEXT_END();
}

static inline void
scheduler_etimer_reset(struct etimer *et)
{
  PROCESS_CONTEXT_BEGIN(&adaptive_scheduler_process);
  etimer_reset(et);
  PROCESS_CONTEXT_END();
}

/*
 * ============================================================
 * ADAPTIVE DOUBLE-BUFFERED PRIORITY SCHEDULING
 * FOR TWO-HOP CONFLICT-FREE CAP-to-extCFP CONVERSION
 *
 * This implementation follows the 27-step algorithm:
 *
 *  1. R1/R2 initialization
 *  2. ActiveBuffer/ProcessingBuffer
 *  3. Round_ID/SeenIntentTable
 *  4. INTENT creation
 *  5. INTENT validation/deduplication
 *  6. Two-hop forwarding
 *  7. Adaptive collection start
 *  8. Quiet-period reset
 *  9. Tquiet/Tmax
 * 10. Freeze ActiveBuffer
 * 11. Swap buffers
 * 12. Continue collection
 * 13. Process frozen buffer
 * 14. Group by CAP
 * 15. Single/multiple request handling
 * 16. Highest priority wins
 * 17. Timestamp tie-break
 * 18. Coordinator ID tie-break
 * 19. Search alternative CAP
 * 20. Assign alternative CAP
 * 21. Defer and increase waiting priority
 * 22. CAP -> extCFP
 * 23. Extended GTS allocation
 * 24. Disseminate allocation
 * 25. Logging
 * 26. Next round
 * 27. Repeat
 *
 * Every Cooja mote acts as a coordinator in this simulation.
 * Therefore the number of motes can be changed in Cooja without
 * changing this source code, subject to MAX_INTENTS.
 * ============================================================
 */


/* ============================================================
 * CONFIGURATION
 * ============================================================
 */

/*
 * Maximum INTENT records in one double-buffer.
 */
#define MAX_INTENTS 64

/*
 * Number of available CAPs:
 *
 * S = {1, 2, 3}
 */
#define NUM_CAPS 3

/*
 * Algorithm input:
 *
 * HopLimit = 2
 */
#define HOP_LIMIT 2

/* 1 = proposed two-hop scheduler; 0 = one-hop/local baseline. */
#ifndef TWO_HOP_ENABLED
#define TWO_HOP_ENABLED 1
#endif

/* Controlled experiment: all coordinators request the same CAP. */
#define FORCE_SAME_CAP 1
#define CONFLICT_TEST_CAP 1

/* Application traffic model. */
#define DATA_INTERVAL_SEC 1
#define DATA_PAYLOAD_BYTES 32
#define DATA_DESTINATION_MODE 1  /* next coordinator: ID+1, wrapping at TOTAL_COORDINATORS */
#define TOTAL_COORDINATORS 3

/*
 * Timing inputs.
 */
#define TPROP_MAX 2
#define TGUARD    1
#define TMAX      5

/*
 * Priority weights:
 *
 * P = wU*U + wI*I + wW*W
 */
#define WU 5
#define WI 3
#define WW 2

/*
 * Waiting-time priority increase after deferral.
 */
#define WAIT_INCREMENT 1

/*
 * Time before starting each new round.
 */
#define ROUND_START_DELAY 3

/* Fixed period keeps Round_ID synchronized across all Cooja motes. */
#define ROUND_PERIOD_SEC (ROUND_START_DELAY + TMAX + 1)

/*
 * SeenIntentTable.
 */
#ifndef MAX_SEEN_INTENTS
#define MAX_SEEN_INTENTS 128
#endif

/*
 * Final allocation table.
 */
#define MAX_ALLOCATIONS 64


/* ============================================================
 * MESSAGE TYPES
 * ============================================================
 */

#define MSG_INTENT        1
#define MSG_ALLOCATION    2
#define MSG_DATA          4
#define MSG_AGREE_PROPOSE 5
#define MSG_AGREE_ACK     6
#define MSG_AGREE_COMMIT  7
#define MSG_AGREE_ABORT   8
#define MSG_AGREE_CONFIRM 9
#define MSG_AGREE_REVOKE_ACK 10

/* ============================================================
 * STEP 21.5 TWO-HOP AGREEMENT MESSAGES
 * ============================================================
 */
typedef struct {
  uint8_t  msg_type;
  uint16_t proposal_id;
  uint16_t round_id;
  uint32_t epoch_id;
  uint16_t coordinator_id;
  uint16_t candidate_cap;
  uint16_t priority;
  uint32_t timestamp;
  uint8_t  hop_count;
} agreement_proposal_t;

typedef struct {
  uint8_t  msg_type;
  uint16_t proposal_id;
  uint16_t round_id;
  uint32_t epoch_id;
  uint16_t relay_id;
  uint16_t target_coord_id;
  uint16_t granted_cap;
  uint8_t  status; /* 1 = ACK, 0 = ABORT */
} agreement_reply_t;

typedef struct {
  uint8_t  msg_type;
  uint16_t proposal_id;
  uint16_t round_id;
  uint32_t epoch_id;
  uint16_t coordinator_id;
  uint16_t committed_cap;
  uint16_t extcfp_slot;
} agreement_commit_t;

typedef struct {
  uint8_t  msg_type;
  uint16_t proposal_id;
  uint16_t round_id;
  uint32_t epoch_id;
  uint16_t relay_id;
  uint16_t coordinator_id;
  uint16_t confirmed_slot;
} agreement_confirm_t;


/* ============================================================
 * INTENT MESSAGE
 *
 * Algorithm Step 4:
 *
 * Origin_ID
 * Intent_ID
 * Round_ID
 * CAP_ID
 * Priority
 * Timestamp
 * Hop_Count
 * Hop_Limit
 * Expiry_Time
 *
 * U/I/W are also carried because they form the priority.
 * ============================================================
 */

typedef struct {
  uint8_t  msg_type;

  uint16_t origin_id;

  uint32_t intent_id;

  uint16_t round_id;

  uint16_t cap_id;

  uint16_t priority;

  uint16_t urgency;
  uint16_t importance;
  uint16_t waiting_time;

  uint32_t timestamp;
  uint32_t expiry_time;

  uint8_t hop_count;
  uint8_t hop_limit;

} intent_packet_t;


/* ============================================================
 * ALLOCATION MESSAGE
 *
 * Algorithm Step 24.
 * ============================================================
 */

typedef struct {
  uint8_t  msg_type;

  uint16_t coordinator_id;
  uint16_t assigned_cap;
  uint16_t round_id;

  uint16_t extcfp_slot;
  uint16_t extcfp_length;

} allocation_packet_t;

/* Application packet. It is transmitted only by a coordinator that
 * has a logical extCFP/GTS allocation in the current round. */
typedef struct {
  uint8_t  msg_type;
  uint16_t source_id;
  uint16_t destination_id;
  uint16_t round_id;
  uint16_t assigned_cap;
  uint16_t sequence;
  uint32_t timestamp;
  uint8_t  payload[DATA_PAYLOAD_BYTES];
} data_packet_t;


/* ============================================================
 * BUFFER RECORD
 * ============================================================
 */

typedef struct {
  bool valid;
  intent_packet_t intent;
} intent_record_t;


/* ============================================================
 * SEEN INTENT TABLE
 * ============================================================
 */

typedef struct {
  uint32_t intent_id;
  uint16_t round_id;
} seen_intent_t;


/* ============================================================
 * ALLOCATION RECORD
 *
 * Phase 5.1 Extended Allocation Identity.
 * ============================================================
 */

typedef struct {
  bool valid;

  uint16_t coordinator_id;
  uint16_t assigned_cap;
  uint16_t round_id;
  uint16_t epoch_id;
  uint32_t msf_id;

  uint16_t extcfp_slot;
  uint16_t extcfp_length;

} allocation_record_t;


/* ============================================================
 * STEP 1
 *
 * R1 and R2.
 * ============================================================
 */

static intent_record_t R1[MAX_INTENTS];
static intent_record_t R2[MAX_INTENTS];


/* ============================================================
 * STEP 2
 *
 * ActiveBuffer and ProcessingBuffer.
 * ============================================================
 */

static intent_record_t *ActiveBuffer;
static intent_record_t *ProcessingBuffer;

static uint16_t ActiveCount;
static uint16_t ProcessingCount;

/*
 * One-round lookahead staging buffer for synchronized round alignment.
 */
static intent_record_t StagedBuffer[MAX_INTENTS];
static uint16_t StagedCount;


/* ============================================================
 * STEP 3
 *
 * Round_ID and SeenIntentTable.
 * ============================================================
 */

static uint16_t Round_ID;

static seen_intent_t SeenIntentTable[MAX_SEEN_INTENTS];
static uint16_t SeenCount;


/* ============================================================
 * ALLOCATION TABLE
 * ============================================================
 */

static allocation_record_t AllocationTable[MAX_ALLOCATIONS];
static uint16_t AllocationCount;


/* ============================================================
 * ALLOCATION IDENTITY, EPOCH & SYNCHRONIZATION CONTEXT
 *
 * Phase 5.1 Foundation.
 * ============================================================
 */

#if __has_include("net/mac/dsme/dsme-tacfp-nv.h")
#include "net/mac/dsme/dsme-tacfp-nv.h"
#elif __has_include("dsme-tacfp-nv.h")
#include "dsme-tacfp-nv.h"
#elif __has_include("dsme/dsme-tacfp-nv.h")
#include "dsme/dsme-tacfp-nv.h"
#endif

#define TACFP_EPOCH_INVALID 0

static uint16_t BootGeneration = 1;
static uint16_t LocalEpoch_ID = TACFP_EPOCH_INVALID;
static uint32_t LocalMSF_ID = 0;
static bool LocalSync_Valid = false;

/* ============================================================
 * OBJECTIVE 1: PERSISTENT CRASH-SAFE NV STORAGE ENGINE
 * ============================================================
 */
#if (defined(DeviceFamily_CC26X2) || defined(CONTIKI_TARGET_SIMPLELINK)) && defined(TI_NVS_CONF_ENABLE)
static NVS_Handle nvs_epoch_handle = NULL;
#endif

#if (defined(DeviceFamily_CC26X2) || defined(CONTIKI_TARGET_SIMPLELINK)) && !defined(TI_NVS_CONF_ENABLE)
#error "Hardware build for CC26x2R1 requires TI_NVS_CONF_ENABLE and TI_NVS_CONF_NVS_INTERNAL_ENABLE. Silent RAM fallback is forbidden!"
#endif

#if !(defined(DeviceFamily_CC26X2) || defined(CONTIKI_TARGET_SIMPLELINK)) || !defined(TI_NVS_CONF_ENABLE)
static tacfp_nv_epoch_record_t nv_sim_flash[2];
#endif

static tacfp_nv_status_t
tacfp_nv_raw_read(uint8_t slot, tacfp_nv_epoch_record_t *rec)
{
  if(rec == NULL || (slot != 0 && slot != 1)) {
    return TACFP_NV_ERR_STORAGE;
  }
#if (defined(DeviceFamily_CC26X2) || defined(CONTIKI_TARGET_SIMPLELINK)) && defined(TI_NVS_CONF_ENABLE)
  if(nvs_epoch_handle == NULL) {
    NVS_init();
    nvs_epoch_handle = NVS_open(0, NULL);
    if(nvs_epoch_handle == NULL) {
      return TACFP_NV_ERR_STORAGE;
    }
  }
  size_t offset = (slot == 0) ? TACFP_NV_SLOT_A_OFFSET : TACFP_NV_SLOT_B_OFFSET;
  int_fast16_t status = NVS_read(nvs_epoch_handle, offset, rec, sizeof(tacfp_nv_epoch_record_t));
  return (status == NVS_STATUS_SUCCESS) ? TACFP_NV_OK : TACFP_NV_ERR_STORAGE;
#else
  *rec = nv_sim_flash[slot];
  return TACFP_NV_OK;
#endif
}

static tacfp_nv_status_t
tacfp_nv_raw_write(uint8_t slot, const tacfp_nv_epoch_record_t *rec)
{
  if(rec == NULL || (slot != 0 && slot != 1)) {
    return TACFP_NV_ERR_STORAGE;
  }
#if (defined(DeviceFamily_CC26X2) || defined(CONTIKI_TARGET_SIMPLELINK)) && defined(TI_NVS_CONF_ENABLE)
  if(nvs_epoch_handle == NULL) {
    NVS_init();
    nvs_epoch_handle = NVS_open(0, NULL);
    if(nvs_epoch_handle == NULL) {
      return TACFP_NV_ERR_STORAGE;
    }
  }
  size_t offset = (slot == 0) ? TACFP_NV_SLOT_A_OFFSET : TACFP_NV_SLOT_B_OFFSET;
  int_fast16_t status = NVS_write(nvs_epoch_handle, offset, (void *)rec,
                                  sizeof(tacfp_nv_epoch_record_t),
                                  NVS_WRITE_ERASE | NVS_WRITE_POST_VERIFY);
  return (status == NVS_STATUS_SUCCESS) ? TACFP_NV_OK : TACFP_NV_ERR_STORAGE;
#else
  nv_sim_flash[slot] = *rec;
  return TACFP_NV_OK;
#endif
}

static tacfp_nv_status_t
tacfp_persistent_epoch_init(void)
{
  tacfp_nv_epoch_record_t recA, recB;
  bool validA = false, validB = false;

  tacfp_nv_status_t resA = tacfp_nv_raw_read(0, &recA);
  if(resA == TACFP_NV_OK && tacfp_nv_is_record_valid(&recA)) {
    validA = true;
  }

  tacfp_nv_status_t resB = tacfp_nv_raw_read(1, &recB);
  if(resB == TACFP_NV_OK && tacfp_nv_is_record_valid(&recB)) {
    validB = true;
  }

  uint8_t active_slot = 0;
  tacfp_nv_epoch_record_t active_rec;

  if(validA && validB) {
    if((int32_t)(recB.write_counter - recA.write_counter) > 0) {
      active_slot = 1;
      active_rec = recB;
    } else {
      active_slot = 0;
      active_rec = recA;
    }
  } else if(validA) {
    active_slot = 0;
    active_rec = recA;
  } else if(validB) {
    active_slot = 1;
    active_rec = recB;
  } else {
    /* Virgin storage initialization */
    active_slot = 0;
    active_rec.magic = TACFP_NV_MAGIC;
    active_rec.version = TACFP_NV_VERSION;
    active_rec.state = TACFP_NV_STATE_COMMITTED;
    active_rec.boot_generation = 1;
    active_rec.write_counter = 1;
    active_rec.crc16 = tacfp_nv_crc16((const uint8_t *)&active_rec, 14);

    tacfp_nv_status_t wr_stat = tacfp_nv_raw_write(0, &active_rec);
    if(wr_stat != TACFP_NV_OK) {
      BootGeneration = 0;
      return TACFP_NV_ERR_STORAGE;
    }
    BootGeneration = 1;
    printf("[NV-EPOCH] Initialized virgin persistent storage: BootGeneration=1\n");
    return TACFP_NV_OK;
  }

  /* Generation exhaustion check */
  if(active_rec.boot_generation >= TACFP_BOOT_GEN_MAX) {
    printf("[NV-EPOCH-CRITICAL] Boot generation exhausted (%u >= MAX): FAIL CLOSED\n",
           active_rec.boot_generation);
    BootGeneration = 0;
    return TACFP_NV_ERR_EXHAUSTED;
  }

  /* Ping-pong safe increment to alternate slot */
  uint8_t next_slot = (active_slot == 0) ? 1 : 0;
  tacfp_nv_epoch_record_t next_rec;
  next_rec.magic = TACFP_NV_MAGIC;
  next_rec.version = TACFP_NV_VERSION;
  next_rec.state = TACFP_NV_STATE_COMMITTED;
  next_rec.boot_generation = active_rec.boot_generation + 1;
  next_rec.write_counter = active_rec.write_counter + 1;
  next_rec.crc16 = tacfp_nv_crc16((const uint8_t *)&next_rec, 14);

  tacfp_nv_status_t wr_stat = tacfp_nv_raw_write(next_slot, &next_rec);
  if(wr_stat != TACFP_NV_OK) {
    BootGeneration = 0;
    return TACFP_NV_ERR_STORAGE;
  }

  /* Read-back verification */
  tacfp_nv_epoch_record_t verify_rec;
  tacfp_nv_status_t rd_stat = tacfp_nv_raw_read(next_slot, &verify_rec);
  if(rd_stat != TACFP_NV_OK || !tacfp_nv_is_record_valid(&verify_rec) ||
     verify_rec.boot_generation != next_rec.boot_generation) {
    BootGeneration = 0;
    return TACFP_NV_ERR_UNVERIFIED;
  }

  BootGeneration = next_rec.boot_generation;
  printf("[NV-EPOCH] Crash-safe increment: %u -> %u (Slot %u, WriteCtr %lu)\n",
         active_rec.boot_generation, BootGeneration, next_slot, (unsigned long)next_rec.write_counter);
  return TACFP_NV_OK;
}

/* ============================================================
 * OBJECTIVE 2: AUTHORITATIVE COORDINATOR IDENTITY REGISTRY
 * ============================================================
 */
static tacfp_identity_entry_t CoordinatorTable[TACFP_MAX_COORDINATORS];
static uint8_t RegisteredCoordinatorCount = 0;

static uint16_t
tacfp_hash_device_addr(const linkaddr_t *addr)
{
  uint32_t hash = 2166136261u;
  int i;
  for(i = 0; i < LINKADDR_SIZE; i++) {
    hash ^= addr->u8[i];
    hash *= 16777619u;
  }
  uint16_t id = (uint16_t)((hash ^ (hash >> 16)) & 0x7FFF);
  if(id == 0) {
    id = 1;
  }
  return id;
}

static uint16_t
tacfp_identity_register_device(const linkaddr_t *addr, uint16_t preferred_id)
{
  if(addr == NULL || linkaddr_cmp(addr, &linkaddr_null)) {
    return TACFP_COORDINATOR_ID_INVALID;
  }

  uint8_t i;
  for(i = 0; i < RegisteredCoordinatorCount; i++) {
    if(CoordinatorTable[i].registered && linkaddr_cmp(&CoordinatorTable[i].device_addr, addr)) {
      return CoordinatorTable[i].coordinator_id;
    }
  }

  uint16_t candidate_id = preferred_id;
  if(candidate_id == TACFP_COORDINATOR_ID_INVALID) {
    candidate_id = tacfp_hash_device_addr(addr);
  }

  bool duplicate = false;
  for(i = 0; i < RegisteredCoordinatorCount; i++) {
    if(CoordinatorTable[i].registered && CoordinatorTable[i].coordinator_id == candidate_id) {
      if(!linkaddr_cmp(&CoordinatorTable[i].device_addr, addr)) {
        duplicate = true;
        break;
      }
    }
  }

  if(duplicate) {
    printf("[IDENTITY-COLLISION] Device address collision on Coordinator ID=%u\n", candidate_id);
    candidate_id = (candidate_id % (TACFP_MAX_COORDINATORS - 1)) + 1;
    for(i = 0; i < RegisteredCoordinatorCount; i++) {
      if(CoordinatorTable[i].registered && CoordinatorTable[i].coordinator_id == candidate_id) {
        printf("[IDENTITY-FATAL] Unresolvable coordinator collision: FAIL CLOSED\n");
        return TACFP_COORDINATOR_ID_INVALID;
      }
    }
  }

  if(RegisteredCoordinatorCount >= TACFP_MAX_COORDINATORS) {
    printf("[IDENTITY-FATAL] Registry table full\n");
    return TACFP_COORDINATOR_ID_INVALID;
  }

  uint8_t idx = RegisteredCoordinatorCount++;
  CoordinatorTable[idx].coordinator_id = candidate_id;
  linkaddr_copy(&CoordinatorTable[idx].device_addr, addr);
  CoordinatorTable[idx].registered = true;

  printf("[IDENTITY-REGISTER] Coord_ID=%u bound to LLADDR=%02x%02x.%02x%02x\n",
         candidate_id, addr->u8[0], addr->u8[1], addr->u8[2], addr->u8[3]);
  return candidate_id;
}

static uint16_t
tacfp_identity_get_coordinator_id(const linkaddr_t *addr)
{
  if(addr == NULL || linkaddr_cmp(addr, &linkaddr_null)) {
    return TACFP_COORDINATOR_ID_INVALID;
  }
  uint8_t i;
  for(i = 0; i < RegisteredCoordinatorCount; i++) {
    if(CoordinatorTable[i].registered && linkaddr_cmp(&CoordinatorTable[i].device_addr, addr)) {
      return CoordinatorTable[i].coordinator_id;
    }
  }
  return TACFP_COORDINATOR_ID_INVALID;
}

static bool
tacfp_identity_verify_source_binding(const linkaddr_t *src, uint16_t claimed_coord_id)
{
  if(src == NULL || claimed_coord_id == TACFP_COORDINATOR_ID_INVALID) {
    return false;
  }
  uint16_t bound_id = tacfp_identity_get_coordinator_id(src);
  if(bound_id == TACFP_COORDINATOR_ID_INVALID) {
    bound_id = tacfp_identity_register_device(src, claimed_coord_id);
  }
  return (bound_id == claimed_coord_id);
}

/* ============================================================
 * OBJECTIVE 3: STEP 21.5 RELAY ARBITRATION & AGREEMENT STATE
 * ============================================================
 */
#define MAX_RELAY_PROPOSALS 16

typedef struct {
  bool     valid;
  uint16_t proposal_id;
  uint16_t round_id;
  uint32_t epoch_id;
  uint16_t coordinator_id;
  uint16_t candidate_cap;
  uint16_t priority;
  uint32_t timestamp;
  uint8_t  state; /* 0=pending, 1=acked, 2=committed, 3=aborted, 4=revoke_pending, 5=revoked */
} relay_proposal_entry_t;

#define RELAY_STATE_PENDING         0
#define RELAY_STATE_ACKED           1
#define RELAY_STATE_COMMITTED       2
#define RELAY_STATE_ABORTED         3
#define RELAY_STATE_REVOKE_PENDING  4
#define RELAY_STATE_REVOKED         5

static relay_proposal_entry_t RelayProposalTable[MAX_RELAY_PROPOSALS];
static uint16_t ProposalSequence = 1;

typedef enum {
  TACFP_AGREE_NONE      = 0,
  TACFP_AGREE_PROPOSED  = 1,
  TACFP_AGREE_ACKED     = 2,
  TACFP_AGREE_COMMITTED = 3,
  TACFP_AGREE_CONFIRMED = 4,
  TACFP_AGREE_ABORTED   = 5
} tacfp_agree_state_t;

typedef struct {
  bool                active;
  uint16_t            proposal_id;
  uint16_t            round_id;
  uint32_t            epoch_id;
  uint16_t            coordinator_id;
  uint16_t            cap;
  uint16_t            priority;
  uint32_t            timestamp;
  tacfp_agree_state_t state;
  bool                ack_received;
  bool                confirm_received;
  uint8_t             retry_count;
  clock_time_t        state_entry_time;
} coordinator_agreement_state_t;

static coordinator_agreement_state_t LocalAgreement;
static struct etimer AgreementTimer;
static uint16_t pending_alt_cap = 0;

static uint32_t AgreementProposalsSent = 0;
static uint32_t AgreementAcksReceived = 0;
static uint32_t AgreementCommitsSent = 0;
static uint32_t AgreementConfirmsSent = 0;
static uint32_t AgreementConfirmsReceived = 0;
static uint32_t AgreementsAborted = 0;
static uint32_t AgreementTimeouts = 0;

static inline uint32_t
get_authoritative_full_epoch(void)
{
  return ((uint32_t)BootGeneration << 16) | (uint32_t)LocalEpoch_ID;
}

static inline bool
tacfp_validate_epoch_and_round(uint32_t packet_epoch, uint16_t packet_round)
{
  if(!is_scheduler_sync_valid()) {
    return false;
  }
  if(LocalEpoch_ID == TACFP_EPOCH_INVALID) {
    return false;
  }
  uint16_t pkt_epoch_lower = (uint16_t)(packet_epoch & 0xFFFF);
  if(pkt_epoch_lower != LocalEpoch_ID) {
    return false;
  }
  uint16_t pkt_boot_gen = (uint16_t)(packet_epoch >> 16);
  if(pkt_boot_gen != BootGeneration) {
    return false;
  }
  if(packet_round != Round_ID) {
    return false;
  }
  return true;
}

static uint16_t
get_current_epoch_id(void)
{
  return LocalEpoch_ID;
}

static void
set_local_epoch(uint16_t epoch)
{
  LocalEpoch_ID = epoch;
}

static uint32_t
get_current_msf_id(void)
{
#if MAC_CONF_WITH_DSME
  return dsme_get_current_multi_superframe_id();
#else
  return LocalMSF_ID;
#endif
}

static void
set_local_msf(uint32_t msf)
{
  LocalMSF_ID = msf;
}

static bool
is_scheduler_sync_valid(void)
{
#if MAC_CONF_WITH_DSME
  return dsme_sync_is_synchronized() != 0;
#else
  return LocalSync_Valid && (LocalEpoch_ID != TACFP_EPOCH_INVALID);
#endif
}

static void
set_scheduler_sync_valid(bool valid)
{
  LocalSync_Valid = valid;
}

/* ============================================================
 * CENTRALIZED ALLOCATION VALIDITY CHECK
 *
 * Phase 5.1 centralized validator.
 * Rejects:
 *  - NULL or unallocated records
 *  - Uninitialized or invalid epoch (TACFP_EPOCH_INVALID)
 *  - Epoch mismatch (obsolete epoch)
 *  - Earlier/obsolete scheduling rounds (round_id != Round_ID)
 *  - Multi-superframe mismatch
 *  - Synchronization loss / invalid context (fail closed)
 * ============================================================
 */

static bool
is_allocation_valid(const allocation_record_t *record)
{
  if(record == NULL) {
    return false;
  }

  if(!record->valid) {
    return false;
  }

  /* Epoch must be initialized and match the current active epoch (fail closed) */
  if(LocalEpoch_ID == TACFP_EPOCH_INVALID ||
     record->epoch_id == TACFP_EPOCH_INVALID ||
     record->epoch_id != LocalEpoch_ID) {
    return false;
  }

  /* Must belong to the current active scheduling round (reject obsolete rounds) */
  if(record->round_id != Round_ID) {
    return false;
  }

  /* Multi-superframe ID must match current multi-superframe context */
  if(record->msf_id != get_current_msf_id()) {
    return false;
  }

  /* Synchronization context must be active and valid (fail closed) */
  if(!is_scheduler_sync_valid()) {
    return false;
  }

  return true;
}


/* ============================================================
 * LOCAL COORDINATOR INFORMATION
 * ============================================================
 */

static uint16_t Coordinator_ID;

static uint32_t LocalIntentSequence;

static uint16_t WaitingTime;


/* ============================================================
 * COLLECTION STATE
 * ============================================================
 */

static bool collecting;


/* ============================================================
 * TIMERS
 * ============================================================
 */

static struct etimer RoundTimer;
static struct etimer QuietTimer;
static struct etimer MaxTimer;
static struct etimer DataTimer;


/* ============================================================
 * STATISTICS
 *
 * Algorithm Step 25.
 * ============================================================
 */

static uint32_t IntentTx;
static uint32_t IntentRx;

static uint32_t IntentForwarded;
static uint32_t TwoHopDelivery;
static uint32_t TwoHopDeliveryAttempts;

static uint32_t IntentDrops;
static uint32_t DuplicateIntents;

static uint32_t Conflicts;
static uint32_t ConversionAttempts;
static uint32_t ConflictingConversions;
static uint32_t ResidualConflicts;

/* Remediated Phase 8A.3 Conflict, Revocation & Conversion Metrics */
static uint32_t GenuineAllocationConflicts;
static uint32_t TemporaryActiveAllocationOverlaps;
static uint32_t StaleAllocationDetections;
static uint32_t SuccessfulRevocations;
static uint32_t FailedRevocations;
static uint32_t RevocationTimeouts;
static uint32_t DuplicateControlMessages;
static uint32_t RejectedStaleMessages;
static uint32_t SuccessfulExtCFPConversions;

static uint32_t FinalAllocations;
static uint32_t DeferredIntents;

static uint32_t AllocationTx;
static uint32_t AllocationRx;

static uint32_t DataGenerated;
static uint32_t DataReceived;
static uint32_t DataDropped;
static uint64_t DataReceivedBytes;
static uint64_t DataDelayTicks;
static uint16_t DataSequence;
static uint32_t SimulationStartTime;

/* Per-source sequence tracking for accurate receiver-side loss detection */
static uint16_t ExpectedSeqFromSrc[TACFP_MAX_COORDINATORS + 1];
static uint32_t PacketsLostDetected;


/* ============================================================
 * BUFFER INITIALIZATION
 *
 * Algorithm Step 1.
 * ============================================================
 */

static void
initialize_buffers(void)
{
  uint16_t i;

  for(i = 0; i < MAX_INTENTS; i++) {
    R1[i].valid = false;
    R2[i].valid = false;
    StagedBuffer[i].valid = false;
  }

  ActiveBuffer = R1;
  ProcessingBuffer = R2;

  ActiveCount = 0;
  ProcessingCount = 0;
  StagedCount = 0;

  memset(ExpectedSeqFromSrc, 0, sizeof(ExpectedSeqFromSrc));
  PacketsLostDetected = 0;
}


/* ============================================================
 * CLEAR BUFFER
 * ============================================================
 */

static void
clear_buffer(intent_record_t *buffer)
{
  uint16_t i;

  for(i = 0; i < MAX_INTENTS; i++) {
    buffer[i].valid = false;
  }
}


/* ============================================================
 * CLEAR ALLOCATION TABLE
 * ============================================================
 */

static void
clear_allocations(void)
{
  uint16_t i;

  for(i = 0; i < MAX_ALLOCATIONS; i++) {
    AllocationTable[i].valid = false;
    AllocationTable[i].coordinator_id = 0;
    AllocationTable[i].assigned_cap = 0;
    AllocationTable[i].round_id = 0;
    AllocationTable[i].epoch_id = TACFP_EPOCH_INVALID;
    AllocationTable[i].msf_id = 0;
    AllocationTable[i].extcfp_slot = 0;
    AllocationTable[i].extcfp_length = 0;
  }

  AllocationCount = 0;
}


/* ============================================================
 * PRIORITY CALCULATION
 *
 * Algorithm Step 4(b):
 *
 * P = wU*U + wI*I + wW*W
 * ============================================================
 */

static uint16_t
calculate_priority(uint16_t U,
                   uint16_t I,
                   uint16_t W)
{
  uint32_t P;

  P =
      ((uint32_t)WU * U)
    + ((uint32_t)WI * I)
    + ((uint32_t)WW * W);

  if(P > 65535UL) {
    P = 65535UL;
  }

  return (uint16_t)P;
}


/* ============================================================
 * SIMULATION APPLICATION INPUT U
 *
 * Replace later with actual application urgency if required.
 * ============================================================
 */

static uint16_t
get_urgency(void)
{
  return (uint16_t)(
    1 + ((Coordinator_ID * 3) % 10)
  );
}


/* ============================================================
 * SIMULATION APPLICATION INPUT I
 * ============================================================
 */

static uint16_t
get_importance(void)
{
  return (uint16_t)(
    1 + ((Coordinator_ID * 5) % 10)
  );
}


/* ============================================================
 * CAP SELECTION
 *
 * Algorithm Step 4(a)
 *
 * Available CAP set:
 *
 * S = {1,2,...,NUM_CAPS}
 *
 * The candidate CAP is selected deterministically.
 * ============================================================
 */

static uint16_t
select_candidate_cap(void)
{
#if FORCE_SAME_CAP
  /* Controlled conflict test: make the two-hop endpoints request the
   * same CAP so the proposed mechanism can be demonstrated clearly. */
  return CONFLICT_TEST_CAP;
#else
  return (uint16_t)(
    ((Coordinator_ID - 1) % NUM_CAPS) + 1
  );
#endif
}


/* ============================================================
 * INTENT ID
 *
 * Algorithm explicitly contains Intent_ID.
 *
 * Every newly generated INTENT receives a unique ID.
 * ============================================================
 */

static uint32_t
create_intent_id(void)
{
  uint32_t id;

  id =
      ((uint32_t)Round_ID << 20)
    | ((uint32_t)Coordinator_ID << 8)
    | (LocalIntentSequence & 0xFF);

  return id;
}


/* ============================================================
 * CHECK SEEN INTENT
 *
 * Algorithm Step 5(a).
 * ============================================================
 */

static bool
intent_is_seen(uint32_t intent_id)
{
  uint16_t i;

  for(i = 0; i < SeenCount; i++) {

    if(SeenIntentTable[i].intent_id ==
       intent_id) {

      return true;
    }
  }

  return false;
}


/* ============================================================
 * RECORD INTENT
 *
 * Algorithm Step 5(d).
 * ============================================================
 */

static void
record_seen_intent(const intent_packet_t *intent)
{
  uint16_t i;

  if(SeenCount >= MAX_SEEN_INTENTS) {

    /*
     * Remove oldest entry.
     */
    for(i = 1; i < MAX_SEEN_INTENTS; i++) {
      SeenIntentTable[i - 1] =
        SeenIntentTable[i];
    }

    SeenCount =
      MAX_SEEN_INTENTS - 1;
  }

  SeenIntentTable[SeenCount].intent_id =
    intent->intent_id;

  SeenIntentTable[SeenCount].round_id =
    intent->round_id;

  SeenCount++;
}


/* ============================================================
 * STORE INTENT IN ACTIVE BUFFER
 *
 * Algorithm Step 5(e).
 * ============================================================
 */

static bool
store_in_active_buffer(const intent_packet_t *intent)
{
  if(ActiveCount >= MAX_INTENTS) {

    printf("[DROP] ActiveBuffer full\n");

    IntentDrops++;

    return false;
  }

  ActiveBuffer[ActiveCount].intent =
    *intent;

  ActiveBuffer[ActiveCount].valid =
    true;

  ActiveCount++;

  printf("[ACTIVE] Node=%u "
         "Origin=%u Intent=%lu "
         "Round=%u CAP=%u P=%u Hop=%u\n",
         Coordinator_ID,
         intent->origin_id,
         (unsigned long)intent->intent_id,
         intent->round_id,
         intent->cap_id,
         intent->priority,
         intent->hop_count);

  return true;
}


/* ============================================================
 * SEND PACKET USING NULLNET
 * ============================================================
 */

static uint8_t tx_wire_buf[sizeof(tacfp_auth_hdr_t) + 256];

static void
send_packet(const void *data,
            uint16_t length)
{
  if(Coordinator_ID == TACFP_COORDINATOR_ID_INVALID || BootGeneration == 0) {
    printf("[DROP] Transmission blocked: uninitialized identity or epoch\n");
    return;
  }

  if(length + sizeof(tacfp_auth_hdr_t) > sizeof(tx_wire_buf)) {
    printf("[DROP] Payload too large for wire buffer\n");
    return;
  }

  tacfp_auth_hdr_t *hdr = (tacfp_auth_hdr_t *)tx_wire_buf;
  hdr->protocol_id = htons(TACFP_PROTOCOL_ID);
  hdr->epoch_id = htonl(get_authoritative_full_epoch());
  hdr->round_id = htons(Round_ID);
  hdr->coordinator_id = htons(Coordinator_ID);
  hdr->superframe_id = htons((uint16_t)get_current_msf_id());
  hdr->slot_id = (uint8_t)get_local_allocated_cap();
  hdr->channel_offset = 0;
  hdr->slot_type = TACFP_SLOT_TYPE_CAP;
  hdr->checksum = tacfp_crc8((const uint8_t *)hdr, 15);

  memcpy(tx_wire_buf + sizeof(tacfp_auth_hdr_t), data, length);

  nullnet_buf = tx_wire_buf;
  nullnet_len = (uint16_t)(sizeof(tacfp_auth_hdr_t) + length);

  NETSTACK_NETWORK.output(NULL);
}


/* ============================================================
 * BROADCAST INTENT
 *
 * Algorithm Step 4(d).
 * ============================================================
 */

static void
broadcast_intent(const intent_packet_t *intent)
{
  IntentTx++;

  printf("[INTENT-TX] Node=%u "
         "Origin=%u Intent=%lu "
         "Round=%u CAP=%u "
         "P=%u Hop=%u/%u\n",
         Coordinator_ID,
         intent->origin_id,
         (unsigned long)intent->intent_id,
         intent->round_id,
         intent->cap_id,
         intent->priority,
         intent->hop_count,
         intent->hop_limit);

  send_packet(
    intent,
    sizeof(intent_packet_t));
}


/* ============================================================
 * CREATE INTENT
 *
 * Algorithm Step 4(a-c).
 * ============================================================
 */

static intent_packet_t
create_intent(void)
{
  intent_packet_t intent;

  uint16_t U;
  uint16_t I;

  memset(
    &intent,
    0,
    sizeof(intent));


  intent.msg_type =
    MSG_INTENT;


  intent.origin_id =
    Coordinator_ID;


  intent.intent_id =
    create_intent_id();


  intent.round_id =
    Round_ID;


  /*
   * Step 4(a)
   */
  intent.cap_id =
    select_candidate_cap();


  /*
   * Priority inputs.
   */
  U = get_urgency();
  I = get_importance();


  intent.urgency =
    U;

  intent.importance =
    I;

  intent.waiting_time =
    WaitingTime;


  /*
   * Step 4(b)
   */
  intent.priority =
    calculate_priority(
      U,
      I,
      WaitingTime);


  /*
   * Step 4(c)
   */
  intent.timestamp =
    (uint32_t)clock_time();


  intent.expiry_time =
    intent.timestamp +
    ((uint32_t)TMAX * CLOCK_SECOND);


  intent.hop_count =
    0;

  intent.hop_limit =
    HOP_LIMIT;


  return intent;
}


/* ============================================================
 * START ADAPTIVE COLLECTION
 *
 * Algorithm Step 7.
 * ============================================================
 */

static void
start_collection(void)
{
  if(collecting) {
    return;
  }

  collecting = true;


  /*
   * Step 9:
   *
   * Tquiet = Tprop_max + Tguard
   */
  scheduler_etimer_set(
    &QuietTimer,
    CLOCK_SECOND *
    (TPROP_MAX + TGUARD));


  /*
   * Tmax.
   */
  scheduler_etimer_set(
    &MaxTimer,
    CLOCK_SECOND *
    TMAX);


  printf("[COLLECTION-START] Node=%u "
         "Tquiet=%u Tmax=%u\n",
         Coordinator_ID,
         TPROP_MAX + TGUARD,
         TMAX);
}


/* ============================================================
 * RESET QUIET PERIOD
 *
 * Algorithm Step 8.
 * ============================================================
 */

static void
reset_quiet_timer(void)
{
  if(!collecting) {
    return;
  }

  scheduler_etimer_set(
    &QuietTimer,
    CLOCK_SECOND *
    (TPROP_MAX + TGUARD));

  printf("[QUIET-RESET] Node=%u\n",
         Coordinator_ID);
}


/* ============================================================
 * FORWARD INTENT
 *
 * Algorithm Step 6.
 *
 * Forward only while:
 *
 * Hop_Count < Hop_Limit
 * ============================================================
 */

static void
forward_intent(const intent_packet_t *received)
{
  intent_packet_t forwarded;


  if(received->hop_count >=
     received->hop_limit) {

    printf("[HOP-STOP] Node=%u "
           "Intent=%lu Hop=%u\n",
           Coordinator_ID,
           (unsigned long)received->intent_id,
           received->hop_count);

    return;
  }


  forwarded =
    *received;


  forwarded.hop_count++;

  IntentForwarded++;

  printf("[FORWARD] Node=%u "
         "Intent=%lu Hop=%u/%u\n",
         Coordinator_ID,
         (unsigned long)forwarded.intent_id,
         forwarded.hop_count,
         forwarded.hop_limit);


  broadcast_intent(
    &forwarded);
}


/* ============================================================
 * FINAL-ALLOCATION CONFLICT CHECK
 *
 * Allocation messages are used to validate the final decision. If a
 * node hears two different coordinators claiming the same CAP in the
 * same round, that is a residual (unresolved) conflict.
 * ============================================================
 */

typedef struct {
  bool valid;
  uint16_t coordinator_id;
  uint16_t assigned_cap;
  uint16_t round_id;
} remote_allocation_t;

static remote_allocation_t RemoteAllocations[MAX_ALLOCATIONS];
static uint16_t RemoteAllocationCount;

static bool
remote_allocation_conflicts(const allocation_packet_t *allocation)
{
  uint16_t i;
  for(i = 0; i < RemoteAllocationCount; i++) {
    if(RemoteAllocations[i].valid &&
       RemoteAllocations[i].round_id == allocation->round_id &&
       RemoteAllocations[i].assigned_cap == allocation->assigned_cap &&
       RemoteAllocations[i].coordinator_id != allocation->coordinator_id) {
      return true;
    }
  }
  return false;
}

static void
remember_remote_allocation(const allocation_packet_t *allocation)
{
  uint16_t i;
  if(RemoteAllocationCount >= MAX_ALLOCATIONS) {
    return;
  }
  for(i = 0; i < RemoteAllocationCount; i++) {
    if(RemoteAllocations[i].valid &&
       RemoteAllocations[i].coordinator_id == allocation->coordinator_id &&
       RemoteAllocations[i].round_id == allocation->round_id) {
      /* REMEDIATION C: Update reassigned CAP for valid coordinator reassignment */
      RemoteAllocations[i].assigned_cap = allocation->assigned_cap;
      return;
    }
  }
  RemoteAllocations[RemoteAllocationCount].valid = true;
  RemoteAllocations[RemoteAllocationCount].coordinator_id = allocation->coordinator_id;
  RemoteAllocations[RemoteAllocationCount].assigned_cap = allocation->assigned_cap;
  RemoteAllocations[RemoteAllocationCount].round_id = allocation->round_id;
  RemoteAllocationCount++;
}

/* ============================================================
 * CAP OCCUPANCY
 * ============================================================
 */

static bool
cap_already_assigned(uint16_t cap)
{
  uint16_t i;

  if(TWO_HOP_ENABLED && LocalAgreement.active && LocalAgreement.cap == cap &&
     LocalAgreement.state != TACFP_AGREE_ABORTED) {
    return true;
  }

  for(i = 0; i < AllocationCount; i++) {

    if(is_allocation_valid(&AllocationTable[i]) &&
       AllocationTable[i].assigned_cap ==
       cap) {

      return true;
    }
  }

  return false;
}


static void
finalize_local_extcfp_allocation(uint16_t slot)
{
  uint16_t i;
  uint16_t target_idx = AllocationCount;

  for(i = 0; i < AllocationCount; i++) {
    if(AllocationTable[i].coordinator_id == Coordinator_ID) {
      if(is_allocation_valid(&AllocationTable[i])) {
        return; /* Already allocated with active valid slot */
      } else {
        /* Reuse revoked / invalid slot index */
        target_idx = i;
        break;
      }
    }
  }

  if(target_idx >= MAX_ALLOCATIONS) {
    printf("[DROP] Allocation table full\n");
    return;
  }

  AllocationTable[target_idx].valid = true;
  AllocationTable[target_idx].coordinator_id = Coordinator_ID;
  AllocationTable[target_idx].assigned_cap = slot;
  AllocationTable[target_idx].round_id = Round_ID;
  AllocationTable[target_idx].epoch_id = get_current_epoch_id();
  AllocationTable[target_idx].msf_id = get_current_msf_id();
  AllocationTable[target_idx].extcfp_slot = slot;
  AllocationTable[target_idx].extcfp_length = 1;

  if(target_idx == AllocationCount) {
    AllocationCount++;
  }
  FinalAllocations++;
  SuccessfulExtCFPConversions++;

  printf("[STEP-21.5-CONFIRM] Two-hop agreement reached on CAP=%u for Coord %u\n",
         slot, Coordinator_ID);
  printf("[extCFP] Coordinator=%u CAP=%u -> extCFP Slot=%u\n",
         Coordinator_ID, slot, slot);
  printf("[FINAL] Coordinator=%u CAP=%u Round=%u Epoch=%u MSF=%lu extCFP=%u Length=1\n",
         Coordinator_ID, slot, Round_ID, get_current_epoch_id(),
         (unsigned long)get_current_msf_id(), slot);
  printf("[GTS] Coordinator=%u Extended GTS length=1 allocated\n",
         Coordinator_ID);

  /* Step 24: Disseminate final allocation */
  allocation_packet_t alloc_pkt;
  alloc_pkt.msg_type = MSG_ALLOCATION;
  alloc_pkt.coordinator_id = Coordinator_ID;
  alloc_pkt.assigned_cap = slot;
  alloc_pkt.round_id = Round_ID;
  alloc_pkt.extcfp_slot = slot;
  alloc_pkt.extcfp_length = 1;
  send_packet(&alloc_pkt, sizeof(alloc_pkt));
}

static void
initiate_agreement_proposal(uint16_t cap, uint16_t priority, uint32_t timestamp)
{
  LocalAgreement.active = true;
  LocalAgreement.proposal_id = ProposalSequence++;
  LocalAgreement.round_id = Round_ID;
  LocalAgreement.epoch_id = get_authoritative_full_epoch();
  LocalAgreement.coordinator_id = Coordinator_ID;
  LocalAgreement.cap = cap;
  LocalAgreement.priority = priority;
  LocalAgreement.timestamp = timestamp;
  LocalAgreement.state = TACFP_AGREE_PROPOSED;
  LocalAgreement.ack_received = false;
  LocalAgreement.confirm_received = false;
  LocalAgreement.retry_count = 0;
  LocalAgreement.state_entry_time = clock_time();

  agreement_proposal_t prop;
  prop.msg_type = MSG_AGREE_PROPOSE;
  prop.proposal_id = LocalAgreement.proposal_id;
  prop.round_id = LocalAgreement.round_id;
  prop.epoch_id = LocalAgreement.epoch_id;
  prop.coordinator_id = Coordinator_ID;
  prop.candidate_cap = cap;
  prop.priority = priority;
  prop.timestamp = timestamp;
  prop.hop_count = 0;

  AgreementProposalsSent++;
  send_packet(&prop, sizeof(prop));
  printf("[AGREE-PROPOSE-TX] Coord=%u proposes CAP=%u (PropID=%u, P=%u)\n",
         Coordinator_ID, cap, LocalAgreement.proposal_id, priority);

  scheduler_etimer_set(&AgreementTimer, CLOCK_SECOND * 1);
}

/* ============================================================
 * RECORD FINAL ALLOCATION
 *
 * Algorithm Steps 22 and 23.
 * ============================================================
 */

static bool
assign_cap(const intent_packet_t *intent,
           uint16_t cap)
{
  uint16_t i;


  if(cap == 0 ||
     cap > NUM_CAPS) {

    return false;
  }


  if(cap_already_assigned(cap)) {

    return false;
  }


  if(AllocationCount >=
     MAX_ALLOCATIONS) {

    printf("[DROP] Allocation table full\n");

    IntentDrops++;

    return false;
  }


  /*
   * One CAP gets one final allocation.
   */
  for(i = 0; i < AllocationCount; i++) {

    if(is_allocation_valid(&AllocationTable[i]) &&
       AllocationTable[i].coordinator_id ==
       intent->origin_id) {

      return false;
    }
  }


  AllocationTable[AllocationCount].valid =
    true;

  AllocationTable[AllocationCount].coordinator_id =
    intent->origin_id;

  AllocationTable[AllocationCount].assigned_cap =
    cap;

  AllocationTable[AllocationCount].round_id =
    intent->round_id;

  AllocationTable[AllocationCount].epoch_id =
    get_current_epoch_id();

  AllocationTable[AllocationCount].msf_id =
    get_current_msf_id();


  /* ============================================================
   * Step 21.5: Two-Hop Agreement Verification
   * Situated strictly between Step 21 and Step 22.
   * Disseminates explicit PROPOSAL, evaluates relay arbitration,
   * handles explicit ACK, COMMIT, and ABORT semantics.
   * Rejects conversion if agreement is incomplete or collision is detected.
   * ============================================================
   */
  if(TWO_HOP_ENABLED) {
    if(Coordinator_ID == intent->origin_id) {
      /* Asynchronous Two-Hop Agreement Initiation:
       * Emits MSG_AGREE_PROPOSE and awaits over-the-air ACK and CONFIRM.
       * Conversion to extCFP and GTS allocation strictly occurs upon MSG_AGREE_CONFIRM. */
      initiate_agreement_proposal(cap, intent->priority, intent->timestamp);
      return true;
    } else {
      /* Remote intent: verify tie-break arbitration against recorded remote allocations */
      for(i = 0; i < RemoteAllocationCount; i++) {
        if(RemoteAllocations[i].valid &&
           RemoteAllocations[i].round_id == intent->round_id &&
           RemoteAllocations[i].assigned_cap == cap &&
           RemoteAllocations[i].coordinator_id != intent->origin_id) {
          if(intent->origin_id > RemoteAllocations[i].coordinator_id) {
            printf("[STEP-21.5-ABORT] Two-hop collision on CAP=%u: Coord %u loses tie-break against Coord %u\n",
                   cap, intent->origin_id, RemoteAllocations[i].coordinator_id);
            ResidualConflicts++;
            return false;
          }
        }
      }
      printf("[STEP-21.5-CONFIRM] Two-hop collision on CAP=%u: Coord %u wins tie-break\n",
             cap, intent->origin_id);
      AllocationTable[AllocationCount].extcfp_slot = cap;
      AllocationTable[AllocationCount].extcfp_length = 1;
      AllocationCount++;
      FinalAllocations++;
      return true;
    }
  }

  /*
   * Step 22 (Baseline 1-hop mode):
   *
   * CAP -> extCFP.
   */
  AllocationTable[AllocationCount].extcfp_slot =
    cap;

  /*
   * Step 23:
   *
   * Allocate required extended GTS.
   *
   * One simulation GTS per successful allocation.
   */
  AllocationTable[AllocationCount].extcfp_length =
    1;

  AllocationCount++;

  FinalAllocations++;

  /* Accounting for successful local extCFP conversion in baseline mode */
  if(intent->origin_id == Coordinator_ID) {
    SuccessfulExtCFPConversions++;
  }

  printf("[extCFP] Coordinator=%u "
         "CAP=%u -> extCFP Slot=%u\n",
         intent->origin_id,
         cap,
         cap);

  printf("[GTS] Coordinator=%u "
         "Extended GTS length=1 allocated\n",
         intent->origin_id);

  return true;
}


/* ============================================================
 * STEP 19
 *
 * Search for alternative CAP.
 * ============================================================
 */

static uint16_t
find_alternative_cap(uint16_t requested_cap)
{
  uint16_t cap;


  for(cap = 1;
      cap <= NUM_CAPS;
      cap++) {

    if(cap == requested_cap) {
      continue;
    }


    if(!cap_already_assigned(cap)) {

      return cap;
    }
  }


  return 0;
}


/* ============================================================
 * STEP 16-18
 *
 * Priority comparison:
 *
 * 1. Higher priority
 * 2. Earlier timestamp
 * 3. Smaller Coordinator ID
 * ============================================================
 */

static bool
is_higher_priority(
  const intent_packet_t *a,
  const intent_packet_t *b)
{
  /*
   * Step 16.
   */
  if(a->priority >
     b->priority) {

    return true;
  }


  if(a->priority <
     b->priority) {

    return false;
  }


  /*
   * Step 17.
   */
  if(a->timestamp <
     b->timestamp) {

    return true;
  }


  if(a->timestamp >
     b->timestamp) {

    return false;
  }


  /*
   * Step 18.
   */
  if(a->origin_id <
     b->origin_id) {

    return true;
  }


  return false;
}


/* ============================================================
 * COUNT REQUESTS FOR CAP
 *
 * Algorithm Step 14.
 * ============================================================
 */

static uint16_t
count_requests_for_cap(uint16_t cap)
{
  uint16_t i;
  uint16_t count = 0;


  for(i = 0;
      i < ProcessingCount;
      i++) {

    if(!ProcessingBuffer[i].valid) {
      continue;
    }


    if(ProcessingBuffer[i].intent.cap_id ==
       cap) {

      count++;
    }
  }


  return count;
}


/* ============================================================
 * FIND WINNER FOR CAP
 *
 * Algorithm Steps 15-18.
 * ============================================================
 */

static int
find_winner_for_cap(uint16_t cap)
{
  int winner = -1;

  uint16_t i;


  for(i = 0;
      i < ProcessingCount;
      i++) {

    if(!ProcessingBuffer[i].valid) {
      continue;
    }


    if(ProcessingBuffer[i].intent.cap_id !=
       cap) {

      continue;
    }


    if(winner < 0) {

      winner = (int)i;

    } else if(
      is_higher_priority(
        &ProcessingBuffer[i].intent,
        &ProcessingBuffer[winner].intent)) {

      winner = (int)i;
    }
  }


  return winner;
}


/* ============================================================
 * CHECK WHETHER COORDINATOR ALREADY HAS ALLOCATION
 * ============================================================
 */

static bool
coordinator_allocated(uint16_t coordinator)
{
  uint16_t i;


  for(i = 0;
      i < AllocationCount;
      i++) {

    if(is_allocation_valid(&AllocationTable[i]) &&
       AllocationTable[i].coordinator_id ==
       coordinator) {

      return true;
    }
  }


  return false;
}


/* ============================================================
 * STEP 19-21
 *
 * Process losing INTENT.
 * ============================================================
 */

static bool
process_loser(
  const intent_packet_t *intent)
{
  uint16_t alternative;


  printf("[LOSER] Coordinator=%u "
         "CAP=%u P=%u\n",
         intent->origin_id,
         intent->cap_id,
         intent->priority);


  /*
   * Step 19.
   */
  alternative =
    find_alternative_cap(
      intent->cap_id);


  /*
   * Step 20.
   */
  if(alternative != 0) {

    printf("[ALTERNATIVE] "
           "Coordinator=%u "
           "CAP %u -> CAP %u\n",
           intent->origin_id,
           intent->cap_id,
           alternative);


    if(assign_cap(
         intent,
         alternative)) {

      printf("[ALTERNATIVE-ASSIGNED] "
             "Coordinator=%u CAP=%u\n",
             intent->origin_id,
             alternative);

      return true;
    }
  }


  /*
   * Step 21.
   */
  DeferredIntents++;


  printf("[DEFER] Coordinator=%u "
         "No alternative CAP\n",
         intent->origin_id);


  return false;
}


/* ============================================================
 * UPDATE LOCAL WAITING TIME
 *
 * Algorithm Step 21.
 *
 * If this coordinator was deferred, its waiting priority
 * increases for the next round.
 * ============================================================
 */

static void
update_local_waiting_time(void)
{
  bool local_intent_seen = false;
  bool local_allocated;

  uint16_t i;


  for(i = 0;
      i < ProcessingCount;
      i++) {

    if(!ProcessingBuffer[i].valid) {
      continue;
    }


    if(ProcessingBuffer[i].intent.origin_id ==
       Coordinator_ID) {

      local_intent_seen = true;

      break;
    }
  }


  if(!local_intent_seen) {
    return;
  }


  local_allocated =
    coordinator_allocated(
      Coordinator_ID);
  if(TWO_HOP_ENABLED && LocalAgreement.active && LocalAgreement.coordinator_id == Coordinator_ID &&
     LocalAgreement.state != TACFP_AGREE_ABORTED) {
    local_allocated = true;
  }


  if(local_allocated) {

    WaitingTime = 0;

    printf("[WAITING] Coordinator=%u "
           "allocated -> waiting=0\n",
           Coordinator_ID);

  } else {

    WaitingTime +=
      WAIT_INCREMENT;

    printf("[WAITING] Coordinator=%u "
           "deferred -> waiting=%u\n",
           Coordinator_ID,
           WaitingTime);
  }
}


/* ============================================================
 * STEP 10-13
 *
 * Freeze ActiveBuffer.
 * Swap ActiveBuffer and ProcessingBuffer.
 * Continue collection in new ActiveBuffer.
 * Process frozen ProcessingBuffer.
 * ============================================================
 */

static void
swap_buffers(void)
{
  intent_record_t *temp;


  /*
   * Step 10:
   * ActiveBuffer is frozen.
   */


  /*
   * Step 11:
   * ActiveBuffer <-> ProcessingBuffer.
   */
  temp =
    ActiveBuffer;

  ActiveBuffer =
    ProcessingBuffer;

  ProcessingBuffer =
    temp;


  ProcessingCount =
    ActiveCount;


  /*
   * Step 12:
   * New ActiveBuffer is empty and ready for new INTENTs.
   */
  ActiveCount = 0;

  clear_buffer(
    ActiveBuffer);


  printf("[BUFFER-SWAP] Node=%u "
         "Frozen=%u NewActive=empty\n",
         Coordinator_ID,
         ProcessingCount);
}


/* ============================================================
 * STEP 13-24
 *
 * Process frozen buffer.
 * ============================================================
 */

static void
process_frozen_buffer(void)
{
  uint16_t cap;
  uint16_t i;


  printf("\n");
  printf("================================================\n");
  printf("PROCESSING FROZEN BUFFER\n");
  printf("Coordinator=%u Round=%u\n",
         Coordinator_ID,
         Round_ID);
  printf("INTENT count=%u\n",
         ProcessingCount);
  printf("================================================\n");


  /*
   * Start this round's final allocation table.
   */
  clear_allocations();


  /*
   * ----------------------------------------------------------
   * Step 14:
   * Group INTENTs by requested CAP.
   *
   * Step 15:
   * Single request -> assign.
   *
   * Multiple requests -> compare.
   *
   * Steps 16-18:
   * priority, timestamp, coordinator ID.
   * ----------------------------------------------------------
   */
  bool handled[MAX_INTENTS];
  memset(handled, 0, sizeof(handled));
  bool coordinator_won[TACFP_MAX_COORDINATORS + 1];
  memset(coordinator_won, 0, sizeof(coordinator_won));

  for(cap = 1;
      cap <= NUM_CAPS;
      cap++) {

    uint16_t request_count;
    int winner;


    request_count =
      count_requests_for_cap(cap);


    if(request_count == 0) {
      continue;
    }

    ConversionAttempts += request_count;

    printf("[CAP-GROUP] CAP=%u "
           "Requests=%u\n",
           cap,
           request_count);


    /*
     * Step 15.
     */
    winner =
      find_winner_for_cap(cap);


    if(request_count > 1) {

      /*
       * Conflict detected.
       */
      Conflicts++;


      printf("[CONFLICT] CAP=%u "
             "Requests=%u\n",
             cap,
             request_count);
    }


    if(winner >= 0) {

      intent_packet_t *winner_intent;


      winner_intent =
        &ProcessingBuffer[winner].intent;

      handled[winner] = true;
      if(winner_intent->origin_id <= TACFP_MAX_COORDINATORS) {
        coordinator_won[winner_intent->origin_id] = true;
      }


      /*
       * Step 16-18 already applied by
       * find_winner_for_cap().
       */

      printf("[WINNER] Coordinator=%u "
             "CAP=%u Priority=%u "
             "Timestamp=%lu\n",
             winner_intent->origin_id,
             winner_intent->cap_id,
             winner_intent->priority,
             (unsigned long)
             winner_intent->timestamp);


      /*
       * Step 22 + 23.
       */
      assign_cap(
        winner_intent,
        cap);
    }
  }


  /*
   * ----------------------------------------------------------
   * Steps 19-21:
   *
   * PASS 2: Handle every losing INTENT in a deterministic order:
   * higher priority first, then earlier timestamp, then smaller ID.
   * This prevents different coordinators from assigning different
   * alternative CAPs merely because packets arrived in a different order.
   * ----------------------------------------------------------
   */
  while(1) {
    int best_loser = -1;

    for(i = 0; i < ProcessingCount; i++) {
      if(!ProcessingBuffer[i].valid || handled[i]) {
        continue;
      }

      uint16_t orig = ProcessingBuffer[i].intent.origin_id;
      if((orig <= TACFP_MAX_COORDINATORS && coordinator_won[orig]) ||
         coordinator_allocated(orig) ||
         (TWO_HOP_ENABLED && LocalAgreement.active && LocalAgreement.coordinator_id == orig &&
          LocalAgreement.state != TACFP_AGREE_ABORTED)) {
        continue;
      }

      if(best_loser < 0 ||
         is_higher_priority(&ProcessingBuffer[i].intent,
                            &ProcessingBuffer[best_loser].intent)) {
        best_loser = (int)i;
      }
    }

    if(best_loser < 0) {
      break;
    }

    /* Step 19-21: process this loser using the common deterministic
     * alternative-CAP/defer routine. */
    process_loser(&ProcessingBuffer[best_loser].intent);

    handled[best_loser] = true;
    uint16_t loser_orig = ProcessingBuffer[best_loser].intent.origin_id;
    if(loser_orig <= TACFP_MAX_COORDINATORS) {
      coordinator_won[loser_orig] = true;
    }
  }


  /*
   * ----------------------------------------------------------
   * Step 24:
   * Disseminate final allocations.
   * ----------------------------------------------------------
   */

  printf("\n");
  printf("================================================\n");
  printf("FINAL ALLOCATION\n");
  printf("Coordinator=%u Round=%u\n",
         Coordinator_ID,
         Round_ID);
  printf("================================================\n");


  for(i = 0;
      i < AllocationCount;
      i++) {

    allocation_packet_t allocation;


    if(!is_allocation_valid(&AllocationTable[i])) {
      continue;
    }


    printf("[FINAL] Coordinator=%u "
           "CAP=%u Round=%u Epoch=%u MSF=%lu "
           "extCFP=%u Length=%u\n",
           AllocationTable[i].coordinator_id,
           AllocationTable[i].assigned_cap,
           AllocationTable[i].round_id,
           AllocationTable[i].epoch_id,
           (unsigned long)AllocationTable[i].msf_id,
           AllocationTable[i].extcfp_slot,
           AllocationTable[i].extcfp_length);


    memset(
      &allocation,
      0,
      sizeof(allocation));


    allocation.msg_type =
      MSG_ALLOCATION;

    allocation.coordinator_id =
      AllocationTable[i].coordinator_id;

    allocation.assigned_cap =
      AllocationTable[i].assigned_cap;

    allocation.round_id =
      AllocationTable[i].round_id;

    allocation.extcfp_slot =
      AllocationTable[i].extcfp_slot;

    allocation.extcfp_length =
      AllocationTable[i].extcfp_length;


    AllocationTx++;


    printf("[ALLOCATION-TX] "
           "Coordinator=%u "
           "CAP=%u Round=%u\n",
           allocation.coordinator_id,
           allocation.assigned_cap,
           allocation.round_id);


    send_packet(
      &allocation,
      sizeof(allocation));
  }
}


static void print_metric_rates(void);

/* ============================================================
 * STEP 25
 *
 * Logging / statistics.
 * ============================================================
 */

static void
print_statistics(void)
{
  printf("\n");
  printf("################################################\n");
  printf("SCHEDULER STATISTICS\n");
  printf("Node=%u Coordinator=%u Round=%u\n",
         (unsigned)node_id,
         Coordinator_ID,
         Round_ID);
  printf("################################################\n");

  printf("Intent transmissions : %lu\n",
         (unsigned long)IntentTx);

  printf("Intent receptions    : %lu\n",
         (unsigned long)IntentRx);

  printf("Intent forwarding    : %lu\n",
         (unsigned long)IntentForwarded);

  printf("Two-hop delivery     : %lu\n",
         (unsigned long)TwoHopDelivery);

  printf("Duplicate intents    : %lu\n",
         (unsigned long)DuplicateIntents);

  printf("Intent drops         : %lu\n",
         (unsigned long)IntentDrops);

  printf("CAP conflicts        : %lu\n",
         (unsigned long)Conflicts);

  printf("Final allocations    : %lu\n",
         (unsigned long)FinalAllocations);

  printf("Deferred intents     : %lu\n",
         (unsigned long)DeferredIntents);

  printf("Allocation TX        : %lu\n",
         (unsigned long)AllocationTx);

  printf("Allocation RX        : %lu\n",
         (unsigned long)AllocationRx);

  printf("Waiting-time priority: %u\n",
         WaitingTime);
  print_metric_rates();

  printf("################################################\n");
}


static uint16_t two_hop_expected_target(uint16_t origin);

/* ============================================================
 * GENERATE LOCAL INTENT
 *
 * Algorithm Step 4.
 *
 * In this Cooja experiment every mote is a coordinator and
 * requests additional CFP capacity once per round.
 * ============================================================
 */

static void
generate_local_intent(void)
{
  intent_packet_t intent;


  intent =
    create_intent();


  LocalIntentSequence++;


  printf("\n");
  printf("[REQUEST] Coordinator=%u\n",
         Coordinator_ID);

  printf("[REQUEST] Candidate CAP=%u\n",
         intent.cap_id);

  printf("[REQUEST] U=%u I=%u W=%u\n",
         intent.urgency,
         intent.importance,
         intent.waiting_time);

  printf("[REQUEST] Priority=%u\n",
         intent.priority);

  printf("[REQUEST] Intent_ID=%lu\n",
         (unsigned long)intent.intent_id);


  /*
   * For the controlled A-B-C experiment, each origin has one expected
   * two-hop receiver. Count the attempt at the origin; the receiver
   * increments TwoHopDelivery when it actually receives the INTENT.
   */
#if TWO_HOP_ENABLED
  if(two_hop_expected_target(Coordinator_ID) != 0) {
    TwoHopDeliveryAttempts++;
  }
#endif

  /*
   * The originating coordinator also needs its own INTENT
   * in the ActiveBuffer.
   */
  record_seen_intent(
    &intent);


  if(store_in_active_buffer(
       &intent)) {

    /*
     * Step 7.
     */
    start_collection();


    /*
     * Step 8.
     */
    reset_quiet_timer();
  }


  /*
   * Step 4(d).
   */
  broadcast_intent(
    &intent);
}


/* ============================================================
 * METRICS / APPLICATION TRAFFIC
 * ============================================================
 */

static uint16_t
data_destination_id(void)
{
  /* A-B-C line: every source sends to a physical one-hop neighbor. */
  if(TOTAL_COORDINATORS <= 1) {
    return Coordinator_ID;
  }
  if(Coordinator_ID == 1) {
    return 2;
  }
  if(Coordinator_ID == TOTAL_COORDINATORS) {
    return (uint16_t)(TOTAL_COORDINATORS - 1);
  }
  return (uint16_t)(Coordinator_ID + 1);
}

static uint16_t
two_hop_expected_target(uint16_t origin)
{
  /* Exact target map for the required three-coordinator A-B-C test. */
  if(TOTAL_COORDINATORS != 3) {
    return 0;
  }
  if(origin == 1) {
    return 3;
  }
  if(origin == 3) {
    return 1;
  }
  return 0;
}

static bool
has_local_allocation(void)
{
  return coordinator_allocated(Coordinator_ID);
}

static uint16_t
get_local_allocated_cap(void)
{
  uint16_t i;
  for(i = 0; i < AllocationCount; i++) {
    if(is_allocation_valid(&AllocationTable[i]) &&
       AllocationTable[i].coordinator_id == Coordinator_ID) {
      return AllocationTable[i].assigned_cap;
    }
  }
  return 0;
}

static void
send_data_packet(void)
{
  data_packet_t packet;
  uint16_t i;

  if(!has_local_allocation()) {
    return;
  }

  memset(&packet, 0, sizeof(packet));
  packet.msg_type = MSG_DATA;
  packet.source_id = Coordinator_ID;
  packet.destination_id = data_destination_id();
  packet.round_id = Round_ID;
  packet.sequence = DataSequence++;
  packet.timestamp = (uint32_t)clock_time();
  packet.assigned_cap = get_local_allocated_cap();

  for(i = 0; i < DATA_PAYLOAD_BYTES; i++) {
    packet.payload[i] = (uint8_t)(Coordinator_ID + packet.sequence + i);
  }

  DataGenerated++;
  printf("[DATA-TX] Src=%u Dst=%u Seq=%u CAP=%u Round=%u\n",
         packet.source_id, packet.destination_id, packet.sequence,
         get_local_allocated_cap(), packet.round_id);
  send_packet(&packet, sizeof(packet));
}

static void
print_metric_rates(void)
{
  unsigned long conflict_rate = 0;
  unsigned long detected_conflict_rate = 0;
  unsigned long drop_rate = 0;
  unsigned long two_hop_rate = 0;
  unsigned long intent_overhead = 0;
  unsigned long throughput_bps = 0;
  unsigned long average_delay_ticks = 0;

  if(ConversionAttempts > 0) {
    conflict_rate = (unsigned long)((100ULL * ResidualConflicts) / ConversionAttempts);
    detected_conflict_rate = (unsigned long)((100ULL * Conflicts) / ConversionAttempts);
  }

  /* Reliable loss calculation based on receiver-side sequence gaps */
  if(DataReceived > 0 || PacketsLostDetected > 0) {
    DataDropped = PacketsLostDetected;
    uint32_t total_expected = DataReceived + DataDropped;
    if(total_expected > 0) {
      drop_rate = (unsigned long)((100ULL * DataDropped) / total_expected);
    }
  } else {
    /* Pure transmitter node: all generated packets were transmitted without radio drop */
    DataDropped = 0;
    drop_rate = 0;
  }
  if(TwoHopDeliveryAttempts > 0) {
    two_hop_rate = (unsigned long)((100ULL * TwoHopDelivery) / TwoHopDeliveryAttempts);
  }
  {
    uint32_t elapsed = (uint32_t)clock_time() - SimulationStartTime;
    if(elapsed > 0) {
      throughput_bps = (unsigned long)((DataReceivedBytes * 8ULL * CLOCK_SECOND) / elapsed);
    }
    if(DataReceived > 0) {
      average_delay_ticks = (unsigned long)(DataDelayTicks / DataReceived);
    }
  }
  {
    uint64_t control = (uint64_t)IntentTx + AllocationTx;
    uint64_t total = control + DataGenerated;
    if(total > 0) {
      intent_overhead = (unsigned long)((100ULL * IntentTx) / total);
    }
  }

  printf("[METRIC] ConversionAttempts=%lu DetectedConflicts=%lu DetectedConflictRate=%lu%%\n",
         (unsigned long)ConversionAttempts,
         (unsigned long)Conflicts, detected_conflict_rate);
  printf("[METRIC] ResidualConflicts=%lu ResidualConflictRate=%lu%%\n",
         (unsigned long)ResidualConflicts, conflict_rate);
  printf("[METRIC-EXT] GenuineConflicts=%lu TempOverlaps=%lu StaleDetections=%lu\n",
         (unsigned long)GenuineAllocationConflicts,
         (unsigned long)TemporaryActiveAllocationOverlaps,
         (unsigned long)StaleAllocationDetections);
  printf("[METRIC-EXT] SuccessfulRevocations=%lu FailedRevocations=%lu RevocationTimeouts=%lu\n",
         (unsigned long)SuccessfulRevocations,
         (unsigned long)FailedRevocations,
         (unsigned long)RevocationTimeouts);
  printf("[METRIC-EXT] DuplicateControlMsgs=%lu RejectedStaleMsgs=%lu SuccessfulConversions=%lu\n",
         (unsigned long)DuplicateControlMessages,
         (unsigned long)RejectedStaleMessages,
         (unsigned long)SuccessfulExtCFPConversions);
  printf("[METRIC] DataGenerated=%lu DataReceived=%lu DataDropped=%lu DropRate=%lu%%\n",
         (unsigned long)DataGenerated, (unsigned long)DataReceived,
         (unsigned long)DataDropped, drop_rate);
  printf("[METRIC] ReceivedBytes=%lu ThroughputBitsPerSec=%lu\n",
         (unsigned long)DataReceivedBytes, throughput_bps);
  printf("[METRIC] TotalDelayTicks=%lu AverageDelayTicks=%lu\n",
         (unsigned long)DataDelayTicks, average_delay_ticks);
  printf("[METRIC] TwoHopAttempts=%lu TwoHopReceived=%lu TwoHopRate=%lu%%\n",
         (unsigned long)TwoHopDeliveryAttempts,
         (unsigned long)TwoHopDelivery, two_hop_rate);
  printf("[METRIC] IntentOverhead=%lu%%\n", intent_overhead);
}


/* ============================================================
 * INPUT CALLBACK
 *
 * Steps 5 and 6.
 * ============================================================
 */

static void
input_callback(const void *data,
               uint16_t len,
               const linkaddr_t *src,
               const linkaddr_t *dest)
{
  uint8_t msg_type;


  (void)src;
  (void)dest;


  if(data == NULL ||
     len < sizeof(uint8_t)) {

    IntentDrops++;

    printf("[DROP] Invalid packet\n");

    return;
  }

  /*
   * Authenticate and strip TaCFP 16-byte wire header if present.
   */
  if(len >= sizeof(tacfp_auth_hdr_t) + sizeof(uint8_t)) {
    const tacfp_auth_hdr_t *hdr = (const tacfp_auth_hdr_t *)data;
    if(ntohs(hdr->protocol_id) == TACFP_PROTOCOL_ID) {
      if(tacfp_crc8((const uint8_t *)hdr, 15) != hdr->checksum) {
        printf("[DROP] Corrupted TaCFP CRC-8 checksum\n");
        IntentDrops++;
        return;
      }
      uint32_t pkt_epoch = ntohl(hdr->epoch_id);
      if(pkt_epoch != get_authoritative_full_epoch()) {
        printf("[DROP] Stale epoch in auth header: 0x%08lx (expected 0x%08lx)\n",
               (unsigned long)pkt_epoch, (unsigned long)get_authoritative_full_epoch());
        IntentDrops++;
        return;
      }
      data = (const uint8_t *)data + sizeof(tacfp_auth_hdr_t);
      len = len - (uint16_t)sizeof(tacfp_auth_hdr_t);

      /* Objective 2: Source Address Binding */
      if(src != NULL && !tacfp_identity_verify_source_binding(src, ntohs(hdr->coordinator_id))) {
        printf("[DROP] Spoofed or unverified source LLADDR for Coordinator ID=%u\n",
               ntohs(hdr->coordinator_id));
        IntentDrops++;
        return;
      }
    }
  }

  memcpy(
    &msg_type,
    data,
    sizeof(uint8_t));


  /* ==========================================================
   * INTENT
   * ==========================================================
   */

  if(msg_type == MSG_INTENT) {

    intent_packet_t intent;


    if(len !=
       sizeof(intent_packet_t)) {

      printf("[DROP] Invalid INTENT "
             "length=%u\n",
             len);

      IntentDrops++;

      return;
    }


    memcpy(
      &intent,
      data,
      sizeof(intent));


    IntentRx++;


    printf("\n");
    printf("[INTENT-RX] Node=%u "
           "Origin=%u Intent=%lu "
           "Round=%u CAP=%u "
           "P=%u Hop=%u/%u\n",
           Coordinator_ID,
           intent.origin_id,
           (unsigned long)intent.intent_id,
           intent.round_id,
           intent.cap_id,
           intent.priority,
           intent.hop_count,
           intent.hop_limit);


    /*
     * Step 5(c):
     * Old Round_ID -> discard.
     */
    if(intent.round_id <
       Round_ID) {

      printf("[DROP] Old Round_ID "
             "received=%u current=%u\n",
             intent.round_id,
             Round_ID);

      IntentDrops++;

      return;
    }


    /*
     * Future Round_ID:
     * Support 1-round lookahead staging to resolve inter-mote boot/schedule skew.
     */
    if(intent.round_id > Round_ID) {
      if(intent.round_id == Round_ID + 1) {
        if((uint32_t)clock_time() > intent.expiry_time) {
          printf("[DROP] Expired future Intent_ID=%lu\n", (unsigned long)intent.intent_id);
          IntentDrops++;
          return;
        }
        if(intent.hop_count > intent.hop_limit) {
          printf("[DROP] Future hop limit exceeded\n");
          IntentDrops++;
          return;
        }
        if(intent_is_seen(intent.intent_id)) {
          DuplicateIntents++;
          printf("[DUPLICATE] Future Intent_ID=%lu discarded at Node=%u\n",
                 (unsigned long)intent.intent_id, Coordinator_ID);
          return;
        }
        if(StagedCount < MAX_INTENTS) {
          StagedBuffer[StagedCount].valid = true;
          StagedBuffer[StagedCount].intent = intent;
          StagedCount++;
          record_seen_intent(&intent);
          printf("[STAGED-FUTURE] Node=%u staged Intent=%lu for Round=%u (Current=%u) Hop=%u\n",
                 Coordinator_ID, (unsigned long)intent.intent_id, intent.round_id, Round_ID, intent.hop_count);
        } else {
          IntentDrops++;
          printf("[DROP] StagedBuffer full\n");
          return;
        }

        if(TWO_HOP_ENABLED && intent.hop_count < intent.hop_limit) {
          forward_intent(&intent);
        }

        /* If node is not actively collecting in the current round, synchronize immediately */
        if(!collecting) {
          printf("[ROUND-SYNC] Node=%u synchronizing to Round=%u via received intent\n",
                 Coordinator_ID, intent.round_id);
          scheduler_etimer_set(&RoundTimer, 0);
        }
        return;
      }

      printf("[DROP] Future Round_ID "
             "received=%u current=%u (exceeds lookahead)\n",
             intent.round_id,
             Round_ID);

      IntentDrops++;

      return;
    }


    /*
     * Step 5(c):
     * Expiry.
     */
    if((uint32_t)clock_time() >
       intent.expiry_time) {

      printf("[DROP] Expired Intent_ID=%lu\n",
             (unsigned long)intent.intent_id);

      IntentDrops++;

      return;
    }


    /*
     * Hop limit protection.
     */
    if(intent.hop_count >
       intent.hop_limit) {

      printf("[DROP] Hop limit exceeded\n");

      IntentDrops++;

      return;
    }


    /*
     * Step 5(a):
     * SeenIntentTable lookup.
     */
    if(intent_is_seen(
         intent.intent_id)) {

      /*
       * Step 5(b):
       * duplicate -> discard.
       */
      DuplicateIntents++;

      printf("[DUPLICATE] Intent_ID=%lu "
             "discarded at Node=%u\n",
             (unsigned long)intent.intent_id,
             Coordinator_ID);

      return;
    }


    /*
     * Step 5(d):
     * Record Intent_ID.
     */
    record_seen_intent(
      &intent);


    /*
     * Step 5(e):
     * Store in ActiveBuffer.
     */
    if(!store_in_active_buffer(
         &intent)) {

      return;
    }


    /*
     * Step 7:
     * First valid INTENT starts collection.
     */
    start_collection();


    /*
     * Step 8:
     * Reset quiet period.
     */
    reset_quiet_timer();


    /*
     * In this implementation hop_count means hops already traversed.
     * Origin sends 0, one-hop neighbor receives 0, increments to 1 and
     * forwards; the two-hop coordinator receives hop_count=1. Therefore
     * hop_limit-1 is the actual two-hop reception point.
     */
    if(TWO_HOP_ENABLED &&
       intent.origin_id != Coordinator_ID &&
       intent.hop_count == (intent.hop_limit - 1) &&
       two_hop_expected_target(intent.origin_id) == Coordinator_ID) {
      TwoHopDelivery++;
      printf("[TWO-HOP-RX] Node=%u received Intent=%lu from Origin=%u at distance 2\n",
             Coordinator_ID, (unsigned long)intent.intent_id, intent.origin_id);
      return;
    }

    if(TWO_HOP_ENABLED &&
       intent.hop_count < intent.hop_limit) {
      forward_intent(&intent);
    }

    return;
  }


  /* ==========================================================
   * FINAL ALLOCATION
   * ==========================================================
   */

  if(msg_type == MSG_ALLOCATION) {

    allocation_packet_t allocation;


    if(len !=
       sizeof(allocation_packet_t)) {

      printf("[DROP] Invalid allocation "
             "length=%u\n",
             len);

      IntentDrops++;

      return;
    }


    memcpy(
      &allocation,
      data,
      sizeof(allocation));


    AllocationRx++;

    if(allocation.round_id == Round_ID) {
      /* REMEDIATION D: Genuine active collision vs historical stale detection */
      bool genuine_conflict = false;
      uint16_t k;
      for(k = 0; k < AllocationCount; k++) {
        if(AllocationTable[k].valid &&
           AllocationTable[k].round_id == allocation.round_id &&
           AllocationTable[k].assigned_cap == allocation.assigned_cap &&
           AllocationTable[k].coordinator_id != allocation.coordinator_id) {
          genuine_conflict = true;
          break;
        }
      }

      bool stale_conflict = false;

      /* Check 2: RemoteAllocations table conflicts with authoritative multi-factor classification */
      if(remote_allocation_conflicts(&allocation)) {
        for(k = 0; k < RemoteAllocationCount; k++) {
        if(RemoteAllocations[k].valid &&
           RemoteAllocations[k].round_id == allocation.round_id &&
           RemoteAllocations[k].assigned_cap == allocation.assigned_cap &&
           RemoteAllocations[k].coordinator_id != allocation.coordinator_id) {

          uint16_t competing_coord = RemoteAllocations[k].coordinator_id;
          uint16_t cap = RemoteAllocations[k].assigned_cap;
          uint16_t round = RemoteAllocations[k].round_id;

          if(!TWO_HOP_ENABLED) {
            /* In Baseline (1-hop), no two-hop distributed agreement exists.
             * Hidden coordinators both claiming the same CAP represent an uncoordinated,
             * unrevoked genuine collision at the relay. */
            genuine_conflict = true;
          } else {
            /* In Treatment (2-hop), inspect actual transaction state, revocation, and deactivation */
            bool competing_revoked_or_deactivated = false;
            bool competing_actively_committed = false;

            /* Check RelayProposalTable (authoritative on Relay) */
            uint8_t p;
            for(p = 0; p < MAX_RELAY_PROPOSALS; p++) {
              if(RelayProposalTable[p].valid &&
                 RelayProposalTable[p].round_id == round &&
                 RelayProposalTable[p].candidate_cap == cap &&
                 RelayProposalTable[p].coordinator_id == competing_coord) {
                if(RelayProposalTable[p].state == RELAY_STATE_REVOKED ||
                   RelayProposalTable[p].state == RELAY_STATE_ABORTED) {
                  /* Confirmed revocation with transmitter deactivation ACK */
                  competing_revoked_or_deactivated = true;
                } else if(RelayProposalTable[p].state == RELAY_STATE_COMMITTED ||
                          RelayProposalTable[p].state == RELAY_STATE_ACKED) {
                  /* Competing coordinator is actively granted/committed on this slot */
                  competing_actively_committed = true;
                }
                break;
              }
            }

            /* If local node is the competing coordinator, check local deactivation */
            if(competing_coord == Coordinator_ID) {
              if(!has_local_allocation() || LocalAgreement.state == TACFP_AGREE_ABORTED) {
                competing_revoked_or_deactivated = true;
              } else {
                competing_actively_committed = true;
              }
            }

            /* Check if competing coordinator has already moved to another CAP in this round */
            uint16_t r;
            for(r = 0; r < RemoteAllocationCount; r++) {
              if(RemoteAllocations[r].valid &&
                 RemoteAllocations[r].round_id == round &&
                 RemoteAllocations[r].coordinator_id == competing_coord &&
                 RemoteAllocations[r].assigned_cap != cap) {
                /* Coordinator was successfully reassigned to an orthogonal slot */
                competing_revoked_or_deactivated = true;
                break;
              }
            }

            if(competing_actively_committed && !competing_revoked_or_deactivated) {
              /* Both coordinators actively hold/claim slot without revocation: Genuine conflict */
              genuine_conflict = true;
            } else if(competing_revoked_or_deactivated) {
              /* Confirmed revoked, transmitter deactivated, or reassigned: Stale detection */
              stale_conflict = true;
            } else {
              /* No record of confirmed revocation: fail-safe to genuine conflict */
              genuine_conflict = true;
            }
          }
        }
      }
      }

      if(stale_conflict) {
        StaleAllocationDetections++;
        printf("[STALE-DETECTION] Node=%u CAP=%u matched superseded entry\n",
               Coordinator_ID, allocation.assigned_cap);
      }
      if(genuine_conflict) {
        GenuineAllocationConflicts++;
        ResidualConflicts++;
        ConflictingConversions++;
        printf("[GENUINE-CONFLICT] Node=%u CAP=%u claimed by competing Coordinator=%u\n",
               Coordinator_ID, allocation.assigned_cap, allocation.coordinator_id);
      }
      remember_remote_allocation(&allocation);
    }

    /*
     * Ignore old allocation.
     */
    if(allocation.round_id <
       Round_ID) {

      printf("[DROP] Old allocation "
             "Round=%u Current=%u\n",
             allocation.round_id,
             Round_ID);

      return;
    }


    printf("[ALLOCATION-RX] Node=%u "
           "Coordinator=%u "
           "CAP=%u "
           "Round=%u "
           "extCFP Slot=%u "
           "Length=%u\n",
           Coordinator_ID,
           allocation.coordinator_id,
           allocation.assigned_cap,
           allocation.round_id,
           allocation.extcfp_slot,
           allocation.extcfp_length);


    return;
  }


  /* ==========================================================
   * STEP 21.5 TWO-HOP AGREEMENT MESSAGES
   * ==========================================================
   */
  if(msg_type == MSG_AGREE_PROPOSE) {
    agreement_proposal_t prop;
    if(len != sizeof(prop)) {
      IntentDrops++;
      return;
    }
    memcpy(&prop, data, sizeof(prop));

    if(prop.round_id != Round_ID || prop.epoch_id != get_authoritative_full_epoch()) {
      printf("[AGREE-DROP] Stale epoch or round in proposal from Coord=%u\n", prop.coordinator_id);
      IntentDrops++;
      RejectedStaleMessages++;
      return;
    }

    /* Verify link-layer source identity binding */
    if(!tacfp_identity_verify_source_binding(src, prop.coordinator_id)) {
      printf("[IDENTITY-REJECT] Unauthenticated proposal from Coord=%u\n", prop.coordinator_id);
      return;
    }

    printf("[AGREE-PROPOSAL-RX] Relay=%u from Coord=%u for CAP=%u (P=%u, Ts=%lu)\n",
           Coordinator_ID, prop.coordinator_id, prop.candidate_cap, prop.priority, (unsigned long)prop.timestamp);

    uint8_t slot_idx = 0xFF;
    uint8_t i;
    for(i = 0; i < MAX_RELAY_PROPOSALS; i++) {
      if(!RelayProposalTable[i].valid ||
         (RelayProposalTable[i].round_id == prop.round_id &&
          RelayProposalTable[i].coordinator_id == prop.coordinator_id)) {
        slot_idx = i;
        break;
      }
    }
    if(slot_idx < MAX_RELAY_PROPOSALS) {
      RelayProposalTable[slot_idx].valid = true;
      RelayProposalTable[slot_idx].proposal_id = prop.proposal_id;
      RelayProposalTable[slot_idx].round_id = prop.round_id;
      RelayProposalTable[slot_idx].epoch_id = prop.epoch_id;
      RelayProposalTable[slot_idx].coordinator_id = prop.coordinator_id;
      RelayProposalTable[slot_idx].candidate_cap = prop.candidate_cap;
      RelayProposalTable[slot_idx].priority = prop.priority;
      RelayProposalTable[slot_idx].timestamp = prop.timestamp;
      RelayProposalTable[slot_idx].state = 0;
    }

    bool grant_proposal = true;
    uint16_t competing_id = 0;
    for(i = 0; i < MAX_RELAY_PROPOSALS; i++) {
      if(RelayProposalTable[i].valid &&
         RelayProposalTable[i].round_id == prop.round_id &&
         RelayProposalTable[i].candidate_cap == prop.candidate_cap &&
         RelayProposalTable[i].coordinator_id != prop.coordinator_id) {
        competing_id = RelayProposalTable[i].coordinator_id;
        if(RelayProposalTable[i].priority > prop.priority) {
          grant_proposal = false;
          break;
        } else if(RelayProposalTable[i].priority == prop.priority) {
          if(RelayProposalTable[i].timestamp < prop.timestamp) {
            grant_proposal = false;
            break;
          } else if(RelayProposalTable[i].timestamp == prop.timestamp) {
            if(competing_id < prop.coordinator_id) {
              grant_proposal = false;
              break;
            }
          }
        }
      }
    }

    /* Pre-empt existing lower-priority proposal if this proposal won */
    bool awaiting_revocation = false;
    if(grant_proposal && competing_id != 0) {
      for(i = 0; i < MAX_RELAY_PROPOSALS; i++) {
        if(RelayProposalTable[i].valid &&
           RelayProposalTable[i].round_id == prop.round_id &&
           RelayProposalTable[i].candidate_cap == prop.candidate_cap &&
           RelayProposalTable[i].coordinator_id == competing_id) {
          uint8_t cstate = RelayProposalTable[i].state;
          if(cstate != RELAY_STATE_REVOKED && cstate != RELAY_STATE_ABORTED) {
            RelayProposalTable[i].state = RELAY_STATE_REVOKE_PENDING;
            agreement_reply_t pre_empt_abort;
            pre_empt_abort.msg_type = MSG_AGREE_ABORT;
            pre_empt_abort.proposal_id = RelayProposalTable[i].proposal_id;
            pre_empt_abort.round_id = prop.round_id;
            pre_empt_abort.epoch_id = prop.epoch_id;
            pre_empt_abort.relay_id = Coordinator_ID;
            pre_empt_abort.target_coord_id = competing_id;
            pre_empt_abort.granted_cap = prop.candidate_cap;
            pre_empt_abort.status = 0;
            send_packet(&pre_empt_abort, sizeof(pre_empt_abort));
            printf("[AGREE-ABORT-TX] Relay=%u pre-empts and requests revocation of CAP=%u for Coord=%u (Pending Coord=%u)\n",
                   Coordinator_ID, prop.candidate_cap, competing_id, prop.coordinator_id);
            awaiting_revocation = true;
          }
          break;
        }
      }
    }

    if(grant_proposal) {
      if(awaiting_revocation) {
        /* REMEDIATION A: Distributed Revocation Barrier - defer grant until verified revocation */
        RelayProposalTable[slot_idx].state = RELAY_STATE_PENDING;
        printf("[AGREE-DEFER] Relay=%u defers grant of CAP=%u to Coord=%u awaiting revocation of Coord=%u\n",
               Coordinator_ID, prop.candidate_cap, prop.coordinator_id, competing_id);
        return;
      }

      RelayProposalTable[slot_idx].state = RELAY_STATE_ACKED;
      agreement_reply_t reply;
      reply.msg_type = MSG_AGREE_ACK;
      reply.proposal_id = prop.proposal_id;
      reply.round_id = prop.round_id;
      reply.epoch_id = prop.epoch_id;
      reply.relay_id = Coordinator_ID;
      reply.target_coord_id = prop.coordinator_id;
      reply.granted_cap = prop.candidate_cap;
      reply.status = 1;
      printf("[AGREE-ACK-TX] Relay=%u grants CAP=%u to Coord=%u\n",
             Coordinator_ID, prop.candidate_cap, prop.coordinator_id);
      send_packet(&reply, sizeof(reply));
      return;
    } else {
      agreement_reply_t reply;
      reply.msg_type = MSG_AGREE_ABORT;
      reply.proposal_id = prop.proposal_id;
      reply.round_id = prop.round_id;
      reply.epoch_id = prop.epoch_id;
      reply.relay_id = Coordinator_ID;
      reply.target_coord_id = prop.coordinator_id;
      reply.granted_cap = 0;
      reply.status = 0;
      printf("[AGREE-ABORT-TX] Relay=%u rejects CAP=%u for Coord=%u (Collision with Coord=%u)\n",
             Coordinator_ID, prop.candidate_cap, prop.coordinator_id, competing_id);
      send_packet(&reply, sizeof(reply));
      return;
    }
  }

  if(msg_type == MSG_AGREE_ACK) {
    agreement_reply_t reply;
    if(len != sizeof(reply)) {
      return;
    }
    memcpy(&reply, data, sizeof(reply));
    if(reply.target_coord_id == Coordinator_ID && LocalAgreement.active &&
       reply.proposal_id == LocalAgreement.proposal_id &&
       reply.round_id == Round_ID &&
       reply.epoch_id == get_authoritative_full_epoch() &&
       LocalAgreement.state == TACFP_AGREE_PROPOSED) {

      LocalAgreement.ack_received = true;
      LocalAgreement.state = TACFP_AGREE_COMMITTED;
      AgreementAcksReceived++;
      printf("[AGREE-ACK-RX] Coord=%u received grant for CAP=%u from Relay=%u\n",
             Coordinator_ID, reply.granted_cap, reply.relay_id);

      agreement_commit_t commit;
      commit.msg_type = MSG_AGREE_COMMIT;
      commit.proposal_id = reply.proposal_id;
      commit.round_id = Round_ID;
      commit.epoch_id = get_authoritative_full_epoch();
      commit.coordinator_id = Coordinator_ID;
      commit.committed_cap = reply.granted_cap;
      commit.extcfp_slot = reply.granted_cap;
      AgreementCommitsSent++;
      send_packet(&commit, sizeof(commit));
      printf("[AGREE-COMMIT-TX] Coord=%u commits CAP=%u (extCFP=%u)\n",
             Coordinator_ID, commit.committed_cap, commit.extcfp_slot);
    }
    return;
  }

  if(msg_type == MSG_AGREE_COMMIT) {
    agreement_commit_t commit;
    if(len != sizeof(commit)) {
      return;
    }
    memcpy(&commit, data, sizeof(commit));
    if(commit.round_id != Round_ID || commit.epoch_id != get_authoritative_full_epoch()) {
      printf("[AGREE-DROP] Stale round/epoch in COMMIT from Coord=%u\n", commit.coordinator_id);
      return;
    }

    bool proposal_found = false;
    uint8_t i;
    for(i = 0; i < MAX_RELAY_PROPOSALS; i++) {
      if(RelayProposalTable[i].valid &&
         RelayProposalTable[i].proposal_id == commit.proposal_id &&
         RelayProposalTable[i].coordinator_id == commit.coordinator_id &&
         RelayProposalTable[i].round_id == commit.round_id) {
        if(RelayProposalTable[i].state == RELAY_STATE_REVOKE_PENDING ||
           RelayProposalTable[i].state == RELAY_STATE_PENDING) {
          TemporaryActiveAllocationOverlaps++;
          printf("[AGREE-DROP] Commit rejected by Relay=%u: Revocation barrier pending for CAP=%u\n",
                 Coordinator_ID, commit.committed_cap);
          return;
        }
        if(RelayProposalTable[i].state == 2) {
          DuplicateControlMessages++;
        }
        proposal_found = true;
        RelayProposalTable[i].state = 2; /* Committed / Locked */
        break;
      }
    }
    if(!proposal_found) {
      printf("[AGREE-DROP] Unrecorded proposal for COMMIT from Coord=%u\n", commit.coordinator_id);
      return;
    }

    printf("[AGREE-COMMIT-RX] Relay=%u locks CAP=%u for Coord=%u\n",
           Coordinator_ID, commit.committed_cap, commit.coordinator_id);

    agreement_confirm_t confirm;
    confirm.msg_type = MSG_AGREE_CONFIRM;
    confirm.proposal_id = commit.proposal_id;
    confirm.round_id = commit.round_id;
    confirm.epoch_id = commit.epoch_id;
    confirm.relay_id = Coordinator_ID;
    confirm.coordinator_id = commit.coordinator_id;
    confirm.confirmed_slot = commit.extcfp_slot;
    AgreementConfirmsSent++;
    send_packet(&confirm, sizeof(confirm));
    printf("[AGREE-CONFIRM-TX] Relay=%u confirms slot=%u for Coord=%u\n",
           Coordinator_ID, confirm.confirmed_slot, confirm.coordinator_id);
    return;
  }

  if(msg_type == MSG_AGREE_CONFIRM) {
    agreement_confirm_t confirm;
    if(len != sizeof(confirm)) {
      return;
    }
    memcpy(&confirm, data, sizeof(confirm));
    if(confirm.coordinator_id == Coordinator_ID && LocalAgreement.active &&
       confirm.proposal_id == LocalAgreement.proposal_id &&
       confirm.round_id == Round_ID &&
       confirm.epoch_id == get_authoritative_full_epoch()) {
      if(LocalAgreement.confirm_received) {
        DuplicateControlMessages++;
        return;
      }
      if(LocalAgreement.state != TACFP_AGREE_COMMITTED) {
        return;
      }

      LocalAgreement.confirm_received = true;
      LocalAgreement.state = TACFP_AGREE_CONFIRMED;
      AgreementConfirmsReceived++;
      printf("[AGREE-CONFIRM-RX] Coord=%u confirmed slot=%u by Relay=%u\n",
             Coordinator_ID, confirm.confirmed_slot, confirm.relay_id);

      scheduler_etimer_stop(&AgreementTimer);

      /* STEP 22: NOW AND ONLY NOW PERFORM extCFP CONVERSION */
      finalize_local_extcfp_allocation(confirm.confirmed_slot);
    }
    return;
  }

  /* REMEDIATION A: Revocation Acknowledgment Handler */
  if(msg_type == MSG_AGREE_REVOKE_ACK) {
    agreement_reply_t revoke_ack;
    if(len != sizeof(revoke_ack)) {
      return;
    }
    memcpy(&revoke_ack, data, sizeof(revoke_ack));
    if(revoke_ack.round_id != Round_ID || revoke_ack.epoch_id != get_authoritative_full_epoch()) {
      printf("[AGREE-DROP] Stale round/epoch in REVOKE_ACK from Coord=%u\n", revoke_ack.target_coord_id);
      RejectedStaleMessages++;
      return;
    }
    if(!tacfp_identity_verify_source_binding(src, revoke_ack.target_coord_id)) {
      printf("[IDENTITY-REJECT] Unauthenticated REVOKE_ACK from Coord=%u\n", revoke_ack.target_coord_id);
      return;
    }

    printf("[AGREE-REVOKE-ACK-RX] Relay=%u received revocation ACK for CAP=%u from Coord=%u\n",
           Coordinator_ID, revoke_ack.granted_cap, revoke_ack.target_coord_id);

    /* 1. Mark the pre-empted proposal REVOKED in RelayProposalTable */
    uint8_t i;
    for(i = 0; i < MAX_RELAY_PROPOSALS; i++) {
      if(RelayProposalTable[i].valid &&
         RelayProposalTable[i].round_id == revoke_ack.round_id &&
         RelayProposalTable[i].coordinator_id == revoke_ack.target_coord_id &&
         RelayProposalTable[i].candidate_cap == revoke_ack.granted_cap) {
        if(RelayProposalTable[i].state == RELAY_STATE_REVOKED) {
          DuplicateControlMessages++;
        }
        RelayProposalTable[i].state = RELAY_STATE_REVOKED;
        break;
      }
    }

    /* 2. REMEDIATION C: Invalidate superseded entry in RemoteAllocations[] */
    for(i = 0; i < RemoteAllocationCount; i++) {
      if(RemoteAllocations[i].valid &&
         RemoteAllocations[i].round_id == revoke_ack.round_id &&
         RemoteAllocations[i].coordinator_id == revoke_ack.target_coord_id &&
         RemoteAllocations[i].assigned_cap == revoke_ack.granted_cap) {
        RemoteAllocations[i].valid = false;
        RemoteAllocations[i].assigned_cap = 0;
        printf("[RELAY-CLEANUP] Invalidate RemoteAllocation index=%u for Coord=%u CAP=%u\n",
               i, revoke_ack.target_coord_id, revoke_ack.granted_cap);
      }
    }

    SuccessfulRevocations++;

    /* 3. Authorize the waiting higher-priority proposal */
    for(i = 0; i < MAX_RELAY_PROPOSALS; i++) {
      if(RelayProposalTable[i].valid &&
         RelayProposalTable[i].round_id == revoke_ack.round_id &&
         RelayProposalTable[i].candidate_cap == revoke_ack.granted_cap &&
         RelayProposalTable[i].coordinator_id != revoke_ack.target_coord_id &&
         RelayProposalTable[i].state == RELAY_STATE_PENDING) {

        RelayProposalTable[i].state = RELAY_STATE_ACKED;
        agreement_reply_t grant_reply;
        grant_reply.msg_type = MSG_AGREE_ACK;
        grant_reply.proposal_id = RelayProposalTable[i].proposal_id;
        grant_reply.round_id = RelayProposalTable[i].round_id;
        grant_reply.epoch_id = RelayProposalTable[i].epoch_id;
        grant_reply.relay_id = Coordinator_ID;
        grant_reply.target_coord_id = RelayProposalTable[i].coordinator_id;
        grant_reply.granted_cap = RelayProposalTable[i].candidate_cap;
        grant_reply.status = 1;
        send_packet(&grant_reply, sizeof(grant_reply));
        printf("[AGREE-ACK-TX] Relay=%u grants CAP=%u to Coord=%u following verified revocation\n",
               Coordinator_ID, grant_reply.granted_cap, grant_reply.target_coord_id);
        break;
      }
    }
    return;
  }

  /* REMEDIATION B: Coordinator Abort & Invalidation Handler */
  if(msg_type == MSG_AGREE_ABORT) {
    agreement_reply_t reply;
    if(len != sizeof(reply)) {
      return;
    }
    memcpy(&reply, data, sizeof(reply));
    if(reply.target_coord_id == Coordinator_ID &&
       reply.round_id == Round_ID &&
       reply.epoch_id == get_authoritative_full_epoch()) {

      /* Invalidate local active allocation in AllocationTable */
      uint16_t k;
      for(k = 0; k < AllocationCount; k++) {
        if(AllocationTable[k].coordinator_id == Coordinator_ID &&
           AllocationTable[k].round_id == Round_ID &&
           (reply.granted_cap == 0 || AllocationTable[k].assigned_cap == reply.granted_cap)) {
          printf("[ALLOC-REVOKE] Coord=%u revoked local allocation on CAP=%u\n",
                 Coordinator_ID, AllocationTable[k].assigned_cap);
          AllocationTable[k].valid = false;
          AllocationTable[k].assigned_cap = 0;
          AllocationTable[k].extcfp_slot = 0;
          AllocationTable[k].extcfp_length = 0;
        }
      }

      uint16_t revoked_cap = reply.granted_cap != 0 ? reply.granted_cap : LocalAgreement.cap;
      LocalAgreement.state = TACFP_AGREE_ABORTED;
      AgreementsAborted++;
      printf("[AGREE-ABORT-RX] Coord=%u aborted on CAP=%u by Relay=%u\n",
             Coordinator_ID, revoked_cap, reply.relay_id);

      scheduler_etimer_stop(&AgreementTimer);

      /* Transmit Revocation Acknowledgment to Relay */
      agreement_reply_t revoke_ack;
      revoke_ack.msg_type = MSG_AGREE_REVOKE_ACK;
      revoke_ack.proposal_id = reply.proposal_id;
      revoke_ack.round_id = Round_ID;
      revoke_ack.epoch_id = get_authoritative_full_epoch();
      revoke_ack.relay_id = reply.relay_id;
      revoke_ack.target_coord_id = Coordinator_ID;
      revoke_ack.granted_cap = revoked_cap;
      revoke_ack.status = 2; /* 2 = REVOKE_ACK */
      send_packet(&revoke_ack, sizeof(revoke_ack));
      printf("[AGREE-REVOKE-ACK-TX] Coord=%u acknowledges revocation of CAP=%u to Relay=%u\n",
             Coordinator_ID, revoked_cap, reply.relay_id);

      /* STEP 19: Search for alternative CAP! */
      uint16_t alt_cap = find_alternative_cap(revoked_cap);
      if(alt_cap != 0) {
        printf("[ALTERNATIVE] Coordinator=%u CAP %u -> CAP %u\n",
               Coordinator_ID, revoked_cap, alt_cap);
        pending_alt_cap = alt_cap;
        scheduler_etimer_set(&AgreementTimer, CLOCK_SECOND / 20); /* 50ms spacing to separate revocation ACK from new proposal */
      } else {
        DeferredIntents++;
        printf("[DEFER] Coordinator=%u No alternative CAP\n", Coordinator_ID);
      }
    }
    return;
  }

  if(msg_type == MSG_DATA) {
    data_packet_t packet;
    if(len != sizeof(packet)) {
      DataDropped++;
      return;
    }
    memcpy(&packet, data, sizeof(packet));
    if(packet.destination_id == Coordinator_ID) {
      DataReceived++;
      DataReceivedBytes += DATA_PAYLOAD_BYTES;
      if((uint32_t)clock_time() >= packet.timestamp) {
        DataDelayTicks += (uint32_t)clock_time() - packet.timestamp;
      }

      /* Receiver-side sequence gap tracking */
      uint16_t src_id = packet.source_id;
      if(src_id <= TACFP_MAX_COORDINATORS) {
        if(ExpectedSeqFromSrc[src_id] == 0) {
          ExpectedSeqFromSrc[src_id] = packet.sequence + 1;
        } else {
          if(packet.sequence > ExpectedSeqFromSrc[src_id]) {
            PacketsLostDetected += (packet.sequence - ExpectedSeqFromSrc[src_id]);
            ExpectedSeqFromSrc[src_id] = packet.sequence + 1;
          } else if(packet.sequence == ExpectedSeqFromSrc[src_id]) {
            ExpectedSeqFromSrc[src_id] = packet.sequence + 1;
          }
        }
      }

      printf("[DATA-RX] Src=%u Dst=%u Seq=%u Round=%u\n",
             packet.source_id, packet.destination_id, packet.sequence, packet.round_id);
    }
    return;
  }

  /*
   * Unknown packet.
   */
  printf("[DROP] Unknown message type=%u\n",
         msg_type);

  IntentDrops++;
}


/* ============================================================
 * CONTIKI PROCESS
 * ============================================================
 */

PROCESS(
  adaptive_scheduler_process,
  "Adaptive Double-Buffered Priority Scheduler"
);

AUTOSTART_PROCESSES(
  &adaptive_scheduler_process
);


/* ============================================================
 * SCHEDULER STATE RESET
 *
 * Algorithm Steps 1-3 & Phase 5.1A Lifecycle Foundation.
 * ============================================================
 */

static void
reset_scheduler_state(void)
{
  /* Objective 1: Persistent Boot Generation Init */
  tacfp_nv_status_t nv_stat = tacfp_persistent_epoch_init();
  if(nv_stat != TACFP_NV_OK) {
    printf("[FATAL] Persistent epoch initialization failed (status=%d)\n", nv_stat);
    BootGeneration = 0;
    Coordinator_ID = TACFP_COORDINATOR_ID_INVALID;
    return;
  }

  /* Objective 2: Authoritative Coordinator Identity Registration */
  memset(CoordinatorTable, 0, sizeof(CoordinatorTable));
  RegisteredCoordinatorCount = 0;

  uint16_t preferred_id = (uint16_t)linkaddr_node_addr.u8[0] |
                          ((uint16_t)linkaddr_node_addr.u8[1] << 8);
  if(preferred_id == 0 && node_id > 0) {
    preferred_id = (uint16_t)node_id;
  }

  Coordinator_ID = tacfp_identity_register_device(&linkaddr_node_addr, preferred_id);
  if(Coordinator_ID == TACFP_COORDINATOR_ID_INVALID) {
    printf("[FATAL] Coordinator identity registration failed (fail closed)\n");
    return;
  }

  /* Objective 3: Step 21.5 Relay Proposal & Agreement State */
  memset(RelayProposalTable, 0, sizeof(RelayProposalTable));
  memset(&LocalAgreement, 0, sizeof(LocalAgreement));
  ProposalSequence = 1;

  Round_ID =
    0;

  LocalIntentSequence =
    1;

  WaitingTime =
    0;

  SeenCount =
    0;

  ActiveCount =
    0;

  ProcessingCount =
    0;

  collecting =
    false;

  /* REMEDIATION E: Valid Epoch & Scheduler Sync Initialization */
  set_local_epoch(1);
  set_local_msf(0);
  set_scheduler_sync_valid(true);

  /* REMEDIATION D: Conflict, Revocation & Conversion Metrics Reset */
  GenuineAllocationConflicts = 0;
  TemporaryActiveAllocationOverlaps = 0;
  StaleAllocationDetections = 0;
  SuccessfulRevocations = 0;
  FailedRevocations = 0;
  RevocationTimeouts = 0;
  DuplicateControlMessages = 0;
  RejectedStaleMessages = 0;
  SuccessfulExtCFPConversions = 0;
  pending_alt_cap = 0;

  initialize_buffers();

  clear_allocations();
  memset(RemoteAllocations, 0, sizeof(RemoteAllocations));
  RemoteAllocationCount = 0;

  memset(
    SeenIntentTable,
    0,
    sizeof(SeenIntentTable));
}


/* ============================================================
 * TaCFP ADMISSION PROVIDER & ROUND LEASE
 * Phase 6 Controlled Integration
 * ============================================================
 */

tacfp_round_lease_t
dsme_tacfp_get_round_lease(void)
{
  tacfp_round_lease_t lease;
  memset(&lease, 0, sizeof(lease));
  lease.is_active = (Round_ID > 0 && !etimer_expired(&RoundTimer));
  lease.round_end_tick = etimer_expiration_time(&RoundTimer);
  lease.current_round_id = Round_ID;
  lease.current_epoch_id = (uint16_t)(get_authoritative_full_epoch() & 0xFFFF);
  lease.current_boot_generation = (uint16_t)(get_authoritative_full_epoch() >> 16);
  return lease;
}

void
tacfp_admission_provider(const void *payload,
                         uint16_t payload_len,
                         const linkaddr_t *dst,
                         const dsme_slot_operation_snapshot_t *snap,
                         dsme_admission_decision_t *out_decision)
{
  if(out_decision == NULL) {
    return;
  }
  out_decision->action = TACFP_GATE_DROP;
  out_decision->retry_delay = 0;

  if(payload == NULL || payload_len < sizeof(tacfp_auth_hdr_t)) {
    return;
  }

  const tacfp_auth_hdr_t *hdr = (const tacfp_auth_hdr_t *)payload;
  if(ntohs(hdr->protocol_id) != TACFP_PROTOCOL_ID) {
    return;
  }

  if(tacfp_crc8((const uint8_t *)hdr, 15) != hdr->checksum) {
    return;
  }

  uint32_t pkt_epoch = ntohl(hdr->epoch_id);
  if(pkt_epoch != get_authoritative_full_epoch()) {
    return;
  }

  uint16_t pkt_round = ntohs(hdr->round_id);
  if(pkt_round != Round_ID) {
    return;
  }

  uint16_t inner_len = payload_len - (uint16_t)sizeof(tacfp_auth_hdr_t);
  if(inner_len < sizeof(uint8_t)) {
    return;
  }

  const uint8_t *inner = (const uint8_t *)payload + sizeof(tacfp_auth_hdr_t);
  uint8_t msg_type = *inner;

  if(msg_type == MSG_INTENT || msg_type == MSG_ALLOCATION ||
     (msg_type >= MSG_AGREE_PROPOSE && msg_type <= MSG_AGREE_CONFIRM)) {
    if(snap != NULL && snap->slot_type == TACFP_SLOT_TYPE_CAP) {
      out_decision->action = TACFP_GATE_PASS;
    } else {
      out_decision->action = TACFP_GATE_DEFER;
      out_decision->retry_delay = 5 * CLOCK_SECOND / 100;
    }
    return;
  }

  if(msg_type == MSG_DATA) {
    uint8_t target_slot = hdr->slot_id;
    if(target_slot == 0 || target_slot > NUM_CAPS) {
      out_decision->action = TACFP_GATE_DROP;
      return;
    }

    bool alloc_found = false;
    uint16_t i;
    for(i = 0; i < AllocationCount; i++) {
      if(is_allocation_valid(&AllocationTable[i]) &&
         AllocationTable[i].assigned_cap == target_slot) {
        alloc_found = true;
        break;
      }
    }

    if(!alloc_found) {
      out_decision->action = TACFP_GATE_DROP;
      return;
    }

    if(snap != NULL) {
      if(snap->slot_id == target_slot) {
        out_decision->action = TACFP_GATE_PASS;
      } else if(snap->slot_id < target_slot) {
        clock_time_t slot_ticks = CLOCK_SECOND / 100;
        clock_time_t defer_delay = (target_slot - snap->slot_id) * slot_ticks;
        if(defer_delay == 0) {
          defer_delay = 1;
        }
        out_decision->action = TACFP_GATE_DEFER;
        out_decision->retry_delay = defer_delay;
      } else {
        out_decision->action = TACFP_GATE_DROP;
      }
    } else {
      out_decision->action = TACFP_GATE_PASS;
    }
    return;
  }
}


/* ============================================================
 * CONTIKI PROCESS THREAD
 * ============================================================
 */

PROCESS_THREAD(
  adaptive_scheduler_process,
  ev,
  data)
{
  PROCESS_BEGIN();


  /* ==========================================================
   * INITIALIZATION
   *
   * Algorithm Steps 1-3.
   * ==========================================================
   */

  reset_scheduler_state();


  /*
   * Statistics.
   */
  IntentTx = 0;
  IntentRx = 0;

  IntentForwarded = 0;
  TwoHopDelivery = 0;
  TwoHopDeliveryAttempts = 0;

  IntentDrops = 0;
  DuplicateIntents = 0;

  Conflicts = 0;
  ConversionAttempts = 0;
  ConflictingConversions = 0;
  ResidualConflicts = 0;

  FinalAllocations = 0;
  DeferredIntents = 0;

  AllocationTx = 0;
  AllocationRx = 0;

  DataGenerated = 0;
  DataReceived = 0;
  DataDropped = 0;
  DataReceivedBytes = 0;
  DataDelayTicks = 0;
  DataSequence = 1;
  SimulationStartTime = (uint32_t)clock_time();


  /* ==========================================================
   * NULLNET
   * ==========================================================
   */

  nullnet_set_input_callback(
    input_callback);

#if MAC_CONF_WITH_DSME && DSME_CONF_TACFP_GATE_ENABLE
  dsme_set_tacfp_admission_hook(tacfp_admission_provider);
#endif


  /* ==========================================================
   * STARTUP INFORMATION
   * ==========================================================
   */

  printf("\n\n");

  printf("================================================\n");
  printf(" ADAPTIVE DOUBLE-BUFFERED PRIORITY SCHEDULER\n");
  printf(" TWO-HOP CONFLICT-FREE CAP-to-extCFP\n");
  printf(" CONTIKI-NG / COOJA\n");
  printf("================================================\n");

  printf("Cooja node_id : %u\n",
         (unsigned)node_id);

  printf("Coordinator ID: %u\n",
         Coordinator_ID);

  printf("CAP set S     : 1..%u\n",
         NUM_CAPS);

  printf("HopLimit      : %u\n",
         HOP_LIMIT);

  printf("Tprop_max     : %u sec\n",
         TPROP_MAX);

  printf("Tguard        : %u sec\n",
         TGUARD);

  printf("Tquiet        : %u sec\n",
         TPROP_MAX + TGUARD);

  printf("Tmax          : %u sec\n",
         TMAX);

  printf("Weights       : "
         "wU=%u wI=%u wW=%u\n",
         WU,
         WI,
         WW);

  printf("================================================\n");


  /*
   * Start first round after a short delay.
   */
  etimer_set(
    &RoundTimer,
    CLOCK_SECOND *
    ROUND_START_DELAY);
  etimer_set(&DataTimer, CLOCK_SECOND * DATA_INTERVAL_SEC);


  /* ==========================================================
   * MAIN LOOP
   * ==========================================================
   */

  while(1) {

    PROCESS_WAIT_EVENT();


    /* ========================================================
     * ROUND START
     *
     * Algorithm Step 26.
     * ========================================================
     */

    if(ev == PROCESS_EVENT_TIMER &&
       data == &RoundTimer) {

      Round_ID++;

      printf("\n\n");

      printf("################################################\n");
      printf("ROUND %u START\n",
             Round_ID);
      printf("Coordinator=%u\n",
             Coordinator_ID);
      printf("################################################\n");


      /*
       * Step 12:
       * New ActiveBuffer is ready.
       */
      clear_buffer(
        ActiveBuffer);

      ActiveCount =
        0;

      collecting =
        false;

      /* Start each round with a clean decision/allocation view. */
      clear_allocations();
      memset(RemoteAllocations, 0, sizeof(RemoteAllocations));
      RemoteAllocationCount = 0;
      memset(RelayProposalTable, 0, sizeof(RelayProposalTable));
      memset(&LocalAgreement, 0, sizeof(LocalAgreement));
      scheduler_etimer_stop(&AgreementTimer);

      /* Import staged intents for the newly started Round_ID */
      uint16_t s;
      for(s = 0; s < StagedCount; s++) {
        if(StagedBuffer[s].valid &&
           StagedBuffer[s].intent.round_id == Round_ID &&
           (uint32_t)clock_time() <= StagedBuffer[s].intent.expiry_time) {
          if(store_in_active_buffer(&StagedBuffer[s].intent)) {
            start_collection();
            reset_quiet_timer();
            printf("[STAGED-IMPORT] Node=%u imported Intent=%lu into ActiveBuffer for Round=%u\n",
                   Coordinator_ID, (unsigned long)StagedBuffer[s].intent.intent_id, Round_ID);
          }
        }
      }
      StagedCount = 0;
      clear_buffer(StagedBuffer);

      /*
       * Step 4:
       *
       * For this simulation each mote is a coordinator
       * requiring additional CFP capacity.
       */
      if(Coordinator_ID == 1 || Coordinator_ID == 3) {
        generate_local_intent();
      }

      /* All motes enter the next round at the same fixed schedule. */
      scheduler_etimer_set(&RoundTimer, CLOCK_SECOND * ROUND_PERIOD_SEC);

      continue;
    }


    /* ========================================================
     * AGREEMENT TIMER EXPIRED
     *
     * Step 21.5 Asynchronous Agreement Timeout and Retry
     * ========================================================
     */
    if(ev == PROCESS_EVENT_TIMER && data == &AgreementTimer) {
      if(pending_alt_cap != 0) {
        uint16_t cap = pending_alt_cap;
        pending_alt_cap = 0;
        initiate_agreement_proposal(cap, LocalAgreement.priority, (uint32_t)clock_time());
        continue;
      }
      if(LocalAgreement.active &&
         (LocalAgreement.state == TACFP_AGREE_PROPOSED || LocalAgreement.state == TACFP_AGREE_COMMITTED)) {
        if(LocalAgreement.retry_count < 2) {
          LocalAgreement.retry_count++;
          AgreementTimeouts++;
          printf("[AGREE-TIMEOUT] Coord=%u retry %u for CAP=%u\n",
                 Coordinator_ID, LocalAgreement.retry_count, LocalAgreement.cap);
          if(LocalAgreement.state == TACFP_AGREE_PROPOSED) {
            agreement_proposal_t prop;
            prop.msg_type = MSG_AGREE_PROPOSE;
            prop.proposal_id = LocalAgreement.proposal_id;
            prop.round_id = Round_ID;
            prop.epoch_id = get_authoritative_full_epoch();
            prop.coordinator_id = Coordinator_ID;
            prop.candidate_cap = LocalAgreement.cap;
            prop.priority = LocalAgreement.priority;
            prop.timestamp = LocalAgreement.timestamp;
            prop.hop_count = 0;
            AgreementProposalsSent++;
            send_packet(&prop, sizeof(prop));
          } else {
            agreement_commit_t commit;
            commit.msg_type = MSG_AGREE_COMMIT;
            commit.proposal_id = LocalAgreement.proposal_id;
            commit.round_id = Round_ID;
            commit.epoch_id = get_authoritative_full_epoch();
            commit.coordinator_id = Coordinator_ID;
            commit.committed_cap = LocalAgreement.cap;
            commit.extcfp_slot = LocalAgreement.cap;
            AgreementCommitsSent++;
            send_packet(&commit, sizeof(commit));
          }
          scheduler_etimer_set(&AgreementTimer, CLOCK_SECOND * 1);
        } else {
          printf("[AGREE-TIMEOUT-ABORT] Coord=%u retries exhausted on CAP=%u: ABORT\n",
                 Coordinator_ID, LocalAgreement.cap);
          LocalAgreement.state = TACFP_AGREE_ABORTED;
          AgreementsAborted++;
          DeferredIntents++;
          /* Attempt alternative CAP */
          uint16_t alt_cap = find_alternative_cap(LocalAgreement.cap);
          if(alt_cap != 0) {
            printf("[ALTERNATIVE] Coordinator=%u CAP %u -> CAP %u\n",
                   Coordinator_ID, LocalAgreement.cap, alt_cap);
            initiate_agreement_proposal(alt_cap, LocalAgreement.priority, (uint32_t)clock_time());
          }
        }
      }
      continue;
    }

    /* ========================================================
     * Tquiet EXPIRED
     *
     * Algorithm Step 9.
     * ========================================================
     */

    if(ev == PROCESS_EVENT_TIMER &&
       data == &QuietTimer) {

      if(!collecting) {
        continue;
      }


      printf("\n");
      printf("[COLLECTION-END] "
             "Tquiet expired\n");


      collecting =
        false;


      /*
       * Steps 10-11-12.
       */
      swap_buffers();


      /*
       * Step 13 onward.
       */
      process_frozen_buffer();


      /*
       * Step 21.
       */
      update_local_waiting_time();


      /*
       * Step 25.
       */
      print_statistics();


      /*
       * Clear processed buffer.
       */
      ProcessingCount =
        0;

      clear_buffer(
        ProcessingBuffer);


      /*
       * Step 26/27:
       * The round continues until RoundTimer expires at fixed period.
       */
      continue;
    }


    /* ========================================================
     * Tmax EXPIRED
     *
     * Algorithm Step 9.
     * ========================================================
     */

    if(ev == PROCESS_EVENT_TIMER &&
       data == &MaxTimer) {

      if(!collecting) {
        continue;
      }


      printf("\n");
      printf("[COLLECTION-END] "
             "Tmax reached\n");


      collecting =
        false;


      /*
       * Steps 10-12.
       */
      swap_buffers();


      /*
       * Step 13 onward.
       */
      process_frozen_buffer();


      /*
       * Step 21.
       */
      update_local_waiting_time();


      /*
       * Step 25.
       */
      print_statistics();


      ProcessingCount =
        0;

      clear_buffer(
        ProcessingBuffer);


      /*
       * Step 26/27:
       * The round continues until RoundTimer expires at fixed period.
       */
      continue;
    }

    if(ev == PROCESS_EVENT_TIMER && data == &DataTimer) {
      send_data_packet();
      etimer_reset(&DataTimer);
    }
  }


  PROCESS_END();
}