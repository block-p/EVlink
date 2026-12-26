# EVlink Code Review & Prioritized Fix Plan

Scope: Recent changes (`b232605..c073759`) and surrounding code in `notifications`, `daemon`, `storage`, `bluetooth`, `calls`, and `ui`.
Baseline test run: `12/12` existing tests passed in isolated build `/tmp/evlink-review.320iZ1f6` (`ctest --output-on-failure --timeout 65`, including `daemon-ipc`). No implementation files were modified.

---

## P0 — Critical Correctness & Safety Bugs

### 1. ANCS queue reordering corrupts in-flight notification attribution (Reproduced)
- **Location:** [notifications.c](file:///home/blockp/works/EVlink/src/notifications/notifications.c#L655-L670), [notifications.c](file:///home/blockp/works/EVlink/src/notifications/notifications.c#L202-L214), [notifications.c](file:///home/blockp/works/EVlink/src/notifications/notifications.c#L254-L266)
- **Root cause:** `ancs_notification_changed()` inserts incoming live events (`(flags & 4U) == 0 && event < 2`) before the first pre-existing item (`(item->flags & 4U) != 0`) **starting at `client->pending.head`**. When a pre-existing notification is already in flight (`client->fetching == TRUE`, `client->response_uid == old_uid`), the new live item becomes `client->pending.head` while `client->response_uid` still points to `old_uid`.
- **Observed evidence:** Reproduced with the fake BlueZ ANCS harness (`/tmp/evlink-review.320iZ1f6/experiment`):
  - `After reply for old UID 2712847316: events=1, last uid=42 flags=18 title=Alice`
  - `Next request UID low byte=212 (live=42, old=212)`
  - The old alert's content and flags are emitted under the live alert's UID, and the old UID is then left in the queue and fetched a second time.
- **Additional queue bug:** `g_queue_pop_tail(&client->pending)` on queue overflow (`> 256`) drops `EV_NOTIFICATION_REMOVED` (`event == 2`) and newer items because removals are always appended to the tail.
- **Fix:**
  1. Never insert ahead of `client->pending.head` when `client->fetching` (or `client->has_current`) is `TRUE`; start the scan at `client->fetching && client->pending.head ? client->pending.head->next : client->pending.head` (or store the active `AncsPending` separately outside the waiting queue, which is cleaner and removes the coupling completely).
  2. On overflow (`> 256`), evict the oldest pre-existing item instead of blindly popping the tail (or preserve `event == 2` removals).
- **Verification:** Add a regression test in `tests/unit/notifications_solicitation_test.c` that queues a pre-existing UID, waits for its `GetNotificationAttributes` CP write, injects a live UID (`flags & 4 == 0`), replies with the old UID, and asserts: (a) the emitted event has the old UID and old title, and (b) the next CP write requests the live UID.

### 2. ANCS 3-second timeout + strict UID mismatch drops subsequent live alerts (Reproduced)
- **Location:** [notifications.c](file:///home/blockp/works/EVlink/src/notifications/notifications.c#L20), [notifications.c](file:///home/blockp/works/EVlink/src/notifications/notifications.c#L254-L265)
- **Root cause:** `ANCS_TIMEOUT_SECONDS` was shortened from `8` to `3`. When a response for an older UID arrives after 3 s, the client has already timed out the old UID (emitting an empty notification) and sent the CP request for the next live UID. When the late old response arrives, `ancs_parse_response()` sees `response_uid` mismatch and calls `ancs_finish_current(client, FALSE)`—immediately aborting and discarding the live UID. When the live UID's real reply arrives afterwards, `client->fetching` is `FALSE` and the reply is dropped.
- **Observed evidence:** Reproduced with `/tmp/evlink-review.320iZ1f6/late` (`LATE=1`):
  - `After reply for old UID 2712847316: events=1, last uid=2712847316 flags=18 title=`
  - `Next request UID low byte=42 (live=42, old=212)`
  - `After reply for live UID 42: events=1, last uid=2712847316 title=`
- **Fix:**
  1. Restore `ANCS_TIMEOUT_SECONDS` to `8` (or make it configurable, keeping a safe default for BLE GATT round-trips).
  2. In `ancs_parse_response()`, if the incoming response's command/UID header does not match `client->response_uid`, discard that stale buffer (`g_byte_array_set_size(client->response, 0)`) and keep waiting for the active UID instead of aborting the in-flight live request. Only fail/reset after an actual timeout or if the buffer stays invalid without matching attributes.
- **Verification:** Add a regression test that lets the first request time out, waits for the second (live) request, sends the late reply for UID 1 followed by the real reply for UID 2, and asserts that UID 2 is still delivered with its full title/body.

### 3. `SetDeviceConnected` worker thread races with `evlink_service_stop()` (Code-verified)
- **Location:** [service.c](file:///home/blockp/works/EVlink/src/daemon/service.c#L1606-L1641), [service.c](file:///home/blockp/works/EVlink/src/daemon/service.c#L1749-L1768), [service.c](file:///home/blockp/works/EVlink/src/daemon/service.c#L2420-L2431), [bluez.c](file:///home/blockp/works/EVlink/src/bluetooth/bluez.c#L520-L541)
- **Root cause:** `connect_worker()` runs on a GLib worker thread and reads `job->service->bluez` without holding a ref/lock or incrementing a tracked active-job counter. `evlink_service_stop()` waits only for `pair_jobs` and `active_obex_jobs`, then calls `ev_bluez_close(&service->bluez)`. Also `ev_bluez_set_connected()` ignores `cancellable` and calls `g_dbus_connection_call_sync(..., NULL, error)` with up to a 30 s timeout, so the worker can keep touching a closed `EvBluez` / freed `service` during shutdown.
- **Authorization gap:** Unlike `SelectCallDevice`/`Dial`, `SetDeviceConnected` does not check whether `device_path` is a saved device (or reject unexpected non-`/org/bluez/` object paths explicitly before spawning the worker).
- **Fix:**
  1. Pass a ref to `system_bus` (and `GCancellable *cancellable`) into `ConnectJob` instead of accessing `job->service->bluez` from the worker thread, OR track active connect jobs in `evlink_service_stop()` like `active_obex_jobs`. Passing `g_object_ref(service->bluez.system_bus)` + `g_object_ref(service->shutdown)` is simpler and avoids blocking daemon shutdown for 30 s.
  2. Wire `GCancellable *cancellable` through `ev_bluez_set_connected()` so `evlink_service_stop()` cancels in-flight D-Bus calls promptly.
  3. Validate `g_variant_is_object_path(device_path) && g_str_has_prefix(device_path, "/org/bluez/")` and consider requiring `saved_phone(service, device_path)` (or pairing state) depending on intended UX.
- **Verification:** Add a test/check that triggers `SetDeviceConnected` against a stalled fake BlueZ endpoint, calls `evlink_service_stop()`, and confirms clean exit with no ASan/TSan findings and prompt cancellation.

---

## P1 — High-Impact Functional Bugs

### 4. "Copy OTP" button is invisible when a card has no other actions (Code-verified)
- **Location:** [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L418-L420), [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L597-L605), [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L620-L626), [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L683-L686)
- **Root cause:** `content()` sets `gtk_widget_set_no_show_all(c->actions, TRUE)`. Normal buttons go through `action()`, which explicitly calls `gtk_widget_show_all(w); gtk_widget_show(c->actions);`. `add_otp_action()` packs the OTP button into `c->actions` without calling `gtk_widget_show_all(w)` or `gtk_widget_show(c->actions)`.
- **Impact:** Any OTP SMS from a non-numeric sender (e.g., bank/service short name where `reply_field` and `Send SMS` are skipped) and any OTP notification with no extra action buttons (only Dismiss/Clear) will silently hide the "Copy OTP" button.
- **Fix:** Call `gtk_widget_show_all(w); gtk_widget_show(c->actions);` inside `add_otp_action()`.
- **Verification:** Show an `alert_sms()` with sender `"BANK"` and body `"Verification code: 123456"`, and an `alert_phone()` with only a `"Clear"` action; confirm the "Copy OTP" button is visible and copies the code.

### 5. `extract_otp_code()` produces false positives and picks the wrong number (Reproduced)
- **Location:** [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L549-L585)
- **Root cause:**
  1. `keyword` is checked once across the entire message rather than relative to each candidate number.
  2. The loop breaks on the **first** numeric match regardless of proximity to an OTP keyword.
  3. Any 5–8 digit number is accepted even when `keyword == FALSE` (`len >= 5`).
  4. Minor cleanup: line 572 calls `g_strdelimit(g_strdup(raw), "-", '\0')` (which truncates at `-`), then immediately frees and re-formats it if `'-'` was present.
- **Observed evidence:** Reproduced with `/tmp/evlink-review.320iZ1f6/lookup`:
  - `"Order 123456 shipped"` -> `123456` (false positive)
  - `"Card 4321. Verification code: 987654"` -> `4321` (wrong code)
  - `"کد ورود ۱۲۳-۴۵۶"` -> `123456` (works)
- **Fix:**
  1. Require an OTP keyword (or `G-` prefix) to accept a candidate code, or score candidates instead of taking the first match.
  2. Prefer matches immediately adjacent to / after an OTP keyword (e.g. a two-pass regex: keyword-anchored first, or scoring by byte/char distance from the nearest keyword match).
  3. Reject obvious non-OTP tokens when unanchored (e.g. numbers preceded by `order`, `card`, `invoice`, `$`, etc., and year-like 4-digit numbers).
  4. Replace the `g_strdelimit` + `if (strchr(raw, '-'))` block with a clean hyphen strip (e.g., copy non-`'-'` chars or `g_regex_replace_literal`).
- **Verification:** Add unit tests covering: `"Order 123456 shipped"` (`NULL`), `"Card 4321. Verification code: 987654"` (`"987654"`), `"G-123456"` (`"123456"`), `"کد ورود ۱۲۳-۴۵۶"` (`"123456"`), `"Your balance is 50000"` (`NULL`).

### 6. `ev_database_find_contact_name()` picks wrong country-code match and rejects Persian/Arabic digits (Reproduced)
- **Location:** [database.c](file:///home/blockp/works/EVlink/src/storage/database.c#L367-L407)
- **Root cause:**
  1. SQL filters only on `substr(digits, -10) = ?3` with no ordering preference for an exact full-number match (`digits = full_target`), so `+1 912 345 6789` can beat `+98 912 345 6789` depending on row order.
  2. Input normalization only accepts ASCII digits (`g_ascii_isdigit(*p)`), so Persian (`۰-۹`, U+06F0–U+06F9) and Arabic-Indic (`٠-٩`, U+0660–U+0669) digits are dropped completely.
  3. Stored `cv.value` normalization only strips `' '`, `'-'`, `'('`, `')'`, `'+'`, `'.'` (not `'/'`, non-breaking spaces, or Persian/Arabic digits).
- **Observed evidence:** Reproduced with `/tmp/evlink-review.320iZ1f6/lookup`:
  - Database has `First = +1 912 345 6789`, `Second = +98 912 345 6789`.
  - `+989123456789` -> `First` (wrong contact)
  - `۰۹۱۲۳۴۵۶۷۸۹` -> `none` (failed lookup)
- **Fix:**
  1. Normalize Persian/Arabic-Indic digits in C (and avoid assuming ASCII-only in stored numbers, or normalize when inserting into `contact_values` / add a `normalized_phone` column or SQLite custom function).
  2. Pass both full normalized digits and last-10-digit tail to SQL; add `ORDER BY (digits = ?full) DESC, (c.device_id = ?1) DESC LIMIT 1` (and consider requiring exact match when both numbers include different country codes).
  3. Also strip common separators (`'/'`, U+00A0 NBSP, LRM/RLM bidi marks) during normalization.
- **Verification:** Add unit tests to `tests/unit/core_test.c` covering conflicting country codes (`+1` vs `+98`), Persian/Arabic-Indic digits, and local `0912...` vs `+98912...`.

### 7. Clicking iOS/KDE notification or call popups passes `NULL` `device_id` (Code-verified)
- **Location:** [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L363-L370), [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L454-L470), [alerts.c](file:///home/blockp/works/EVlink/src/daemon/alerts.c#L664-L692)
- **Root cause:** `alert_phone()` only sets `c->device = g_strdup(e->device_id)` when `e->source == EV_NOTIFICATION_SOURCE_ANDROID_ADB` (line 689). `alert_call()` never sets `c->device` at all. When the user clicks the notification or call banner, `card_clicked()` calls `evlink_service_request_open(c->service, kind, c->device, c->number, c->id)` with `c->device == NULL`, so multi-device users are not switched to the alert's phone.
- **Fix:**
  - Set `c->device = g_strdup(service->call_device)` in `alert_call()`.
  - Set `c->device = g_strdup(e->device_id)` unconditionally in `alert_phone()` (before `android_request`).
  - Also pass the sender/number for SMS-app notifications if available, or ensure `apply_open_target()` handles empty `target_id` cleanly.
- **Verification:** Click an iOS ANCS notification while another device is selected in the UI and verify `OpenTarget` carries the iPhone's BlueZ path and selects it.

### 8. ANCS watchdog stops permanently after a single advertisement failure (Code-verified)
- **Location:** [service.c](file:///home/blockp/works/EVlink/src/daemon/service.c#L194-L212), [service.c](file:///home/blockp/works/EVlink/src/daemon/service.c#L223-L234)
- **Root cause:** When `ev_ancs_solicitation_start_finish()` fails, `solicitation_started()` clears `service->ancs_solicitation_device = NULL`. On the next 30 s tick, `ancs_watchdog_cb()` sees `service->ancs_solicitation_device == NULL`, sets `ancs_watchdog_source = 0`, and returns `G_SOURCE_REMOVE`. The watchdog therefore stops retrying after the very first transient BlueZ error.
- **Fix:** Track the desired ANCS solicitation device separately (or derive it from `service->notification_target` when it starts with `"ios:"`), and keep the watchdog alive until the client is authorized, notifications are disabled, or the target changes.
- **Verification:** Fail the first `RegisterAdvertisement` call in a test or fake BlueZ harness and confirm the watchdog retries 30 s later and succeeds.

---

## P2 — Reliability, Performance & UI Bugs

### 9. `ListDevices` blocks daemon main loop on synchronous GATT & UPower D-Bus calls (Code-verified)
- **Location:** [service.c](file:///home/blockp/works/EVlink/src/daemon/service.c#L1662-L1684), [bluez.c](file:///home/blockp/works/EVlink/src/bluetooth/bluez.c#L659-L779)
- **Root cause:** `ListDevices` calls `ev_bluez_get_device_status()` synchronously on the daemon main loop for every saved non-mock device. Each call issues `GetManagedObjects` and can additionally block on `GattCharacteristic1.ReadValue` (1.5 s) plus `UPower.EnumerateDevices` (1 s) and `GetAll` (1 s per UPower device).
- **Additional correctness bug:** `read_upower_battery()` matches `Model` against BlueZ `Alias`/`Name` (case-insensitive) instead of MAC address/serial, so renamed devices miss and duplicate model names (e.g., two `"iPhone"` devices) can report the wrong phone's battery.
- **Fix:**
  1. Cache battery fallback results with a short TTL or fetch `GetManagedObjects` once per `ListDevices` call and perform GATT/UPower fallbacks asynchronously (or in a worker thread with a cache).
  2. In `read_upower_battery()`, match UPower `NativePath`/`Serial` against the BlueZ device address (`Address`) when available before falling back to `Model`.
- **Verification:** Measure `ListDevices` latency with a connected device lacking `Battery1` and with multiple UPower devices; confirm main-loop responsiveness.

### 10. Window edge hover/resize logic runs while maximized and non-titlebar fallback misbehaves (Code-verified)
- **Location:** [cui-window.patch](file:///home/blockp/works/EVlink/src/ui/cui-window.patch#L139-L160), [cui-window.patch](file:///home/blockp/works/EVlink/src/ui/cui-window.patch#L161-L184), [dashboard.c](file:///home/blockp/works/EVlink/src/ui/dashboard.c#L3008-L3015)
- **Root cause:**
  1. In `MotionNotify`, `evlink_hit_edge()` does not check `cui__plat_window_state(app) != CUI_WINDOW_MAXIMIZED`. On a maximized window, hovering edges changes the cursor to a resize handle and `break;` drops `cui_input_mouse_move()`, even though `ButtonPress` refuses to resize.
  2. When `EVLINK_TITLEBAR` is not defined, `dashboard.c` calls `cui_app_restore(NULL)`, which only unminimizes/unmaximizes (it does not raise/focus a normal window, and unmaximizes a maximized window).
- **Fix:**
  1. Guard the `MotionNotify` edge check with `cui__plat_window_state(app) != CUI_WINDOW_MAXIMIZED`.
  2. Cache `_NET_WM_MOVERESIZE` as an `Atom` on `cui__x11` instead of calling `XInternAtom()` on every button press.
  3. Only call `cui_app_restore(NULL)` if `cui_app_window_state(NULL) == CUI_WINDOW_MINIMIZED`.
- **Verification:** Maximize the window and sweep the cursor along all 4 edges/corners; confirm normal cursor and working UI hover near edges.

### 11. `oFono` HFP retry state is not reset on modem change and retries permanent errors (Code-verified)
- **Location:** [ofono.c](file:///home/blockp/works/EVlink/src/calls/ofono.c#L425-L462), [ofono.c](file:///home/blockp/works/EVlink/src/calls/ofono.c#L590-L606)
- **Root cause:**
  1. `activation_begin()` does not reset `manager->activation_retries = 0`. Switching modems after partial retries leaves fewer retries for the new modem.
  2. `activation_set_property_done()` only exempts `.AccessDenied` from retrying; permanent errors (e.g., `.NotSupported`, `.InvalidArguments`, `.UnknownObject`) waste 4 retries (~6 s).
  3. `activation_retry_cb()` checks `manager->bluez_device_path != NULL && !manager->available` without checking `manager->modem_path != NULL`.
- **Fix:** Reset `activation_retries = 0` in `activation_begin()`, guard `activation_retry_cb()` with `manager->modem_path != NULL`, and skip retries on permanent D-Bus errors.
- **Verification:** Add a unit test in `tests/unit/calls_test.c` for transient retry success, permanent error immediate failure, and retry-count reset when changing modems.

### 12. Open-target handoff race between `evlinkd` and `evlink` UI (Code-verified)
- **Location:** [service.c](file:///home/blockp/works/EVlink/src/daemon/service.c#L2219-L2255), [dashboard.c](file:///home/blockp/works/EVlink/src/ui/dashboard.c#L884-L910), [dashboard.c](file:///home/blockp/works/EVlink/src/ui/dashboard.c#L3218-L3229)
- **Root cause:**
  1. `evlink_service_request_open()` runs a synchronous 500 ms `NameHasOwner("org.evlink.App")` check on the daemon main loop. If an `evlink` process is starting up and hasn't acquired `org.evlink.App` yet, clicking a notification spawns a second `evlink` instance.
  2. `apply_open_target()` switches devices via `select_phone(state, device_id)` and immediately looks up `target_id` in `state->contact_names`, which still holds the previous device's contact map until the next refresh.
- **Fix:**
  1. Use an async or single-instance activation path (e.g. store `pending_open_*` with a short timestamp/TTL and check/track a launching flag, or use D-Bus activation / `GApplication` single-instance semantics) and avoid blocking `evlinkd` on `NameHasOwner`.
  2. Populate `state->contact_names` from the newly loaded `state->contacts` (or resolve `target_id` after `state->contacts` refreshes) in `apply_open_target()`.
- **Verification:** Test clicking two notification banners rapidly while the UI is closed; confirm only one `evlink` window opens and navigates to the target.

### 13. Shutdown handling for `SetDeviceConnected` in UI (Code-verified)
- **Location:** [dashboard.c](file:///home/blockp/works/EVlink/src/ui/dashboard.c#L1283-L1312), [dashboard.c](file:///home/blockp/works/EVlink/src/ui/dashboard.c#L3242)
- **Root cause:** `connect_bluetooth_device()` calls `g_dbus_connection_call(..., NULL, connect_device_done, state)` with no `GCancellable`, and `evlink_ui_run()` does not wait for or cancel it on exit. If the user closes the window while a connect/disconnect is in flight and `adb_busy || power_busy` spins the loop, `connect_device_done` can run against partially torn-down `state`.
- **Fix:** Reuse `state.detail_reads` (or a dedicated `GCancellable`) cancelled before tearing down `DashboardState`, and ignore `G_IO_ERROR_CANCELLED` in `connect_device_done()`.
- **Verification:** Trigger `Connect`, immediately close the app, confirm clean shutdown.

---

## Suggested Implementation Order

1. **Batch 1 (ANCS stability):** Fixes #1, #2, #8 + new ANCS queue/timeout regression tests in `tests/unit/notifications_solicitation_test.c`.
2. **Batch 2 (Alerts, OTP & Caller Lookup):** Fixes #4, #5, #6, #7 + unit tests for OTP extraction and contact lookup.
3. **Batch 3 (Daemon safety & BlueZ/oFono):** Fixes #3, #9, #11 + `calls_test` coverage.
4. **Batch 4 (UI polish & handoff):** Fixes #10, #12, #13.
5. **Final verification:** Run full `ctest --output-on-failure` (all 12+ tests including `daemon-ipc`), rebuild release package, and install/smoke-test.
