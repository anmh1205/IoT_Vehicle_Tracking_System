# ESP32 local configuration portal

The ESP32-S3 serves a temporary browser interface for its own identity, cellular
and MQTT connection settings, OBD target and operating policy. Settings are
validated and saved locally in NVS. The portal does not require a backend login,
change cloud configuration, or ask a server to approve settings. MQTT connectivity
is diagnostic information; it does not prove that a payload token is accepted.

## Enable and prepare a device

The feature defaults off. Enable **IVTS > Enable local maintenance configuration
portal** in `idf.py menuconfig`. `sdkconfig.portal.defaults` is the corresponding
opt-in defaults file for a fresh build. CI builds both configurations on IDF
5.5.3. Target builds on IDF 6.1 are also checked during development. The existing
16 MB partition table and 1.5 MiB application slots are retained.

Each device needs unique Wi-Fi and setup credentials in the separate
`ivts/portal_setup` NVS record. Generate factory handover material outside the
repository:

```sh
python tools/generate_portal_setup.py --output-dir /private/factory/device-001
```

The tool creates a versioned binary record, `setup.json` for secure handover, and
an NVS CSV. The CSV is input to the factory partition-image assembly process; it
is not an upgrade image for an existing tracker. Merge it with other required
factory records. Never replace an existing device's NVS partition with this CSV:
that would remove its configuration, session, boot counter and command records.
The tool does not flash anything. Missing/invalid credentials keep the portal
closed. Credentials and generated partition images must remain outside Git.

The setup SSID is `IVTS-Setup-` followed by the last three bytes of the Wi-Fi AP
MAC address. The WPA2 password and the separate web setup secret are in the
device's private handover file. No common password or open-AP fallback exists.

## Open and use the portal

Hold **BOOT (GPIO0) for 3 seconds** after the firmware has started. The button is
active low with a pull-up, sampled every 20 ms with 30 ms debounce. The hold is
measured from the first observed LOW; a release before 3000 ms cancels it. Holding
longer produces one request; a debounced release rearms it. USB is not required.
BOOT/GPIO0 also wakes explicit light/deep sleep. Continue holding after wake for
the firmware to observe the full 3 seconds. A short wake press does not open the
portal; a completed hold remains latched even if released before the app polls.
Setup wake has a separate classification and does not synthesize motion.
Do not hold BOOT across power-on/reset: GPIO0 is also the ESP32-S3 download strap.

Entry is available from INIT, ignition checking, DRIVING, PARKED, ALARM,
HEARTBEAT and sleep, including ignition ON or unknown. Ignition changes do not
close the portal. The app reserves the radio while opening and waits for OBD to
stop before starting the AP. A request expires after five minutes if radio
shutdown cannot finish. Repeated holds while requested/open do not queue another
opening or extend the window.

The page is available during an existing OTA download, image verification or
pending command. Configuration validation/save/confirm/cancel returns
`configuration_busy` until that operation finishes, and the UI explains the lock.
Downloads and health checks continue. Accepted command/OTA reboots wait while
local physical input or the setup network owns the device; closing/expiry releases
that hold even if a separate configuration trial remains. A failed running
image's health deadline still triggers normal OTA rollback.

On a cold boot with incomplete device configuration, the app also requests setup.
A timer or motion deep-sleep wake does not reopen it. As an alternative service
entry, connect a USB host and send this line on the configured console:

```text
portal start
```

A USB power-only cable is not a service console. The console input path must be
verified on the actual board/console configuration.

Connect the phone or PC to `IVTS-Setup-xxxxxx` using its device-specific Wi-Fi
password. DHCP advertises `192.168.4.1` as gateway and DNS; the local responder
resolves DNS A queries to the ESP32. HTTP connectivity probes, including Android
`/generate_204`, Apple `/hotspot-detect.html` and Windows `/connecttest.txt`, receive
a redirect with a nonempty HTML body to `http://192.168.4.1/`. Tap the operating
system's sign-in/configure-network notification to open the configuration page,
then authenticate with the separate setup secret. All page assets are embedded.
Notification display and wording depend on the OS and its detection settings;
if none appears, open that HTTP URL directly. HTTPS interception is not supported.
The browser keeps its session token in memory.

The portal shows firmware, supplies, ignition/motion, GNSS, OBD, SD backlog and
heap diagnostics. It accepts device ID/token, APN, broker/port/credentials, OBD
address and validated operating intervals/thresholds. Empty secret inputs keep
existing secrets; an explicit checkbox clears the MQTT password. Reads never
return the stored token or password.

Device ID changes are blocked while identified offline records, a session,
session boundaries or an alarm remain pending. An unprovisioned backlog with no
identity requires explicit adoption before assigning it to a new ID. This avoids
silently replaying old records under another device identity.

## Save and recover

Policy-only changes are committed before being applied on the app task. Network,
identity or OBD changes are staged and require a controlled reboot. The page
shows a transaction ID, which can be recovered from device status after a lost
HTTP response. Reconnect and authenticate after reboot to inspect the trial.

Choose **Keep these settings** to confirm the trial locally or **Cancel** to
request restoration of the previous configuration. Boot checkpoints completion
of that restoration before using the previous settings. An unconfirmed trial
expires after five minutes once configuration writes are available; a transaction admits
at most two automatic trial attempts.

Device identity is protected across that entire transition. If records, a trip,
an alarm, an in-flight capture or unavailable configured storage still bind the
trial Device ID, rollback waits and retains that identity across reboot, including
beyond the attempt budget. The page explains why restoration is blocked. Either
confirm the current identity locally, or let its pending data clear before
restoring. Records that arrive under the old ID after staging instead prevent
the first switch to a new ID. A cancelled identity that has already been restored
is never resurrected by later records belonging to the old ID.

Initial provisioning without a previous valid configuration returns to setup
after completed cancellation. A requested configuration reboot is allowed from
any ignition state after OTA/command work and pending capture/publication finish.
Both broker success and broker failure remain observations for the operator;
neither automatically approves the configuration.

The original `cfg` v3 record remains unchanged until confirmation. The separate
`cfg_trial` v1 record checkpoints staging, attempts, the commit decision and the
pending restoration phase. Boot reconciles interrupted promotion; a committed
decision cannot be cancelled by a later request. Failed checkpoint responses are
reconciled against an authoritative reread before releasing configuration ownership.
Storage faults are reported without erasing NVS. An unresolved recovery error
prevents application startup under an uncertain identity and needs local service
inspection. Runtime retry attempts back off rather than writing flash on every tick.

The app owns configuration, revision checks and NVS operations. HTTP handlers
communicate through a bounded copied mailbox. MQTT configuration commands and
new OTA/restart commands are excluded while maintenance owns the device. Every
sleep mode, including simulated sleep, is inhibited during maintenance. Closing,
or expiry revokes the portal and restores normal FSM control;
partial adapter cleanup remains busy and is retried. Once actual portal radio
ownership ends, the app reconciles OBD demand even if maintenance delayed the
one-time transition into driving.

## Validation and acceptance

Run `python -m pytest tests -q` for host regressions, including configuration
patches, transaction failure injection, app maintenance, transport input and
factory record generation, the exact 2999/3000 ms hold boundary, early release,
debounce, long uptime and sleep wake, every FSM/ignition combination, deferred
reboot ownership, DHCP advertisement and OS
probe responses. Build with the feature enabled and disabled and
check partition fit. Use sanitizer-enabled host tests in a supported environment.
CI runs the portal/transaction boundaries and maintenance reboot regressions
with address and undefined behavior sanitizers in addition to the full host suite.

Before enabling the feature on fleet devices, bench checks must demonstrate BOOT
activation while awake and from light/deep sleep, USB activation, Android/iPhone/
Windows notifications and page access, repeated start/stop, OBD and sleep recovery,
current consumption, and real power cuts during each persistence phase. Mock UI
and host failure-injection tests do not establish those physical results.

## Implementation references

The button-to-AP flow and OS probe handling were compared with
[MEHT-IVM26-ESP32S3 at ef638dae](https://github.com/ME-HIGH-TECH-SOLUTIONS/MEHT-IVM26-ESP32S3/tree/ef638dae7dcc67c742a3026ee3069303a38a0d8a/main/config_portal).
IVTS retains its own app-owned maintenance and configuration lifecycle.
The [ESP-IDF captive portal example](https://github.com/espressif/esp-idf/tree/v5.5.3/examples/protocols/http_server/captive_portal)
documents DNS/HTTP detection and the nonempty redirect response for Apple clients;
the [ESP32-S3 sleep API](https://docs.espressif.com/projects/esp-idf/en/v5.5.3/esp32s3/api-reference/system/sleep_modes.html)
defines independent EXT0 wake and restoring RTC pads to digital GPIO after wake.
