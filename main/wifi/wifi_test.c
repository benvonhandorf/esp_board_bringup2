/*
 * The TX-power sweep: see wifi_test.h and docs/wifi-test.md.
 *
 * Everything runs on the executor task, so a sweep blocks the shell for its whole
 * length and nothing can change the radio underneath it. That is deliberate: a
 * background task would let `wifi txpower` or `wifi off` land mid-step and the
 * numbers would describe a link nobody set up.
 */
#include "app_bringup.h"
#include "wifi.h"
#include "wifi_test.h"

#include <math.h>
#include <stdlib.h>

#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "iperf.h"
#include "lwip/ip_addr.h"
#include "lwip/stats.h"
#include "ping/ping_sock.h"
#include "wifi_manager.h"

#define MAX_LEVELS     10
#define MAX_NETWORKS   4
#define MAX_STEPS      (MAX_LEVELS * MAX_NETWORKS)

#define JOIN_POLL_MS       100
#define JOIN_TIMEOUT_MS    22000   /* the manager's own timeout is 20 s by default */
#define IPERF_GRACE_S      6       /* past the dwell before iperf is stopped regardless */

/* ------------------------------------------------------------------ */
/* Settings                                                            */
/* ------------------------------------------------------------------ */

static struct {
    char server[64];
    char levels[48];
    unsigned dwell_s;
    unsigned ping_ms;
    unsigned max_loss_pct;
    unsigned min_mbps;
} s_cfg = {
    .server = "", .levels = "20,17,14,11,8,5,2", .dwell_s = 20, .ping_ms = 200, .max_loss_pct = 1, .min_mbps = 5,
};

void wifi_test_init(const char *iperf_server, const char *levels, unsigned dwell_s,
                    unsigned ping_interval_ms, unsigned max_ping_loss_pct, unsigned min_mbps)
{
    snprintf(s_cfg.server, sizeof(s_cfg.server), "%s", iperf_server);
    snprintf(s_cfg.levels, sizeof(s_cfg.levels), "%s", levels);
    s_cfg.dwell_s = dwell_s;
    s_cfg.ping_ms = ping_interval_ms;
    s_cfg.max_loss_pct = max_ping_loss_pct;
    s_cfg.min_mbps = min_mbps;
}

/* "20,14,8" -> {20,14,8}. False on anything that is not 1..MAX_LEVELS whole
 * numbers in the range the driver accepts. */
static bool parse_levels(const char *text, int *out, size_t *count)
{
    size_t n = 0;
    const char *p = text;
    while (*p) {
        char *end;
        long v = strtol(p, &end, 10);
        if (end == p || v < 2 || v > 20 || n >= MAX_LEVELS) {
            return false;
        }
        out[n++] = (int)v;
        if (*end == ',') {
            p = end + 1;
            if (!*p) {
                return false;
            }
        } else if (*end == '\0') {
            p = end;
        } else {
            return false;
        }
    }
    *count = n;
    return n > 0;
}

/* ------------------------------------------------------------------ */
/* Results                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    char ssid[33];
    int dbm;
    bool joined, have_iperf, pass;
    uint32_t join_ms;
    int rssi_mean, rssi_min;
    double up_mean, up_min, up_sd;
    unsigned zeros;
    unsigned ping_sent, ping_recv, loss_tenths, rtt_avg, rtt_max;
    bool rtt_valid;
    uint32_t losses, drops;
    uint16_t reason;
} step_t;

static step_t s_steps[MAX_STEPS];
static size_t s_nsteps;
static bool s_ran;

/* ------------------------------------------------------------------ */
/* Uplink: iperf's reports, collected rather than printed              */
/* ------------------------------------------------------------------ */

static struct {
    volatile uint32_t n, zeros;
    volatile bool done;
    double sum, sumsq, min;
} s_up;

/* Runs on iperf's report task; the sweep reads it after the run has ended. */
static void up_hook(const iperf_report_t *report)
{
    if (report->report_type == IPERF_REPORT_SUMMARY) {
        s_up.done = true;
        return;
    }
    if (report->report_type != IPERF_REPORT_PERIOD) {
        return;
    }
    const iperf_traffic_report_t *t = &report->traffic;
    uint32_t secs = t->end_sec - t->period_start_sec;
    if (secs == 0) {
        return;
    }
    double mbit = t->period_bytes * 8.0 / ((double)secs * 1e6);
    if (s_up.n == 0 || mbit < s_up.min) {
        s_up.min = mbit;
    }
    if (t->period_bytes == 0) {
        s_up.zeros++;
    }
    s_up.sum += mbit;
    s_up.sumsq += mbit * mbit;
    s_up.n++;
}

/* ------------------------------------------------------------------ */
/* Ping, alongside it                                                  */
/* ------------------------------------------------------------------ */

/* The round trip is only trusted when it is under the ping timeout. A step on a
 * board that has just booted can see SNTP step the clock mid-run, and the
 * driver's time-gap then comes back as tens of millions of milliseconds. Those
 * replies still count as received; they just carry no latency. */
#define PING_TIMEOUT_MS 1000

static struct {
    volatile uint32_t recv, timeouts, rtt_n, rtt_sum, rtt_max;
} s_ping;

static void ping_ok(esp_ping_handle_t handle, void *args)
{
    (void)args;
    uint32_t ms = 0;
    esp_ping_get_profile(handle, ESP_PING_PROF_TIMEGAP, &ms, sizeof(ms));
    s_ping.recv++;
    if (ms > PING_TIMEOUT_MS) {
        return;
    }
    s_ping.rtt_n++;
    s_ping.rtt_sum += ms;
    if (ms > s_ping.rtt_max) {
        s_ping.rtt_max = ms;
    }
}

static void ping_timeout(esp_ping_handle_t handle, void *args)
{
    (void)handle;
    (void)args;
    s_ping.timeouts++;
}

static esp_err_t ping_start(esp_ping_handle_t *handle)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.gw.addr == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    memset((void *)&s_ping, 0, sizeof(s_ping));

    esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
    ip_addr_set_ip4_u32(&config.target_addr, ip.gw.addr);
    config.count = ESP_PING_COUNT_INFINITE;
    config.interval_ms = s_cfg.ping_ms;
    config.timeout_ms = PING_TIMEOUT_MS;

    esp_ping_callbacks_t callbacks = {
        .on_ping_success = ping_ok,
        .on_ping_timeout = ping_timeout,
        .on_ping_end = NULL,
        .cb_args = NULL,
    };
    esp_err_t err = esp_ping_new_session(&config, &callbacks, handle);
    if (err != ESP_OK) {
        return err;
    }
    return esp_ping_start(*handle);
}

/* ------------------------------------------------------------------ */
/* One step: one network at one power level                            */
/* ------------------------------------------------------------------ */

static uint32_t lwip_drops(void)
{
    return (uint32_t)(lwip_stats.link.drop + lwip_stats.ip.drop + lwip_stats.tcp.drop);
}

static bool join(const char *ssid, uint32_t *join_ms, uint16_t *reason)
{
    int64_t start = esp_timer_get_time();
    *reason = 0;

    esp_err_t err = wifi_manager_connect_to(ssid);
    if (err == ESP_OK) {
        for (int waited = 0; waited < JOIN_TIMEOUT_MS; waited += JOIN_POLL_MS) {
            vTaskDelay(pdMS_TO_TICKS(JOIN_POLL_MS));
            char ip[16] = "";
            wifi_manager_get_address(ip, sizeof(ip));
            if (wifi_manager_get_state() == WIFI_MANAGER_STA_CONNECTED && ip[0]) {
                *join_ms = (uint32_t)((esp_timer_get_time() - start) / 1000);
                return true;
            }
        }
    }

    *join_ms = (uint32_t)((esp_timer_get_time() - start) / 1000);
    wifi_manager_link_info_t info;
    if (wifi_manager_get_link_info(&info) == ESP_OK) {
        *reason = info.last_disconnect_reason;
    }
    return false;
}

static void run_step(step_t *r, const char *ssid, int dbm, const esp_ip4_addr_t *server, uint16_t port)
{
    memset(r, 0, sizeof(*r));
    snprintf(r->ssid, sizeof(r->ssid), "%s", ssid);
    r->dbm = dbm;

    /* Power first, then a fresh join: an association is negotiated at the
     * ceiling in force when it is made, so setting it after would measure the
     * previous level. */
    wifi_tx_power_set(dbm);
    r->joined = join(ssid, &r->join_ms, &r->reason);
    if (!r->joined) {
        STRRES_PRINTF(STR_WIFI_TEST_STEP_FAIL, r->ssid, dbm, (unsigned long)r->join_ms,
                      (unsigned)r->reason);
        return;
    }

    wifi_manager_link_info_t before = {0}, after = {0};
    wifi_manager_get_link_info(&before);
    uint32_t drops_before = lwip_drops();

    /* Ping. A failure to start it costs the latency figure, not the step. */
    esp_ping_handle_t ping = NULL;
    esp_err_t ping_err = ping_start(&ping);
    if (ping_err != ESP_OK) {
        STRRES_ERROR(STR_WIFI_TEST_START_FAILED, "ping", esp_err_to_name(ping_err));
        ping = NULL;
    }

    /* Uplink. */
    memset((void *)&s_up, 0, sizeof(s_up));
    wifi_iperf_set_hook(up_hook);
    esp_ip_addr_t destination = {0};
    destination.u_addr.ip4 = *server;
    destination.type = ESP_IPADDR_TYPE_V4;
    iperf_cfg_t config = IPERF_DEFAULT_CONFIG_CLIENT(IPERF_FLAG_TCP, destination);
    config.dport = port;
    config.interval = 1;
    config.time = s_cfg.dwell_s;
    iperf_id_t iperf = iperf_start_instance(&config);
    if (iperf < 0) {
        STRRES_ERROR(STR_WIFI_TEST_START_FAILED, "iperf", "no instance");
    }

    /* Sample RSSI once a second for the dwell, and leave early once iperf has
     * said it is finished. */
    int rssi_sum = 0, rssi_n = 0, rssi_min = 0;
    for (unsigned s = 0; s < s_cfg.dwell_s + IPERF_GRACE_S; s++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            rssi_sum += ap.rssi;
            rssi_min = (rssi_n == 0 || ap.rssi < rssi_min) ? ap.rssi : rssi_min;
            rssi_n++;
        }
        if (iperf < 0 ? s + 1 >= s_cfg.dwell_s : s_up.done) {
            break;
        }
    }

    /* A run that reached its summary has closed itself; stopping it again only
     * makes iperf log "instance not found". */
    if (iperf >= 0 && !s_up.done) {
        iperf_stop_instance(iperf);
    }
    wifi_iperf_set_hook(NULL);

    if (ping) {
        esp_ping_stop(ping);
        esp_ping_delete_session(ping);
    }

    wifi_manager_get_link_info(&after);
    r->losses = after.link_losses - before.link_losses;
    r->drops = lwip_drops() - drops_before;
    r->reason = after.last_disconnect_reason;
    if (r->losses == 0) {
        r->reason = 0;     /* an old reason is not this step's */
    }

    r->rssi_mean = rssi_n ? rssi_sum / rssi_n : 0;
    r->rssi_min = rssi_min;

    r->have_iperf = s_up.n > 0;
    if (r->have_iperf) {
        r->up_mean = s_up.sum / s_up.n;
        r->up_min = s_up.min;
        double var = s_up.sumsq / s_up.n - r->up_mean * r->up_mean;
        r->up_sd = var > 0 ? sqrt(var) : 0;
        r->zeros = s_up.zeros;
    }

    r->ping_recv = s_ping.recv;
    r->ping_sent = s_ping.recv + s_ping.timeouts;
    r->loss_tenths = r->ping_sent ? (1000u * s_ping.timeouts) / r->ping_sent : 0;
    r->rtt_valid = s_ping.rtt_n > 0;
    r->rtt_avg = r->rtt_valid ? s_ping.rtt_sum / s_ping.rtt_n : 0;
    r->rtt_max = s_ping.rtt_max;
    char rtt_avg_text[12] = "n/a", rtt_max_text[12] = "n/a";
    if (r->rtt_valid) {
        snprintf(rtt_avg_text, sizeof(rtt_avg_text), "%ums", r->rtt_avg);
        snprintf(rtt_max_text, sizeof(rtt_max_text), "%ums", r->rtt_max);
    }

    r->pass = r->have_iperf && r->up_mean >= (double)s_cfg.min_mbps && r->zeros == 0 && r->losses == 0 &&
              r->loss_tenths <= s_cfg.max_loss_pct * 10u && r->ping_sent > 0;

    wifi_ap_record_t ap;
    const char *phy = "-", *bw = "-";
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        phy = wifi_phy_mode_name(&ap);
        bw = wifi_bandwidth_name(ap.bandwidth);
    }

    if (r->have_iperf) {
        STRRES_PRINTF(STR_WIFI_TEST_STEP_OK, r->ssid, dbm, (unsigned long)r->join_ms,
                      r->rssi_mean, r->rssi_min, phy, bw, r->up_mean, r->up_min, r->up_sd, r->zeros,
                      r->ping_recv, r->ping_sent, r->loss_tenths / 10, r->loss_tenths % 10,
                      rtt_avg_text, rtt_max_text, (unsigned long)r->losses, (unsigned long)r->drops,
                      r->pass ? "PASS" : "FAIL");
    } else {
        STRRES_PRINTF(STR_WIFI_TEST_STEP_OK_NO_IPERF, r->ssid, dbm, (unsigned long)r->join_ms,
                      r->rssi_mean, r->rssi_min, phy, bw,
                      r->ping_recv, r->ping_sent, r->loss_tenths / 10, r->loss_tenths % 10,
                      rtt_avg_text, rtt_max_text, (unsigned long)r->losses, (unsigned long)r->drops);
    }
}

/* ------------------------------------------------------------------ */
/* Summary                                                             */
/* ------------------------------------------------------------------ */

static void print_summary(void)
{
    unsigned passed = 0;
    for (size_t i = 0; i < s_nsteps; i++) {
        passed += s_steps[i].pass;
    }
    STRRES_PRINTF(STR_WIFI_TEST_SUMMARY_TITLE, (unsigned)s_nsteps, s_nsteps == 1 ? "" : "s", passed);

    /* Steps are stored network by network, so a change of SSID starts a table. */
    for (size_t i = 0; i < s_nsteps;) {
        const char *ssid = s_steps[i].ssid;
        STRRES_PRINTF(STR_WIFI_TEST_SUMMARY_HEADER, ssid);
        STRRES_PRINTF(STR_WIFI_TEST_SUMMARY_COLUMNS, "dBm", "join", "join_ms", "up_mean", "up_min",
                      "ping_loss", "losses", "result");

        int best_pass = 0, best_up_dbm = 0;
        double best_up = -1;
        size_t j = i;
        for (; j < s_nsteps && strcmp(s_steps[j].ssid, ssid) == 0; j++) {
            const step_t *r = &s_steps[j];
            if (!r->joined) {
                STRRES_PRINTF(STR_WIFI_TEST_SUMMARY_ROW_FAIL, r->dbm, "fail", (unsigned long)r->join_ms,
                              "-", "-", "-", "-", (unsigned)r->reason);
                continue;
            }
            STRRES_PRINTF(STR_WIFI_TEST_SUMMARY_ROW, r->dbm, "ok", (unsigned long)r->join_ms,
                          r->up_mean, r->up_min, r->loss_tenths / 10, r->loss_tenths % 10,
                          (unsigned long)r->losses, r->pass ? "PASS" : "FAIL");
            if (r->pass && r->dbm > best_pass) {
                best_pass = r->dbm;
            }
            if (r->have_iperf && r->up_mean > best_up) {
                best_up = r->up_mean;
                best_up_dbm = r->dbm;
            }
        }

        char pass_text[8] = "none", up_text[8] = "none";
        if (best_pass) {
            snprintf(pass_text, sizeof(pass_text), "%d", best_pass);
        }
        if (best_up_dbm) {
            snprintf(up_text, sizeof(up_text), "%d", best_up_dbm);
        }
        STRRES_PRINTF(STR_WIFI_TEST_SUMMARY_VERDICT, pass_text, up_text);
        i = j;
    }
    STRRES_PRINTF(STR_WIFI_TEST_SUMMARY_FOOTER);
}

/* ------------------------------------------------------------------ */
/* Commands                                                            */
/* ------------------------------------------------------------------ */

int cmd_wifi_test_config(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    STRRES_PRINTF(STR_WIFI_TEST_CONFIG_SERVER, s_cfg.server[0] ? s_cfg.server : "(none)");
    STRRES_PRINTF(STR_WIFI_TEST_CONFIG_LEVELS, s_cfg.levels);
    STRRES_PRINTF(STR_WIFI_TEST_CONFIG_DWELL, s_cfg.dwell_s);
    STRRES_PRINTF(STR_WIFI_TEST_CONFIG_PING, s_cfg.ping_ms, s_cfg.max_loss_pct);
    STRRES_PRINTF(STR_WIFI_TEST_CONFIG_FLOOR, s_cfg.min_mbps);
    return 0;
}

int cmd_wifi_test_last(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    if (!s_ran) {
        STRRES_PRINTF(STR_WIFI_TEST_NO_RUN);
        return 0;
    }
    print_summary();
    return 0;
}

int cmd_wifi_test_run(int argc, char **argv)
{
    unsigned dwell = s_cfg.dwell_s;
    char levels_text[sizeof(s_cfg.levels)];
    char server_text[sizeof(s_cfg.server)];
    snprintf(levels_text, sizeof(levels_text), "%s", s_cfg.levels);
    snprintf(server_text, sizeof(server_text), "%s", s_cfg.server);

    /* run [<seconds>] [<levels>] [server <host>[:<port>]]. One positional is
     * levels if it has a comma and seconds otherwise, so a single level needs
     * its seconds in front of it: `run 20 14`. */
    int i = 1;
    int npos = 0;
    while (i + npos < argc && strcasecmp(argv[i + npos], "server") != 0) {
        npos++;
    }
    if (npos > 2) {
        STRRES_PRINTF(STR_WIFI_TEST_USAGE_RUN);
        return -1;
    }
    bool have_seconds = npos == 2 || (npos == 1 && !strchr(argv[i], ','));
    if (have_seconds) {
        int v;
        if (cli_parse_int_arg(argv[i], &v) < 0 || v < 5 || v > 600) {
            STRRES_ERROR(STR_WIFI_TEST_BAD_SECONDS);
            return -1;
        }
        dwell = (unsigned)v;
        i++;
        npos--;
    }
    if (npos == 1) {
        snprintf(levels_text, sizeof(levels_text), "%s", argv[i]);
        i++;
    }
    if (i < argc) {
        if (i + 2 != argc) {
            STRRES_PRINTF(STR_WIFI_TEST_USAGE_RUN);
            return -1;
        }
        snprintf(server_text, sizeof(server_text), "%s", argv[i + 1]);
    }

    int levels[MAX_LEVELS];
    size_t nlevels = 0;
    if (!parse_levels(levels_text, levels, &nlevels)) {
        STRRES_ERROR(STR_WIFI_TEST_BAD_LEVELS);
        return -1;
    }

    wifi_manager_state_t state = wifi_manager_get_state();
    if (state == WIFI_MANAGER_POWERED_OFF) {
        STRRES_ERROR(STR_WIFI_RADIO_OFF);
        return -1;
    }
    if (state == WIFI_MANAGER_AP_MODE) {
        STRRES_ERROR(STR_WIFI_TEST_AP_MODE);
        return -1;
    }

    char ssids[MAX_NETWORKS][33];
    size_t nnets = 0;
    wifi_manager_get_known_networks(ssids, MAX_NETWORKS, &nnets);
    if (nnets == 0) {
        STRRES_ERROR(STR_WIFI_TEST_NO_NETWORKS);
        return -1;
    }

    if (server_text[0] == '\0') {
        STRRES_ERROR(STR_WIFI_TEST_NO_SERVER);
        return -1;
    }
    /* Resolved now, while the link is whatever it was: a name that will not
     * resolve should fail before a minute of sweeping, not at its first step. */
    esp_ip4_addr_t server = {0};
    uint16_t port = IPERF_DEFAULT_PORT;
    if (wifi_parse_iperf_target(server_text, &server, &port) < 0) {
        STRRES_ERROR(STR_WIFI_TEST_SERVER_BAD_TARGET, server_text);
        return -1;
    }

    /* The sweep owns iperf and the power ceiling from here. */
    wifi_iperf_stop();
    int prior_power = wifi_tx_power_get();

    unsigned steps = (unsigned)(nnets * nlevels);
    STRRES_PRINTF(STR_WIFI_TEST_PLAN, (unsigned)nnets, nnets == 1 ? "" : "s", (unsigned)nlevels,
                  nlevels == 1 ? "" : "s", dwell, steps * (dwell + 4));

    unsigned saved_dwell = s_cfg.dwell_s;
    s_cfg.dwell_s = dwell;           /* run_step() reads it; restored below */
    s_nsteps = 0;
    for (size_t n = 0; n < nnets; n++) {
        for (size_t l = 0; l < nlevels; l++) {
            run_step(&s_steps[s_nsteps++], ssids[n], levels[l], &server, port);
        }
    }
    s_cfg.dwell_s = saved_dwell;
    s_ran = true;

    /* Put everything back: the user's ceiling, normal network selection. The
     * manager is left on whichever network the sweep ended on until it next has
     * a reason to move. */
    wifi_tx_power_set(prior_power);
    wifi_manager_connect_to(NULL);
    wifi_manager_scan_and_connect();

    print_summary();
    return 0;
}
