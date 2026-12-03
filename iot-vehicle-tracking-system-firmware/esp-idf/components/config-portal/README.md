# Local configuration portal transport

This component owns the temporary setup Wi-Fi network, captive DNS responder,
HTTP authentication and a single bounded request/reply mailbox. The app task
owns device configuration, permissions, validation, transactions, flash writes,
maintenance deadlines and radio coordination. No HTTP handler reads app state.

Call `config_portal_init()` once with a unique SSID, a printable 12–63-byte WPA2
password and a separate printable 16–64-byte setup secret. Empty or identical
credentials are rejected; the component never falls back to an open network.
Factory setup must supply and hand over the unique credentials. They must not
be copied from the cloud authentication token or shared across the fleet.

The app calls `config_portal_start()` only after admitting maintenance and
stopping OBD. It polls `config_portal_take_request()` and responds with
`config_portal_respond(ticket, http_status, json)`. Requests and responses are
copied; the app must not retain pointers into the adapter. Request bodies are
limited to 2,048 bytes and replies to 3,072 bytes. The single HTTP worker waits
at most two seconds. Responses to expired tickets are ignored. After a close
or reboot response, defer shutdown until a subsequent app tick so the HTTP
worker can transmit it.

`config_portal_stop()` revokes authentication and stops HTTP, DNS and the Wi-Fi
resources it created. The DNS task owns its socket until acknowledging stop.
NVS, TCP/IP and the shared default event loop are not erased or destroyed. The
adapter refuses to start when another default Wi-Fi AP interface already exists.
The app must retry/report a stop failure rather than assuming the radios stopped.

## Browser flow and API

The app's qualified 3-second BOOT/GPIO0 hold opens the setup SSID from any FSM or
ignition state after OBD stops. A raw wake event does not itself open setup.
Opening/open/stopping reserves the OBD radio; a closed configuration trial does
not reserve it. Existing OTA work continues, with configuration writes locked
until OTA/verification or pending command work completes. Accepted remote/OTA
reboots wait for local input and the setup network to release ownership. Firmware
health confirmation and its failure rollback deadline remain active.
DHCP advertises `192.168.4.1` as gateway and DNS. DNS A questions, including those
with EDNS0, resolve to that address. Captive HTTP probes receive a 303 redirect
with a nonempty HTML link to that canonical origin. Connect to the SSID and tap
the phone/PC's network sign-in notification. The manual URL remains available
when the OS does not show a captive login window. HTML/CSS/JavaScript are embedded
in the app image; no Internet resources are loaded.

`POST /api/session` accepts `{"setup_secret":"..."}` and returns a random 64-hex
bearer token. Subsequent API calls send `Authorization: Bearer <token>`. The
browser keeps that token in memory only. Login attempts are rate limited, and
sessions expire after five minutes without authenticated API traffic or a total
of fifteen minutes. App maintenance lifetime limits apply independently. `DELETE
/api/session` revokes the token. All mutations require the canonical Host and an
Origin of `http://192.168.4.1` (explicit `:80` is accepted). Other origins are
rejected and no CORS permissions are returned. This is HTTP carried over the
per-device protected Wi-Fi network; it is not application-layer TLS encryption.

Authenticated app operations:

| Route | App operation |
| --- | --- |
| `GET /api/status` | `CONFIG_PORTAL_STATUS` |
| `GET /api/config` | `CONFIG_PORTAL_CONFIG` |
| `POST /api/config/validate` | `CONFIG_PORTAL_VALIDATE` |
| `POST /api/config/transactions` | `CONFIG_PORTAL_STAGE` |
| `GET /api/config/transactions/{32-lowercase-hex-ID}` | `CONFIG_PORTAL_TRANSACTION` |
| `POST /api/config/transactions/{ID}/confirm` | `CONFIG_PORTAL_CONFIRM` |
| `POST /api/config/transactions/{ID}/cancel` | `CONFIG_PORTAL_CANCEL` |
| `POST /api/portal/close` | `CONFIG_PORTAL_CLOSE` |

Configuration mutations carry `{expected_revision, config:{...partial fields}}`.
Secret inputs left empty preserve the stored values. Clearing the broker
password requires `config.clear_mqtt_password=true`. The app masks all secret
fields on reads. The UI stores only the last transaction ID in sessionStorage
to resume viewing a trial after reauthentication; setup credentials and tokens
are never persisted by the browser.

## Verification boundary

SDK-free helper fixtures under `tests/` check malformed DNS packets, output
bounds, origin restrictions, credential limits and transaction paths. Target
compilation and runtime checks must also cover repeated start/stop, malformed
or slow HTTP requests, mailbox timeout/races, authentication expiry, phone
captive-window behavior and recovery of OBD/sleep after maintenance. Pure helper
tests do not prove Wi-Fi current consumption or physical coexistence behavior.
