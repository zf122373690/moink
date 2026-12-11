#ifndef MOINK_NTP_H
#define MOINK_NTP_H
#include <stdbool.h>
#include <stdint.h>
bool ntp_sync(uint32_t timeout_ms);
bool ntp_synced(void);
#endif
