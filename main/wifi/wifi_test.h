#ifndef WIFI_TEST_H
#define WIFI_TEST_H

/*
 * `wifi-test`: sweep the known networks across TX power levels and report how
 * the link behaves at each, for judging a change to the RF chain or comparing
 * boards. See docs/wifi-test.md.
 *
 * Like the rest of the bring-up WiFi code it owns nothing in the driver: it asks
 * wifi_manager to join a network and reads what the driver reports. The power
 * ceiling is the one `wifi txpower` sets, so a sweep restores whatever was set
 * before it.
 */

int cmd_wifi_test_run(int argc, char **argv);
int cmd_wifi_test_last(int argc, char **argv);
int cmd_wifi_test_config(int argc, char **argv);

/* Settings from config.json. `levels` is "20,14,8"; it is parsed when a sweep
 * runs, so a bad list is reported then, with the command that uses it. */
void wifi_test_init(const char *iperf_server, const char *levels, unsigned dwell_s,
                    unsigned ping_interval_ms, unsigned max_ping_loss_pct, unsigned min_mbps);

#endif /* WIFI_TEST_H */
