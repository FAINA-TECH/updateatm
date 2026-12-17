#pragma once
#include <stdbool.h>

typedef enum { NET_NONE = 0, NET_WIFI, NET_GSM } net_transport_t;

/* One-time setup (netif, event loop). */
void net_init(void);

/* Blocking: WiFi first if enabled and the broker is reachable over it,
 * otherwise GSM (SIM800L PPP). Returns false if neither could be brought up. */
bool net_connect(void);

/* True while the active transport has an IP. */
bool net_is_up(void);

net_transport_t net_current(void);
const char *net_transport_name(net_transport_t t);
