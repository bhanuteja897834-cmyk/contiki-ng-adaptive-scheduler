#ifndef PROJECT_CONF_H_
#define PROJECT_CONF_H_

#ifndef TI_NVS_CONF_ENABLE
#define TI_NVS_CONF_ENABLE 1
#endif
#ifndef TI_NVS_CONF_NVS_INTERNAL_ENABLE
#define TI_NVS_CONF_NVS_INTERNAL_ENABLE 1
#endif

#ifndef __int64_t_defined
#define __int64_t_defined 1
#endif
#ifndef PRIu64
#define PRIu64 "llu"
#endif
#ifndef PRIx64
#define PRIx64 "llx"
#endif

#define MAX_SEEN_INTENTS 128
#define IEEE802154_CONF_DEFAULT_CHANNEL 26

#endif /* PROJECT_CONF_H_ */
