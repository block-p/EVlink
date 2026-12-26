#!/bin/sh
set -eu

daemon=$1
client=$2
data_dir=$(mktemp -d "${TMPDIR:-/tmp}/evlink-ipc-test.XXXXXX")
export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
export G_DEBUG=fatal-criticals
monitor_pid=
export XDG_DATA_HOME="$data_dir"
export XDG_CONFIG_HOME="$data_dir/config"
export XDG_CACHE_HOME="$data_dir/cache"
cat >"$data_dir/adb" <<'ADB_SCRIPT'
#!/bin/sh
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ ! -f "$dir/adb-ready" ]; then
    exec /bin/sleep 20
fi
mode=$(cat "$dir/adb-mode" 2>/dev/null || printf 'one')
case "$*" in
    "devices -l")
        printf 'List of devices attached\nemulator-5554          device product:sdk_gphone64_x86_64 model:sdk_gphone64_x86_64 device:emu64xa transport_id:1\n'
        ;;
    "-s emulator-5554 shell dumpsys notification --noredact")
        cat "$dir/notification-$mode.txt"
        ;;
    *)
        exit 1
        ;;
esac
ADB_SCRIPT
chmod 700 "$data_dir/adb"
cat >"$data_dir/notification-one.txt" <<'NOTIFICATION_ONE'
Current Notification Manager state:
  Notification List:
    NotificationRecord(0x1: pkg=com.android.systemui id=9 tag=sys key=0|com.android.systemui|9|sys|1000: Notification(channel=sys))
      flags=0
      key=0|com.android.systemui|9|sys|1000
      notification=
            extras={
                android.title=String (System UI)
                android.text=String (Ignored)
            }
    NotificationRecord(0x2: pkg=com.whatsapp id=42 tag=chat key=0|com.whatsapp|42|chat|1000: Notification(channel=chat))
      flags=0
      key=0|com.whatsapp|42|chat|1000
      notification=
            extras={
                android.title=String (Alice)
                android.text=String (Hello from Android)
                android.subText=String (Chat)
            }
NOTIFICATION_ONE
cat >"$data_dir/notification-two.txt" <<'NOTIFICATION_TWO'
Current Notification Manager state:
  Notification List:
    NotificationRecord(0x1: pkg=com.whatsapp id=43 tag=chat key=0|com.whatsapp|43|chat|1000: Notification(channel=chat))
      flags=0
      key=0|com.whatsapp|43|chat|1000
      notification=
            extras={
                android.title=String (Bob)
                android.text=String (Second alert)
            }
NOTIFICATION_TWO
export PATH="$data_dir:$PATH"
"$daemon" >"$data_dir/daemon.log" 2>&1 &
daemon_pid=$!
cleanup() {
    if [ -n "$monitor_pid" ]; then
        kill "$monitor_pid" 2>/dev/null || true
        wait "$monitor_pid" 2>/dev/null || true
    fi
    kill "$daemon_pid" 2>/dev/null || true
    wait "$daemon_pid" 2>/dev/null || true
    rm -rf "$data_dir"
}
trap cleanup EXIT HUP INT TERM

# Do not auto-activate an installed copy while the test daemon starts.
if ! gdbus wait --session --timeout 8 org.evlink.Daemon1; then
    cat "$data_dir/daemon.log" >&2
    exit 1
fi

status=$("$client" status)
case "$status" in
    *"Devices: 0"*) ;;
    *) printf 'Unexpected initial status: %s\n' "$status" >&2; exit 1 ;;
esac
if gdbus call --session --dest org.evlink.Daemon1 --object-path /org/evlink/Daemon1 \
    --method org.evlink.Daemon1.SetDeviceConnected /org/bluez/hci0/dev_00_11_22_33_44_55 true \
    >"$data_dir/unsaved" 2>&1; then
    echo "Unexpected connection to an unsaved phone" >&2
    exit 1
fi
grep -q 'saved Bluetooth phone' "$data_dir/unsaved"
mirror_status=$("$client" mirror-status)
case "$mirror_status" in
    *"iPhone: stopped"*"Android: stopped"*) ;;
    *) printf 'Unexpected mirroring status: %s\n' "$mirror_status" >&2; exit 1 ;;
esac
calls=$("$client" calls)
case "$calls" in
    *"active calls"*|*"oFono"*) ;;
    *) printf 'Unexpected call status: %s\n' "$calls" >&2; exit 1 ;;
esac
call_setup=$("$client" call-setup)
case "$call_setup" in
    *"oFono"*"WirePlumber"*"org.ofono"*) ;;
    *) printf 'Unexpected call setup output: %s\n' "$call_setup" >&2; exit 1 ;;
esac
"$client" call-setup policy | grep -q 'send_destination="org.ofono"'
"$client" call-setup wireplumber >/dev/null
test -f "$data_dir/config/wireplumber/wireplumber.conf.d/51-evlink-ofono.conf"
grep -q 'bluez5.hfphsp-backend = "ofono"' \
    "$data_dir/config/wireplumber/wireplumber.conf.d/51-evlink-ofono.conf"
grep -q 'bluez5.roles = \[ hfp_hf \]' \
    "$data_dir/config/wireplumber/wireplumber.conf.d/51-evlink-ofono.conf"
notification_status=$("$client" notifications status)
case "$notification_status" in
    *"enabled"*) ;;
    *) printf 'Unexpected notification status: %s\n' "$notification_status" >&2; exit 1 ;;
esac

added=$("$client" mock-add)
device_id=$(printf '%s\n' "$added" | sed -n 's/^Added development mock device //p')
[ -n "$device_id" ]
listed=$("$client" devices)
case "$listed" in
    *"$device_id"*"EVlink Demo Phone"*"battery 87%"*) ;;
    *) printf 'Mock device missing from listing: %s\n' "$listed" >&2; exit 1 ;;
esac

removed=$("$client" remove "$device_id")
case "$removed" in
    *"Removed device $device_id"*) ;;
    *) printf 'Device removal failed: %s\n' "$removed" >&2; exit 1 ;;
esac

# Only the private test bus is reachable. These must fail before contacting a backend.
for action in contacts call-device; do
    if "$client" "$action" /unknown 2>/dev/null; then exit 1; fi
done
if "$client" notifications ios:/unknown 2>/dev/null; then exit 1; fi
if "$client" dial /unknown 123 2>/dev/null; then exit 1; fi
"$client" notifications off >/dev/null
"$client" notifications status | grep -q disabled
"$client" notifications on >/dev/null
"$client" notifications status | grep -q enabled
"$client" status >/dev/null

# A stalled platform tool must not stall unrelated IPC or leave an active worker.
"$client" android-devices >"$data_dir/adb.out" 2>&1 &
adb_client=$!
sleep 0.2
"$client" status >/dev/null
if wait "$adb_client"; then exit 1; fi
grep -q "ADB timed out" "$data_dir/adb.out"
"$client" status >/dev/null

# Now let the fake ADB respond. The daemon discovers the Android phone and
# surfaces its notifications inside EVlink without any phone-side app.
if "$client" notifications android: 2>/dev/null; then exit 1; fi
if "$client" notifications 'android:bad serial' 2>/dev/null; then exit 1; fi
if "$client" notifications kde: 2>/dev/null; then exit 1; fi
if "$client" notifications dismiss missing-id 2>/dev/null; then exit 1; fi
if "$client" notifications action missing-id positive 2>/dev/null; then exit 1; fi
: >"$data_dir/adb-ready"
stdbuf -oL gdbus monitor --session --dest org.evlink.Daemon1 --object-path /org/evlink/Daemon1 \
    >"$data_dir/monitor.out" 2>&1 &
monitor_pid=$!
found=0
attempt=0
while [ "$attempt" -lt 150 ]; do
    out=$("$client" notifications list 2>/dev/null || true)
    case "$out" in
        *"Hello from Android"*) found=1; break ;;
    esac
    attempt=$((attempt + 1))
    sleep 0.2
done
if [ "$found" -ne 1 ]; then
    cat "$data_dir/monitor.out" >&2 || true
    cat "$data_dir/daemon.log" >&2 || true
    exit 1
fi
case "$out" in
    *"android|emulator-5554|0|com.whatsapp|42|chat|1000"*"WhatsApp (android): Alice"*"Hello from Android"*) ;;
    *) printf 'Unexpected Android notification listing: %s\n' "$out" >&2; exit 1 ;;
esac
notification_status=$("$client" notifications status)
case "$notification_status" in
    *"android:emulator-5554 (android)"*) ;;
    *) printf 'Unexpected Android target status: %s\n' "$notification_status" >&2; exit 1 ;;
esac
notif_id=$("$client" notifications list | sed -n 's/^\(android|emulator-5554|.*\)$/\1/p' | head -n 1)
[ -n "$notif_id" ]
# ADB cannot invoke remote actions in the background; EVlink offers only dismiss.
if "$client" notifications action "$notif_id" positive 2>/dev/null; then exit 1; fi
"$client" notifications list | grep -q 'Hello from Android'
"$client" notifications dismiss "$notif_id" | grep -q 'Dismissed notification'
"$client" notifications list | grep -q 'No active phone notifications'
sleep 2
"$client" notifications list | grep -q 'No active phone notifications'
printf 'two' >"$data_dir/adb-mode"
found=0
attempt=0
while [ "$attempt" -lt 60 ]; do
    out=$("$client" notifications list 2>/dev/null || true)
    case "$out" in
        *"Second alert"*) found=1; break ;;
    esac
    attempt=$((attempt + 1))
    sleep 0.2
done
if [ "$found" -ne 1 ]; then
    cat "$data_dir/monitor.out" >&2 || true
    cat "$data_dir/daemon.log" >&2 || true
    exit 1
fi
"$client" notifications clear | grep -q 'Cleared active phone notifications'
"$client" notifications list | grep -q 'No active phone notifications'
sleep 2
"$client" notifications list | grep -q 'No active phone notifications'
kill "$monitor_pid" 2>/dev/null || true
wait "$monitor_pid" 2>/dev/null || true
monitor_pid=
grep -q 'NotificationChanged' "$data_dir/monitor.out"
