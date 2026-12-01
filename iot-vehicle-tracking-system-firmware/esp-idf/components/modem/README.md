# Modem

The SIM7600 task is the sole UART and AT owner. Other tasks post link and GNSS requests or copy data through the publish slot and command FIFO. The OTA task calls HTTP synchronously. Its URL and output buffers remain valid until the modem task signals completion.

| Source | Responsibility |
| --- | --- |
| `transport/`, `at/` | UART, PWRKEY, PM lock, AT execution, parsing and raw dispatch |
| `services/link.c` | LTE registration, retry backoff and MQTT connection steps |
| `mqtt/` | TLS setup, broker session, QoS 1 publication and command receive |
| `services/http.c`, `services/gnss.c` | HTTPS byte source and GNSS power or fix parsing |
| `mqtt/mqtt_slots.c` | Publish slot, result and command FIFO under one copy mutex |

Public APIs are in `include/modem/modem.h`. Add an LTE step in `services/link.c` and its enum entry in `modem_internal.h`. MQTT setup and command framing are in `mqtt/mqtt_session.c` and `mqtt/mqtt_rx.c`. Deployment selects TLS in app wiring. PWRKEY sequencing and the restart guard live in `transport/modem_power.c`. The PCB routes RESET, which the current task does not use.

### Startup and sleep

The first AT probe distinguishes a responsive module from one that needs PWRKEY. A cold start polls AT and SIM readiness within the existing 12 s startup window. The separate PWRKEY shutdown guard still applies after a power-off pulse. MQTT START result 23 triggers DISC, REL and STOP, followed by one immediate START retry. The retry follows the disconnect and stop result lines and preserves the link generation guard.

For light or simulated sleeps of up to `CONFIG_IVTS_MODEM_RETAIN_MAX_SLEEP_S` (default 300 s), the modem task attempts GNSS shutdown, applies `AT+CFUN=4`, reports link down and releases the UART PM lock. Resume uses `AT+CFUN=1`. The module stays powered, so it can retain GNSS acquisition data. Expect more parked current than with a PWRKEY shutdown. Measure current, register time and TTFF on the deployed module and carrier. The PCB exposes TX and RX with no controllable DTR, so the adapter leaves `AT+CSCLK` alone. Deep sleep, longer sleeps, and rejected RF shutdown fall back to PWRKEY. Set the retention threshold to zero to use PWRKEY for every sleep.

GNSS shutdown tries `AT+CGPS=0` twice, confirming each attempt with `AT+CGPS?` even
after OK, ERROR or timeout. The sleep budget is 2500 ms nominal: two 700 ms stop
deadlines, two 500 ms query deadlines and a 100 ms settling delay before retry.
UART scheduling can add latency. Only a parsed off reply confirms shutdown. Stop
warnings include the command outcome and observed power (`on` or `unknown`); query
warnings distinguish timeout, ERROR and malformed replies. If stop remains
unconfirmed, the task logs `modem sleep gnss=unconfirmed policy=retain` and still
attempts RF-off. It conservatively tracks GNSS as on with unknown state so the
next GNSS demand queries and adopts a running engine. This explicitly trades
potentially higher sleep current for avoiding a full modem shutdown and slow
network startup. A rejected RF-off still uses guarded PWRKEY shutdown.

An engine adopted after an ESP reset has valid on-state but deferred constellation
setup (`mode_checked=false`). Previously that flag made only the first stop query
power after OK; an immediate still-on reply rejected shutdown without retry or a
diagnostic, and the retention gate forced PWRKEY. Later configured sessions could
trust OK without confirmation. The supplied board log does not identify whether
the first stop saw still-on power, ERROR or timeout; the new diagnostics separate
those cases. Shutdown confirmation now follows the same policy for both adopted
and configured sessions.

Power knowledge uses a versioned RTC no-init word across software, panic, watchdog,
deep-sleep, USB and JTAG resets. A supply-related reset or an invalid record starts
with unknown power. An acknowledged retained RF-off resumes at SYNC even when UART
stays silent through the cold-probe window. Powered resets query CFUN; a failed or
malformed reply keeps RF unknown and retries with backoff before SIM/registration.

PWRKEY transitions are recorded as pending before either pulse. Shutdown remains
pending until the pulse, 30-second guard and silent AT probes have completed;
startup remains pending until AT synchronization succeeds. An ESP reset in either
pending state restarts the full guard because the old monotonic clock is no longer
valid. After the guard, queued shutdown bytes are discarded before fresh probes.
AT replies or fresh RX activity prevent a cold-start pulse, including after an
interrupted shutdown. Only three silent exchanges authorize a new startup pulse.
Disconnect URCs during MQTT connect or subscription invalidate stale success
without clearing the shared attempts or backoff. Losses between those steps also
count, once per failed establishment, toward the eight-failure recovery threshold.
Establishment remains active through the final CSQ query; only then does the task
commit UP and clear attempts. A CONNECT error that reinitializes MQTT counts first
and preserves its backoff deadline; failure eight takes precedence over reinitialization.

### GNSS acquisition and polling

- `AT+CGPS?` adopts a session left running across an ESP reset. Otherwise a recent fix on a retained module selects `AT+CGPSHOT` up to two hours since that fix. Up to four hours, `AT+CGPS=1,1` lets the module select its own acquisition mode. When the board RTC is trusted, `AT+CCLK` seeds the module clock for XTRA validity. `CGPSWARM` and direct GNSS position injection require variant-specific verification.
- Once per modem power cycle, the adapter confirms GNSS is off before querying `AT+CGNSSMODE=?` and `AT+CGNSSMODE?`. An adopted engine keeps running and configuration waits until the next start, after confirming GNSS is off. The optional queries and writes use up to 2500 ms of nominal AT deadlines before starting and do not run during shutdown; GNSS suspension uses up to 2500 ms. The V3.00 SIM7600 manual describes an additive mask, with GPS always enabled and bits 0–3 for GLONASS, BeiDou, Galileo, and QZSS. The adapter ranks advertised masks by the number of set bits, prefers the current mask on a tie, and tries up to three candidates after explicit rejections. Other firmware may encode combinations differently, so the actual constellation mapping and acceptance of reported modes need board verification. An unreadable response preserves the current setting. The adapter prefers advertised `dpo_mode=0` to avoid power-saving duty cycling during driving. The setting persists across ignition transitions, and GNSS is stopped during sleep. An accepted change is logged with `activation=reboot` and takes effect on the next modem restart.
- Once MQTT is up, `AT+CGPSXE=1` and `AT+CGPSXDAUTO=1` configure assistance in separate modem loop iterations. The modem decides when its assistance file needs a download. `AT+CGPSXTRADATA?` reports validity and a positive validity selects the assisted automatic start. The first inactive GNSS session can wait up to five seconds for setup before starting standalone. A running session is adopted immediately and stays running while XTRA is configured. The GNSS application note specifies a modem restart to activate a changed XTRA setting. Activation timing and automatic download behavior vary by firmware and need hardware verification. On unavailable commands the adapter continues with standalone GNSS.
- Driving requests a `CGNSSINFO` query at the faster of the driving sampling period and configured slow period. Subsecond polling requests `AT+CGPSNMEARATE=1` (10 Hz NMEA output) and restores `=0` (1 Hz) at the slow rate. Firmware falls back to at least 1 s between fast-mode queries if the command is unsupported, the full fix report is unavailable, fix timestamps show a slower output, or the measured GNSS query and MQTT publish latencies leave too little time. The GNSS budget is one quarter of the requested interval, capped at 125 ms. Any GNSS sample age is measured from the last distinct report. Verify on hardware whether the NMEA output rate changes the underlying `CGNSSINFO` fix rate.

- After a valid fix, a no-fix poll clears it after two consecutive no-fix reads or when the last distinct fix is at least 3,000 ms old. A suppressed poll emits no event, so it cannot refresh sample age.

See sections 3.2.1, 3.2.17, 16, 17 and 19.2.17 of the [SIM7500/SIM7600 AT Command Manual V3.00](https://www.tinytronics.nl/product_files/005073_SIM7500_SIM7600_Series_AT_Command_Manual_V3.00.pdf) and sections 5 and 8 of the [SIM7500/SIM7600 GNSS Application Note V3.00](https://altronics.cl/uploads/sim7600/SIM7500_SIM7600%20Series_GNSS_Application%20Note_V3.00.pdf).
