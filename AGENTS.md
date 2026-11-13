# AGENTS.md

Orientation for anyone — human or agent — working in this project. Read this
before changing code; it should save most of a codebase scan. `docs/` is the
user-facing manual, one page per group with every command documented, so consult
`docs/<group>.md` rather than reverse-engineering behaviour from source.
`README.md` is the front door.

## What this is

An ESP-IDF application that turns any ESP32-series board into a CLI-driven
bring-up rig, built from the `idf_template` template. The parts every project
needs — configuration, WiFi, mDNS, NTP, MQTT, the command shell, HTTP, OTA — and
every device driver live in **shared components** in a separate repository
(`esp_components`), fetched by tag; see `main/idf_component.yml`. What is *here*
is the part specific to a bring-up rig: the commands.

That split is the whole design. If you find yourself editing a shared component
to make this project work, ask first whether the component is missing a general
capability or whether this project is reaching through an abstraction it should
be using. `wifi_manager_scan()` exists because the answer was the former — see
"Things that will bite".

ESP-IDF **v6.0.2**. C11, `-Wall -Wextra -Werror` on `main`.

Targets built against: **ESP32-C3** (the sensor board on the bench) and
**ESP32-S3**; several board presets are for the ESP32.

## Layout

```
components/strres/          string resources: the reader, and the JSON->blob
                            compiler the build runs (headed for esp_components)
config/config_schema.json   the ONE description of this device's configuration
strings/<locale>/           user-visible prose, one JSON file per command group
fs/                         LittleFS image contents; config.json and the
                            compiled str/ are gitignored
main/
  main.c                    app_main: bring-up order, and the reasons for it
  app_console.c             THE wiring point: every group and command is here
  config_reader.{c,h}       loads the config; dispatches sections to their owners
  app_status.{c,h}          what this device reports
  app_http.{c,h}            this project's HTTP routes
  app_bringup.h             the includes every command module wants
  audio/                    i2s_bus.c (transport), tone.c (the player: packing,
                            bus writes, rate measurement -- the waveform is the
                            `tone_gen` component),
                            capture.c (input statistics, FFT, tone detection),
                            pcm_stats.c (the statistics), audio.c (the group + codec registry), codec_*.c,
                            stream_common.c (the open microphone as an `audio_stream` source, and the
                            words for a refusal), usb_stream.c (`audio-usb`), net_stream.c (`audio-net`
                            and its HTTP handler)
  board/board.c             named pinouts and per-subsystem setup presets
  display/                  display.c (SPI transport, panel registry, test
                            patterns), panel_st7789.c
  gpio/                     gpio.c (set/read/aread/blink/short/rc/survey), pwm.c
  i2c/                      i2c.c (bus/scan/read) plus the console half of each
                            part: ina219_cmd.c, ina226_cmd.c, ina237_cmd.c,
                            sht4x_cmd.c, nau7802_cmd.c, lm75bdp_cmd.c,
                            rx8130ce_cmd.c, aw9523b_cmd.c, pi4ioe5v6408_cmd.c
  loadcell/hx711_cmd.c      the console half; the driver is the hx711 component
  sd/sd.c                   SD over SPI / 1-bit / 4-bit, benchmarks, clock sweep
  spi/spi.c                 SPI master
  sys/sys_hw.c              the chip half of `sys`: chip info, lfxtal
  touch/touch.c             capacitive touch pads
  uart/uart.c               auxiliary UART, separate from the console
  wifi/wifi.c               the bring-up half of WiFi, layered on wifi_manager
  wifi/wifi_test.c          `wifi-test`: the TX-power sweep (join, uplink iperf, ping)
partitions/                 A/B OTA layouts for 4/8/16 MB
patches/                    shared-component changes this project needs but
                            that are not tagged in esp_components yet
tools/                      flashing, OTA upload, status, MQTT tail, console
                            driver (bringup.py), docs check (check_docs.py)
```

**The subdirectories under `main/` are plain source folders, not ESP-IDF
components.** IDF only auto-discovers components under `components/` or
`EXTRA_COMPONENT_DIRS`, so an `idf_component_register()` in `main/gpio/` would be
silently ignored. **A new file must be added to `SRCS` in `main/CMakeLists.txt`**
or it is never compiled, silently.

## How a command works

1. The serial reader (in the `cli` component) or `cli_web` receives a line. Both
   call `cli_submit()`, which queues it for a single executor task — so commands
   never run concurrently and modules need no locking of their own.
2. `cli_execute()` resolves `<group> <command>` against the registered groups,
   case-folding *command tokens only* (argument values keep their case).
3. The command receives `argv[0] == its own name`. So `gpio set 19 true` reaches
   `cmd_gpio_set()` as `argc=3`, `argv={"set","19","true"}`.

**Every command line is exactly two tokens.** There is no current group and no
way to stand inside one; depth is a hyphenated group name (`i2c-nau7802`,
`gpio-pwm`), never a third token. See the note at the top of `cli.h` for the two
failure modes the nested menus this replaced brought with them.

## Adding things

**A command.** Implement `int cmd_<module>_<name>(int argc, char **argv)` in the
module's `.c`, declare it in the module's `.h`, add a `cli_command_t` row to the
group in `app_console.c`, and document it under a matching heading in
`docs/<group>.md`. `./tools/check_docs.py` fails if you skip the last step.

**A user-visible string.** Add it to `strings/en-US/<group>.json` and print it
with `STRRES_PRINTF(STR_<GROUP>_<KEY>)`. The id is generated, so a rebuild is
enough — but it is a *re-configure*, and `idf.py build` does that on its own
because the JSON is a configure dependency. A group whose help text has moved
also needs a `cli_command_text_t` array parallel to its command table; the
`_Static_assert` beside `i2c_text[]` is the pattern, and it catches the rows
drifting out of step.

**A group.** A `cli_command_t[]` and a `cli_group_t` in `app_console.c`, a row in
the `groups[]` array, and an entry in `PAGE` in `tools/check_docs.py` naming the
docs page that covers it.

**Test signals** -- tones, sweeps and DTMF -- are the `tone_gen` component: mono `int16`,
a pull model, no heap. `tone.c` only packs those samples into the bus frame and writes
them, and `audio_play_dtmf()` reuses the same player. Do not add waveform code to
`tone.c`; add it to the component, where its host test (`make -C
../esp_components/tone_gen/test`) can check it.

**Streaming a microphone** is three components in `esp_components`: `audio_stream` (resolve a
request against the source, decimate a raw PDM source, convert, run the stream task, a WAV
header, and a buffer-and-drain queue that lives in PSRAM when there is some), and one sink each,
`audio_stream_usb` and `audio_stream_http`. What is here is the console half: `stream_common.c`
describes the open receiver (`audio_bus_*`) as an `audio_stream_source_t` and words the refusals,
`usb_stream.c` and `net_stream.c` are the two groups. A new transport is a new sink component,
not code in `main/`; a new refusal is a code in `audio_stream_why_t` and a row in `stream_report()`.

**Codecs** attach through `audio_codec_t`. `es8311` and `nau8822` are both
register-driver components in `esp_components` plus a `codec_*.c` shim here. The ES8311
has no MCLK pin on the Cardputer Adv and clocks from the bit clock.

**Raw PDM decimation** is the `pdm_decimator` component (any channel count, two
filters, a portable C stage 2 beside the S3 vector one). `i2s_bus.c` owns the receiver
and feeds it; `audio pdmbench` checks the vector stage against the C one on the chip.

**A device driver.** It goes in `esp_components`, not here. What lives here is
the `_cmd.c` shim: argument parsing, which parts the user has configured, and
every line of text. The component must never include `diag.h` or format prose —
verify with `grep -rn "diag_printf\|diag_error" ../esp_components/<name>/`, which
must be empty.

**A configuration section.** Add a `$ref` to `config/config_schema.json` naming
the component that owns the schema, add the field to `app_config_full_t` and a
`SECTION_PARSER_<name>` line in `config_reader.c`. Forgetting the last step does
not compile.

**An HTTP route.** A `http_route_t` row in `app_http.c`. Set `require_auth` on
anything that exposes credentials or changes the device.

## Conventions

- **Never `printf()`.** Use `diag_printf()`, or output never reaches the web
  console. `ESP_LOGx` is already routed through the same fan-out.
- **Prose belongs in `strings/`, not in a literal.** A sentence a user reads is
  authored in `strings/en-US/<group>.json`, compiled to the `res` partition, and
  printed with `STRRES_PRINTF()` / `STRRES_ERROR()` naming a generated
  `STR_<GROUP>_<KEY>` id. The words then cost one copy of a data partition
  instead of a copy of each OTA slot. Arguments are still checked at compile
  time — see `components/strres/README.md` for how, and for the `[str:04F2]`
  that a missing string prints. Short layout fragments (a column separator, a
  lone `"\n"`) stay literals: a two-byte id plus a lookup costs more than they
  do. So does anything printed before `strres_init()` succeeds.
- **A sentence that has to be a *value* is the one hard case.** Almost all prose
  is printed and never held, which `STRRES_PRINTF()` covers. The exceptions are
  text that goes to two sinks (`sd.c`'s benchmark tables, which the console
  shows and the results file keeps) and text that sits inside a wider sentence
  as a `%s` (why a pin cannot be driven, a codec's input name, the description
  column of `i2c identify`). Do not solve that by leaving the fragment a literal
  and moving the frame — that keeps the words in the image and moves the part
  that costs nothing. Either split it into whole sentences behind a branch,
  which is usually right, or resolve the id with `app_str()` into a caller-owned
  buffer. Prose that travels between functions travels as a `strres_id_t`, never
  as a `const char *`.
- **Report failures with `diag_error()`** — it prefixes `ERR:` so a host script
  can detect failure without parsing prose — and return `-1`; return `0` on
  success. Usage complaints are printed as `Usage: ...`.
- **Parse arguments with `cli_parse_*`**, never `atoi()`. They consume the whole
  token, so `gpio read foo` is an error rather than a read of pin 0.
- **A message that names a command must name it in full.** `run 'tare' first` was
  correct when you could stand inside a menu and is wrong now; it has to be `run
  'i2c-nau7802 tare' first`. This is the single most common way to break the
  manual and the error messages at once, and it is invisible until someone is
  already stuck. `tools/check_docs.py` catches the docs half.
- **`main` must never set `REQUIRES` or `PRIV_REQUIRES`.** `project.cmake` grants
  it an implicit dependency on every component in the build *only* while both are
  unset; naming one silently strips the rest.
- Output is line-oriented and script-friendly: one record per line.

## Things that will bite

- **`idf.py flash` is not enough.** It writes `ota_0` while the bootloader
  follows `otadata`, so after an OTA a plain flash leaves the device running the
  old firmware, silently. Use `tools/flash_a.py`.
- **`wifi-test run` blocks the shell and drops the web console.** It rejoins at every
  power level, so run it from serial; there is no abort, a reset ends it. It owns
  iperf and the TX-power ceiling while it runs (`wifi_iperf_set_hook()`,
  `wifi_tx_power_set()`) and restores the ceiling after. It pins `wifi_manager` to one
  network with `wifi_manager_connect_to()` and clears the pin at the end.
- **Do not call `esp_wifi_scan_start()` from this project.** `wifi_manager` owns
  the WiFi driver and its `WIFI_EVENT_SCAN_DONE` handler consumes or clears the
  records before a blocking scan started here returns — the command reports no
  access points while the manager's log names three. Use `wifi_manager_scan()`.
  The same reasoning covers the rest of the radio: ask the manager to change
  state, do not reach around it.
- **One SPI host, except for the display.** `BP_SPI_HOST_ID` (`SPI2_HOST`) is
  shared by the `spi` and `sd` groups; on the C3 it is the only general-purpose
  host. Each refuses rather than stealing it, via the mirrored
  `spi_group_owns_host()` and `sd_owns_spi_host()`. `display` uses
  `BP_DISPLAY_SPI_HOST`, which is `SPI3_HOST` on chips that have a third host
  (ESP32, S3) — so a display and an SD card can run together there. The C3 has
  no SPI3, so `BP_DISPLAY_SPI_HOST` falls back to `SPI2_HOST` and `display`
  joins the same three-way refusal via `display_owns_spi_host()`; on chips with
  SPI3 that check never fires, which is intended.
- **The default S3 build enables octal PSRAM, which boards without it cannot boot.**
  It claims GPIO 33-37 too. The Sinn board (ESP32-S3FH4R2, quad PSRAM) puts its I2C
  bus and NAU7802 DRDY on 35-37, so build it with `sdkconfig.defaults.sinn` in a
  separate `build_sinn` directory; the command is in `docs/board.md`. The
  Cardputer Adv has no PSRAM at all and builds with `sdkconfig.defaults.adv` into
  `build_adv` for the same reason. Generated `sdkconfig.<board>` files stay untracked.
- **SD host peripheral is chip-dependent.** `sd mmc` is behind
  `SOC_SDMMC_HOST_SUPPORTED`; it exists on the S3 and not on the C3.
- **SD bring-up is deliberately two-stage.** `sd spi` / `sd mmc` init the host and
  card; FAT is mounted only when `sd bench` needs it. A blank or non-FAT card must
  still report its identity and still be measurable.
- **`audio/i2s_bus.c` is the only file that includes `driver/i2s_*.h`**, which is
  what keeps the `#if SOC_I2S_SUPPORTED` guard to one file; the `#else` half
  provides stubs so everything above builds on a chip with no I2S.
- **One microphone stream at a time, across both sinks.** `audio-usb` and `audio-net` read the
  same receiver, and two readers would each get every other block, so `audio_stream_start()`
  refuses the second with `AUDIO_STREAM_ERR_BUSY` and `stream_report_start_error()` names the
  owner. The owner tags (`"audio-usb"`, `"audio-net"`) are the group names on purpose: the
  message says `run '<owner> stop' first`. A USB stream that ended by itself keeps its place
  until `audio-usb stop` (the device is still up); an HTTP one frees it at once.
- **`audio-net` does not stream from the httpd task.** `audio_stream_http_serve()`
  takes an async copy of the request so the handler returns at once; the shared server is also the
  web console's. Async requests are exempt from the server's LRU purge. The route is
  `require_auth`: it is what the microphones hear.
- **A new component needs a commit and a tag before this project can build it, even with
  `ESP_COMPONENTS_DIR`.** The component manager reads each component's files from its tagged
  commit and checks the tag exists on the remote, whatever the override says. To build before
  pushing, make the commit and annotated tags locally in `esp_components`, then point git at the
  local repo and the manager at a throwaway cache so nothing of yours is touched:
  `IDF_COMPONENT_CACHE_PATH=/tmp/cm GIT_CONFIG_COUNT=1
  GIT_CONFIG_KEY_0=url.file:///abs/esp_components.insteadOf
  GIT_CONFIG_VALUE_0=https://github.com/benvonhandorf/esp_components.git idf.py ... build`.
  Restore `dependencies.lock` afterwards (`git checkout dependencies.lock`) and regenerate it with
  `idf.py reconfigure` once the tags are pushed.
- **Two codecs attach at once, one per direction.** `detach()` powers a part down,
  so a single slot would make attaching a microphone silently stop the amplifier.
- **`audio bus` leaves the transmitter running**, sending silence. Codecs mute or
  reset when their clocks stop, and cycling the clock around every tone pops an
  amplifier.
- **A supplied scale factor is gain-specific**, in both load-cell drivers, and
  `weight` refuses when a factor is set with no tare. See `docs/i2c.md` and
  `docs/loadcell.md`; both explain why, and both are easy to undo by accident.
- **A PDM microphone with an ultrasonic mode must not be started in it.** The
  SPH0641LU4H-1 wants 1-2.475 MHz first, then 3.072-4.8 MHz. `audio pdmultra`
  does that on one open channel (`audio_bus_open_pdm_ultra()`); closing and
  reopening the receiver stops the clock and loses the standard-mode entry.
- **Ultrasonic capture is CPU-bound.** 300 kHz stereo is 1.2 MB/s of raw words,
  decimated in software. At 160 MHz or `-Og` the receiver overruns silently and
  the spectrum floor is 20 dB too high; the `pdm_decimator` component builds itself `-O2`, `capture.c` and
  `pcm_stats.c` are `-O2` here, and the S3 defaults to 240 MHz. `audio pdmbits dump` plus a host decimator is
  how to tell an overrun from a real floor.
- **`audio-usb start` ends the serial console.** The USB device and USB-Serial-JTAG
  share the S3's one PHY, so the port is gone until reset; `start timeout <s>` resets the
  chip afterwards, which is how to bench it without touching the board. Control during a
  stream is the web console only. One USB packet holds 712 bytes on the S3 (the controller's
  FIFO RAM, not the bus), which is what `audio-usb config` validates against; the `usb_mic`
  component owns that arithmetic and its host test.
- **Raw PDM captures one line only; use `audio pdm` for more.** `pdm_raw` with two lines
  delivers the first line's pair twice (`[A, B, A', B']`) and ignores the second line, even
  with the slot mask applied before the GPIOs and `rx_tdm_tot_chan_num` widened, as ESP-IDF's
  PDM RX usage note describes. `audio_bus_open_pdm_lines()` (hardware filter, mask set the
  same way) does give four channels from two lines.
- **A raw PDM receiver's `bclk_hz` from the driver is twice the pin's clock.** The pin runs
  at 32 x `rate`; `audio_bus_pdm_clk_hz()` returns that for raw receivers.
- **The image is on trial after an OTA.** `app_main()` confirms it at the very
  end, so firmware that crashes during start-up rolls back on the next reset. Do
  not move that call earlier.
- **A component's own pins outrank this project's.** `cli_web` names the `cli`
  tag it wants, and the solver takes that over the direct pin here **without
  reporting a conflict** — so bumping `cli` alone resolved the old version and
  the build failed on a type the requested tag plainly defines. Retagging a
  component means retagging every sibling that pins it. `main/idf_component.yml`
  states an intention; `dependencies.lock` states the fact, and the extracted
  source under `managed_components/` is the only thing the compiler sees. When a
  bump will not take, delete `dependencies.lock` and the affected
  `managed_components/<name>`, then `idf.py reconfigure` — a stale lock is
  sticky enough to report a change it then does not make. See
  `patches/README.md`, which also covers why `git push --follow-tags` silently
  fails to push a tag made with plain `git tag`.
- **A shared component is pinned to a git tag, not a version range.** To work on a
  component and this project together, build with
  `-DESP_COMPONENTS_DIR=/abs/path` — use an **absolute** path, since CMake
  resolves a relative one against the build directory. That build rewrites
  `dependencies.lock` with local paths; committing it would un-pin the project for
  everyone. `idf.py reconfigure` puts the pins back — check `git diff` before
  committing after working that way. Anything changed that way has to be committed
  and tagged in `esp_components`, **and pushed**, before a plain `idf.py build`
  resolves it.
- **`dependencies.lock` is committed and target-specific.** `idf.py set-target`
  rewrites it. That churn belongs in the commit.
- **`sdkconfig` is generated and gitignored.** Edit `sdkconfig.defaults` or
  `sdkconfig.defaults.<target>`, then `idf.py reconfigure`.
- **`.vscode/settings.json` sets `IDF_TARGET` as an environment variable**, which
  outranks everything else. Build from a plain shell to avoid a cache mismatch.
- **Flash is getting tight, but less so.** The image is 1.54 MB against a
  1.69 MB OTA slot on 4 MB parts (ESP32-C3), with ~223 kB spare. Moving every
  command group's prose to the `res` partition rather than the slot, where it
  was duplicated across both, bought 58 kB; the ES8311 codec, DTMF and the
  Cardputer Adv preset have since spent some of it. `strings/en-US/` is
  31 files and 65 kB of `.sr` blobs in a partition that is still 446 kB empty.
  What is left in `main/` is short labels a lookup would cost more than -- reset
  reasons, "pull-up", "driven low" -- plus the boot-time `ESP_LOG` lines and the
  HTTP responses in `app_http.c`, which are not console prose. Adding another
  large subsystem is now a question for `.text`, not for the words.

## Verifying a change

```sh
idf.py build                       # -Werror is on for main
./tools/check_docs.py              # commands and the manual agree
make -C components/strres/test     # the string blob format and its reader
./tools/flash_a.py -p /dev/ttyACM0 # writes res as well as ota_0
./tools/bringup.py "sys info" "i2c scan"
```

`idf.py flash` writes `res`, so a build whose strings changed must be flashed,
not OTA'd, or every migrated line comes out as `[str:XXXX]`. That is the
catalogue check doing its job rather than a bug — see `components/strres/README.md`.

There is no test suite here; the components carry host tests for the arithmetic
that fails silently (`make -C ../esp_components/js2c/test`). Verification of this
project is a build, the docs check, and running commands on hardware.
