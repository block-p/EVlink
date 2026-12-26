#!/bin/sh
set -eu

daemon=$1
client=$2
fake_bluez=$3
data_dir=$(mktemp -d "${TMPDIR:-/tmp}/evlink-autoconnect-test.XXXXXX")
export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
export G_DEBUG=fatal-criticals
export XDG_DATA_HOME="$data_dir/data"
export XDG_CONFIG_HOME="$data_dir/config"
export XDG_CACHE_HOME="$data_dir/cache"
export NO_AT_BRIDGE=1
device=/org/bluez/hci0/dev_11_22_33_44_55_66
calls="$data_dir/calls.log"
mkdir -p "$data_dir/data/evlink"
python3 - "$data_dir/data/evlink/evlink.db" "$device" <<'PY'
import sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.executescript("""
CREATE TABLE IF NOT EXISTS devices (
 id TEXT PRIMARY KEY NOT NULL, name TEXT NOT NULL, platform TEXT NOT NULL,
 battery_percent INTEGER NOT NULL CHECK(battery_percent BETWEEN -1 AND 100),
 connected INTEGER NOT NULL CHECK(connected IN (0,1)),
 is_mock INTEGER NOT NULL CHECK(is_mock IN (0,1)),
 created_at INTEGER NOT NULL DEFAULT(unixepoch())
);
""")
db.execute("INSERT INTO devices(id,name,platform,battery_percent,connected,is_mock) "
           "VALUES(?,?,?,?,?,?)", (sys.argv[2], "BLOCKPHONE", "iphone", -1, 0, 0))
db.commit()
db.close()
PY

"$fake_bluez" "$calls" >"$data_dir/fake.log" 2>&1 &
fake_pid=
daemon_pid=
cleanup() {
    if [ -n "$daemon_pid" ]; then
        kill "$daemon_pid" 2>/dev/null || true
        wait "$daemon_pid" 2>/dev/null || true
    fi
    if [ -n "$fake_pid" ]; then
        kill "$fake_pid" 2>/dev/null || true
        wait "$fake_pid" 2>/dev/null || true
    fi
    rm -rf "$data_dir"
}
trap cleanup EXIT HUP INT TERM

fake_pid=$!
attempt=0
until grep -q '^fake-bluez ready$' "$data_dir/fake.log" 2>/dev/null; do
    attempt=$((attempt + 1))
    if [ "$attempt" -ge 100 ]; then
        cat "$data_dir/fake.log" >&2 || true
        exit 1
    fi
    sleep 0.05
done

"$daemon" >"$data_dir/daemon.log" 2>&1 &
daemon_pid=$!
if ! gdbus wait --session --timeout 8 org.evlink.Daemon1; then
    cat "$data_dir/daemon.log" >&2
    exit 1
fi

count_calls() {
    grep -c "^$1$" "$calls" 2>/dev/null || true
}

wait_for_calls() {
    pattern=$1
    minimum=$2
    attempt=0
    while [ "$(count_calls "$pattern")" -lt "$minimum" ] && [ "$attempt" -lt 160 ]; do
        attempt=$((attempt + 1))
        sleep 0.05
    done
    [ "$(count_calls "$pattern")" -ge "$minimum" ]
}

# A saved paired phone must be connected automatically when the daemon starts,
# and a paired iPhone must keep ANCS solicitation advertising while disconnected.
if ! wait_for_calls connect 1; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "Daemon did not auto-connect the saved paired phone" >&2
    exit 1
fi
if ! wait_for_calls advertise 1; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "Daemon did not advertise ANCS for the paired iPhone" >&2
    exit 1
fi

# A manual Disconnect must be respected; the 5 s auto-refresh must not reconnect
# and must stop advertising so the phone does not immediately dial back in.
gdbus call --session --dest org.evlink.Daemon1 --object-path /org/evlink/Daemon1 \
    --method org.evlink.Daemon1.SetDeviceConnected "$device" false >/dev/null
if ! wait_for_calls disconnect 1; then
    echo "Manual disconnect was not sent to BlueZ" >&2
    exit 1
fi
if ! wait_for_calls unadvertise 1; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "ANCS solicitation was not stopped after a manual disconnect" >&2
    exit 1
fi
before_connects=$(count_calls connect)
before_advertises=$(count_calls advertise)
sleep 6
after_connects=$(count_calls connect)
after_advertises=$(count_calls advertise)
if [ "$after_connects" -ne "$before_connects" ]; then
    echo "Daemon reconnected after a manual disconnect" >&2
    exit 1
fi
if [ "$after_advertises" -ne "$before_advertises" ]; then
    echo "Daemon kept advertising after a manual disconnect" >&2
    exit 1
fi

# Waking from sleep clears the manual-disconnect hold, re-advertises ANCS, and reconnects.
gdbus call --session --dest org.bluez --object-path /org/evlink/Test \
    --method org.evlink.Test.SimulateResume >/dev/null
if ! wait_for_calls connect "$((before_connects + 1))"; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "Daemon did not reconnect after resume" >&2
    exit 1
fi
if ! wait_for_calls advertise "$((before_advertises + 1))"; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "Daemon did not re-arm ANCS solicitation after resume" >&2
    exit 1
fi
"$client" devices | grep -q 'BLOCKPHONE  \[iphone\]  connected'

# A connection that drops immediately must not turn into a tight reconnect loop.
gdbus call --session --dest org.bluez --object-path /org/evlink/Test \
    --method org.evlink.Test.SetDropAfterConnect true >/dev/null
gdbus call --session --dest org.bluez --object-path /org/evlink/Test \
    --method org.evlink.Test.DropConnection >/dev/null
sleep 0.3
unadvertises_before_rapid=$(count_calls unadvertise)
sleep 0.3
connects_before_rapid=$(count_calls connect)
gdbus call --session --dest org.bluez --object-path /org/evlink/Test \
    --method org.evlink.Test.SimulateResume >/dev/null
if ! wait_for_calls connect "$((connects_before_rapid + 1))"; then
    echo "Daemon did not attempt a single reconnect after resume" >&2
    exit 1
fi
if ! wait_for_calls rapid-drop 1; then
    echo "Fake BlueZ did not drop the connection" >&2
    exit 1
fi
sleep 6
connects_after_rapid=$(count_calls connect)
if [ "$connects_after_rapid" -ne "$((connects_before_rapid + 1))" ]; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "Daemon entered a reconnect loop after a rapid Bluetooth drop" >&2
    exit 1
fi
if [ "$(count_calls unadvertise)" -ne "$unadvertises_before_rapid" ]; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "Daemon stopped ANCS solicitation after a rapid drop" >&2
    exit 1
fi
"$client" devices | grep -q 'BLOCKPHONE  \[iphone\]  disconnected'

# Once the link no longer drops, one wake-up dial connects and stays connected.
gdbus call --session --dest org.bluez --object-path /org/evlink/Test \
    --method org.evlink.Test.SetDropAfterConnect false >/dev/null
connects_before_final=$(count_calls connect)
gdbus call --session --dest org.bluez --object-path /org/evlink/Test \
    --method org.evlink.Test.SimulateResume >/dev/null
if ! wait_for_calls connect "$((connects_before_final + 1))"; then
    cat "$data_dir/daemon.log" >&2 || true
    cat "$calls" >&2 || true
    echo "Daemon did not reconnect when the link became stable" >&2
    exit 1
fi
sleep 0.4
"$client" devices | grep -q 'BLOCKPHONE  \[iphone\]  connected'
