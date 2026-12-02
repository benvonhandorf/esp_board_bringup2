# wifi-test

[← Command reference](README.md) · [Project README](../README.md)

A TX-power sweep over the known networks, for judging a change to the RF chain
(matching network, antenna, layout) or comparing boards. At each power level it
joins the network afresh, runs TCP uplink traffic to an iperf2 server with pings to
the gateway alongside, and reports whether the link held and how fast it was. The
manual version is [`wifi txpower`](wifi.md#txpower-dbmdefault), `wifi connect`,
`wifi iperf` and `wifi netstats` by hand at every level.

**It blocks the shell for its whole length and must be run from serial.** Every
step rejoins, which drops the web console, and there is no abort: the plan line
prints the estimated time first, and a reset ends a run. This is deliberate. A
sweep running in the background would let `wifi txpower` or `wifi off` change the
radio mid-step, and the numbers would describe a link nobody set up.

The networks swept are the ones `wifi_manager` holds: those in `config.json` plus
any added with [`wifi connect`](wifi.md#connect-ssid-password) since boot. Up to
four.

## `run [<seconds>] [<dBm,dBm,...>] [server <host>[:<port>]]`

Sweeps every known network across every level, `<seconds>` of traffic at each
step (one network at one level). The dwell is per step rather than a total so two
boards with different numbers of networks give comparable figures. Defaults come
from `config.json` (see [`config`](#config)).

One positional argument is read as levels if it has a comma and as seconds
otherwise, so a single level needs its seconds in front: `wifi-test run 20 14`.

```
wifi-test run                       # the configured levels and dwell
wifi-test run 30 20,14,8,5          # 30 s at each of four levels
wifi-test run 10 server nas.lan:5001
```

Each step prints one `STEP` line, so a host script can read the run:

```
STEP net=Oblivion dbm=14 join=ok join_ms=2310 rssi=-48/-52 phy=802.11b/g/n bw=20 MHz up=18.20/12.10/2.40/0z ping=148/150/1.3%/9ms/180ms losses=0 drops=0 PASS
STEP net=Oblivion dbm=20 join=fail join_ms=22000 reason=2
```

| Field | Meaning |
|---|---|
| `join` / `join_ms` | Whether the fresh join succeeded, and how long until connected with an address. |
| `reason` | On a failed join, the driver's last disconnect reason: 2 `AUTH_EXPIRE` (the transmit-side fault described under `wifi txpower`), 15 handshake timeout, 201 no AP found. On a joined step it is the reason for a link loss during the dwell, else 0. |
| `rssi` | Mean/minimum over the dwell, sampled once a second. |
| `phy`, `bw` | Negotiated PHY mode and bandwidth. |
| `up` | Uplink Mbit/s over one-second intervals: mean/minimum/standard deviation, then the number of seconds that carried no traffic (`0z`). Stalls are what a mean hides. |
| `ping` | Gateway pings received/sent, loss, mean and maximum round trip, measured while the uplink is saturating the link. The round trip reads `n/a` when no reply carried a trustworthy time, e.g. when SNTP stepped the clock mid-step on a board that has just booted; loss is still counted. |
| `losses` | Times the link dropped during the dwell (`wifi_manager`'s link-loss counter). |
| `drops` | lwIP link, IP and TCP drops during the dwell. |

A step **passes** when it joined, there were no link losses, no second without
traffic, ping loss within `wifi_test_max_ping_loss_pct`, and a mean uplink of at least
`wifi_test_min_mbps`. The floor is what catches a level that joins and then crawls;
set it to what the board should manage on the network under test. A failed join skips
the traffic and the sweep goes on to the next level: a board that cannot join at
full power is a result, not an error.

After the sweep, a table per network gives one row per level and names the
**highest passing level** and the **best uplink level**. They are often not the
same, as on the Sinn board, which was fastest at 4–5 dBm. `last` shows the
table again.

When it finishes, or finds nothing to do, the sweep restores the transmit-power
ceiling that was set before it and returns `wifi_manager` to its normal choice of
network. The manager stays on whichever network the sweep ended on until it has
a reason to move.

It refuses when the radio is off (naming `wifi on`), when the access point is
running (naming `wifi ap stop`), with no known network, and with no iperf server
or one that will not resolve — the last before any sweeping starts.

### Comparing boards and RF changes

Run the same command on each: same network, same placement, same server, same
levels. Compare the highest passing level, the uplink at that level, and
`ping` loss. Run twice if the two numbers disagree by much; a busy channel moves
them more than a board change does. A board that passes only at low levels, or
whose uplink falls as power rises, is telling you about its output stage.

## `last`

Prints the summary tables of the last sweep since boot again, since a long run's
output scrolls away.

## `config`

Shows the settings a `run` uses when not told otherwise. They come from
`config.json`:

| Key | Default | |
|---|---|---|
| `wifi_test_iperf_server` | `sleeperservice.lan:6002` | iperf2 server, `<host>[:<port>]` |
| `wifi_test_levels` | `20,17,14,11,8,5,2` | dBm, comma separated, at most 10, 2 to 20 |
| `wifi_test_dwell_s` | `20` | seconds of traffic per step, 5 to 600 |
| `wifi_test_ping_interval_ms` | `200` | gateway ping interval, 50 to 2000 |
| `wifi_test_max_ping_loss_pct` | `1` | most ping loss a passing step may show |
| `wifi_test_min_mbps` | `5` | least mean uplink a passing step may show; 0 disables |

## Not measured yet

Downlink throughput is not run. The iperf component has no reverse mode, so it
needs iperf2's dual-test handshake, which depends on how the server is started.
Uplink is the direction transmit power affects, which is why it comes first.
