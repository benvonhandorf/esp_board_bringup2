#ifndef WIFI_H
#define WIFI_H

/*
 * WiFi commands for bringing a board up, as opposed to the `net` group, which
 * reports and steers the link this device joins on its own.
 *
 * The division is by who decides. `net` is about the configured link:
 * wifi_manager works from config.json, joins the best known network, falls back
 * to its own access point and reconnects, all without being told to. This group
 * is about the radio in front of you -- join something that is not in the
 * configuration, host an AP with a chosen SSID, take the radio away entirely to
 * see whether it was the source of the noise in an analog reading, and measure
 * what the link can actually carry.
 *
 * None of it owns the driver. wifi_manager does, and reaching around it to call
 * esp_wifi_stop() or esp_wifi_connect() directly would leave its state machine
 * describing a radio that is no longer in that state. Everything here either
 * asks wifi_manager to do something, or reads what the driver reports.
 */

#include "esp_err.h"
#include "esp_netif_ip_addr.h"
#include "esp_wifi_types.h"
#include <sys/socket.h>   /* iperf_types.h uses sockaddr_storage without including it */
#include "iperf_types.h"

int cmd_wifi_scan(int argc, char **argv);
int cmd_wifi_connect(int argc, char **argv);
int cmd_wifi_ap(int argc, char **argv);
int cmd_wifi_status(int argc, char **argv);
int cmd_wifi_off(int argc, char **argv);
int cmd_wifi_on(int argc, char **argv);
int cmd_wifi_iperf(int argc, char **argv);
int cmd_wifi_netstats(int argc, char **argv);
int cmd_wifi_txpower(int argc, char **argv);

/*
 * Cap the transmit power at `dbm` (2..20), or 0 to leave the driver's default.
 *
 * The driver forgets the cap every time the radio stops and starts -- a switch
 * to access point mode and back, `wifi off` and `on` -- so this registers a
 * handler that reapplies it on each STA_START and AP_START rather than setting
 * it once. Call it before wifi_manager_init() so the first start is covered.
 * That is also why the cap is not wifi_manager's to set: it is a property of
 * this board's RF, not of the network being joined.
 */
void wifi_tx_power_init(int dbm);

/*
 * What `wifi-test` needs from this file. It shares the transmit-power ceiling
 * with `wifi txpower` rather than keeping a second copy, so the reapply-on-restart
 * handler covers both.
 */

/* Set the ceiling (2..20 dBm) or 0 for the driver's default, and apply it now. */
esp_err_t wifi_tx_power_set(int dbm);
/* The ceiling in force: 0 means none. */
int wifi_tx_power_get(void);

const char *wifi_phy_mode_name(const wifi_ap_record_t *ap);   /* static buffer */
const char *wifi_bandwidth_name(wifi_bandwidth_t bw);

/* "<host>[:<port>]" to an address and port; -1 if it will not parse or resolve. */
int wifi_parse_iperf_target(const char *text, esp_ip4_addr_t *addr, uint16_t *port);

/* While a hook is set iperf's reports go to it instead of the console. The hook
 * runs on iperf's report task. Pass NULL to restore printing. */
typedef void (*wifi_iperf_hook_t)(const iperf_report_t *report);
void wifi_iperf_set_hook(wifi_iperf_hook_t hook);
/* Stop an iperf run `wifi iperf` left going. */
void wifi_iperf_stop(void);

#endif /* WIFI_H */
