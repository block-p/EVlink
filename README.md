<p align="center"><img src="assets/icons/org.evlink.EVlink.svg" width="84" alt="EVlink logo"></p>

# EVlink

EVlink is a native Linux desktop companion for iPhone and Android, built in C23 with CUI. The first implementation slice establishes the desktop application, a session D-Bus daemon, a CLI, local SQLite storage, and a mock device backend.

## Install on Linux

[Download EVlink for Linux](https://github.com/block-p/EVlink/releases/latest) and choose the package for your **x86-64** desktop. Open the downloaded package in your software manager or run the matching command in the download folder.

| Distribution | Install |
| --- | --- |
| Debian 13, Ubuntu 24.04 and compatible releases | `sudo apt install ./evlink_0.1.0-3_amd64.deb` |
| Fedora 43 and compatible releases | `sudo dnf install ./evlink-0.1.0-3.x86_64.rpm` |
| Arch Linux | `sudo pacman -U ./evlink-0.1.0-3-x86_64.pkg.tar.zst` |

For automatic package selection on those distributions, download and run the [installer](https://github.com/block-p/EVlink/releases/download/v0.1.0/install.sh).

```sh
curl -fL https://github.com/block-p/EVlink/releases/download/v0.1.0/install.sh -o evlink-install.sh && bash evlink-install.sh
```

The installer verifies the package against the release checksum before asking your package manager to install it. The packages are unsigned. X11 or XWayland is required. For other architectures and distributions, see [Build dependencies](#build-dependencies).

Launch **EVlink** from your application menu and pair your phone in **Devices**. The desktop starts the background service on demand. If upgrading, close the app and run `systemctl --user daemon-reload` followed by `systemctl --user try-restart evlinkd.service` before reopening it.

For Android notifications, install ADB and authorize your computer. Screen mirroring uses scrcpy for Android and UxPlay for iPhone. Calls require oFono and a compatible phone. These integrations depend on your distribution and phone permissions.

## Current status

The repository has working C backends and application entry points for Bluetooth pairing, Android ADB discovery and notification reading, UxPlay and scrcpy process supervision, PBAP contacts, MAP message listing/details/SMS submission, oFono call control, iPhone ANCS notifications, and an EVlink-owned in-app notification store. Phone notifications appear in standalone GTK windows and in the EVlink notification list; EVlink does not call `org.freedesktop.Notifications` or depend on a desktop notification center. Contacts and message reads run away from the CUI frame thread. The Messages view has a searchable recent-message list, a conversation pane with rounded incoming/outgoing bubbles, and a composer inspired by iMessage. EVlink still uses the phone’s Bluetooth message service, so available history and iMessage behavior depend on the phone.

Most flows are automatic: the app selects a connected saved phone, loads and refreshes messages and contacts, enables phone notifications, activates calls when oFono is present, and detects authorized Android devices over ADB. Android screen mirroring starts only when requested from the Screen page. Android notifications need only ADB debugging authorization (USB or wireless) — no KDE Connect and no phone-side helper app. Live iPhone ANCS authorization (including the Control Point probe), Android emulator ADB notification polling, UxPlay startup, and manual Android scrcpy startup and mirroring were exercised; the ANCS notification-attribute/action exchange is covered by an automated fake-BlueZ GATT test, and calls with a fake oFono include incoming-call, Answer, and Hangup coverage. Actual incoming-notification delivery from a physical iPhone, iPhone MAP/PBAP access, HFP calls against a real phone/oFono service, and a physical Android device still need on-device verification. MAP, PBAP, ANCS, HFP and mirroring depend on what the phone exposes and on phone-side prompts after pairing. Contact sync and observed message metadata are stored locally in SQLite; the Phone workspace reads cached contacts and recent messages before syncing. iPhone full remote control, USB file transfer, and local notification-history browsing are not implemented. Android text replies require the optional EVlink Reply bridge. EVlink does not install a companion app on the phone.

## Phone and desktop alerts

Phone groups Calls, Contacts and Messages. The desktop daemon uses GTK 3 for floating alerts.
The SMS composer sends through Bluetooth MAP. ANCS supports only the actions supplied by iOS.
For Android direct reply, install EVlink-Reply.apk on the desired Android 9+ device and enable
EVlink Reply under Special app access → Notification access. Only notifications with a free-form
semantic Reply action qualify. The optional helper requires an authorized ADB connection.
Build it with sh android-reply/build.sh using JDK 17+, Android platform 36 and Build Tools 36.0.0.
The local build uses a development signing key. Reply data travels as Base64 arguments to ADB
and can be visible in process listings. No APK is needed for notification display.

## Build dependencies

- CMake 3.25+, Ninja, GCC 14+ or Clang with C23 support
- GLib and GIO development files
- SQLite development files
- BlueZ running as the system Bluetooth service
- UxPlay for iPhone mirroring (`uxplay`)
- scrcpy for Android mirroring and remote control (`scrcpy`)
- X11 development files for the default Linux build
- SDL2 2.0.22+ development files for a native Wayland build
- Noto Sans Arabic or Noto Naskh Arabic for readable Persian and Arabic UI text
- Git and network access on the first configure, to fetch pinned CUI 1.5.0

On Debian, install the available build dependencies with:

```sh
sudo apt install build-essential cmake ninja-build git pkg-config libgtk-3-dev libimobiledevice-utils libglib2.0-dev libsqlite3-dev libx11-dev fonts-noto-core
```

Then build and run the core test:

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

For native Wayland, install SDL2 development files and configure with `-DEVLINK_UI_BACKEND=WAYLAND`. `AUTO` picks Wayland when the current session is Wayland and SDL2 is available, otherwise it builds the X11 backend. X11 windows run under XWayland in a Wayland session.

## Run

The D-Bus service is activated automatically after installation. From a build tree, start the daemon explicitly:

```sh
./build/debug/evlinkd
```

In another terminal, try:

```sh
./build/debug/evlinkctl status
./build/debug/evlinkctl bluetooth
./build/debug/evlinkctl android-devices
./build/debug/evlinkctl mirror-status
./build/debug/evlinkctl calls
./build/debug/evlinkctl identity
./build/debug/evlinkctl notifications status
./build/debug/evlinkctl mock-add
./build/debug/evlinkctl devices
./build/debug/evlink
```

The Devices page can turn Bluetooth on, scan and pair a phone. Pairing requires confirmation on the phone and lets the user choose its platform. Removing a saved phone now asks for confirmation before erasing its local data. `evlinkctl mock-add` remains available as a development CLI command for diagnostics.

Opening EVlink selects a connected saved phone automatically. Contacts, inbox/sent messages, calls, and phone notifications turn on without per-device setup; failed phone reads retry automatically and show the phone-side permission prompt. The Messages page refreshes the inbox about every 15 seconds while open, and the Contacts page refreshes while open. Manual refresh buttons remain for immediate retries.

The Screen page shows two independent mirroring cards. The iPhone AirPlay receiver (UxPlay) starts on request and displays its four-digit pairing PIN; open Control Center → Screen Mirroring → EVlink on the iPhone and enter the PIN if asked. Its optional YouTube HLS mode is experimental. Android devices are detected over ADB, but scrcpy starts only when you press Start Android mirror; approve the USB debugging prompt on the phone once. If the host session does not have `adb` in `PATH`, EVlink also checks `ANDROID_HOME/platform-tools`, `ANDROID_SDK_ROOT/platform-tools`, and `~/Android/Sdk/platform-tools`. The scrcpy binary is searched in `PATH` and `~/.local/bin`; its server is searched via `SCRCPY_SERVER_PATH`, `~/.local/share/scrcpy/scrcpy-server`, `/usr/local/share/scrcpy/scrcpy-server`, and `/usr/share/scrcpy/scrcpy-server`. Each card has its own Stop/Restart button, and both platforms can run at the same time. Maximum resolution, bitrate, frame rate, fullscreen, audio forwarding, and opt-in control/clipboard sync apply when scrcpy starts or restarts. Mirroring runs in separate windows managed by `evlinkd`; a failed process shows its last log line and the full log is written under `~/.cache/evlink/`.

Useful CLI commands include `evlinkctl scan ADAPTER_PATH`, `evlinkctl stop-scan ADAPTER_PATH`, and `evlinkctl pair DEVICE_PATH iphone|android`.

After selecting a paired phone's BlueZ object path in Devices, the CLI can also run `evlinkctl contacts DEVICE_PATH`, `evlinkctl messages DEVICE_PATH [inbox|sent|outbox|draft|deleted]`, `evlinkctl get-message DEVICE_PATH MESSAGE_PATH`, and `evlinkctl send-sms DEVICE_PATH RECIPIENT BODY`. Use the UI for sensitive messages because CLI arguments can appear in process listings and shell history. MAP acceptance does not confirm carrier delivery. If the result is unknown, check your phone before sending again.

### Phone calls

Call control needs oFono and WirePlumber's oFono HFP backend. EVlink never edits system-wide root-owned files or elevates privileges. On daemon startup it writes the user-level WirePlumber fragment `~/.config/wireplumber/wireplumber.conf.d/51-evlink-ofono.conf` with:

```text
monitor.bluez.properties = {
  bluez5.hfphsp-backend = "ofono",
  bluez5.roles = [ hfp_hf ]
}
```

That exposes only the Bluetooth Hands-Free client role: calls are answered and ended from EVlink, while A2DP audio sink/source and HFP AG are never offered so this computer does not take over music or media playback from the phone. The daemon automatically selects the connected saved phone when a matching oFono HFP modem appears. The Calls page needs no enable button: the global call banner and Calls page show incoming/active calls with Answer, Decline, and Hang Up using the auto-selected phone (or a saved phone passed by a client).

Run `evlinkctl call-setup` to check the current state and print the remaining root-only steps; `evlinkctl call-setup policy` prints a D-Bus policy drop-in for the current desktop user, and `evlinkctl call-setup wireplumber` rewrites the user-level fragment.

1. Install and start oFono as a system service (requires root).
2. Save the printed policy as `/etc/dbus-1/system.d/ofono-local.conf` (for example `evlinkctl call-setup policy | sudo tee /etc/dbus-1/system.d/ofono-local.conf`) and reload the system bus if needed. This grants every process running as that user full control of oFono, so prefer a `user=` policy over a broad group.
3. Restart WirePlumber after the fragment changes (for example `systemctl --user restart wireplumber`) and reconnect the phone. If oFono was already running while WirePlumber switched to its backend, restart oFono once with `sudo systemctl restart ofono` so it registers its HFP profile with BlueZ.

`evlinkctl call-device DEVICE_PATH` remains available as an explicit override, and `evlinkctl call-device off` disables calls. Only a matching oFono HFP modem can handle `dial DEVICE_PATH NUMBER`, `answer DEVICE_PATH CALL_PATH` and `hangup DEVICE_PATH CALL_PATH`.

`CallChanged` carries `(event, call_path, number, name, state, message)` with sanitized UTF-8 strings, so clients refresh and show incoming-call status without another round trip.

### MacBook Bluetooth identity

EVlink sets the BlueZ adapter Alias to `MacBook Pro` on daemon startup and reports the adapter alias, local name, and Bluetooth Class with `evlinkctl identity`. The adapter already identifies as a laptop; the CLI checks the laptop type bits and ignores the separate Bluetooth service bits, which can vary.

This changes the nearby Bluetooth name and device category. Bluetooth does not report a specific manufacturer or model, and the alias/Class cannot add macOS services or Apple Continuity features. If the adapter is not classified as a laptop, `evlinkctl identity` prints the root command and persistent BlueZ setting to correct its device type. EVlink does not change Bluetooth Class from the unprivileged session.

### Permissions and safety

- Phone notifications are enabled by default in `~/.config/evlink/notifications.ini` and are rendered inside EVlink itself. EVlink automatically chooses a connected iPhone (ANCS), then an authorized ADB Android phone, then a paired disconnected iPhone, and retries while permission or ADB authorization is pending; no target selection or code is needed. `evlinkctl notifications off` / `evlinkctl notifications on` toggle them, and `evlinkctl notifications ios:DEVICE_PATH` / `evlinkctl notifications android:ADB_SERIAL` remain manual overrides. `evlinkctl notifications list`, `dismiss ID`, `action ID positive|negative`, and `clear` operate on the daemon-owned store. Android alerts support local dismiss/clear (and stay suppressed until the phone changes or removes them); remote notification actions are only sent for iPhone ANCS notifications. Legacy `kde:ID` targets remain accepted for existing configurations but are not needed on Android.
- iPhone notification sharing, Contact Sync, and Message Access are iOS-side permissions and cannot be bypassed from Linux. When ANCS is not exposed yet, EVlink advertises the ANCS solicitation over Bluetooth LE and retries. Unlock the iPhone, open Settings → Bluetooth → ⓘ next to this computer, and enable Show Message Notifications / Share System Notifications (the toggles can appear only while EVlink is advertising and the phone is connected). EVlink probes ANCS authorization automatically and reports when the phone denies it. The advertisement stops when the phone disconnects, pairing starts, or notifications are disabled.
- Contacts and messages load automatically over PBAP/MAP. If the phone denies access, EVlink keeps showing the last copy, reports the denial, and retries automatically. On iPhone enable Sync Contacts and Show Message Notifications in Settings → Bluetooth → ⓘ; on Android accept the access prompt. No re-pairing is needed.
- Android notifications are read over ADB (`adb shell dumpsys notification --noredact`) once USB debugging or wireless debugging is authorized on the phone. No KDE Connect, desktop notification service, or phone-side helper app is required. ADB does not provide a reliable background way to invoke notification action buttons, so EVlink offers dismiss/clear for Android notifications; approve the RSA debugging prompt on the phone once.
- Each Android mirroring session starts with control and automatic clipboard sync unchecked. Enable control first to opt into automatic clipboard sync. Manual paste can still transfer clipboard text when control is enabled. Closing or restarting EVlink does not start scrcpy; press Start Android mirror when you want it.
- Android screen mirroring requires USB debugging authorization on the phone the first time; approve the RSA prompt on the device. iPhone AirPlay mirroring requires starting Screen Mirroring from Control Center and entering the PIN shown in EVlink.

## Architecture and privacy

- `evlink` is the CUI desktop client.
- `evlinkd` owns the `org.evlink.Daemon1` session-bus name.
- `evlinkctl` is a small diagnostics and development client.
- SQLite data is kept under `$XDG_DATA_HOME/evlink/evlink.db` (or `~/.local/share/evlink/evlink.db`) with a private directory and file mode.
- The application has no cloud service or account requirement.

See [docs/architecture.md](docs/architecture.md) for the service and device model.

## Licensing

EVlink is GPL-3.0-or-later. CUI is fetched at the pinned v1.5.0 commit under its MIT license. The CUI font, icon, and Unicode notices are installed under the EVlink documentation directory.
