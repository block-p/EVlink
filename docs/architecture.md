# Architecture

## Phase 0 process model

```text
┌────────────────────┐     session D-Bus     ┌────────────────────┐
│ evlink CUI client  │ ────────────────────▶ │ evlinkd service    │
└────────────────────┘                       └─────────┬──────────┘
                                                       │
┌────────────────────┐     session D-Bus               │
│ evlinkctl          │ ────────────────────────────────┘
└────────────────────┘                                 │
                                               ┌───────▼────────┐
                                               │ SQLite storage │
                                               └────────────────┘
```

The daemon exports `org.evlink.Daemon1` at `/org/evlink/Daemon1`. Its methods cover saved-device listing, BlueZ adapter and device listing, adapter MacBook identity queries, user-triggered adapter power and discovery, asynchronous pairing jobs, supervised mirroring, ADB device listing, PBAP contacts, MAP message operations, oFono calls, the in-app notification store (`GetActiveNotifications`, `NotificationAction`, `DismissNotification`, `ClearNotifications`), mock-device development, and device removal. Device listing returns stable IDs, display names, a platform string, live battery percentage when BlueZ exposes it, and connection state.

`CallChanged` emits six strings after call events: event name (`available`, `unavailable`, `added`, `updated`, `removed`, `connecting`, or `unknown`), oFono call object path, caller number, caller name, call state, and a short message. Every string is made valid UTF-8, stripped of control characters, and length-limited before emission. Untrusted call metadata is sanitized the same way in `GetCalls` results.

Phone notifications are enabled by default in `~/.config/evlink/notifications.ini`. The daemon owns an in-app notification store (`src/notifications/notifications.c`) and never contacts `org.freedesktop.Notifications`; the UI renders records from `GetActiveNotifications` and refreshes on `NotificationChanged`. Auto-selection preference is connected iPhone (ANCS), authorized ADB Android, then paired disconnected iPhone; manual `ios:`, `android:`, and legacy `kde:` targets are still accepted, retries continue while a source is unavailable, and state is exposed through `GetNotificationStatus`. Composite IDs are `source|device_id|remote_id` and may contain `|` in remote IDs, so action/dismiss routing looks up stored records by ID rather than splitting the composite key.

For iPhone notifications, the daemon first tries to start the ANCS GATT client on the connected device. If the phone has not exposed ANCS yet, it registers a BlueZ LE advertisement soliciting the ANCS service, only on adapters that expose `LEAdvertisingManager1`. The advertisement is generation-guarded and torn down on disconnect, pairing activity, target changes, and daemon shutdown. A Control Point GetAppAttributes probe confirms notification-sharing permission before notification attributes are fetched. Remote actions are sent only over an active ANCS connection; `NotificationAction` rejects Android ADB records.

For Android, a 1.5-second daemon timer runs a bounded background `GTask` worker against `adb devices -l` and, for the target serial, `adb shell dumpsys notification --noredact`. The parser filters system/group-summary entries, deduplicates by key, prefers expanded text/summary fields, and maps known packages to friendly app names. Parsed alerts enter the same store with source `android`. Local dismiss and Clear add remote keys to a suppression table and prune them once the phone no longer reports them, preventing the next poll from re-importing an alert the user dismissed; ADB has no reliable background action invocation, so Android labels are stored only as metadata while the service exposes no remote actions for them. Android polling has 5-6 second subprocess timeouts and cancellation on shutdown so a stalled ADB never blocks IPC.

The Calls page and daemon select the connected saved phone with a matching oFono HFP modem automatically. The daemon writes `~/.config/wireplumber/wireplumber.conf.d/51-evlink-ofono.conf` with `bluez5.hfphsp-backend = "ofono"` and `bluez5.roles = [ hfp_hf ]`, exposing only the Hands-Free client role so Bluetooth never takes over A2DP media playback from the phone; oFono installation and system D-Bus policy remain root-only steps. At startup the daemon also sets the BlueZ adapter Alias to `MacBook Pro`; `evlinkctl identity` reports the adapter Class and recognizes the Bluetooth laptop device type while ignoring service-class bits. Alias and Class describe Bluetooth presentation only; they do not add macOS or Apple Continuity services. UxPlay starts with the UI, while ADB device discovery and notifications run automatically; scrcpy starts only after the user presses Start Android mirror. Mirroring uses independent iPhone/UxPlay and Android/scrcpy supervision slots, each with its own process, log, PIN/error state, and Stop/Restart control.

## Device boundary

`EvDevice` is the normalized device record used by clients and persistence. The BlueZ backend enumerates adapters and devices, starts and stops discovery, and pairs or imports devices after the user selects iPhone or Android. Pairing runs on a worker thread. The mock backend remains available to validate IPC and UI flows without using a phone.

## Data ownership

The daemon owns database writes. Clients request changes through D-Bus and render returned snapshots. SQLite stores device profiles, synchronized contacts, MAP message metadata and bodies the user opens, and accepted outgoing message records. Contact and message cache browsing while the phone is disconnected is not exposed yet.

## Threading

The daemon uses one GLib main context. Bluetooth pairing uses a worker thread and a session-bus job ID so confirmation can take place without blocking UI requests. PBAP and MAP requests run through `GTask` workers, Android device listing and notification polling run in bounded `GTask` workers, and oFono call operations are asynchronous. UxPlay and scrcpy are supervised as subprocesses, and a monitor thread records when the mirroring process ends. BlueZ discovery actions and device snapshots are D-Bus calls. The daemon renders independent GTK alert windows. SyncMessages uses the MAP PeriodBegin filter and SyncContacts compares PBAP version counters when available. The UI refreshes device snapshots every few seconds, auto-selects the connected saved phone, loads and polls messages/contacts in background `GTask` workers, polls call, notification, mirroring, and ADB state on timers, and logs UxPlay/scrcpy output under `~/.cache/evlink/`. Tests isolate storage with temporary `XDG_DATA_HOME`/`XDG_CONFIG_HOME`/`XDG_CACHE_HOME` and private buses so live user cache/config and services are not touched.

## UI text

CUI's experimental Arabic shaping option is enabled at build time. EVlink loads a system Arabic-script font as a fallback for CUI's embedded Latin fonts. Conversation editing in RTL remains unsupported by the pinned CUI release, so a custom editor or a different text-entry path is still required before Persian message composition is complete.
