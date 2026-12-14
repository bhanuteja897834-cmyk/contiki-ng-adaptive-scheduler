#ifndef DSME_MAC_H_
#define DSME_MAC_H_

#include "net/mac/mac.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const struct mac_driver dsme_driver;

void dsme_mac_set_allocation(uint16_t coordinator_id,
                             uint16_t assigned_cap,
                             uint16_t round_id,
                             uint16_t extcfp_slot,
                             uint16_t extcfp_length);

void dsme_mac_clear_allocation(void);
void dsme_mac_set_tx_allowed(uint8_t allowed);

#ifdef __cplusplus
}
#endif

#endif /* DSME_MAC_H_ */
