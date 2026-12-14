#include "dsme-mac.h"

extern "C" {
#include "net/netstack.h"
#include "net/mac/csma/csma-output.h"
#include "net/mac/mac-sequence.h"
#include "net/packetbuf.h"
#include "net/mac/framer/frame802154.h"
#include "dev/radio.h"
#include "sys/log.h"
#include "sys/clock.h"
}

#define LOG_MODULE "DSME"
#define LOG_LEVEL LOG_LEVEL_MAC

/* ------------------------------------------------ */
/* DSME allocation state                            */
/* ------------------------------------------------ */

static uint16_t DSME_Coordinator_ID = 0;
static uint16_t DSME_Assigned_CAP = 0;
static uint16_t DSME_Round_ID = 0;
static uint16_t DSME_extCFP_Slot = 0;
static uint16_t DSME_extCFP_Length = 0;
static uint8_t DSME_Has_Allocation = 0;
static uint8_t DSME_TX_Allowed = 1;

/* ------------------------------------------------ */
/* CAP timing                                       */
/*                                                  */
/* CAP1 = 1 second                                  */
/* CAP2 = 1 second                                  */
/* CAP3 = 1 second                                  */
/*                                                  */
/* All nodes use the same Contiki clock, so the     */
/* CAP number is deterministic across the network.  */
/* ------------------------------------------------ */

#define DSME_NUM_CAPS       3
#define DSME_CAP_DURATION   CLOCK_SECOND

/* ------------------------------------------------ */
/* Check whether the current packet is application  */
/* DATA and whether it is allowed in this CAP.      */
/* ------------------------------------------------ */


/* ------------------------------------------------ */
/* Scheduler -> DSME MAC allocation interface       */
/* ------------------------------------------------ */

void
dsme_mac_set_allocation(uint16_t coordinator_id,
                        uint16_t assigned_cap,
                        uint16_t round_id,
                        uint16_t extcfp_slot,
                        uint16_t extcfp_length)
{
  DSME_Coordinator_ID = coordinator_id;
  DSME_Assigned_CAP = assigned_cap;
  DSME_Round_ID = round_id;
  DSME_extCFP_Slot = extcfp_slot;
  DSME_extCFP_Length = extcfp_length;
  DSME_Has_Allocation = 1;

  LOG_INFO("DSME-ALLOC Coordinator=%u CAP=%u Round=%u "
           "Slot=%u Length=%u\n",
           coordinator_id,
           assigned_cap,
           round_id,
           extcfp_slot,
           extcfp_length);
}

void
dsme_mac_set_tx_allowed(uint8_t allowed)
{
  DSME_TX_Allowed = allowed ? 1 : 0;

  LOG_INFO("DSME-TX %s\n",
           DSME_TX_Allowed ? "ALLOWED" : "BLOCKED");
}

/* ------------------------------------------------ */
/* Clear current allocation                         */
/* ------------------------------------------------ */

void
dsme_mac_clear_allocation(void)
{
  DSME_Coordinator_ID = 0;
  DSME_Assigned_CAP = 0;
  DSME_Round_ID = 0;
  DSME_extCFP_Slot = 0;
  DSME_extCFP_Length = 0;
  DSME_Has_Allocation = 0;
  DSME_TX_Allowed = 0;

  LOG_INFO("DSME-ALLOC cleared\n");
}

/* ------------------------------------------------ */
/* MAC initialization                               */
/* ------------------------------------------------ */

static void
dsme_init(void)
{
  mac_sequence_init();
  csma_output_init();
  NETSTACK_RADIO.on();

  LOG_INFO("DSME MAC initialized\n");
}

/* ------------------------------------------------ */
/* MAC send                                         */
/* ------------------------------------------------ */

static void
dsme_send(mac_callback_t sent_callback, void *ptr)
{
  int transmissions = 1;
  const uint8_t *payload =
    static_cast<const uint8_t *>(packetbuf_dataptr());

  bool is_data_packet =
    packetbuf_datalen() > 0 && payload[0] == 4;

  if(DSME_Has_Allocation &&
     !DSME_TX_Allowed &&
     is_data_packet) {
    LOG_INFO("DSME-GTS BLOCK Coordinator=%u CAP=%u\n",
             DSME_Coordinator_ID,
             DSME_Assigned_CAP);

    mac_call_sent_callback(sent_callback,
                           ptr,
                           MAC_TX_DEFERRED,
                           transmissions);
    return;
  }

  if(is_data_packet) {
    LOG_INFO("[DATA-TX-ATTEMPT] Coordinator=%u CAP=%u Time=%lu\n",
             DSME_Coordinator_ID,
             DSME_Assigned_CAP,
             (unsigned long)clock_time());
  }

  /*
   * Keep DSME allocation gating here, but use Contiki's queued MAC
   * contention path for actual radio access. It snapshots packetbuf,
   * performs CCA/backoff, and retries collisions instead of making two
   * hidden-terminal broadcasts transmit at the same instant.
   */
  csma_output_packet(sent_callback, ptr);
}

/* ------------------------------------------------ */
/* MAC input                                        */
/* ------------------------------------------------ */

static void
dsme_input(void)
{
  int parsed;

  parsed = NETSTACK_FRAMER.parse();

  if(parsed < 0) {
    LOG_ERR("DSME: frame parse failed\n");
    return;
  }

  LOG_INFO("DSME: packet received len=%u\n",
           packetbuf_datalen());

  NETSTACK_NETWORK.input();
}

/* ------------------------------------------------ */
/* MAC ON                                           */
/* ------------------------------------------------ */

static int
dsme_on(void)
{
  return NETSTACK_RADIO.on();
}

/* ------------------------------------------------ */
/* MAC OFF                                          */
/* ------------------------------------------------ */

static int
dsme_off(void)
{
  return NETSTACK_RADIO.off();
}

/* ------------------------------------------------ */
/* Maximum payload                                 */
/* ------------------------------------------------ */

static int
dsme_max_payload(void)
{
  radio_value_t max_payload;
  int header_len;

  if(NETSTACK_RADIO.get_value(
       RADIO_CONST_MAX_PAYLOAD_LEN,
       &max_payload) != RADIO_RESULT_OK) {

    return 0;
  }

  header_len = NETSTACK_FRAMER.length();

  if(header_len < 0) {
    return 0;
  }

  return MIN(max_payload, PACKETBUF_SIZE) - header_len;
}

/* ------------------------------------------------ */
/* DSME MAC driver                                  */
/* ------------------------------------------------ */

const struct mac_driver dsme_driver = {
  const_cast<char *>("DSME"),
  dsme_init,
  dsme_send,
  dsme_input,
  dsme_on,
  dsme_off,
  dsme_max_payload
};
