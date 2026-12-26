#include "evlink/ipc.h"
#include "evlink/calls.h"
#include "evlink/bluez.h"

#include <stdio.h>
#include <locale.h>
#include <string.h>

#define BLUETOOTH_CLASS_COMPUTER_LAPTOP 0x010cU
#define BLUETOOTH_CLASS_DEVICE_MASK 0x1ffcU

static void print_usage(const char *program) {
    g_print("Usage: %s <status|devices|bluetooth|identity|android-devices|calls|call-device DEVICE_PATH|call-device off|call-setup [policy|wireplumber]|dial DEVICE_PATH NUMBER|answer DEVICE_PATH CALL_PATH|hangup DEVICE_PATH CALL_PATH|contacts DEVICE_PATH|messages DEVICE_PATH [folder]|get-message DEVICE_PATH MESSAGE_PATH|send-sms DEVICE_PATH RECIPIENT BODY|notifications status|on|off|auto|ios:DEVICE_PATH|android:ADB_SERIAL|kde:ID|list|clear|dismiss ID|action ID positive|negative|mirror-status|mock-add|remove DEVICE_ID|scan ADAPTER_PATH|stop-scan ADAPTER_PATH|pair DEVICE_PATH iphone|android>\n", program);
}

static gboolean ofono_name_has_owner(gboolean *has_owner) {
    GError *error = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (bus == NULL) {
        g_clear_error(&error);
        return FALSE;
    }
    GVariant *reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", "org.ofono"),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &error);
    g_object_unref(bus);
    if (reply == NULL) {
        g_clear_error(&error);
        return FALSE;
    }
    g_variant_get(reply, "(b)", has_owner);
    g_variant_unref(reply);
    return TRUE;
}

static int call_setup_command(int argc, char **argv) {
    if (argc == 3 && g_str_equal(argv[2], "policy")) {
        char *policy = ev_call_setup_ofono_policy_xml(g_get_user_name());
        if (policy == NULL) {
            g_printerr("Could not build an oFono D-Bus policy for this user name\n");
            return 1;
        }
        g_print("%s", policy);
        g_free(policy);
        return 0;
    }
    if (argc == 3 && g_str_equal(argv[2], "wireplumber")) {
        char *path = NULL;
        GError *error = NULL;
        if (!ev_call_setup_install_wireplumber_conf(&path, &error)) {
            g_printerr("Could not write WirePlumber configuration: %s\n", error->message);
            g_error_free(error);
            return 1;
        }
        g_print("Wrote %s\nThe fragment exposes only the Bluetooth Hands-Free client role (hfp_hf); phone media audio stays on the phone and is never routed to this computer.\nRestart WirePlumber (for example: systemctl --user restart wireplumber) and reconnect the phone. If oFono was already running, also restart it once (sudo systemctl restart ofono). EVlink selects the phone automatically once oFono is running.\n", path);
        g_free(path);
        return 0;
    }
    if (argc != 2) {
        print_usage(argv[0]);
        return 2;
    }
    gboolean has_owner = FALSE;
    gboolean checked = ofono_name_has_owner(&has_owner);
    char *wp_path = ev_call_setup_wireplumber_conf_path();
    char *wp_content = NULL;
    gboolean wp_present = g_file_get_contents(wp_path, &wp_content, NULL, NULL) && wp_content != NULL;
    gboolean wp_matches = FALSE;
    if (wp_present) {
        char *expected = ev_call_setup_wireplumber_conf();
        wp_matches = g_strcmp0(wp_content, expected) == 0;
        g_free(expected);
    }
    g_free(wp_content);
    g_print("Call backend setup (oFono + WirePlumber)\n\n");
    if (!checked) g_print("oFono system service: could not query the system bus\n");
    else g_print("oFono system service: %s\n",
                 has_owner ? "running" : "not running (install and start the ofono package)");
    g_print("WirePlumber oFono fragment: %s (%s)\n\n",
            wp_matches ? "installed" : (wp_present ? "present but differs" : "not installed"), wp_path);
    char *policy = ev_call_setup_ofono_policy_xml(g_get_user_name());
    g_print("1. Install and start oFono as a system service.\n"
            "2. Allow this desktop user to use oFono (requires root). Save this as\n"
            "   /etc/dbus-1/system.d/ofono-local.conf and reload the system bus if needed:\n\n%s\n"
            "   Tip: evlinkctl call-setup policy | sudo tee /etc/dbus-1/system.d/ofono-local.conf\n"
            "3. The daemon writes the WirePlumber fragment automatically. It restricts Bluetooth audio roles\n"
            "   to hfp_hf (calls only; music/media stays on the phone). If WirePlumber was already running,\n"
            "   restart it once (systemctl --user restart wireplumber) and reconnect the phone.\n"
            "4. If oFono was already running before WirePlumber switched to its backend, restart oFono\n"
            "   once so it registers its HFP profile with BlueZ: sudo systemctl restart ofono\n"
            "5. Once oFono is running, EVlink selects the connected saved phone and its HFP modem automatically.\n"
            "   Optional manual override: evlinkctl call-device DEVICE_PATH (or 'off' to disable calls).\n",
            policy != NULL ? policy : "");
    g_free(policy);
    g_free(wp_path);
    return 0;
}

static int identity_command(void) {
    EvBluez bluez = {0};
    GError *error = NULL;
    if (!ev_bluez_open(&bluez, &error)) {
        g_printerr("Bluetooth is unavailable: %s\n", error != NULL ? error->message : "system bus unavailable");
        g_clear_error(&error);
        return 1;
    }
    if (!ev_bluez_prepare_macbook_identity(&bluez, &error)) {
        g_printerr("Could not set the MacBook adapter alias: %s\n",
                   error != NULL ? error->message : "BlueZ unavailable");
        g_clear_error(&error);
    }
    GVariant *identities = ev_bluez_list_adapter_identities(&bluez, &error);
    if (identities == NULL) {
        g_printerr("Could not read Bluetooth adapter identity: %s\n",
                   error != NULL ? error->message : "BlueZ unavailable");
        g_clear_error(&error);
        ev_bluez_close(&bluez);
        return 1;
    }
    g_print("Bluetooth adapter identity (MacBook Pro presentation)\n\n");
    GVariantIter iterator;
    const char *path = NULL;
    const char *alias = NULL;
    const char *name = NULL;
    guint32 device_class = 0;
    gboolean alias_ok = TRUE;
    gboolean class_ok = TRUE;
    gboolean have_adapter = FALSE;
    g_variant_iter_init(&iterator, identities);
    if (g_variant_n_children(identities) == 0) {
        g_print("No Bluetooth adapters found.\n");
        alias_ok = FALSE;
        class_ok = FALSE;
    }
    while (g_variant_iter_next(&iterator, "(&o&s&su)", &path, &alias, &name, &device_class)) {
        have_adapter = TRUE;
        g_print("%s\n  Alias: %s\n  Name:  %s\n  Class: 0x%06x\n",
                path, alias, name, (unsigned int)device_class);
        if (!g_str_equal(alias, "MacBook Pro")) alias_ok = FALSE;
        if ((device_class & BLUETOOTH_CLASS_DEVICE_MASK) != BLUETOOTH_CLASS_COMPUTER_LAPTOP)
            class_ok = FALSE;
    }
    g_variant_unref(identities);
    if (have_adapter && !alias_ok)
        g_print("\nAlias could not be changed automatically; run as root: "
                "btmgmt --index hci0 name 'MacBook Pro'\n");
    if (have_adapter && !class_ok)
        g_print("\nThe adapter class does not identify a laptop. To set the Bluetooth device type,\n"
                "run once as root (and re-run after a reboot if needed):\n"
                "  sudo btmgmt --index hci0 class 0x010c\n"
                "To persist it, set `Class = 0x010c` under [General] in /etc/bluetooth/main.conf\n"
                "and restart bluetoothd. This changes only the Bluetooth device type; it does not\n"
                "add macOS services or Apple Continuity features.\n");
    else if (have_adapter)
        g_print("\nThe Bluetooth class identifies this adapter as a laptop. The alias is the\n"
                "MacBook Pro name presented to nearby devices; Bluetooth does not report a\n"
                "specific computer manufacturer or model.\n");
    ev_bluez_close(&bluez);
    return 0;
}

int main(int argc, char **argv) {
    setlocale(LC_CTYPE, "");
    if (argc < 2 || argc > 6) {
        print_usage(argv[0]);
        return 2;
    }
    if (argc >= 3 && (g_str_equal(argv[1], "contacts") || g_str_equal(argv[1], "messages") ||
        g_str_equal(argv[1], "get-message") || g_str_equal(argv[1], "send-sms") ||
        g_str_equal(argv[1], "pair") || g_str_equal(argv[1], "scan") || g_str_equal(argv[1], "stop-scan")) &&
        !g_variant_is_object_path(argv[2])) {
        g_printerr("Invalid D-Bus object path\n");
        return 2;
    }
    if (argc == 4 && (g_str_equal(argv[1], "get-message") || g_str_equal(argv[1], "answer") ||
        g_str_equal(argv[1], "hangup")) && !g_variant_is_object_path(argv[3])) {
        g_printerr("Invalid D-Bus object path\n");
        return 2;
    }
    if (g_str_equal(argv[1], "call-setup")) return call_setup_command(argc, argv);
    if (g_str_equal(argv[1], "identity") && argc == 2) return identity_command();
    GError *error = NULL;
    GDBusConnection *connection = evlink_bus_connect(&error);
    if (connection == NULL) {
        g_printerr("Cannot connect to EVlink session bus: %s\n", error->message);
        g_error_free(error);
        return 1;
    }
    int result = 0;
    if (g_str_equal(argv[1], "status") && argc == 2) {
        guint count = 0;
        if (!evlink_ipc_get_status(connection, &count, &error)) goto failed;
        g_print("EVlink daemon is running. Devices: %u\n", count);
    } else if (g_str_equal(argv[1], "devices") && argc == 2) {
        GVariant *devices = evlink_ipc_list_devices(connection, &error);
        if (devices == NULL) goto failed;
        GVariantIter iterator;
        const char *id = NULL;
        const char *name = NULL;
        const char *platform = NULL;
        int battery = -1;
        gboolean connected = FALSE;
        g_variant_iter_init(&iterator, devices);
        if (!g_variant_iter_next(&iterator, "(&s&s&sib)", &id, &name, &platform, &battery, &connected)) {
            g_print("No paired devices. Use 'evlinkctl mock-add' for the development mock.\n");
        }
        g_variant_iter_init(&iterator, devices);
        while (g_variant_iter_next(&iterator, "(&s&s&sib)", &id, &name, &platform, &battery, &connected)) {
            char level[16] = "unavailable";
            if (battery >= 0 && battery <= 100) g_snprintf(level, sizeof level, "%d%%", battery);
            g_print("%s  %s  [%s]  %s  battery %s\n", id, name, platform,
                    connected ? "connected" : "disconnected", level);
        }
        g_variant_unref(devices);
    } else if (g_str_equal(argv[1], "mock-add") && argc == 2) {
        char *id = NULL;
        if (!evlink_ipc_add_mock_device(connection, &id, &error)) goto failed;
        g_print("Added development mock device %s\n", id);
        g_free(id);
    } else if (g_str_equal(argv[1], "bluetooth") && argc == 2) {
        GVariant *adapters = evlink_ipc_get_bluetooth_adapters(connection, &error);
        if (adapters == NULL) goto failed;
        GVariantIter iterator;
        const char *path = NULL;
        const char *name = NULL;
        gboolean powered = FALSE;
        gboolean discovering = FALSE;
        g_variant_iter_init(&iterator, adapters);
        if (g_variant_n_children(adapters) == 0) g_print("No Bluetooth adapters found.\n");
        while (g_variant_iter_next(&iterator, "(&o&sbb)", &path, &name, &powered, &discovering)) {
            g_print("%s  %s  %s  %s\n", path, name, powered ? "powered" : "off",
                    discovering ? "scanning" : "idle");
        }
        g_variant_unref(adapters);
        GVariant *nearby = evlink_ipc_list_nearby_devices(connection, &error);
        if (nearby == NULL) goto failed;
        g_variant_iter_init(&iterator, nearby);
        gboolean paired = FALSE;
        gboolean connected = FALSE;
        if (g_variant_n_children(nearby) == 0) g_print("No BlueZ phone devices are currently visible.\n");
        while (g_variant_iter_next(&iterator, "(&o&sbb)", &path, &name, &paired, &connected)) {
            g_print("  %s  %s  %s  %s\n", path, name,
                    paired ? "paired" : "unpaired", connected ? "connected" : "disconnected");
        }
        g_variant_unref(nearby);
    } else if (g_str_equal(argv[1], "mirror-status") && argc == 2) {
        static const char *const platforms[] = {"iphone", "android"};
        for (gsize index = 0; index < G_N_ELEMENTS(platforms); index++) {
            char *state = NULL;
            char *pin = NULL;
            char *message = NULL;
            if (!evlink_ipc_get_mirroring_platform_status(connection, platforms[index],
                    &state, &pin, &message, &error)) goto failed;
            g_print("%s: %s\n", g_str_equal(platforms[index], "iphone") ? "iPhone" : "Android", state);
            if (*pin != '\0') g_print("  PIN: %s\n", pin);
            if (*message != '\0') g_print("  Message: %s\n", message);
            g_free(state);
            g_free(pin);
            g_free(message);
        }
    } else if (g_str_equal(argv[1], "android-devices") && argc == 2) {
        GVariant *devices = evlink_ipc_list_android_devices(connection, &error);
        if (devices == NULL) goto failed;
        GVariantIter iterator;
        const char *serial = NULL;
        const char *state = NULL;
        g_variant_iter_init(&iterator, devices);
        if (g_variant_n_children(devices) == 0) g_print("No Android devices are visible to ADB.\n");
        while (g_variant_iter_next(&iterator, "(&s&s)", &serial, &state))
            g_print("%s  %s\n", serial, state);
        g_variant_unref(devices);
    } else if (g_str_equal(argv[1], "calls") && argc == 2) {
        gboolean available = FALSE;
        GVariant *calls = evlink_ipc_get_calls(connection, &available, &error);
        if (calls == NULL) goto failed;
        if (!available) g_print("Phone call control is unavailable. Check oFono and Bluetooth HFP setup.\n");
        GVariantIter iterator;
        const char *path = NULL;
        const char *number = NULL;
        const char *name = NULL;
        const char *state = NULL;
        g_variant_iter_init(&iterator, calls);
        if (g_variant_n_children(calls) == 0) g_print("No active calls.\n");
        while (g_variant_iter_next(&iterator, "(&s&s&s&s)", &path, &number, &name, &state))
            g_print("%s  %s  %s  %s\n", path, number, name, state);
        g_variant_unref(calls);
    } else if (argc == 3 && (g_str_equal(argv[1], "call-device") || (g_str_equal(argv[1], "notifications") &&
               (g_str_has_prefix(argv[2], "ios:") || g_str_has_prefix(argv[2], "android:") ||
                g_str_has_prefix(argv[2], "kde:") || g_str_equal(argv[2], "auto"))))) {
        gboolean reset = g_str_equal(argv[2], "off") || g_str_equal(argv[2], "auto") ||
            (g_str_equal(argv[1], "call-device") && g_str_equal(argv[2], "off"));
        GVariant *reply = evlink_ipc_target(connection, g_str_equal(argv[1], "call-device") ?
            "SelectCallDevice" : "SetNotificationTarget", reset ? "" : argv[2], &error);
        if (!reply) goto failed;
        const char *message = NULL;
        if (g_variant_is_of_type(reply, G_VARIANT_TYPE("(s)"))) {
            g_variant_get(reply, "(&s)", &message);
            if (message != NULL && *message != '\0') g_print("%s\n", message);
        }
        g_variant_unref(reply);
    } else if (g_str_equal(argv[1], "dial") && argc == 4) {
        char *call_path = NULL;
        if (!evlink_ipc_dial(connection, argv[2], argv[3], &call_path, &error)) goto failed;
        g_print("Dial request accepted by call service (%s).\n", call_path);
        g_free(call_path);
    } else if ((g_str_equal(argv[1], "answer") || g_str_equal(argv[1], "hangup")) && argc == 4) {
        const char *method = g_str_equal(argv[1], "answer") ? "Answer" : "Hangup";
        if (!evlink_ipc_call_action(connection, argv[2], method, argv[3], &error)) goto failed;
        g_print("%s request accepted.\n", argv[1]);
    } else if (g_str_equal(argv[1], "contacts") && argc == 3) {
        GVariant *contacts = evlink_ipc_get_contacts(connection, argv[2], &error);
        if (contacts == NULL) goto failed;
        GVariantIter iterator;
        const char *uid = NULL, *display = NULL, *family = NULL, *given = NULL;
        GVariant *phones = NULL, *emails = NULL;
        g_variant_iter_init(&iterator, contacts);
        while (g_variant_iter_next(&iterator, "(&s&s&s&s@as@as)", &uid, &display, &family, &given, &phones, &emails)) {
            g_print("%s\n", *display != '\0' ? display : given);
            GVariantIter values;
            const char *value = NULL;
            g_variant_iter_init(&values, phones);
            while (g_variant_iter_next(&values, "&s", &value)) g_print("  phone: %s\n", value);
            g_variant_iter_init(&values, emails);
            while (g_variant_iter_next(&values, "&s", &value)) g_print("  email: %s\n", value);
            g_variant_unref(phones);
            g_variant_unref(emails);
        }
        if (g_variant_n_children(contacts) == 0) g_print("No contacts returned by the phone.\n");
        g_variant_unref(contacts);
    } else if (g_str_equal(argv[1], "messages") && (argc == 3 || argc == 4)) {
        GVariant *messages = evlink_ipc_list_messages(connection, argv[2], argc == 4 ? argv[3] : "inbox", &error);
        if (messages == NULL) goto failed;
        GVariantIter iterator;
        const char *id = NULL, *folder = NULL, *subject = NULL, *timestamp = NULL;
        const char *sender = NULL, *sender_address = NULL, *recipient = NULL, *recipient_address = NULL;
        const char *type = NULL, *status = NULL, *body = NULL;
        gboolean read = FALSE, sent = FALSE;
        g_variant_iter_init(&iterator, messages);
        if (g_variant_n_children(messages) == 0) g_print("No messages in that folder.\n");
        while (g_variant_iter_next(&iterator, "(&s&s&s&s&s&s&s&s&s&s&sbb)", &id, &folder, &subject,
                &timestamp, &sender, &sender_address, &recipient, &recipient_address, &type, &status, &body,
                &read, &sent)) {
            (void)folder; (void)sender; (void)recipient; (void)type; (void)status; (void)body; (void)read; (void)sent;
            g_print("%s  %s  %s  %s\n", id, *subject != '\0' ? subject : "(no subject)",
                *sender_address != '\0' ? sender_address : recipient_address, timestamp);
        }
        g_variant_unref(messages);
    } else if (g_str_equal(argv[1], "get-message") && argc == 4) {
        GVariant *message = evlink_ipc_get_message(connection, argv[2], argv[3], &error);
        if (message == NULL) goto failed;
        const char *id = NULL, *folder = NULL, *subject = NULL, *timestamp = NULL;
        const char *sender = NULL, *sender_address = NULL, *recipient = NULL, *recipient_address = NULL;
        const char *type = NULL, *status = NULL, *body = NULL;
        gboolean read = FALSE, sent = FALSE;
        g_variant_get(message, "(&s&s&s&s&s&s&s&s&s&s&sbb)", &id, &folder, &subject, &timestamp,
            &sender, &sender_address, &recipient, &recipient_address, &type, &status, &body, &read, &sent);
        g_print("%s\n%s\n%s\n", *subject != '\0' ? subject : "(no subject)",
            *sender_address != '\0' ? sender_address : recipient_address, body);
        g_variant_unref(message);
    } else if (g_str_equal(argv[1], "send-sms") && argc == 5) {
        if (!evlink_ipc_send_message(connection, argv[2], argv[3], argv[4], &error)) goto failed;
        g_print("The phone accepted the MAP send transfer. Carrier delivery is not confirmed.\n");
    } else if (g_str_equal(argv[1], "notifications") && argc == 3 && g_str_equal(argv[2], "list")) {
        GVariant *notifications = evlink_ipc_get_active_notifications(connection, &error);
        if (notifications == NULL) goto failed;
        if (g_variant_n_children(notifications) == 0) g_print("No active phone notifications.\n");
        GVariantIter iterator;
        const char *id = NULL, *source = NULL, *device_id = NULL, *remote_id = NULL;
        const char *app_identifier = NULL, *app_name = NULL, *title = NULL, *subtitle = NULL;
        const char *body = NULL, *date = NULL, *positive = NULL, *negative = NULL, *received_at = NULL;
        g_variant_iter_init(&iterator, notifications);
        while (g_variant_iter_next(&iterator, "(&s&s&s&s&s&s&s&s&s&s&s&s&s)",
                &id, &source, &device_id, &remote_id, &app_identifier, &app_name, &title, &subtitle,
                &body, &date, &positive, &negative, &received_at)) {
            (void)device_id; (void)remote_id; (void)app_identifier; (void)subtitle; (void)date; (void)received_at;
            g_print("%s\n  %s (%s): %s%s%s%s\n", id, app_name, source, title,
                (*body != '\0' && *title != '\0') ? " — " : "", body, *subtitle != '\0' ? "" : "");
            if (*positive != '\0' || *negative != '\0')
                g_print("  Actions: %s%s%s\n", positive, (*positive != '\0' && *negative != '\0') ? " / " : "", negative);
        }
        g_variant_unref(notifications);
    } else if (g_str_equal(argv[1], "notifications") && argc == 3 && g_str_equal(argv[2], "clear")) {
        if (!evlink_ipc_clear_notifications(connection, &error)) goto failed;
        g_print("Cleared active phone notifications.\n");
    } else if (g_str_equal(argv[1], "notifications") && argc == 4 && g_str_equal(argv[2], "dismiss")) {
        if (!evlink_ipc_dismiss_notification(connection, argv[3], &error)) goto failed;
        g_print("Dismissed notification.\n");
    } else if (g_str_equal(argv[1], "notifications") && argc == 5 && g_str_equal(argv[2], "action") &&
               (g_str_equal(argv[4], "positive") || g_str_equal(argv[4], "negative"))) {
        if (!evlink_ipc_notification_action(connection, argv[3], argv[4], &error)) goto failed;
        g_print("Notification action sent.\n");
    } else if (g_str_equal(argv[1], "notifications") && argc == 3 &&
               (g_str_equal(argv[2], "status") || g_str_equal(argv[2], "on") || g_str_equal(argv[2], "off"))) {
        if (g_str_equal(argv[2], "status")) {
            char *status = NULL;
            char *target = NULL;
            char *source = NULL;
            gboolean enabled = FALSE;
            if (!evlink_ipc_get_notification_status(connection, &status, &target, &source, &enabled, &error))
                goto failed;
            g_print("Phone notifications are %s.\n", enabled ? "enabled" : "disabled");
            if (status != NULL && *status != '\0') g_print("%s\n", status);
            if (target != NULL && *target != '\0')
                g_print("Active target: %s (%s)\n", target, source != NULL && *source != '\0' ? source : "auto");
            g_free(status);
            g_free(target);
            g_free(source);
        } else {
            char *message = NULL;
            if (!evlink_ipc_set_notifications_enabled(connection, g_str_equal(argv[2], "on"), &message, &error))
                goto failed;
            g_print("%s\n", message);
            g_free(message);
        }
    } else if ((g_str_equal(argv[1], "scan") || g_str_equal(argv[1], "stop-scan")) && argc == 3) {
        gboolean enabled = g_str_equal(argv[1], "scan");
        if (!evlink_ipc_set_discovery(connection, argv[2], enabled, &error)) goto failed;
        g_print("Bluetooth discovery %s on %s\n", enabled ? "started" : "stopped", argv[2]);
    } else if (g_str_equal(argv[1], "pair") && argc == 4) {
        if (!g_str_equal(argv[3], "iphone") && !g_str_equal(argv[3], "android")) {
            print_usage(argv[0]);
            result = 2;
            goto done;
        }
        guint job_id = 0;
        if (!evlink_ipc_begin_pairing(connection, argv[2], argv[3], &job_id, &error)) goto failed;
        g_print("Waiting for phone confirmation...\n");
        for (guint attempt = 0; attempt < 600u; attempt++) {
            char *state = NULL;
            char *device_id = NULL;
            char *message = NULL;
            if (!evlink_ipc_get_pairing_status(connection, job_id, &state, &device_id, &message, &error)) {
                g_free(state);
                g_free(device_id);
                g_free(message);
                goto failed;
            }
            if (g_str_equal(state, "done")) {
                g_print("Paired device %s\n", device_id);
                g_free(state);
                g_free(device_id);
                g_free(message);
                break;
            }
            if (g_str_equal(state, "error")) {
                g_printerr("Pairing failed: %s\n", message);
                result = 1;
                g_free(state);
                g_free(device_id);
                g_free(message);
                goto done;
            }
            g_free(state);
            g_free(device_id);
            g_free(message);
            g_usleep(200000);
            if (attempt == 599u) {
                g_printerr("Pairing is still pending. Check the phone and run 'devices' later.\n");
                result = 1;
            }
        }
    } else if (g_str_equal(argv[1], "remove") && argc == 3) {
        gboolean removed = FALSE;
        if (!evlink_ipc_remove_device(connection, argv[2], &removed, &error)) goto failed;
        g_print(removed ? "Removed device %s\n" : "Device %s was not found\n", argv[2]);
    } else {
        print_usage(argv[0]);
        result = 2;
    }
done:
    g_object_unref(connection);
    return result;

failed:
    g_printerr("evlinkctl: %s\n", error->message);
    g_error_free(error);
    g_object_unref(connection);
    return 1;
}
