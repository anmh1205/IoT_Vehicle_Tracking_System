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

On a cold boot with incomplete device configuration, the app requests a five
minute setup window. A deep-sleep wake does not reopen setup. On a configured
device, connect a USB host and send this line on the configured console:

```text
portal start
```

The request waits for known ignition OFF, no active/pending-verification OTA and
no scheduled restart or blocking command. The app stops OBD before opening the
AP. A USB power-only cable is not a service console. The console input path must
be verified on the actual board/console configuration.

Connect to the setup Wi-Fi, open `http://192.168.4.1/`, and authenticate with the
setup secret. The page, scripts and styles are embedded in the firmware and work
without Internet. A captive-network pop-up is a convenience; the direct URL is
always the supported fallback. The browser keeps its session token in memory.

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
expires after five minutes in a safe maintenance window; a transaction admits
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
after completed cancellation. Unknown ignition/ignition ON defers disruptive reboot.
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
OTA/restart operations are excluded while maintenance owns the device. Every
sleep mode, including simulated sleep, is inhibited during maintenance. Closing,
expiry or ignition ON revokes the portal and restores normal FSM control;
partial adapter cleanup remains busy and is retried. Once actual portal radio
ownership ends, the app reconciles OBD demand even if maintenance delayed the
one-time transition into driving.

## Validation and acceptance

Run `python -m pytest tests -q` for host regressions, including configuration
patches, transaction failure injection, app maintenance, transport input and
factory record generation. Build with the feature enabled and disabled and
check partition fit. Use sanitizer-enabled host tests in a supported environment.

Before enabling the feature on fleet devices, bench checks must demonstrate USB
activation, Android/iPhone access, repeated start/stop, OBD and sleep recovery,
current consumption, and real power cuts during each persistence phase. Mock UI
and host failure-injection tests do not establish those physical results.
