#include "service.h"

#include "evlink/device.h"
#include "evlink/android.h"
#include "evlink/ipc.h"
#include "evlink/obex.h"

#define AUTO_CONNECT_STABLE_USEC (8 * G_TIME_SPAN_SECOND)
#define AUTO_CONNECT_RAPID_DROP_USEC (8 * G_TIME_SPAN_SECOND)

static void auto_connect_note_state(EvlinkService *service, const char *connected_path);

static void return_error(GDBusMethodInvocation *invocation, GError *error);

typedef struct {
    EvlinkService *service;
    guint id;
    char *device_path;
    char *platform;
    char *status;
    char *device_id;
    char *message;
    GThread *thread;
    GCond confirmation_cond;
    gboolean confirmation_pending;
    gboolean confirmation_answered;
    gboolean confirmation_accepted;
    guint32 confirmation_passkey;
} PairJob;

typedef struct {
    GDBusMethodInvocation *invocation;
} CallRequest;

typedef enum { OBEX_GET_CONTACTS, OBEX_LIST_MESSAGES, OBEX_GET_MESSAGE, OBEX_SEND_MESSAGE } ObexOperation;
typedef struct {
    EvlinkService *service;
    GDBusMethodInvocation *invocation;
    ObexOperation operation;
    char *device_path;
    char *folder;
    char *recipient;
    char *body;
    char *message_path;
    char *since;
    gboolean unconfirmed_stored;
} ObexRequest;

static const char *nonnull_string(const char *value) {
    return value != NULL ? value : "";
}

typedef struct {
    EvlinkService *service;
    guint generation;
} NotificationContext;

static NotificationContext *notification_context_new(EvlinkService *service) {
    NotificationContext *context = g_new0(NotificationContext, 1);
    context->service = service;
    context->generation = service->notification_generation;
    return context;
}

static void notification_context_free(gpointer data) {
    g_free(data);
}

static void notification_store_changed(gpointer user_data) {
    EvlinkService *service = user_data;
    if (service->connection == NULL) return;
    g_dbus_connection_emit_signal(service->connection, NULL, EVLINK_OBJECT_PATH, EVLINK_INTERFACE,
        "NotificationChanged", NULL, NULL);
}

static gboolean bluez_paths_same_device(const char *a, const char *b) {
    if (a == NULL || b == NULL) return FALSE;
    if (g_str_equal(a, b)) return TRUE;
    if (!g_str_has_prefix(a, "/org/bluez/") || !g_str_has_prefix(b, "/org/bluez/")) return FALSE;
    const char *leaf_a = strrchr(a, '/');
    const char *leaf_b = strrchr(b, '/');
    return leaf_a != NULL && leaf_b != NULL &&
        g_str_has_prefix(leaf_a + 1, "dev_") &&
        g_ascii_strcasecmp(leaf_a + 1, leaf_b + 1) == 0;
}

static char *saved_phone_id_for_bluez_path(EvlinkService *service, const char *path) {
    if (service == NULL || path == NULL || !g_variant_is_object_path(path)) return NULL;
    GPtrArray *devices = NULL;
    if (!ev_database_list_devices(&service->database, &devices, NULL)) return NULL;
    char *match = NULL;
    for (guint index = 0; index < devices->len; index++) {
        EvDevice *device = g_ptr_array_index(devices, index);
        if (device->is_mock) continue;
        if (g_str_equal(device->id, path) || bluez_paths_same_device(device->id, path)) {
            match = g_strdup(device->id);
            break;
        }
    }
    g_ptr_array_unref(devices);
    return match;
}

static gboolean notification_is_target(const EvlinkService *service,
                                       const EvPhoneNotification *notification) {
    if (service->notification_target == NULL || notification == NULL || notification->device_id == NULL)
        return FALSE;
    const char *separator = strchr(service->notification_target, ':');
    if (separator == NULL) return FALSE;
    gsize prefix_length = (gsize)(separator - service->notification_target);
    const char *source_name = ev_notification_source_name(notification->source);
    return strlen(source_name) == prefix_length &&
        strncmp(service->notification_target, source_name, prefix_length) == 0 &&
        (notification->source == EV_NOTIFICATION_SOURCE_IOS_ANCS
            ? bluez_paths_same_device(separator + 1, notification->device_id)
            : g_str_equal(separator + 1, notification->device_id));
}

static void phone_notification(const EvPhoneNotification *notification, gpointer user_data) {
    NotificationContext *context = user_data;
    EvlinkService *service = context->service;
    if (!service->notifications_enabled || service->notification_store == NULL ||
        context->generation != service->notification_generation ||
        !notification_is_target(service, notification)) return;
    EvPhoneNotification normalized = *notification;
    const char *separator = strchr(service->notification_target, ':');
    if (notification->source == EV_NOTIFICATION_SOURCE_IOS_ANCS && separator != NULL)
        normalized.device_id = separator + 1;
    if (ev_notification_store_apply(service->notification_store, &normalized))
        alert_phone(service, &normalized);
}

static void auto_refresh(EvlinkService *service);

static char *notification_state_path(void) {
    return g_build_filename(g_get_user_config_dir(), "evlink", "notifications.ini", NULL);
}

static void load_notification_preferences(EvlinkService *service) {
    service->notifications_enabled = TRUE;
    char *path = notification_state_path();
    GKeyFile *file = g_key_file_new();
    GError *error = NULL;
    if (g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, &error)) {
        GError *key_error = NULL;
        gboolean enabled = g_key_file_get_boolean(file, "notifications", "enabled", &key_error);
        if (key_error == NULL) service->notifications_enabled = enabled;
        g_clear_error(&key_error);
    }
    g_clear_error(&error);
    g_key_file_free(file);
    g_free(path);
}

static void save_notification_preferences(EvlinkService *service) {
    char *path = notification_state_path();
    char *directory = g_path_get_dirname(path);
    if (g_mkdir_with_parents(directory, 0700) == 0) {
        GKeyFile *file = g_key_file_new();
        g_key_file_set_boolean(file, "notifications", "enabled", service->notifications_enabled);
        gsize length = 0;
        char *data = g_key_file_to_data(file, &length, NULL);
        GError *error = NULL;
        if (!g_file_set_contents(path, data, (gssize)length, &error)) {
            g_warning("Could not save notification preference: %s", error->message);
            g_clear_error(&error);
        }
        g_free(data);
        g_key_file_free(file);
    }
    g_free(directory);
    g_free(path);
}

static void set_notification_status(EvlinkService *service, const char *status) {
    g_free(service->notification_status);
    service->notification_status = g_strdup(status != NULL ? status : "");
}

static gboolean stream_has_key(GVariant *dictionary, const char *key) {
    GVariantIter iterator;
    const char *name = NULL;
    GVariant *value = NULL;
    gboolean found = FALSE;
    g_variant_iter_init(&iterator, dictionary);
    while (g_variant_iter_next(&iterator, "{&sv}", &name, &value)) {
        if (g_str_equal(name, key)) found = TRUE;
        g_variant_unref(value);
        if (found) break;
    }
    return found;
}

typedef struct {
    EvlinkService *service;
    EvAncsSolicitation *advertisement;
    guint generation;
} SolicitationStart;

static char *adapter_path_for_device(const char *device_path) {
    if (device_path == NULL || !g_variant_is_object_path(device_path) ||
        !g_str_has_prefix(device_path, "/org/bluez/hci")) return NULL;
    const char *leaf = strrchr(device_path, '/');
    if (leaf == NULL || leaf == device_path || !g_str_has_prefix(leaf + 1, "dev_")) return NULL;
    char *adapter = g_strndup(device_path, (gsize)(leaf - device_path));
    const char *index = adapter + strlen("/org/bluez/hci");
    gboolean valid = *index != '\0';
    for (const char *cursor = index; valid && *cursor != '\0'; cursor++)
        valid = g_ascii_isdigit(*cursor) != 0;
    if (!valid) {
        g_free(adapter);
        return NULL;
    }
    return adapter;
}

static void stop_ancs_solicitation(EvlinkService *service) {
    service->ancs_solicitation_generation++;
    service->ancs_solicitation_starting = FALSE;
    if (service->ancs_watchdog_source != 0) {
        g_source_remove(service->ancs_watchdog_source);
        service->ancs_watchdog_source = 0;
    }
    if (service->ancs_solicitation != NULL) {
        ev_ancs_solicitation_free(service->ancs_solicitation);
        service->ancs_solicitation = NULL;
    }
    g_clear_pointer(&service->ancs_solicitation_device, g_free);
    g_clear_pointer(&service->ancs_solicitation_error, g_free);
}

static void start_ancs_solicitation(EvlinkService *service, const char *device_path);

static gboolean ancs_watchdog_cb(gpointer data) {
    EvlinkService *service = data;
    if (service->stopping || !service->notifications_enabled || service->ancs_solicitation_device == NULL) {
        service->ancs_watchdog_source = 0;
        return G_SOURCE_REMOVE;
    }
    EvAncsClient *client = service->ancs_clients != NULL
        ? g_hash_table_lookup(service->ancs_clients, service->ancs_solicitation_device) : NULL;
    if (client != NULL && ev_ancs_client_is_authorized(client) && ev_ancs_client_is_live(client)) {
        service->ancs_watchdog_source = 0;
        return G_SOURCE_REMOVE;
    }
    if (service->ancs_solicitation == NULL ||
        (!service->ancs_solicitation_starting && !ev_ancs_solicitation_is_active(service->ancs_solicitation))) {
        g_autofree char *path = g_strdup(service->ancs_solicitation_device);
        start_ancs_solicitation(service, path);
    }
    return G_SOURCE_CONTINUE;
}

static void solicitation_started(GObject *source, GAsyncResult *result, gpointer user_data) {
    (void)source;
    SolicitationStart *start = user_data;
    EvlinkService *service = start->service;
    if (service->ancs_solicitation == start->advertisement &&
        service->ancs_solicitation_generation == start->generation) {
        GError *error = NULL;
        gboolean ok = ev_ancs_solicitation_start_finish(start->advertisement, result, &error);
        service->ancs_solicitation_starting = FALSE;
        if (!ok) {
            if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
                g_free(service->ancs_solicitation_error);
                service->ancs_solicitation_error = g_strdup(error != NULL ? error->message :
                    "ANCS advertisement registration failed");
            }
            ev_ancs_solicitation_free(service->ancs_solicitation);
            service->ancs_solicitation = NULL;
            /* Keep the desired device for the watchdog retry. */
        }
        g_clear_error(&error);
    }
    g_free(start);
}

static void start_ancs_solicitation(EvlinkService *service, const char *device_path) {
    if (service->ancs_solicitation != NULL &&
        g_strcmp0(service->ancs_solicitation_device, device_path) == 0 &&
        (service->ancs_solicitation_starting ||
         ev_ancs_solicitation_is_active(service->ancs_solicitation))) return;
    stop_ancs_solicitation(service);
    if (service->bluez.system_bus == NULL) return;
    char *adapter_path = adapter_path_for_device(device_path);
    if (adapter_path == NULL) return;
    service->ancs_solicitation_device = g_strdup(device_path);
    service->ancs_watchdog_source = g_timeout_add_seconds(5, ancs_watchdog_cb, service);
    GError *error = NULL;
    EvAncsSolicitation *advertisement = ev_ancs_solicitation_new(service->bluez.system_bus,
        adapter_path, 0, &error);
    g_free(adapter_path);
    if (advertisement == NULL) {
        g_free(service->ancs_solicitation_error);
        service->ancs_solicitation_error = g_strdup(error != NULL ? error->message :
            "LE advertising is unavailable");
        g_clear_error(&error);
        return;
    }
    g_free(service->ancs_solicitation_error);
    service->ancs_solicitation_error = NULL;
    service->ancs_solicitation = advertisement;

    service->ancs_solicitation_generation++;
    service->ancs_solicitation_starting = TRUE;
    SolicitationStart *start = g_new0(SolicitationStart, 1);
    start->service = service;
    start->advertisement = advertisement;
    start->generation = service->ancs_solicitation_generation;
    ev_ancs_solicitation_start_async(advertisement, NULL, solicitation_started, start);
}

static void stop_notification_sources(EvlinkService *service, gboolean clear_active) {
    service->notification_generation++;
    stop_ancs_solicitation(service);
    g_clear_pointer(&service->ancs_solicitation_error, g_free);
    if (service->notification_reconnect_source != 0) {
        g_source_remove(service->notification_reconnect_source);
        service->notification_reconnect_source = 0;
    }
    if (service->kde_notifications != NULL) {
        ev_kdeconnect_monitor_free(service->kde_notifications);
        service->kde_notifications = NULL;
    }
    if (service->ancs_clients != NULL) g_hash_table_remove_all(service->ancs_clients);
    if (clear_active && service->notification_store != NULL)
        ev_notification_store_clear(service->notification_store);
    if (service->android_suppressed != NULL) g_hash_table_remove_all(service->android_suppressed);
}

static gboolean ios_target_is_paired(EvlinkService *service, const char *device_path, GError **error) {
    if (service->bluez.system_bus == NULL || !g_variant_is_object_path(device_path) ||
        !g_str_has_prefix(device_path, "/org/bluez/")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Choose a saved iPhone BlueZ device path");
        return FALSE;
    }
    GPtrArray *saved_devices = NULL;
    if (!ev_database_list_devices(&service->database, &saved_devices, error)) return FALSE;
    gboolean saved_iphone = FALSE;
    for (guint i = 0; i < saved_devices->len; i++) {
        EvDevice *saved = g_ptr_array_index(saved_devices, i);
        if (!saved->is_mock && g_str_equal(saved->id, device_path) &&
            g_str_equal(saved->platform, "iphone")) {
            saved_iphone = TRUE;
            break;
        }
    }
    g_ptr_array_unref(saved_devices);
    if (!saved_iphone) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "Choose an iPhone that is already saved in EVlink");
        return FALSE;
    }
    g_autofree char *live_path = ev_bluez_resolve_device_path(&service->bluez, device_path);
    GVariant *reply = g_dbus_connection_call_sync(service->bluez.system_bus, "org.bluez", live_path,
        "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", "org.bluez.Device1"),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, error);
    if (reply == NULL) return FALSE;
    GVariant *properties = NULL;
    g_variant_get(reply, "(@a{sv})", &properties);
    gboolean paired = FALSE;
    gboolean found = g_variant_lookup(properties, "Paired", "b", &paired);
    g_variant_unref(properties);
    g_variant_unref(reply);
    if (!found || !paired) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "The selected iPhone is not paired with this laptop");
        return FALSE;
    }
    return TRUE;
}

static char *find_auto_ios_target(EvlinkService *service, gboolean *connected_out) {
    if (connected_out != NULL) *connected_out = FALSE;
    if (service->bluez.system_bus == NULL) return NULL;
    GPtrArray *saved = NULL;
    GError *error = NULL;
    if (!ev_database_list_devices(&service->database, &saved, &error)) {
        g_clear_error(&error);
        return NULL;
    }
    GPtrArray *iphones = g_ptr_array_new();
    for (guint index = 0; index < saved->len; index++) {
        EvDevice *device = g_ptr_array_index(saved, index);
        if (!device->is_mock && g_str_equal(device->platform, "iphone") &&
            g_variant_is_object_path(device->id))
            g_ptr_array_add(iphones, device->id);
    }
    char *connected = NULL;
    char *paired = NULL;
    if (iphones->len > 0) {
        GVariant *devices = ev_bluez_list_nearby_devices(&service->bluez, &error);
        g_clear_error(&error);
        if (devices != NULL) {
            GVariantIter iterator;
            const char *path = NULL;
            const char *name = NULL;
            gboolean is_paired = FALSE;
            gboolean is_connected = FALSE;
            g_variant_iter_init(&iterator, devices);
            while (g_variant_iter_next(&iterator, "(&o&sbb)", &path, &name, &is_paired, &is_connected)) {
                if (!is_paired) continue;
                const char *saved_id = NULL;
                for (guint i = 0; i < iphones->len; i++) {
                    const char *id = g_ptr_array_index(iphones, i);
                    if (bluez_paths_same_device(id, path)) { saved_id = id; break; }
                }
                if (saved_id == NULL) continue;
                if (is_connected && connected == NULL) connected = g_strdup_printf("ios:%s", saved_id);
                else if (paired == NULL) paired = g_strdup_printf("ios:%s", saved_id);
            }
            g_variant_unref(devices);
        }
    }
    g_ptr_array_unref(iphones);
    g_ptr_array_unref(saved);
    if (connected != NULL) {
        if (connected_out != NULL) *connected_out = TRUE;
        g_free(paired);
        return connected;
    }
    return paired;
}

static char *find_auto_android_target(EvlinkService *service) {
    if (service->android_default_serial == NULL || *service->android_default_serial == '\0')
        return NULL;
    return g_strdup_printf("android:%s", service->android_default_serial);
}

static char *auto_notification_target(EvlinkService *service) {
    gboolean ios_connected = FALSE;
    char *ios_target = find_auto_ios_target(service, &ios_connected);
    char *android_target = find_auto_android_target(service);
    /* A connected iPhone wins, then an authorized ADB Android phone, then a
     * paired but currently disconnected iPhone. Manual targets bypass this. */
    if (android_target != NULL && !ios_connected) {
        g_free(ios_target);
        return android_target;
    }
    g_free(android_target);
    return ios_target;
}

static void notification_subscriptions_ensure(EvlinkService *service);
static void schedule_auto_refresh(EvlinkService *service);
static void notification_bluez_changed(GDBusConnection *connection, const char *sender,
                                       const char *object_path, const char *interface_name,
                                       const char *signal_name, GVariant *parameters, gpointer user_data);
static void notification_bluez_objects_changed(GDBusConnection *connection, const char *sender,
                                               const char *object_path, const char *interface_name,
                                               const char *signal_name, GVariant *parameters,
                                               gpointer user_data);

static char *sync_notification_target(EvlinkService *service, GError **error) {
    if (service->notification_target == NULL)
        return g_strdup("No phone is selected for notifications yet.");
    if (service->connection == NULL ||
        (g_str_has_prefix(service->notification_target, "ios:") && service->bluez.system_bus == NULL)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                            "Bluetooth or the EVlink session bus is unavailable");
        return NULL;
    }
    if (service->ancs_clients == NULL)
        service->ancs_clients = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
            (GDestroyNotify)ev_ancs_client_free);
    const char *separator = strchr(service->notification_target, ':');
    if (separator == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid notification target");
        return NULL;
    }
    if (g_str_has_prefix(service->notification_target, "android:")) {
        if (service->ancs_clients != NULL) g_hash_table_remove_all(service->ancs_clients);
        stop_ancs_solicitation(service);
        const char *serial = separator + 1;
        if (g_strcmp0(service->android_verified_serial, serial) == 0)
            return g_strdup("Android notifications are active over ADB. Alerts appear inside EVlink — no phone app is needed.");
        if (service->android_last_error != NULL && *service->android_last_error != '\0')
            return g_strdup_printf("Waiting for Android over ADB: %.150s", service->android_last_error);
        return g_strdup("Waiting for the Android phone over ADB. Enable USB debugging (or wireless debugging), authorize this computer, and keep the phone unlocked.");
    }
    if (g_str_has_prefix(service->notification_target, "ios:")) {
        const char *path = separator + 1;
        g_mutex_lock(&service->pair_lock);
        gboolean pairing = service->pairing_device_path != NULL;
        gboolean failed = g_strcmp0(service->pairing_failed_path, path) == 0;
        g_mutex_unlock(&service->pair_lock);
        if (pairing) {
            stop_ancs_solicitation(service);
            return g_strdup("iPhone pairing is active; notifications start automatically when pairing finishes.");
        }
        if (failed) {
            stop_ancs_solicitation(service);
            return g_strdup("iPhone pairing failed. Pair it again from Devices and notifications will resume automatically.");
        }
        GVariant *devices = ev_bluez_list_nearby_devices(&service->bluez, error);
        if (devices == NULL) return NULL;
        gboolean target_paired = FALSE;
        gboolean target_connected = FALSE;
        g_autofree char *live_path = NULL;
        GVariantIter iterator;
        const char *candidate = NULL;
        const char *name = NULL;
        gboolean paired = FALSE;
        gboolean connected = FALSE;
        g_variant_iter_init(&iterator, devices);
        while (g_variant_iter_next(&iterator, "(&o&sbb)", &candidate, &name, &paired, &connected)) {
            if (!bluez_paths_same_device(candidate, path)) continue;
            target_paired = paired;
            target_connected = connected;
            live_path = g_strdup(candidate);
            if (g_str_equal(candidate, path)) break;
        }
        g_variant_unref(devices);
        const char *active_path = live_path != NULL ? live_path : path;
        if (!target_paired) {
            g_hash_table_remove(service->ancs_clients, path);
            g_hash_table_remove(service->ancs_clients, active_path);
            stop_ancs_solicitation(service);
            return g_strdup("The saved iPhone is not paired with this computer yet. Pair it from Devices.");
        }
        if (!target_connected) {
            g_hash_table_remove(service->ancs_clients, path);
            g_hash_table_remove(service->ancs_clients, active_path);
            gboolean manually_disconnected = service->auto_connect_suppressed_path != NULL &&
                (bluez_paths_same_device(service->auto_connect_suppressed_path, path) ||
                 bluez_paths_same_device(service->auto_connect_suppressed_path, active_path));
            if (manually_disconnected) {
                stop_ancs_solicitation(service);
                return g_strdup("The iPhone is disconnected. Reconnect it from Devices or wake the computer to clear the manual disconnect hold.");
            }
            start_ancs_solicitation(service, active_path);
            if (service->ancs_solicitation_starting)
                return g_strdup("The iPhone is paired but disconnected. EVlink is advertising ANCS and waiting for it to connect automatically…");
            if (service->ancs_solicitation_error != NULL) {
                char *status = g_strdup_printf("The iPhone is paired but disconnected, and ANCS advertising failed: %.140s EVlink retries automatically.",
                    service->ancs_solicitation_error);
                return status;
            }
            if (service->ancs_solicitation != NULL &&
                ev_ancs_solicitation_is_active(service->ancs_solicitation))
                return g_strdup("The iPhone is paired but disconnected. EVlink is advertising ANCS now so the iPhone can connect automatically.");
            return g_strdup("The iPhone is paired but disconnected. Waiting for it to reconnect.");
        }
        EvAncsClient *client = g_hash_table_lookup(service->ancs_clients, active_path);
        if (client != NULL && !ev_ancs_client_is_live(client)) {
            g_hash_table_remove(service->ancs_clients, active_path);
            client = NULL;
        }
        if (client == NULL) {
            GError *ancs_error = NULL;
            EvAncsClient *fresh = ev_ancs_client_new(service->bluez.system_bus, active_path,
                phone_notification, notification_context_new(service), notification_context_free);
            if (fresh != NULL && ev_ancs_client_start(fresh, &ancs_error)) {
                g_hash_table_insert(service->ancs_clients, g_strdup(active_path), fresh);
                client = fresh;
            } else if (fresh != NULL) {
                ev_ancs_client_free(fresh);
            }
            if (client == NULL) {
                start_ancs_solicitation(service, active_path);
                char *status = NULL;
                if (service->ancs_solicitation_starting)
                    status = g_strdup("The iPhone is connected. EVlink is advertising ANCS and waiting for the notification service…");
                else if (service->ancs_solicitation_error != NULL)
                    status = g_strdup_printf("The iPhone is connected, but ANCS advertising failed: %.140s. Open Settings > Bluetooth > ⓘ on the iPhone and enable notification sharing; EVlink retries automatically.",
                        service->ancs_solicitation_error);
                else
                    status = g_strdup_printf("The iPhone is connected; waiting for it to expose ANCS (%s). EVlink is advertising ANCS right now — unlock the iPhone and open Settings > Bluetooth > ⓘ next to this computer to enable notification sharing.",
                        ancs_error != NULL ? ancs_error->message : "service not found");
                g_clear_error(&ancs_error);
                return status;
            }
            g_clear_error(&ancs_error);
        }
        if (ev_ancs_client_is_authorized(client)) {
            stop_ancs_solicitation(service);
            return g_strdup("iPhone notifications are active. New alerts appear on this desktop automatically.");
        }
        start_ancs_solicitation(service, active_path);
        const char *issue = ev_ancs_client_authorization_error(client);
        if (issue != NULL)
            return g_strdup_printf("The iPhone is connected. Enable notification sharing for this computer on the iPhone (Settings > Bluetooth > ⓘ): %.140s EVlink keeps advertising and retries automatically.",
                issue);
        return g_strdup("The iPhone is connected. On the iPhone open Settings > Bluetooth > ⓘ next to this computer and enable Show Message Notifications / Share System Notifications. EVlink is advertising ANCS now and starts showing alerts as soon as it is allowed.");
    }
    if (g_str_has_prefix(service->notification_target, "kde:")) {
        if (service->ancs_clients != NULL) g_hash_table_remove_all(service->ancs_clients);
        stop_ancs_solicitation(service);
        const char *device_id = separator + 1;
        if (service->kde_notifications == NULL)
            service->kde_notifications = ev_kdeconnect_monitor_new(service->connection, device_id,
                phone_notification, notification_context_new(service), notification_context_free);
        GError *kde_error = NULL;
        if (service->kde_notifications != NULL &&
            !ev_kdeconnect_monitor_start(service->kde_notifications, &kde_error)) {
            ev_kdeconnect_monitor_free(service->kde_notifications);
            service->kde_notifications = NULL;
        }
        if (service->kde_notifications != NULL)
            return g_strdup("Android notifications are active through KDE Connect.");
        char *status = g_strdup_printf("Android notifications are waiting for KDE Connect: %.140s",
            kde_error != NULL ? kde_error->message : "device unavailable");
        g_clear_error(&kde_error);
        return status;
    }
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid notification target");
    return NULL;
}

static void auto_select_and_enable_notifications(EvlinkService *service) {
    if (!service->notifications_enabled) {
        set_notification_status(service, "Phone notifications are off. Turn them on to receive phone alerts automatically.");
        return;
    }
    notification_subscriptions_ensure(service);
    char *desired = NULL;
    if (service->notification_target_manual && service->notification_target != NULL)
        desired = g_strdup(service->notification_target);
    else
        desired = auto_notification_target(service);
    if (g_strcmp0(desired, service->notification_target) != 0) {
        stop_notification_sources(service, TRUE);
        g_free(service->notification_target);
        service->notification_target = desired != NULL ? g_strdup(desired) : NULL;
    }
    g_free(desired);
    if (service->notification_target == NULL) {
        if (service->ancs_clients != NULL && g_hash_table_size(service->ancs_clients) > 0) {
            service->notification_generation++;
            g_hash_table_remove_all(service->ancs_clients);
        }
        stop_ancs_solicitation(service);
        if (service->kde_notifications != NULL) {
            ev_kdeconnect_monitor_free(service->kde_notifications);
            service->kde_notifications = NULL;
        }
        set_notification_status(service,
            "Waiting for a phone. Pair an iPhone, or connect an Android phone with USB/wireless debugging authorized, and notifications start automatically.");
        return;
    }
    GError *error = NULL;
    char *status = sync_notification_target(service, &error);
    if (status == NULL) {
        char *message = g_strdup_printf("Notifications are waiting: %.180s",
            error != NULL ? error->message : "phone unavailable");
        set_notification_status(service, message);
        g_free(message);
        g_clear_error(&error);
    } else {
        set_notification_status(service, status);
        g_free(status);
    }
}

char *set_notification_target(EvlinkService *service, const char *target, GError **error) {
    g_return_val_if_fail(service != NULL, NULL);
    const char *new_target = target != NULL ? target : "";
    if (*new_target == '\0') {
        service->notification_target_manual = FALSE;
        if (!service->notifications_enabled) {
            set_notification_status(service, "Phone notifications are off.");
            return g_strdup("Notifications are off; automatic phone selection is used when they are enabled.");
        }
        auto_select_and_enable_notifications(service);
        return g_strdup(service->notification_status != NULL ? service->notification_status : "");
    }
    const char *separator = strchr(new_target, ':');
    if (separator == NULL || separator == new_target || separator[1] == '\0') {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Notification target must be ios:<BlueZ path>, android:<ADB serial>, or kde:<paired device id>");
        return NULL;
    }
    char *kind = g_strndup(new_target, (gsize)(separator - new_target));
    gboolean valid = FALSE;
    if (g_str_equal(kind, "ios")) {
        valid = ios_target_is_paired(service, separator + 1, error);
    } else if (g_str_equal(kind, "android")) {
        const char *serial = separator + 1;
        valid = strlen(serial) <= 128;
        for (const char *cursor = serial; valid && *cursor != '\0'; cursor++)
            valid = (unsigned char)*cursor > 0x20U && (unsigned char)*cursor != 0x7fU;
        if (!valid)
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "The Android ADB serial is invalid");
    } else if (g_str_equal(kind, "kde")) {
        if (service->connection == NULL) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                                "The EVlink session bus is unavailable");
        } else {
            valid = ev_kdeconnect_device_is_paired(service->connection, separator + 1, error);
        }
    } else {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Notification target type must be ios, android, or kde");
    }
    g_free(kind);
    if (!valid) return NULL;
    if (g_strcmp0(service->notification_target, new_target) == 0 &&
        service->notification_target_manual && service->notifications_enabled)
        return g_strdup("Notification target is active.");
    stop_notification_sources(service, TRUE);
    g_free(service->notification_target);
    service->notification_target = g_strdup(new_target);
    service->notification_target_manual = TRUE;
    service->notifications_enabled = TRUE;
    save_notification_preferences(service);
    auto_select_and_enable_notifications(service);
    return g_strdup(service->notification_status != NULL ? service->notification_status : "");
}

void notification_device_removed(EvlinkService *service, const char *id) {
    if (service == NULL || service->notification_target == NULL || id == NULL) return;
    const char *separator = strchr(service->notification_target, ':');
    if (separator == NULL || !g_str_equal(separator + 1, id)) return;
    g_clear_pointer(&service->notification_target, g_free);
    service->notification_target_manual = FALSE;
    stop_notification_sources(service, TRUE);
    if (service->notifications_enabled) auto_select_and_enable_notifications(service);
    else set_notification_status(service, "Phone notifications are off.");
}

static char *enable_phone_notifications(EvlinkService *service, gboolean enabled, GError **error) {
    (void)error;
    service->notifications_enabled = enabled;
    save_notification_preferences(service);
    if (!enabled) {
        stop_notification_sources(service, TRUE);
        set_notification_status(service, "Phone notifications are off.");
        return g_strdup("Phone notifications are off.");
    }
    notification_subscriptions_ensure(service);
    auto_select_and_enable_notifications(service);
    return g_strdup(service->notification_status != NULL && *service->notification_status != '\0' ?
                    service->notification_status : "Phone notifications are enabled.");
}

static void notification_subscriptions_ensure(EvlinkService *service) {
    if (service->bluez.system_bus == NULL) return;
    if (service->notification_bluez_subscription == 0)
        service->notification_bluez_subscription = g_dbus_connection_signal_subscribe(
            service->bluez.system_bus, "org.bluez", "org.freedesktop.DBus.Properties",
            "PropertiesChanged", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            notification_bluez_changed, service, NULL);
    if (service->notification_om_subscription == 0)
        service->notification_om_subscription = g_dbus_connection_signal_subscribe(
            service->bluez.system_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
            "InterfacesAdded", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            notification_bluez_objects_changed, service, NULL);
    if (service->notification_om_removed_subscription == 0)
        service->notification_om_removed_subscription = g_dbus_connection_signal_subscribe(
            service->bluez.system_bus, "org.bluez", "org.freedesktop.DBus.ObjectManager",
            "InterfacesRemoved", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            notification_bluez_objects_changed, service, NULL);
}

static gboolean auto_refresh_debounced(gpointer data) {
    EvlinkService *service = data;
    service->notification_reconnect_source = 0;
    auto_refresh(service);
    return G_SOURCE_REMOVE;
}

static void schedule_auto_refresh(EvlinkService *service) {
    if (service->notification_reconnect_source != 0) return;
    service->notification_reconnect_source = g_timeout_add(150, auto_refresh_debounced, service);
}

static void notification_bluez_changed(GDBusConnection *connection, const char *sender,
                                       const char *object_path, const char *interface_name,
                                       const char *signal_name, GVariant *parameters, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)signal_name;
    EvlinkService *service = user_data;
    const char *changed_interface = NULL;
    GVariant *changed = NULL;
    GVariant *invalidated = NULL;
    g_variant_get(parameters, "(&s@a{sv}@as)", &changed_interface, &changed, &invalidated);
    gboolean relevant = FALSE;
    if (g_str_equal(changed_interface, "org.bluez.Device1") &&
        (stream_has_key(changed, "Connected") || stream_has_key(changed, "Paired") ||
         stream_has_key(changed, "ServicesResolved"))) {
        relevant = TRUE;
        gboolean is_connected = FALSE;
        if (stream_has_key(changed, "Connected") &&
            g_variant_lookup(changed, "Connected", "b", &is_connected)) {
            char *saved = saved_phone_id_for_bluez_path(service, object_path);
            if (saved != NULL) {
                if (is_connected) {
                    if (service->auto_connect_connected_path == NULL ||
                        bluez_paths_same_device(service->auto_connect_connected_path, saved))
                        auto_connect_note_state(service, saved);
                } else if (service->auto_connect_connected_path != NULL &&
                           bluez_paths_same_device(service->auto_connect_connected_path, saved)) {
                    auto_connect_note_state(service, NULL);
                }
                g_free(saved);
            }
        }
    } else if (g_str_equal(changed_interface, "org.bluez.Adapter1") &&
             stream_has_key(changed, "Powered")) {
        gboolean powered = FALSE;
        g_variant_lookup(changed, "Powered", "b", &powered);
        relevant = powered;
    } else if (g_str_has_prefix(changed_interface, "org.bluez.Gatt"))
        relevant = TRUE;
    g_variant_unref(changed);
    g_variant_unref(invalidated);
    if (relevant) schedule_auto_refresh(service);
}

static void notification_bluez_objects_changed(GDBusConnection *connection, const char *sender,
                                               const char *object_path, const char *interface_name,
                                               const char *signal_name, GVariant *parameters,
                                               gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name;
    EvlinkService *service = user_data;
    const char *path = NULL;
    gboolean relevant = FALSE;
    if (g_str_equal(signal_name, "InterfacesAdded")) {
        GVariant *interfaces = NULL;
        g_variant_get(parameters, "(&o@a{sa{sv}})", &path, &interfaces);
        relevant = g_str_has_prefix(path != NULL ? path : "", "/org/bluez/");
        g_variant_unref(interfaces);
    } else if (g_str_equal(signal_name, "InterfacesRemoved")) {
        GVariant *interfaces = NULL;
        g_variant_get(parameters, "(&o@as)", &path, &interfaces);
        relevant = g_str_has_prefix(path != NULL ? path : "", "/org/bluez/");
        g_variant_unref(interfaces);
    }
    if (relevant) schedule_auto_refresh(service);
}

static gboolean ofono_service_available(EvlinkService *service) {
    if (service->bluez.system_bus == NULL) return FALSE;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(service->bluez.system_bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", "org.ofono"),
        G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE, 1500, NULL, &error);
    if (reply == NULL) {
        g_clear_error(&error);
        return FALSE;
    }
    gboolean owner = FALSE;
    g_variant_get(reply, "(b)", &owner);
    g_variant_unref(reply);
    return owner;
}

static char *auto_call_device_path(EvlinkService *service) {
    if (service->bluez.system_bus == NULL) return NULL;
    GPtrArray *saved = NULL;
    if (!ev_database_list_devices(&service->database, &saved, NULL)) return NULL;
    GPtrArray *phones = g_ptr_array_new();
    for (guint index = 0; index < saved->len; index++) {
        EvDevice *device = g_ptr_array_index(saved, index);
        if (!device->is_mock && (g_str_equal(device->platform, "iphone") ||
            g_str_equal(device->platform, "android")) && g_variant_is_object_path(device->id))
            g_ptr_array_add(phones, device->id);
    }
    char *connected = NULL;
    if (phones->len > 0) {
        GError *error = NULL;
        GVariant *devices = ev_bluez_list_nearby_devices(&service->bluez, &error);
        g_clear_error(&error);
        if (devices != NULL) {
            GVariantIter iterator;
            const char *path = NULL;
            const char *name = NULL;
            gboolean is_paired = FALSE;
            gboolean is_connected = FALSE;
            g_variant_iter_init(&iterator, devices);
            while (g_variant_iter_next(&iterator, "(&o&sbb)", &path, &name, &is_paired, &is_connected)) {
                if (!is_paired || !is_connected) continue;
                for (guint i = 0; i < phones->len; i++) {
                    const char *id = g_ptr_array_index(phones, i);
                    if (bluez_paths_same_device(id, path)) {
                        connected = g_strdup(id);
                        break;
                    }
                }
                if (connected != NULL) break;
            }
            g_variant_unref(devices);
        }
    }
    g_ptr_array_unref(phones);
    g_ptr_array_unref(saved);
    return connected;
}

static void auto_select_call_device(EvlinkService *service) {
    if (service->calls == NULL) return;
    if (!ofono_service_available(service)) {
        if (service->call_device != NULL) {
            ev_call_manager_select_device(service->calls, NULL, NULL);
            g_clear_pointer(&service->call_device, g_free);
        }
        return;
    }
    char *choice = auto_call_device_path(service);
    if (g_strcmp0(choice, service->call_device) == 0 &&
        (!choice || ev_call_manager_get_modem_path(service->calls))) {
        g_free(choice);
        return;
    }
    GError *error = NULL;
    if (choice != NULL && ev_call_manager_select_device(service->calls, choice, &error)) {
        g_free(service->call_device);
        service->call_device = g_strdup(choice);
    } else if (choice == NULL && service->call_device != NULL) {
        ev_call_manager_select_device(service->calls, NULL, NULL);
        g_clear_pointer(&service->call_device, g_free);
    }
    g_clear_error(&error);
    g_free(choice);
}

static void auto_connect_clear_retry(EvlinkService *service) {
    service->auto_connect_retry_delay = 0;
    service->auto_connect_next_at = 0;
    service->auto_connect_rapid_drops = 0;
    service->auto_connect_ios_dial_used = FALSE;
}

static void auto_connect_apply_drop_backoff(EvlinkService *service) {
    service->auto_connect_rapid_drops = MIN(service->auto_connect_rapid_drops + 1u, 6u);
    guint delay = 5u;
    for (guint index = 1; index < service->auto_connect_rapid_drops; index++)
        delay = MIN(delay * 2u, 30u);
    service->auto_connect_retry_delay = delay;
    service->auto_connect_next_at = g_get_monotonic_time() + (gint64)delay * G_USEC_PER_SEC;
}

static void auto_connect_note_state(EvlinkService *service, const char *connected_path) {
    gint64 now = g_get_monotonic_time();
    if (connected_path != NULL) {
        if (service->auto_connect_connected_path == NULL ||
            !bluez_paths_same_device(service->auto_connect_connected_path, connected_path)) {
            g_free(service->auto_connect_connected_path);
            service->auto_connect_connected_path = g_strdup(connected_path);
            service->auto_connect_connected_since = now;
            return;
        }
        if (service->auto_connect_connected_since != 0 &&
            now - service->auto_connect_connected_since >= AUTO_CONNECT_STABLE_USEC &&
            (service->auto_connect_retry_delay != 0 || service->auto_connect_next_at != 0 ||
             service->auto_connect_rapid_drops != 0 || service->auto_connect_ios_dial_used))
            auto_connect_clear_retry(service);
        return;
    }
    if (service->auto_connect_connected_path == NULL) return;
    gint64 since = service->auto_connect_connected_since;
    gboolean rapid = since == 0 || now - since < AUTO_CONNECT_RAPID_DROP_USEC;
    g_clear_pointer(&service->auto_connect_connected_path, g_free);
    service->auto_connect_connected_since = 0;
    if (rapid) {
        auto_connect_apply_drop_backoff(service);
        g_debug("Bluetooth phone disconnected quickly (%u rapid drops); backing off %u s",
            service->auto_connect_rapid_drops, service->auto_connect_retry_delay);
    } else {
        auto_connect_clear_retry(service);
    }
}

static char *auto_connect_target(EvlinkService *service, gboolean *target_is_ios) {
    if (target_is_ios != NULL) *target_is_ios = FALSE;
    if (service->bluez.system_bus == NULL) return NULL;
    GPtrArray *saved = NULL;
    GError *error = NULL;
    if (!ev_database_list_devices(&service->database, &saved, &error)) {
        g_clear_error(&error);
        return NULL;
    }
    const char *preferred = NULL;
    if (service->notification_target != NULL &&
        g_str_has_prefix(service->notification_target, "ios:"))
        preferred = strchr(service->notification_target, ':') + 1;
    if (preferred == NULL && service->call_device != NULL) preferred = service->call_device;
    GPtrArray *phones = g_ptr_array_new();
    for (guint index = 0; index < saved->len; index++) {
        EvDevice *device = g_ptr_array_index(saved, index);
        if (!device->is_mock && (g_str_equal(device->platform, "iphone") ||
            g_str_equal(device->platform, "android")) && g_variant_is_object_path(device->id))
            g_ptr_array_add(phones, device);
    }
    GPtrArray *candidates = g_ptr_array_new();
    char *connected = NULL;
    gboolean connected_is_preferred = FALSE;
    if (phones->len > 0) {
        GVariant *devices = ev_bluez_list_nearby_devices(&service->bluez, &error);
        g_clear_error(&error);
        if (devices != NULL) {
            GVariantIter iterator;
            const char *path = NULL;
            const char *name = NULL;
            gboolean is_paired = FALSE;
            gboolean is_connected = FALSE;
            g_variant_iter_init(&iterator, devices);
            while (g_variant_iter_next(&iterator, "(&o&sbb)", &path, &name, &is_paired, &is_connected)) {
                if (!is_paired) continue;
                EvDevice *match = NULL;
                for (guint i = 0; i < phones->len; i++) {
                    EvDevice *device = g_ptr_array_index(phones, i);
                    if (bluez_paths_same_device(device->id, path)) {
                        match = device;
                        break;
                    }
                }
                if (match == NULL) continue;
                if (is_connected) {
                    gboolean match_preferred = preferred != NULL &&
                        bluez_paths_same_device(match->id, preferred);
                    if (connected == NULL || (match_preferred && !connected_is_preferred)) {
                        g_free(connected);
                        connected = g_strdup(match->id);
                        connected_is_preferred = match_preferred;
                    }
                } else if (service->auto_connect_suppressed_path == NULL ||
                           !bluez_paths_same_device(service->auto_connect_suppressed_path, match->id)) {
                    if (g_str_equal(match->platform, "iphone") &&
                        service->auto_connect_ios_dial_used)
                        continue;
                    gboolean duplicate = FALSE;
                    for (guint c = 0; c < candidates->len; c++) {
                        EvDevice *existing = g_ptr_array_index(candidates, c);
                        if (bluez_paths_same_device(existing->id, match->id)) {
                            duplicate = TRUE;
                            break;
                        }
                    }
                    if (!duplicate) g_ptr_array_add(candidates, match);
                }
            }
            g_variant_unref(devices);
        }
    }
    auto_connect_note_state(service, connected);
    g_clear_pointer(&connected, g_free);
    EvDevice *chosen_device = NULL;
    if (candidates->len > 0) {
        chosen_device = g_ptr_array_index(candidates, 0);
        if (preferred != NULL) {
            for (guint i = 0; i < candidates->len; i++) {
                EvDevice *candidate = g_ptr_array_index(candidates, i);
                if (bluez_paths_same_device(candidate->id, preferred)) {
                    chosen_device = candidate;
                    break;
                }
            }
        }
    }
    char *chosen = chosen_device != NULL ? g_strdup(chosen_device->id) : NULL;
    if (chosen_device != NULL && target_is_ios != NULL)
        *target_is_ios = g_str_equal(chosen_device->platform, "iphone");
    g_ptr_array_unref(candidates);
    g_ptr_array_unref(phones);
    g_ptr_array_unref(saved);
    return chosen;
}

static void auto_connect_worker(GTask *task, gpointer source_object, gpointer task_data,
                                GCancellable *cancellable) {
    EvBluez bluez = {.system_bus = G_DBUS_CONNECTION(source_object), .cancellable = cancellable};
    GError *error = NULL;
    if (!ev_bluez_set_connected(&bluez, task_data, TRUE, &error)) {
        g_task_return_error(task, error);
    } else {
        g_task_return_boolean(task, TRUE);
    }
}

static void auto_connect_done(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    (void)source_object;
    EvlinkService *service = user_data;
    GError *error = NULL;
    gboolean connected = g_task_propagate_boolean(G_TASK(result), &error);
    g_autofree char *path = g_steal_pointer(&service->auto_connect_path);
    service->auto_connect_busy = FALSE;
    g_clear_object(&service->auto_connect_cancel);
    if (service->stopping) {
        g_clear_error(&error);
        return;
    }
    if (connected) {
        /* A successful Connect call is not a stable link yet; keep the
         * backoff and dial budget until the connection has survived. */
        g_clear_error(&error);
        schedule_auto_refresh(service);
        return;
    }
    gboolean cancelled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    if (!cancelled && error != NULL)
        g_debug("Automatic Bluetooth reconnect to %s failed: %s",
                path != NULL ? path : "phone", error->message);
    g_clear_error(&error);
    if (service->resume_reconnect_source != 0) {
        service->auto_connect_next_at = 0;
        return;
    }
    if (cancelled) {
        service->auto_connect_next_at = g_get_monotonic_time() + 800 * G_TIME_SPAN_MILLISECOND;
        return;
    }
    guint delay = service->auto_connect_retry_delay == 0
        ? 5u : MIN(service->auto_connect_retry_delay * 2u, 30u);
    service->auto_connect_retry_delay = delay;
    service->auto_connect_next_at = g_get_monotonic_time() + (gint64)delay * G_USEC_PER_SEC;
}

static void auto_connect_phone(EvlinkService *service) {
    if (service->stopping || service->bluez.system_bus == NULL) return;
    gboolean target_is_ios = FALSE;
    g_autofree char *target = auto_connect_target(service, &target_is_ios);
    if (service->auto_connect_busy || target == NULL) return;
    if (service->auto_connect_next_at > g_get_monotonic_time()) return;
    if (target_is_ios) service->auto_connect_ios_dial_used = TRUE;
    GDBusConnection *bus = g_object_ref(service->bluez.system_bus);
    GCancellable *cancel = g_cancellable_new();
    service->auto_connect_busy = TRUE;
    service->auto_connect_path = g_strdup(target);
    service->auto_connect_cancel = cancel;
    GTask *task = g_task_new(bus, cancel, auto_connect_done, service);
    g_task_set_task_data(task, g_strdup(target), g_free);
    g_task_run_in_thread(task, auto_connect_worker);
    g_object_unref(task);
    g_object_unref(bus);
}

static gboolean resume_reconnect_cb(gpointer data) {
    EvlinkService *service = data;
    service->resume_reconnect_source = 0;
    auto_refresh(service);
    return G_SOURCE_REMOVE;
}

static void auto_connect_after_resume(EvlinkService *service) {
    if (service == NULL || service->stopping) return;
    auto_connect_clear_retry(service);
    g_clear_pointer(&service->auto_connect_connected_path, g_free);
    service->auto_connect_connected_since = 0;
    g_clear_pointer(&service->auto_connect_suppressed_path, g_free);
    if (service->auto_connect_busy && service->auto_connect_cancel != NULL)
        g_cancellable_cancel(service->auto_connect_cancel);
    if (service->resume_reconnect_source == 0)
        service->resume_reconnect_source = g_timeout_add(1200, resume_reconnect_cb, service);
}

static void logind_prepare_for_sleep(GDBusConnection *connection, const char *sender,
    const char *object_path, const char *interface_name, const char *signal_name,
    GVariant *parameters, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)signal_name;
    gboolean sleeping = TRUE;
    if (parameters != NULL && g_variant_is_of_type(parameters, G_VARIANT_TYPE("(b)")))
        g_variant_get(parameters, "(b)", &sleeping);
    if (!sleeping) auto_connect_after_resume(user_data);
}

static void auto_refresh(EvlinkService *service) {
    auto_select_and_enable_notifications(service);
    auto_select_call_device(service);
    auto_connect_phone(service);
}

static gboolean auto_refresh_cb(gpointer data) {
    EvlinkService *service = data;
    gint64 now_real = g_get_real_time();
    if (service->last_auto_refresh_real != 0 &&
        now_real - service->last_auto_refresh_real > 15 * G_USEC_PER_SEC)
        auto_connect_after_resume(service);
    service->last_auto_refresh_real = now_real;
    auto_refresh(service);
    return G_SOURCE_CONTINUE;
}

typedef struct {
    EvlinkService *service;
    char *requested_serial;
} AndroidPollRequest;

static void android_poll_request_free(gpointer data) {
    AndroidPollRequest *request = data;
    if (request == NULL) return;
    g_free(request->requested_serial);
    g_free(request);
}

typedef struct {
    GVariant *devices;
    char *default_serial;
    GPtrArray *notifications;
    char *error_message;
} AndroidPollResult;

static void android_poll_result_free(gpointer data) {
    AndroidPollResult *result = data;
    if (result == NULL) return;
    g_clear_pointer(&result->devices, g_variant_unref);
    g_free(result->default_serial);
    if (result->notifications != NULL) g_ptr_array_unref(result->notifications);
    g_free(result->error_message);
    g_free(result);
}

static void android_poll_worker(GTask *task, gpointer source_object, gpointer task_data,
                                GCancellable *cancellable) {
    (void)source_object;
    (void)cancellable;
    AndroidPollRequest *request = task_data;
    AndroidPollResult *result = g_new0(AndroidPollResult, 1);
    GError *error = NULL;
    GVariant *devices = ev_android_list_adb_devices(&error);
    if (devices == NULL) {
        result->error_message = g_strdup(error != NULL ? error->message : "ADB device listing failed");
        g_clear_error(&error);
        g_task_return_pointer(task, result, android_poll_result_free);
        return;
    }
    result->devices = devices;
    gboolean requested_connected = request->requested_serial == NULL;
    GVariantIter iterator;
    const char *serial = NULL;
    const char *state = NULL;
    g_variant_iter_init(&iterator, devices);
    while (g_variant_iter_next(&iterator, "(&s&s)", &serial, &state)) {
        if (!g_str_equal(state, "device")) continue;
        if (result->default_serial == NULL) result->default_serial = g_strdup(serial);
        if (request->requested_serial != NULL && g_str_equal(serial, request->requested_serial))
            requested_connected = TRUE;
    }
    if (request->requested_serial != NULL) {
        if (!requested_connected) {
            result->error_message = g_strdup_printf(
                "Android device %s is not connected or not authorized for ADB", request->requested_serial);
        } else {
            result->notifications = ev_android_list_notifications(request->requested_serial, &error);
            if (result->notifications == NULL)
                result->error_message = g_strdup(error != NULL ? error->message : "ADB notification query failed");
            g_clear_error(&error);
        }
    }
    g_task_return_pointer(task, result, android_poll_result_free);
}

static const char *android_target_serial(const EvlinkService *service) {
    static const char prefix[] = "android:";
    if (service->notification_target == NULL || !g_str_has_prefix(service->notification_target, prefix))
        return NULL;
    return service->notification_target + sizeof(prefix) - 1;
}

static void clear_android_store(EvlinkService *service, const char *serial) {
    if (service->notification_store == NULL || serial == NULL) return;
    GHashTable *keep_none = g_hash_table_new(g_str_hash, g_str_equal);
    ev_notification_store_prune(service->notification_store, EV_NOTIFICATION_SOURCE_ANDROID_ADB,
                                serial, keep_none);
    g_hash_table_unref(keep_none);
}

static void apply_android_notifications(EvlinkService *service, const char *serial,
                                        GPtrArray *notifications) {
    if (service->notification_store == NULL) return;
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint index = 0; index < notifications->len; index++) {
        EvAndroidNotification *notification = g_ptr_array_index(notifications, index);
        g_hash_table_add(seen, g_strdup(notification->key));
        if (g_hash_table_contains(service->android_suppressed, notification->key)) continue;
        EvPhoneNotification event = {
            .source = EV_NOTIFICATION_SOURCE_ANDROID_ADB,
            .event = EV_NOTIFICATION_ADDED,
            .device_id = serial,
            .remote_id = notification->key,
            .app_identifier = notification->package,
            .app_name = notification->app_name,
            .title = notification->title,
            .subtitle = notification->subtitle,
            .body = notification->text,
            .date = "",
            /* dumpsys exposes labels but ADB has no reliable background
             * action invocation; only local dismiss is offered. */
            .positive_action_label = NULL,
            .negative_action_label = NULL
        };
        if (ev_notification_store_apply(service->notification_store, &event) &&
            service->android_verified_serial && !notification->ongoing)
            alert_phone(service,&event);
    }
    GHashTableIter iterator;
    gpointer key = NULL;
    GPtrArray *stale_flags = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iterator, service->android_suppressed);
    while (g_hash_table_iter_next(&iterator, &key, NULL)) {
        if (!g_hash_table_contains(seen, key)) g_ptr_array_add(stale_flags, g_strdup(key));
    }
    for (guint index = 0; index < stale_flags->len; index++)
        g_hash_table_remove(service->android_suppressed, g_ptr_array_index(stale_flags, index));
    g_ptr_array_unref(stale_flags);
    ev_notification_store_prune(service->notification_store, EV_NOTIFICATION_SOURCE_ANDROID_ADB,
                                serial, seen);
    g_hash_table_unref(seen);
}

static void android_poll_complete(GObject *source, GAsyncResult *result, gpointer user_data) {
    (void)source;
    EvlinkService *service = user_data;
    GTask *task = G_TASK(result);
    AndroidPollRequest *request = g_task_get_task_data(task);
    GError *error = NULL;
    AndroidPollResult *poll = g_task_propagate_pointer(task, &error);
    service->android_poll_busy = FALSE;
    if (poll == NULL) {
        g_clear_error(&error);
        return;
    }
    if (service->stopping) {
        android_poll_result_free(poll);
        return;
    }
    gboolean serial_changed = g_strcmp0(service->android_default_serial, poll->default_serial) != 0;
    g_free(service->android_default_serial);
    service->android_default_serial = g_strdup(poll->default_serial);
    if (poll->error_message != NULL) {
        g_free(service->android_last_error);
        service->android_last_error = g_strdup(poll->error_message);
    } else {
        g_clear_pointer(&service->android_last_error, g_free);
    }
    const char *current_serial = android_target_serial(service);
    gboolean same_target = service->notifications_enabled && request->requested_serial != NULL &&
        current_serial != NULL && g_str_equal(request->requested_serial, current_serial);
    if (same_target) {
        if (poll->notifications != NULL) {
            apply_android_notifications(service, current_serial, poll->notifications);
            g_free(service->android_verified_serial);
            service->android_verified_serial = g_strdup(current_serial);
        } else {
            g_clear_pointer(&service->android_verified_serial, g_free);
            clear_android_store(service, current_serial);
        }
        GError *status_error = NULL;
        char *status = sync_notification_target(service, &status_error);
        if (status != NULL) {
            set_notification_status(service, status);
            g_free(status);
        } else {
            char *message = g_strdup_printf("Notifications are waiting: %.180s",
                status_error != NULL ? status_error->message : "phone unavailable");
            set_notification_status(service, message);
            g_free(message);
        }
        g_clear_error(&status_error);
    } else if (serial_changed) {
        auto_refresh(service);
    }
    android_poll_result_free(poll);
}

static gboolean android_poll_tick(gpointer data) {
    EvlinkService *service = data;
    if (service->stopping) return G_SOURCE_REMOVE;
    if (!service->notifications_enabled || service->android_poll_busy) return G_SOURCE_CONTINUE;
    const char *serial = android_target_serial(service);
    AndroidPollRequest *request = g_new0(AndroidPollRequest, 1);
    request->service = service;
    request->requested_serial = g_strdup(serial);
    GTask *task = g_task_new(NULL, service->shutdown, android_poll_complete, service);
    g_task_set_task_data(task, request, android_poll_request_free);
    service->android_poll_busy = TRUE;
    g_task_run_in_thread(task, android_poll_worker);
    g_object_unref(task);
    return G_SOURCE_CONTINUE;
}

static void obex_request_free(gpointer data) {
    ObexRequest *request = data;
    g_object_unref(request->invocation);
    g_free(request->device_path);
    g_free(request->folder);
    g_free(request->recipient);
    g_free(request->body);
    g_free(request->since);
    g_free(request->message_path);
    g_free(request);
}

static void obex_job_finished(EvlinkService *service) {
    g_mutex_lock(&service->obex_lock);
    if (service->active_obex_jobs > 0) service->active_obex_jobs--;
    g_cond_broadcast(&service->obex_cond);
    g_mutex_unlock(&service->obex_lock);
}

static char *device_address_for_path(const char *device_path, GCancellable *cancellable, GError **error) {
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, cancellable, error);
    if (bus == NULL) return NULL;
    EvBluez bluez = {.system_bus = bus, .cancellable = cancellable};
    g_autofree char *live_path = ev_bluez_resolve_device_path(&bluez, device_path);
    g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.bluez", live_path,
        "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", "org.bluez.Device1"),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 5000, cancellable, error);
    g_object_unref(bus);
    if (!reply) return NULL;
    g_autoptr(GVariant) properties = g_variant_get_child_value(reply, 0);
    gboolean paired = FALSE;
    const char *address = NULL;
    if (!g_variant_lookup(properties, "Paired", "b", &paired) || !paired ||
        !g_variant_lookup(properties, "Address", "&s", &address)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Bluetooth pairing required");
        return NULL;
    }
    return g_strdup(address);
}

static GVariant *strings_variant(const GPtrArray *strings) {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("as"));
    if (strings != NULL) {
        for (guint index = 0; index < strings->len; index++)
            g_variant_builder_add(&builder, "s", nonnull_string(g_ptr_array_index((GPtrArray *)strings, index)));
    }
    return g_variant_builder_end(&builder);
}

static void obex_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable) {
    (void)source_object;
    ObexRequest *request = task_data;
    GError *error = NULL;
    char *address = device_address_for_path(request->device_path, cancellable, &error);
    if (address == NULL) {
        g_task_return_error(task, error);
        obex_job_finished(request->service);
        return;
    }
    // Only one OBEX job runs at a time. Message paths belong to this session.
    EvObexClient *client = g_hash_table_lookup(request->service->clients, request->device_path);
    if (!client) {
        client = ev_obex_client_new(address, &error);
        if (client) g_hash_table_insert(request->service->clients, g_strdup(request->device_path), client);
    }
    g_free(address);
    if (client == NULL) {
        g_task_return_error(task, error);
        obex_job_finished(request->service);
        return;
    }
    GVariant *result = NULL;
    if (request->operation == OBEX_GET_CONTACTS) {
        sqlite3 *db=request->service->database.handle;
        sqlite3_stmt *st=NULL;
        g_autofree char *version=ev_obex_phonebook_version(client,cancellable);
        if (version && g_str_equal(g_dbus_method_invocation_get_method_name(request->invocation),"SyncContacts") &&
            sqlite3_prepare_v2(db,"SELECT 1 FROM phonebook_sync WHERE device_id=? AND revision=?",-1,&st,NULL)==SQLITE_OK) {
            sqlite3_bind_text(st,1,request->device_path,-1,SQLITE_STATIC);
            sqlite3_bind_text(st,2,version,-1,SQLITE_STATIC);
            gboolean same=sqlite3_step(st)==SQLITE_ROW;
            sqlite3_finalize(st);
            if (same) {
                GVariant *empty=g_variant_new_array(G_VARIANT_TYPE("(ssssasas)"),NULL,0);
                g_task_return_pointer(task,g_variant_ref_sink(g_variant_new("(@a(ssssasas))",empty)),(GDestroyNotify)g_variant_unref);
                obex_job_finished(request->service);
                return;
            }
        }
        GPtrArray *contacts = ev_obex_pull_contacts(client, TRUE, 30000, cancellable, &error);
        if (contacts != NULL) {
            GError *storage_error = NULL;
            if (!ev_database_replace_contacts(&request->service->database, request->device_path,
                                               contacts, &storage_error)) {
                g_warning("Could not store synchronized contact metadata: %s", storage_error->message);
                g_clear_error(&storage_error);
            } else if (sqlite3_prepare_v2(db,"INSERT OR REPLACE INTO phonebook_sync VALUES(?,?)",-1,&st,NULL)==SQLITE_OK) {
                sqlite3_bind_text(st,1,request->device_path,-1,SQLITE_STATIC);
                sqlite3_bind_text(st,2,version,-1,SQLITE_STATIC);
                sqlite3_step(st);
                sqlite3_finalize(st);
            }
            GVariantBuilder builder;
            g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ssssasas)"));
            for (guint index = 0; index < contacts->len; index++) {
                const EvObexContact *contact = g_ptr_array_index(contacts, index);
                g_variant_builder_add(&builder, "(ssss@as@as)", nonnull_string(contact->uid),
                    nonnull_string(contact->display_name), nonnull_string(contact->family_name),
                    nonnull_string(contact->given_name), strings_variant(contact->phone_numbers),
                    strings_variant(contact->email_addresses));
            }
            result = g_variant_ref_sink(g_variant_new("(@a(ssssasas))", g_variant_builder_end(&builder)));
            g_ptr_array_unref(contacts);
        }
    } else if (request->operation == OBEX_LIST_MESSAGES) {
        g_autofree char *since = NULL;
        if (g_str_equal(g_dbus_method_invocation_get_method_name(request->invocation), "SyncMessages")) {
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(request->service->database.handle,
                    "SELECT timestamp FROM messages WHERE device_id=? AND folder='/telecom/msg/'||? "
                    "AND length(timestamp)=15 ORDER BY timestamp DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                sqlite3_bind_text(st, 1, request->device_path, -1, SQLITE_STATIC);
                sqlite3_bind_text(st, 2, request->folder, -1, SQLITE_STATIC);
                if (sqlite3_step(st)==SQLITE_ROW) since = g_strdup((const char *)sqlite3_column_text(st,0));
            }
            sqlite3_finalize(st);
        }
        request->since=g_strdup(since);
        GPtrArray *messages = ev_obex_list_messages(client, request->folder, since, 200, 30000, cancellable, &error);
        if (messages != NULL) {
            if (since != NULL) {
                guint hydrated = 0U;
                for (guint index = 0U; index < messages->len && hydrated < 5U &&
                     !g_cancellable_is_cancelled(cancellable); index++) {
                    EvObexMessage *message = g_ptr_array_index(messages, index);
                    if (message->body != NULL || message->id == NULL || *message->id != '/') continue;
                    GError *body_error = NULL;
                    EvObexMessage *full = ev_obex_get_message(client, message->id, 15000, cancellable, &body_error);
                    if (full != NULL) {
                        if (full->body != NULL) {
                            g_free(message->body);
                            message->body = g_steal_pointer(&full->body);
                        }
                        ev_obex_message_free(full);
                        hydrated++;
                    } else g_clear_error(&body_error);
                }
            }
            GError *storage_error = NULL;
            if (!ev_database_store_messages(&request->service->database, request->device_path,
                                             messages, &storage_error)) {
                g_warning("Could not store synchronized message metadata: %s", storage_error->message);
                g_clear_error(&storage_error);
            }
            GVariantBuilder builder;
            g_variant_builder_init(&builder, G_VARIANT_TYPE("a(sssssssssssbb)"));
            for (guint index = 0; index < messages->len; index++) {
                const EvObexMessage *message = g_ptr_array_index(messages, index);
                g_variant_builder_add(&builder, "(sssssssssssbb)", nonnull_string(message->id),
                    nonnull_string(message->folder), nonnull_string(message->subject),
                    nonnull_string(message->timestamp), nonnull_string(message->sender),
                    nonnull_string(message->sender_address), nonnull_string(message->recipient),
                    nonnull_string(message->recipient_address), nonnull_string(message->type),
                    nonnull_string(message->status), nonnull_string(message->body), message->read, message->sent);
            }
            result = g_variant_ref_sink(g_variant_new("(@a(sssssssssssbb))", g_variant_builder_end(&builder)));
            g_ptr_array_unref(messages);
        }
    } else if (request->operation == OBEX_GET_MESSAGE) {
        EvObexMessage *message = ev_obex_get_message(client, request->message_path, 30000,
            cancellable, &error);
        if (message != NULL) {
            GError *storage_error = NULL;
            if (!ev_database_store_message(&request->service->database, request->device_path,
                                            message, &storage_error)) {
                g_warning("Could not store an observed phone message: %s", storage_error->message);
                g_clear_error(&storage_error);
            }
            result = g_variant_ref_sink(g_variant_new("(sssssssssssbb)", nonnull_string(message->id),
                nonnull_string(message->folder), nonnull_string(message->subject), nonnull_string(message->timestamp),
                nonnull_string(message->sender), nonnull_string(message->sender_address),
                nonnull_string(message->recipient), nonnull_string(message->recipient_address),
                nonnull_string(message->type), nonnull_string(message->status), nonnull_string(message->body),
                message->read, message->sent));
            ev_obex_message_free(message);
        }
    } else {
        g_autoptr(GDateTime) submitted=g_date_time_new_now_utc();
        gboolean accepted=ev_obex_send_message(client, request->recipient, request->body, 30000, cancellable, &error);
        if (accepted || g_error_matches(error,EV_OBEX_ERROR,EV_OBEX_ERROR_OUTCOME_UNKNOWN)) {
            if (accepted) result = g_variant_ref_sink(g_variant_new("()"));
            EvObexMessage message = {0};
            char *uuid = g_uuid_string_random();
            message.id = g_strdup_printf("local:%s", uuid);
            g_free(uuid);
            message.folder = g_strdup("outbox");
            message.timestamp = g_date_time_format_iso8601(submitted);
            message.recipient_address = g_strdup(request->recipient);
            message.type = g_strdup("SMS_GSM");
            message.status = g_strdup(accepted?"accepted by phone":"unconfirmed");
            message.body = g_strdup(request->body);
            message.read = TRUE;
            message.sent = TRUE;
            GError *storage_error = NULL;
            if (!ev_database_store_message(&request->service->database, request->device_path,
                                            &message, &storage_error)) {
                g_warning("Could not store sent message metadata: %s", storage_error->message);
                g_clear_error(&storage_error);
            } else request->unconfirmed_stored=!accepted;
            g_free(message.id); g_free(message.folder); g_free(message.timestamp);
            g_free(message.recipient_address); g_free(message.type); g_free(message.status); g_free(message.body);
        }
    }
    if (error && !g_error_matches(error, EV_OBEX_ERROR, EV_OBEX_ERROR_INVALID_ARGUMENT))
        g_hash_table_remove(request->service->clients, request->device_path);
    obex_job_finished(request->service);
    if (error != NULL) g_task_return_error(task, error);
    else g_task_return_pointer(task, result, (GDestroyNotify)g_variant_unref);
}

static void obex_complete(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    (void)source_object;
    GTask *task = G_TASK(result);
    ObexRequest *request = g_task_get_task_data(task);
    GError *error = NULL;
    GVariant *reply = g_task_propagate_pointer(task, &error);
    if (g_error_matches(error, EV_OBEX_ERROR, EV_OBEX_ERROR_OUTCOME_UNKNOWN)) {
        g_dbus_method_invocation_return_dbus_error(request->invocation,
            request->unconfirmed_stored?"org.evlink.Error.SendUnknownStored":"org.evlink.Error.SendUnknown",
            "Send outcome unknown. Check the phone before sending again.");
        g_clear_error(&error);
    } else if (reply == NULL) return_error(request->invocation, error);
    else {
        if (request->since && request->service->notifications_enabled && g_str_equal(request->folder,"inbox")) {
            g_autoptr(GVariant) list=g_variant_get_child_value(reply,0);
            for (gsize i=0;i<g_variant_n_children(list);i++) {
                g_autoptr(GVariant) row=g_variant_get_child_value(list,i);
                const char *stamp,*number,*name,*subject,*type;
                g_variant_get_child(row,3,"&s",&stamp);
                g_variant_get_child(row,4,"&s",&name);
                g_variant_get_child(row,5,"&s",&number);
                g_variant_get_child(row,2,"&s",&subject);
                g_variant_get_child(row,8,"&s",&type);
                const char *body;
                g_variant_get_child(row,10,"&s",&body);
                if (strcmp(stamp,request->since)>0 && !g_ascii_strncasecmp(type,"sms",3) && *number) {
                    alert_sms(request->service,request->device_path,number,name,*body?body:subject,stamp);
                    break;
                }
            }
        }
        g_dbus_method_invocation_return_value(request->invocation, reply);
        g_variant_unref(reply);
    }
    (void)user_data;
}

static gboolean saved_phone(EvlinkService *service, const char *path) {
    g_autoptr(GPtrArray) devices = NULL;
    if (!ev_database_list_devices(&service->database, &devices, NULL)) return FALSE;
    for (guint i = 0; i < devices->len; i++) {
        EvDevice *d = g_ptr_array_index(devices, i);
        if (!d->is_mock && g_str_equal(d->id, path)) return TRUE;
    }
    return FALSE;
}

static gboolean obex_busy(EvlinkService *service, GDBusMethodInvocation *invocation) {
    g_mutex_lock(&service->obex_lock);
    gboolean busy = service->active_obex_jobs != 0;
    g_mutex_unlock(&service->obex_lock);
    if (busy) g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_BUSY,
        "A phone transfer is in progress. Wait for it to finish.");
    return busy;
}

static void start_obex_operation(EvlinkService *service, GDBusMethodInvocation *invocation, ObexOperation operation,
                                 const char *device_path, const char *folder,
                                 const char *recipient, const char *body, const char *message_path) {
    if (!saved_phone(service, device_path)) {
        g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                              "Select a saved phone first");
        return;
    }
    if (obex_busy(service, invocation)) return;
    ObexRequest *request = g_new0(ObexRequest, 1);
    request->invocation = g_object_ref(invocation);
    request->service = service;
    request->operation = operation;
    request->device_path = g_strdup(device_path);
    request->folder = g_strdup(folder);
    request->recipient = g_strdup(recipient);
    request->body = g_strdup(body);
    request->message_path = g_strdup(message_path);
    GTask *task = g_task_new(NULL, service->shutdown, obex_complete, NULL);
    g_task_set_check_cancellable(task, FALSE);
    g_task_set_task_data(task, request, obex_request_free);
    g_mutex_lock(&service->obex_lock);
    service->active_obex_jobs++;
    g_mutex_unlock(&service->obex_lock);
    g_task_run_in_thread(task, obex_worker);
    g_object_unref(task);
}

static void call_operation_finished(EvCallManager *manager, const gchar *created_call_path,
                                    const GError *error, gpointer user_data) {
    (void)manager;
    CallRequest *request = user_data;
    if (error != NULL) {
        g_dbus_method_invocation_return_dbus_error(request->invocation, "org.evlink.Error.Call", error->message);
    } else if (created_call_path != NULL) {
        g_dbus_method_invocation_return_value(request->invocation, g_variant_new("(o)", created_call_path));
    } else {
        g_dbus_method_invocation_return_value(request->invocation, NULL);
    }
    g_object_unref(request->invocation);
    g_free(request);
}

static char *sanitize_call_text(const char *value, gsize limit) {
    if (value == NULL || *value == '\0') return g_strdup("");
    char *valid = g_utf8_make_valid(value, -1);
    GString *clean = g_string_sized_new(MIN(strlen(valid), limit));
    for (const char *cursor = valid; *cursor != '\0';) {
        gunichar character = g_utf8_get_char(cursor);
        cursor = g_utf8_next_char(cursor);
        if (g_unichar_iscntrl(character)) {
            if (character == '\n' || character == '\r' || character == '\t') character = ' ';
            else continue;
        }
        gchar encoded_buffer[8];
        gint encoded = g_unichar_to_utf8(character, encoded_buffer);
        if (encoded <= 0 || clean->len + (gsize)encoded > limit) break;
        g_string_append_len(clean, encoded_buffer, encoded);
    }
    g_free(valid);
    return g_string_free(clean, FALSE);
}

static const char *call_event_name(EvCallEvent event) {
    switch (event) {
        case EV_CALL_EVENT_AVAILABLE: return "available";
        case EV_CALL_EVENT_UNAVAILABLE: return "unavailable";
        case EV_CALL_EVENT_ADDED: return "added";
        case EV_CALL_EVENT_UPDATED: return "updated";
        case EV_CALL_EVENT_REMOVED: return "removed";
        case EV_CALL_EVENT_CONNECTING: return "connecting";
    }
    return "unknown";
}

static void call_event(EvCallManager *manager, EvCallEvent event, const EvCall *call,
                       const gchar *message, gpointer user_data) {
    (void)manager;
    EvlinkService *service = user_data;
    if (service->connection == NULL) return;
    alert_call(service);
    char *path = sanitize_call_text(call != NULL ? call->path : NULL, 256);
    char *number = sanitize_call_text(call != NULL ? call->number : NULL, 128);
    char *name = sanitize_call_text(call != NULL ? call->name : NULL, 128);
    char *state = sanitize_call_text(call != NULL ? call->state : NULL, 32);
    char *detail = sanitize_call_text(message, 256);
    g_dbus_connection_emit_signal(service->connection, NULL, EVLINK_OBJECT_PATH, EVLINK_INTERFACE,
        "CallChanged", g_variant_new("(ssssss)", call_event_name(event), path, number, name, state, detail),
        NULL);
    g_free(path);
    g_free(number);
    g_free(name);
    g_free(state);
    g_free(detail);
}

static void pair_job_free(gpointer data) {
    PairJob *job = data;
    if (job->thread != NULL) g_thread_join(job->thread);
    g_cond_clear(&job->confirmation_cond);
    g_free(job->device_path);
    g_free(job->platform);
    g_free(job->status);
    g_free(job->device_id);
    g_free(job->message);
    g_free(job);
}

static gboolean pair_confirmation_requested(const char *device_path, guint32 passkey,
                                             gpointer user_data, GError **error) {
    PairJob *job = user_data;
    EvlinkService *service = job->service;
    g_mutex_lock(&service->pair_lock);
    if (!g_str_equal(device_path, job->device_path)) {
        g_mutex_unlock(&service->pair_lock);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "Bluetooth confirmation was requested for another device");
        return FALSE;
    }
    job->confirmation_pending = TRUE;
    job->confirmation_answered = FALSE;
    job->confirmation_accepted = FALSE;
    job->confirmation_passkey = passkey;
    g_free(job->status);
    job->status = g_strdup("confirming");
    g_free(job->message);
    job->message = g_strdup_printf("Compare code %06u on this computer and your phone. Confirm only if both codes match.", passkey);
    gint64 deadline = g_get_monotonic_time() + 45000000;
    while (!job->confirmation_answered && g_get_monotonic_time() < deadline)
        if (!g_cond_wait_until(&job->confirmation_cond, &service->pair_lock, deadline)) break;
    gboolean accepted = job->confirmation_answered && job->confirmation_accepted;
    gboolean answered = job->confirmation_answered;
    job->confirmation_pending = FALSE;
    g_free(job->status);
    job->status = g_strdup("pairing");
    g_free(job->message);
    job->message = g_strdup(accepted ? "Code confirmed; finishing the Bluetooth connection." : "Passkey comparison was declined or timed out.");
    g_mutex_unlock(&service->pair_lock);
    if (!accepted)
        g_set_error_literal(error, G_IO_ERROR,
            answered ? G_IO_ERROR_PERMISSION_DENIED : G_IO_ERROR_TIMED_OUT,
            "Passkey comparison was not approved on this computer");
    return accepted;
}

static gpointer pair_worker(gpointer data) {
    PairJob *job = data;
    EvlinkService *service = job->service;
    GError *error = NULL;
    char *name = NULL;
    char *device_id = NULL;
    gboolean automatic = g_str_equal(job->platform, "auto");
    const char *platform = automatic ? ev_bluez_detect_platform(&service->bluez, job->device_path) : job->platform;
    if (!platform) platform = "android";
    gboolean bluetooth_paired = ev_bluez_pair_with_confirmation(&service->bluez, job->device_path,
        platform, &name, pair_confirmation_requested, job, &error);
    gboolean paired = bluetooth_paired;
    if (paired) {
        device_id = g_strdup(job->device_path);
        if (automatic) {
            const char *resolved = ev_bluez_detect_platform(&service->bluez, device_id);
            if (resolved) platform = resolved;
        }
        paired = ev_database_store_device(&service->database, device_id, name, platform, &error);
    }
    g_free(name);
    g_mutex_lock(&service->pair_lock);
    g_free(job->status);
    g_free(job->device_id);
    g_free(job->message);
    if (paired) {
        job->status = g_strdup("done");
        job->device_id = device_id;
        job->message = g_strdup("");
    } else {
        g_free(device_id);
        job->status = g_strdup("error");
        job->device_id = g_strdup("");
        job->message = g_strdup(error != NULL ? error->message : "Phone pairing failed");
    }
    if (g_strcmp0(service->pairing_device_path, job->device_path) == 0) {
        g_clear_pointer(&service->pairing_device_path, g_free);
        if (!bluetooth_paired) {
            g_free(service->pairing_failed_path);
            service->pairing_failed_path = g_strdup(job->device_path);
        } else if (g_strcmp0(service->pairing_failed_path, job->device_path) == 0) {
            g_clear_pointer(&service->pairing_failed_path, g_free);
        }
    }
    g_clear_error(&error);
    g_mutex_unlock(&service->pair_lock);
    return NULL;
}

static const char extra_methods[] =
    "<method name='SetNotificationTarget'><arg type='s'/><arg type='s' direction='out'/></method>"
    "<method name='GetNotificationTarget'><arg type='s' direction='out'/></method>"
    "<method name='GetNotificationStatus'><arg name='status' type='s' direction='out'/><arg name='target' type='s' direction='out'/><arg name='source' type='s' direction='out'/><arg name='enabled' type='b' direction='out'/></method>"
    "<method name='GetMirroringPlatformStatus'><arg name='platform' type='s' direction='in'/><arg name='state' type='s' direction='out'/><arg name='pin' type='s' direction='out'/><arg name='message' type='s' direction='out'/></method>"
    "<method name='StopMirroringPlatform'><arg name='platform' type='s' direction='in'/></method>"
    "<method name='SelectCallDevice'><arg type='s'/></method>"
    "<method name='GetCallDevice'><arg type='s' direction='out'/></method>"
    "<method name='GetActiveNotifications'><arg name='notifications' type='a(sssssssssssss)' direction='out'/></method>"
    "<method name='NotificationAction'><arg name='id' type='s' direction='in'/><arg name='action' type='s' direction='in'/></method>"
    "<method name='DismissNotification'><arg name='id' type='s' direction='in'/></method>"
    "<method name='ClearNotifications'></method>"
    "<method name='GetPendingOpen'><arg name='kind' type='s' direction='out'/><arg name='device_id' type='s' direction='out'/><arg name='target_id' type='s' direction='out'/><arg name='notification_id' type='s' direction='out'/></method>"
    "<signal name='NotificationChanged'></signal>"
    "<signal name='OpenTarget'><arg name='kind' type='s'/><arg name='device_id' type='s'/><arg name='target_id' type='s'/><arg name='notification_id' type='s'/></signal>"
    "<signal name='DeviceRemoved'><arg type='s'/></signal>";

static const char introspection_xml_start[] =
    "<node><interface name='org.evlink.Daemon1'>"
    "<method name='GetStatus'><arg name='device_count' type='u' direction='out'/></method>"
    "<method name='ListDevices'><arg name='devices' type='a(sssib)' direction='out'/></method>"
    "<method name='AddMockDevice'><arg name='id' type='s' direction='out'/></method>"
    "<method name='RemoveDevice'><arg name='id' type='s' direction='in'/><arg name='removed' type='b' direction='out'/></method>"
    "<method name='GetBluetoothAdapters'><arg name='adapters' type='a(osbb)' direction='out'/></method>"
    "<method name='ListNearbyDevices'><arg name='devices' type='a(osbb)' direction='out'/></method>"
    "<method name='SetBluetoothPower'><arg name='adapter_path' type='o' direction='in'/><arg name='powered' type='b' direction='in'/></method>"
    "<method name='SetDiscovery'><arg name='adapter_path' type='o' direction='in'/><arg name='enabled' type='b' direction='in'/></method>"
    "<method name='SetDeviceConnected'><arg name='device_path' type='o' direction='in'/><arg name='connected' type='b' direction='in'/></method>"
    "<method name='BeginPairing'><arg name='device_path' type='o' direction='in'/><arg name='platform' type='s' direction='in'/><arg name='job_id' type='u' direction='out'/></method>"
    "<method name='ConfirmPairing'><arg name='job_id' type='u' direction='in'/><arg name='accepted' type='b' direction='in'/></method>"
    "<method name='GetPairingStatus'><arg name='job_id' type='u' direction='in'/><arg name='status' type='s' direction='out'/><arg name='device_id' type='s' direction='out'/><arg name='message' type='s' direction='out'/></method>"
    "<method name='GetMirroringStatus'><arg name='state' type='s' direction='out'/><arg name='platform' type='s' direction='out'/><arg name='pin' type='s' direction='out'/><arg name='message' type='s' direction='out'/></method>"
    "<method name='ListAndroidDevices'><arg name='devices' type='a(ss)' direction='out'/></method>"
    "<method name='GetCalls'><arg name='available' type='b' direction='out'/><arg name='calls' type='a(ssss)' direction='out'/></method>"
    "<method name='Dial'><arg name='device' type='s'/><arg name='number' type='s' direction='in'/><arg name='call_path' type='o' direction='out'/></method>"
    "<method name='Answer'><arg name='device' type='s'/><arg name='call_path' type='o' direction='in'/></method>"
    "<method name='Hangup'><arg name='device' type='s'/><arg name='call_path' type='o' direction='in'/></method>";

static const char introspection_xml_end[] =
    "<method name='SyncContacts'><arg name='device_path' type='o' direction='in'/><arg name='contacts' type='a(ssssasas)' direction='out'/></method>"
    "<method name='GetContacts'><arg name='device_path' type='o' direction='in'/><arg name='contacts' type='a(ssssasas)' direction='out'/></method>"
    "<method name='SyncMessages'><arg name='device_path' type='o' direction='in'/><arg name='folder' type='s' direction='in'/><arg name='messages' type='a(sssssssssssbb)' direction='out'/></method>"
    "<method name='ListMessages'><arg name='device_path' type='o' direction='in'/><arg name='folder' type='s' direction='in'/><arg name='messages' type='a(sssssssssssbb)' direction='out'/></method>"
    "<method name='GetMessage'><arg name='device_path' type='o' direction='in'/><arg name='message_path' type='o' direction='in'/><arg name='id' type='s' direction='out'/><arg name='folder' type='s' direction='out'/><arg name='subject' type='s' direction='out'/><arg name='timestamp' type='s' direction='out'/><arg name='sender' type='s' direction='out'/><arg name='sender_address' type='s' direction='out'/><arg name='recipient' type='s' direction='out'/><arg name='recipient_address' type='s' direction='out'/><arg name='type' type='s' direction='out'/><arg name='status' type='s' direction='out'/><arg name='body' type='s' direction='out'/><arg name='read' type='b' direction='out'/><arg name='sent' type='b' direction='out'/></method>"
    "<method name='SendMessage'><arg name='device_path' type='o' direction='in'/><arg name='recipient' type='s' direction='in'/><arg name='body' type='s' direction='in'/></method>"
    "<method name='SetNotificationsEnabled'><arg name='enabled' type='b' direction='in'/><arg name='status' type='s' direction='out'/></method>"
    "<method name='GetNotificationsEnabled'><arg name='enabled' type='b' direction='out'/></method>"
    "<signal name='CallChanged'><arg name='event' type='s'/><arg name='call_path' type='s'/><arg name='number' type='s'/><arg name='name' type='s'/><arg name='state' type='s'/><arg name='message' type='s'/></signal>"
    "<method name='StartMirroring'><arg name='platform' type='s' direction='in'/><arg name='device_id' type='s' direction='in'/><arg name='hls' type='b' direction='in'/><arg name='pin' type='s' direction='out'/></method>"
    "<method name='StartAndroidMirroring'><arg name='device_id' type='s' direction='in'/><arg name='max_size' type='u' direction='in'/><arg name='bitrate_mbps' type='u' direction='in'/><arg name='max_fps' type='u' direction='in'/><arg name='fullscreen' type='b' direction='in'/><arg name='audio' type='b'/><arg name='control' type='b'/><arg name='clipboard' type='b'/></method>"
    "<method name='StopMirroring'></method>"
    "</interface></node>";

static void return_error(GDBusMethodInvocation *invocation, GError *error) {
    g_dbus_method_invocation_return_gerror(invocation, error);
    g_error_free(error);
}

static void adb_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source; (void)data; (void)cancel;
    GError *error = NULL;
    GVariant *devices = ev_android_list_adb_devices(&error);
    if (!devices) g_task_return_error(task, error);
    else g_task_return_pointer(task, g_variant_ref_sink(devices), (GDestroyNotify)g_variant_unref);
}

static void adb_complete(GObject *source, GAsyncResult *result, gpointer data) {
    (void)data;
    GError *error = NULL;
    g_autoptr(GVariant) devices = g_task_propagate_pointer(G_TASK(result), &error);
    if (!devices) return_error(G_DBUS_METHOD_INVOCATION(source), error);
    else g_dbus_method_invocation_return_value(G_DBUS_METHOD_INVOCATION(source), g_variant_new("(@a(ss))", devices));
}

static GVariant *active_notifications_variant(EvlinkService *service) {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(sssssssssssss)"));
    if (service->notification_store != NULL) {
        GPtrArray *list = ev_notification_store_list(service->notification_store);
        for (guint index = 0; index < list->len; index++) {
            const EvStoredNotification *record = g_ptr_array_index(list, index);
            g_variant_builder_add(&builder, "(sssssssssssss)",
                nonnull_string(record->id),
                ev_notification_source_name(record->source),
                nonnull_string(record->device_id),
                nonnull_string(record->remote_id),
                nonnull_string(record->app_identifier),
                nonnull_string(record->app_name),
                nonnull_string(record->title),
                nonnull_string(record->subtitle),
                nonnull_string(record->body),
                nonnull_string(record->date),
                nonnull_string(record->positive_action_label),
                nonnull_string(record->negative_action_label),
                nonnull_string(record->received_at));
        }
        g_ptr_array_unref(list);
    }
    return g_variant_ref_sink(g_variant_builder_end(&builder));
}

static void suppress_active_android_notifications(EvlinkService *service) {
    if (service->notification_store == NULL || service->android_suppressed == NULL) return;
    GPtrArray *list = ev_notification_store_list(service->notification_store);
    for (guint index = 0; index < list->len; index++) {
        const EvStoredNotification *record = g_ptr_array_index(list, index);
        if (record->source == EV_NOTIFICATION_SOURCE_ANDROID_ADB && record->remote_id != NULL &&
            *record->remote_id != '\0')
            g_hash_table_add(service->android_suppressed, g_strdup(record->remote_id));
    }
    g_ptr_array_unref(list);
}

typedef struct {
    GDBusMethodInvocation *invocation;
    char *device_path;
    gboolean connected;
} ConnectJob;

static void connect_job_free(ConnectJob *job) {
    if (job == NULL) return;
    g_object_unref(job->invocation);
    g_free(job->device_path);
    g_free(job);
}

static void connect_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable) {
    EvBluez bluez = {.system_bus = G_DBUS_CONNECTION(source_object), .cancellable = cancellable};
    ConnectJob *job = task_data;
    GError *error = NULL;
    if (!ev_bluez_set_connected(&bluez, job->device_path, job->connected, &error)) {
        g_task_return_error(task, error);
    } else {
        g_task_return_boolean(task, TRUE);
    }
}

static void connect_ready(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    (void)source_object;
    GTask *task = G_TASK(result);
    ConnectJob *job = user_data;
    GError *error = NULL;
    if (!g_task_propagate_boolean(task, &error)) {
        return_error(job->invocation, error);
    } else {
        g_dbus_method_invocation_return_value(job->invocation, NULL);
    }
}

static void list_devices_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    GPtrArray *devices = data;
    if (source) {
        EvBluez bluez = {.system_bus = G_DBUS_CONNECTION(source), .cancellable = cancel};
        ev_bluez_refresh_devices(&bluez, devices);
    }
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(sssib)"));
    for (guint i = 0; i < devices->len; i++) {
        const EvDevice *device = g_ptr_array_index(devices, i);
        int battery = source || device->is_mock ? device->battery_percent : -1;
        g_variant_builder_add(&builder, "(sssib)", device->id, device->name, device->platform,
                              battery, device->connected);
    }
    GVariant *reply = g_variant_new("(@a(sssib))", g_variant_builder_end(&builder));
    g_task_return_pointer(task, g_variant_ref_sink(reply), (GDestroyNotify)g_variant_unref);
}

static void list_devices_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    g_autoptr(GDBusMethodInvocation) invocation = data;
    GError *error = NULL;
    g_autoptr(GVariant) reply = g_task_propagate_pointer(G_TASK(result), &error);
    if (reply) g_dbus_method_invocation_return_value(invocation, reply);
    else return_error(invocation, error);
}

static void handle_method_call(GDBusConnection *connection, const char *sender, const char *object_path,
                               const char *interface_name, const char *method_name, GVariant *parameters,
                               GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection;
    (void)sender;
    (void)object_path;
    (void)interface_name;
    EvlinkService *service = user_data;
    GError *error = NULL;
    if (g_str_equal(method_name, "GetStatus")) {
        guint count = 0;
        if (!ev_database_count_devices(&service->database, &count, &error)) {
            return_error(invocation, error);
            return;
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", count));
        return;
    }
    if (g_str_equal(method_name, "ListDevices")) {
        GPtrArray *devices = NULL;
        if (!ev_database_list_devices(&service->database, &devices, &error)) {
            return_error(invocation, error);
            return;
        }
        GTask *task = g_task_new(service->bluez.system_bus, service->shutdown, list_devices_ready,
                                 g_object_ref(invocation));
        g_task_set_task_data(task, devices, (GDestroyNotify)g_ptr_array_unref);
        g_task_run_in_thread(task, list_devices_worker);
        g_object_unref(task);
        return;
    }
    if (g_str_equal(method_name, "AddMockDevice")) {
        char *id = NULL;
        if (!ev_database_add_mock_device(&service->database, &id, &error)) {
            return_error(invocation, error);
            return;
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", id));
        g_free(id);
        return;
    }
    if (g_str_equal(method_name, "RemoveDevice")) {
        const char *id = NULL;
        gboolean removed = FALSE;
        g_variant_get(parameters, "(&s)", &id);
        if (obex_busy(service, invocation)) return;
        if (!ev_database_remove_device(&service->database, id, &removed, &error)) {
            return_error(invocation, error);
            return;
        }
        if (removed) {
            g_hash_table_remove(service->clients, id);
            notification_device_removed(service, id);
            if (g_strcmp0(service->call_device, id) == 0) {
                ev_call_manager_select_device(service->calls, NULL, NULL);
                g_clear_pointer(&service->call_device, g_free);
            }
            g_dbus_connection_emit_signal(service->connection, NULL, EVLINK_OBJECT_PATH,
                EVLINK_INTERFACE, "DeviceRemoved", g_variant_new("(s)", id), NULL);
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", removed));
        return;
    }
    if (g_str_equal(method_name, "GetBluetoothAdapters")) {
        GVariant *adapters = ev_bluez_list_adapters(&service->bluez, &error);
        if (adapters == NULL) {
            return_error(invocation, error);
            return;
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(@a(osbb))", adapters));
        return;
    }
    if (g_str_equal(method_name, "ListNearbyDevices")) {
        GVariant *devices = ev_bluez_list_nearby_devices(&service->bluez, &error);
        if (devices == NULL) {
            return_error(invocation, error);
            return;
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(@a(osbb))", devices));
        return;
    }
    if (g_str_equal(method_name, "SetBluetoothPower") || g_str_equal(method_name, "SetDiscovery")) {
        const char *adapter_path = NULL;
        gboolean enabled = FALSE;
        g_variant_get(parameters, "(&ob)", &adapter_path, &enabled);
        gboolean success = g_str_equal(method_name, "SetBluetoothPower")
            ? ev_bluez_set_powered(&service->bluez, adapter_path, enabled, &error)
            : ev_bluez_set_discovery(&service->bluez, adapter_path, enabled, &error);
        if (!success) {
            return_error(invocation, error);
            return;
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "SetDeviceConnected")) {
        if (service->bluez.system_bus == NULL) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                                                  "Bluetooth system bus is unavailable");
            return;
        }
        const char *device_path = NULL;
        gboolean connected = FALSE;
        g_variant_get(parameters, "(&ob)", &device_path, &connected);
        if (!g_str_has_prefix(device_path, "/org/bluez/") || !saved_phone(service, device_path)) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                                  "Select a saved Bluetooth phone");
            return;
        }
        if (!connected) {
            g_free(service->auto_connect_suppressed_path);
            service->auto_connect_suppressed_path = g_strdup(device_path);
            if (service->auto_connect_connected_path != NULL &&
                bluez_paths_same_device(service->auto_connect_connected_path, device_path)) {
                g_clear_pointer(&service->auto_connect_connected_path, g_free);
                service->auto_connect_connected_since = 0;
            }
            auto_connect_clear_retry(service);
            if (service->auto_connect_busy && service->auto_connect_cancel != NULL &&
                service->auto_connect_path != NULL &&
                bluez_paths_same_device(service->auto_connect_path, device_path))
                g_cancellable_cancel(service->auto_connect_cancel);
            schedule_auto_refresh(service);
        } else {
            if (service->auto_connect_suppressed_path != NULL &&
                bluez_paths_same_device(service->auto_connect_suppressed_path, device_path))
                g_clear_pointer(&service->auto_connect_suppressed_path, g_free);
            auto_connect_clear_retry(service);
            schedule_auto_refresh(service);
        }
        ConnectJob *job = g_new0(ConnectJob, 1);
        job->invocation = g_object_ref(invocation);
        job->device_path = g_strdup(device_path);
        job->connected = connected;
        GTask *task = g_task_new(service->bluez.system_bus, service->shutdown, connect_ready, job);
        g_task_set_task_data(task, job, (GDestroyNotify)connect_job_free);
        g_task_run_in_thread(task, connect_worker);
        g_object_unref(task);
        return;
    }
    if (g_str_equal(method_name, "BeginPairing")) {
        const char *device_path = NULL;
        const char *platform = NULL;
        if (service->bluez.system_bus == NULL) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                                                  "Bluetooth system bus is unavailable");
            return;
        }
        g_variant_get(parameters, "(&o&s)", &device_path, &platform);
        if (!g_str_equal(platform, "auto") && !g_str_equal(platform, "iphone") && !g_str_equal(platform, "android")) {
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                                                  "Phone platform must be auto, iphone or android");
            return;
        }
        if (g_hash_table_size(service->pair_jobs) >= 128u) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                                                  "Too many pairing jobs in this session");
            return;
        }
        g_mutex_lock(&service->pair_lock);
        if (service->pairing_device_path != NULL) {
            g_mutex_unlock(&service->pair_lock);
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_BUSY,
                                                  "Another Bluetooth pairing is already active");
            return;
        }
        PairJob *job = g_new0(PairJob, 1);
        job->service = service;
        job->id = service->next_pair_job_id++;
        if (job->id == 0) job->id = service->next_pair_job_id++;
        job->device_path = g_strdup(device_path);
        job->platform = g_strdup(platform);
        job->status = g_strdup("pairing");
        job->device_id = g_strdup("");
        job->message = g_strdup("");
        g_cond_init(&job->confirmation_cond);
        g_free(service->pairing_failed_path);
        service->pairing_failed_path = NULL;
        service->pairing_device_path = g_strdup(device_path);
        g_hash_table_insert(service->pair_jobs, GUINT_TO_POINTER(job->id), job);
        job->thread = g_thread_new("evlink-pair", pair_worker, job);
        if (service->ancs_clients != NULL && service->notification_target != NULL &&
            g_str_has_prefix(service->notification_target, "ios:") &&
            g_str_equal(service->notification_target + strlen("ios:"), device_path))
            g_hash_table_remove(service->ancs_clients, device_path);
        g_mutex_unlock(&service->pair_lock);
        if (service->notification_target != NULL &&
            g_str_has_prefix(service->notification_target, "ios:") &&
            g_str_equal(service->notification_target + strlen("ios:"), device_path))
            stop_ancs_solicitation(service);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", job->id));
        return;
    }
    if (g_str_equal(method_name, "ConfirmPairing")) {
        guint job_id = 0;
        gboolean accepted = FALSE;
        g_variant_get(parameters, "(ub)", &job_id, &accepted);
        g_mutex_lock(&service->pair_lock);
        PairJob *job = g_hash_table_lookup(service->pair_jobs, GUINT_TO_POINTER(job_id));
        if (job == NULL || !job->confirmation_pending || job->confirmation_answered) {
            g_mutex_unlock(&service->pair_lock);
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                                  "No passkey confirmation is pending for pairing job %u", job_id);
            return;
        }
        job->confirmation_answered = TRUE;
        job->confirmation_accepted = accepted;
        g_cond_broadcast(&job->confirmation_cond);
        g_mutex_unlock(&service->pair_lock);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "GetPairingStatus")) {
        guint job_id = 0;
        g_variant_get(parameters, "(u)", &job_id);
        g_mutex_lock(&service->pair_lock);
        PairJob *job = g_hash_table_lookup(service->pair_jobs, GUINT_TO_POINTER(job_id));
        if (job == NULL) {
            g_mutex_unlock(&service->pair_lock);
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT,
                                                  "Pairing job %u was not found", job_id);
            return;
        }
        GVariant *result = g_variant_new("(sss)", job->status, job->device_id, job->message);
        g_mutex_unlock(&service->pair_lock);
        g_dbus_method_invocation_return_value(invocation, result);
        return;
    }
    if (g_str_equal(method_name, "GetMirroringStatus")) {
        char *state = NULL;
        char *platform = NULL;
        char *pin = NULL;
        char *message = NULL;
        ev_mirror_get_state(&service->mirror, &state, &platform, &pin, &message);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(ssss)", state, platform, pin, message));
        g_free(state);
        g_free(platform);
        g_free(pin);
        g_free(message);
        return;
    }
    if (g_str_equal(method_name, "GetMirroringPlatformStatus")) {
        const char *platform = NULL;
        g_variant_get(parameters, "(&s)", &platform);
        char *state = NULL;
        char *pin = NULL;
        char *message = NULL;
        if (!ev_mirror_get_platform_state(&service->mirror, platform, &state, &pin, &message)) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                                  "Platform must be iphone or android");
            return;
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(sss)", state, pin, message));
        g_free(state);
        g_free(pin);
        g_free(message);
        return;
    }
    if (g_str_equal(method_name, "StopMirroringPlatform")) {
        const char *platform = NULL;
        g_variant_get(parameters, "(&s)", &platform);
        if (!g_str_equal(platform, "iphone") && !g_str_equal(platform, "android")) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                                  "Platform must be iphone or android");
            return;
        }
        ev_mirror_stop_platform(&service->mirror, platform);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "GetNotificationStatus")) {
        const char *target = nonnull_string(service->notification_target);
        const char *source = "";
        if (g_str_has_prefix(target, "ios:")) source = "ios";
        else if (g_str_has_prefix(target, "android:")) source = "android";
        else if (g_str_has_prefix(target, "kde:")) source = "kde";
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(sssb)",
            nonnull_string(service->notification_status), target, source, service->notifications_enabled));
        return;
    }
    if (g_str_equal(method_name, "ListAndroidDevices")) {
        GTask *task = g_task_new(invocation, NULL, adb_complete, NULL);
        g_task_run_in_thread(task, adb_worker);
        g_object_unref(task);
        return;
    }
    if (g_str_equal(method_name, "SetNotificationTarget")) {
        const char *target;
        g_variant_get(parameters, "(&s)", &target);
        g_autofree char *status = set_notification_target(service, target, &error);
        if (!status) return_error(invocation, error);
        else g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", status));
        return;
    }
    if (g_str_equal(method_name, "GetNotificationTarget") || g_str_equal(method_name, "GetCallDevice")) {
        const char *target = g_str_equal(method_name, "GetCallDevice") ? service->call_device : service->notification_target;
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", nonnull_string(target)));
        return;
    }
    if (g_str_equal(method_name, "SelectCallDevice")) {
        const char *path;
        g_variant_get(parameters, "(&s)", &path);
        if (*path && !saved_phone(service, path)) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Choose a saved phone");
            return;
        }
        if (!ev_call_manager_select_device(service->calls, *path ? path : NULL, &error)) {
            ev_call_manager_select_device(service->calls, NULL, NULL);
            g_clear_pointer(&service->call_device, g_free);
            return_error(invocation, error);
            return;
        }
        g_free(service->call_device);
        service->call_device = g_strdup(path);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "GetCalls")) {
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ssss)"));
        gboolean available = service->calls != NULL && ev_call_manager_is_available(service->calls);
        if (service->calls != NULL) {
            GPtrArray *calls = ev_call_manager_list(service->calls);
            for (guint index = 0; index < calls->len; index++) {
                const EvCall *call = g_ptr_array_index(calls, index);
                char *path = sanitize_call_text(call->path, 256);
                char *number = sanitize_call_text(call->number, 128);
                char *name = sanitize_call_text(call->name, 128);
                char *state = sanitize_call_text(call->state, 32);
                g_variant_builder_add(&builder, "(ssss)", path, number, name, state);
                g_free(path);
                g_free(number);
                g_free(name);
                g_free(state);
            }
            g_ptr_array_unref(calls);
        }
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(b@a(ssss))", available, g_variant_builder_end(&builder)));
        return;
    }
    if (g_str_equal(method_name, "GetContacts") || g_str_equal(method_name,"SyncContacts")) {
        const char *device_path = NULL;
        g_variant_get(parameters, "(&o)", &device_path);
        start_obex_operation(service, invocation, OBEX_GET_CONTACTS, device_path, NULL, NULL, NULL, NULL);
        return;
    }
    if (g_str_equal(method_name, "ListMessages") || g_str_equal(method_name, "SyncMessages")) {
        const char *device_path = NULL;
        const char *folder = NULL;
        g_variant_get(parameters, "(&o&s)", &device_path, &folder);
        start_obex_operation(service, invocation, OBEX_LIST_MESSAGES, device_path, folder, NULL, NULL, NULL);
        return;
    }
    if (g_str_equal(method_name, "GetMessage")) {
        const char *device_path = NULL;
        const char *message_path = NULL;
        g_variant_get(parameters, "(&o&o)", &device_path, &message_path);
        start_obex_operation(service, invocation, OBEX_GET_MESSAGE, device_path, NULL, NULL, NULL, message_path);
        return;
    }
    if (g_str_equal(method_name, "SetNotificationsEnabled")) {
        gboolean enabled = FALSE;
        g_variant_get(parameters, "(b)", &enabled);
        char *status = enable_phone_notifications(service, enabled, &error);
        if (status == NULL) {
            if (enabled) {
                service->notifications_enabled = FALSE;
                stop_notification_sources(service, TRUE);
                g_clear_pointer(&service->notification_target, g_free);
            }
            return_error(invocation, error);
        }
        else {
            g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", status));
            g_free(status);
        }
        return;
    }
    if (g_str_equal(method_name, "GetNotificationsEnabled")) {
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(b)", service->notifications_enabled));
        return;
    }
    if (g_str_equal(method_name, "GetActiveNotifications")) {
        GVariant *notifications = active_notifications_variant(service);
        g_dbus_method_invocation_return_value(invocation,
            g_variant_new("(@a(sssssssssssss))", notifications));
        return;
    }
    if (g_str_equal(method_name, "NotificationAction")) {
        const char *id = NULL;
        const char *action_name = NULL;
        g_variant_get(parameters, "(&s&s)", &id, &action_name);
        EvNotificationAction action;
        if (g_str_equal(action_name, "positive")) action = EV_NOTIFICATION_ACTION_POSITIVE;
        else if (g_str_equal(action_name, "negative")) action = EV_NOTIFICATION_ACTION_NEGATIVE;
        else {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                                  "Notification action must be positive or negative");
            return;
        }
        EvStoredNotification *record = service->notification_store != NULL
            ? ev_notification_store_get(service->notification_store, id) : NULL;
        if (record == NULL) {
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
                                                  G_DBUS_ERROR_UNKNOWN_OBJECT,
                                                  "The notification is no longer active");
            return;
        }
        if (!service->notifications_enabled || record->source != EV_NOTIFICATION_SOURCE_IOS_ANCS ||
            service->notification_target == NULL ||
            !g_str_has_prefix(service->notification_target, "ios:") ||
            record->device_id == NULL || *record->device_id == '\0' ||
            !g_str_equal(service->notification_target + 4, record->device_id)) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR,
                G_IO_ERROR_NOT_SUPPORTED,
                "This notification does not support remote actions over its current connection");
            ev_stored_notification_free(record);
            return;
        }
        EvAncsClient *client = service->ancs_clients != NULL
            ? g_hash_table_lookup(service->ancs_clients, record->device_id) : NULL;
        guint64 parsed = record->remote_id != NULL ? g_ascii_strtoull(record->remote_id, NULL, 10) : 0;
        if (client == NULL || parsed > G_MAXUINT32) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR,
                G_IO_ERROR_NOT_CONNECTED,
                "The iPhone notification connection is not active");
            ev_stored_notification_free(record);
            return;
        }
        if (!ev_ancs_client_perform_action(client, (guint32)parsed, action, &error)) {
            return_error(invocation, error);
            ev_stored_notification_free(record);
            return;
        }
        ev_stored_notification_free(record);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "DismissNotification")) {
        const char *id = NULL;
        g_variant_get(parameters, "(&s)", &id);
        EvStoredNotification *record = service->notification_store != NULL
            ? ev_notification_store_get(service->notification_store, id) : NULL;
        if (record == NULL) {
            g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
                                                  G_DBUS_ERROR_UNKNOWN_OBJECT,
                                                  "The notification is no longer active");
            return;
        }
        if (record->source == EV_NOTIFICATION_SOURCE_ANDROID_ADB &&
            record->remote_id != NULL && *record->remote_id != '\0' &&
            service->android_suppressed != NULL)
            g_hash_table_add(service->android_suppressed, g_strdup(record->remote_id));
        (void)ev_notification_store_remove_id(service->notification_store, id);
        ev_stored_notification_free(record);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "ClearNotifications")) {
        suppress_active_android_notifications(service);
        if (service->notification_store != NULL)
            ev_notification_store_clear(service->notification_store);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "SendMessage")) {
        const char *device_path = NULL;
        const char *recipient = NULL;
        const char *body = NULL;
        g_variant_get(parameters, "(&o&s&s)", &device_path, &recipient, &body);
        start_obex_operation(service, invocation, OBEX_SEND_MESSAGE, device_path, NULL, recipient, body, NULL);
        return;
    }
    if (g_str_equal(method_name, "Dial") || g_str_equal(method_name, "Answer") || g_str_equal(method_name, "Hangup")) {
        const char *selected;
        g_variant_get_child(parameters, 0, "&s", &selected);
        const char *phone = *selected != '\0' ? selected : service->call_device;
        if (phone == NULL || !*phone || !saved_phone(service, phone)) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                "No saved phone is available for calls");
            return;
        }
        if (g_strcmp0(service->call_device, phone) != 0) {
            if (!ev_call_manager_select_device(service->calls, phone, &error)) {
                return_error(invocation, error);
                return;
            }
            g_free(service->call_device);
            service->call_device = g_strdup(phone);
        }
    }
    if (g_str_equal(method_name, "Dial")) {
        const char *number = NULL;
        g_variant_get_child(parameters, 1, "&s", &number);
        if (service->calls == NULL) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                                                  "oFono call control is unavailable");
            return;
        }
        CallRequest *request = g_new0(CallRequest, 1);
        request->invocation = g_object_ref(invocation);
        if (!ev_call_manager_dial_async(service->calls, number, NULL, call_operation_finished, request, &error)) {
            g_object_unref(request->invocation);
            g_free(request);
            return_error(invocation, error);
        }
        return;
    }
    if (g_str_equal(method_name, "Answer") || g_str_equal(method_name, "Hangup")) {
        const char *path = NULL;
        g_variant_get_child(parameters, 1, "&o", &path);
        if (service->calls == NULL) {
            g_dbus_method_invocation_return_error(invocation, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                                                  "oFono call control is unavailable");
            return;
        }
        CallRequest *request = g_new0(CallRequest, 1);
        request->invocation = g_object_ref(invocation);
        gboolean queued = g_str_equal(method_name, "Answer")
            ? ev_call_manager_answer_async(service->calls, path, NULL, call_operation_finished, request, &error)
            : ev_call_manager_hangup_async(service->calls, path, NULL, call_operation_finished, request, &error);
        if (!queued) {
            g_object_unref(request->invocation);
            g_free(request);
            return_error(invocation, error);
        }
        return;
    }
    if (g_str_equal(method_name, "StartMirroring")) {
        const char *platform = NULL;
        const char *device_id = NULL;
        gboolean hls = FALSE;
        g_variant_get(parameters, "(&s&sb)", &platform, &device_id, &hls);
        if (!ev_mirror_start(&service->mirror, platform, device_id, hls, &error)) {
            return_error(invocation, error);
            return;
        }
        char *state = NULL;
        char *active_platform = NULL;
        char *pin = NULL;
        char *message = NULL;
        ev_mirror_get_state(&service->mirror, &state, &active_platform, &pin, &message);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(s)", pin));
        g_free(state);
        g_free(active_platform);
        g_free(pin);
        g_free(message);
        return;
    }
    if (g_str_equal(method_name, "StartAndroidMirroring")) {
        const char *device_id = NULL;
        EvAndroidMirrorOptions options = {0};
        g_variant_get(parameters, "(&suuubbbb)", &device_id, &options.max_size, &options.bitrate_mbps,
                      &options.max_fps, &options.fullscreen, &options.audio, &options.control, &options.clipboard);
        if (!ev_mirror_start_android(&service->mirror, device_id, &options, &error)) {
            return_error(invocation, error);
            return;
        }
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    if (g_str_equal(method_name, "GetPendingOpen")) {
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(ssss)",
            nonnull_string(service->pending_open_kind),
            nonnull_string(service->pending_open_device),
            nonnull_string(service->pending_open_target),
            nonnull_string(service->pending_open_notification)));
        g_clear_pointer(&service->pending_open_kind, g_free);
        g_clear_pointer(&service->pending_open_device, g_free);
        g_clear_pointer(&service->pending_open_target, g_free);
        g_clear_pointer(&service->pending_open_notification, g_free);
        return;
    }
    if (g_str_equal(method_name, "StopMirroring")) {
        ev_mirror_stop(&service->mirror);
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                                          "Unknown EVlink method: %s", method_name);
}

static const GDBusInterfaceVTable interface_vtable = {
    .method_call = handle_method_call,
    .get_property = NULL,
    .set_property = NULL
};

void evlink_service_request_open(EvlinkService *service, const char *kind, const char *device_id,
                                 const char *target_id, const char *notification_id) {
    if (service == NULL || service->connection == NULL || service->stopping) return;
    const char *k = nonnull_string(kind);
    const char *d = nonnull_string(device_id);
    const char *t = nonnull_string(target_id);
    const char *n = nonnull_string(notification_id);
    if (service->app_running) {
        g_dbus_connection_emit_signal(service->connection, "org.evlink.App", EVLINK_OBJECT_PATH,
            EVLINK_INTERFACE, "OpenTarget", g_variant_new("(ssss)", k, d, t, n), NULL);
        return;
    }
    g_free(service->pending_open_kind);
    g_free(service->pending_open_device);
    g_free(service->pending_open_target);
    g_free(service->pending_open_notification);
    service->pending_open_kind = g_strdup(k);
    service->pending_open_device = g_strdup(d);
    service->pending_open_target = g_strdup(t);
    service->pending_open_notification = g_strdup(n);
    if (g_get_monotonic_time() < service->app_launch_until) return;
    g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
    g_autofree char *dir = exe != NULL ? g_path_get_dirname(exe) : NULL;
    g_autofree char *sibling = dir != NULL ? g_build_filename(dir, "evlink", NULL) : NULL;
    const char *bin = (sibling != NULL && g_file_test(sibling, G_FILE_TEST_IS_EXECUTABLE)) ? sibling : "evlink";
    const char *argv[] = { bin, NULL };
    if (g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL))
        service->app_launch_until = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
}

static void app_appeared(GDBusConnection *bus, const char *name, const char *owner, gpointer data) {
    (void)bus; (void)name; (void)owner;
    EvlinkService *service = data;
    service->app_running = TRUE;
    service->app_launch_until = 0;
    if (service->pending_open_kind) {
        evlink_service_request_open(service, service->pending_open_kind, service->pending_open_device,
                                    service->pending_open_target, service->pending_open_notification);
        g_clear_pointer(&service->pending_open_kind, g_free);
        g_clear_pointer(&service->pending_open_device, g_free);
        g_clear_pointer(&service->pending_open_target, g_free);
        g_clear_pointer(&service->pending_open_notification, g_free);
    }
}

static void app_vanished(GDBusConnection *bus, const char *name, gpointer data) {
    (void)bus; (void)name;
    EvlinkService *service = data;
    service->app_running = FALSE;
}

gboolean evlink_service_start(EvlinkService *service, GError **error) {
    g_return_val_if_fail(service != NULL, FALSE);
    g_mutex_init(&service->pair_lock);
    g_mutex_init(&service->obex_lock);
    g_cond_init(&service->obex_cond);
    service->obex_lock_initialized = TRUE;
    service->shutdown = g_cancellable_new();
    service->clients = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)ev_obex_client_free);
    service->pair_lock_initialized = TRUE;
    service->pair_jobs = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, pair_job_free);
    service->next_pair_job_id = 1;
    ev_mirror_init(&service->mirror);
    if (!ev_database_open(&service->database, error)) {
        evlink_service_stop(service);
        return FALSE;
    }
    service->calls = ev_call_manager_new(call_event, service, NULL);
    GError *calls_error = NULL;
    if (!ev_call_manager_open(service->calls, &calls_error)) {
        g_warning("Call integration unavailable: %s", calls_error->message);
        g_clear_error(&calls_error);
    }
    GError *bluez_error = NULL;
    if (!ev_bluez_open(&service->bluez, &bluez_error)) {
        g_warning("Bluetooth integration unavailable: %s", bluez_error->message);
        g_error_free(bluez_error);
    } else {
        GError *identity_error = NULL;
        if (!ev_bluez_prepare_macbook_identity(&service->bluez, &identity_error)) {
            g_debug("Bluetooth MacBook alias was not applied: %s",
                    identity_error != NULL ? identity_error->message : "adapter unavailable");
        }
        g_clear_error(&identity_error);
    }
    service->connection = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, error);
    if (service->connection == NULL) {
        evlink_service_stop(service);
        return FALSE;
    }
    service->app_watch = g_bus_watch_name_on_connection(service->connection, "org.evlink.App",
        G_BUS_NAME_WATCHER_FLAGS_NONE, app_appeared, app_vanished, service, NULL);
    GString *introspection_xml = g_string_new(introspection_xml_start);
    g_string_append(introspection_xml, extra_methods);
    g_string_append(introspection_xml, introspection_xml_end);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(introspection_xml->str, error);
    g_string_free(introspection_xml, TRUE);
    if (node == NULL) {
        evlink_service_stop(service);
        return FALSE;
    }
    service->registration_id = g_dbus_connection_register_object(service->connection, EVLINK_OBJECT_PATH,
                                                                  node->interfaces[0], &interface_vtable,
                                                                  service, NULL, error);
    g_dbus_node_info_unref(node);
    if (service->registration_id == 0) {
        evlink_service_stop(service);
        return FALSE;
    }
    GVariant *reply = g_dbus_connection_call_sync(service->connection, "org.freedesktop.DBus",
                                                   "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                                   "RequestName", g_variant_new("(su)", EVLINK_BUS_NAME, 4u),
                                                   G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, error);
    if (reply == NULL) {
        evlink_service_stop(service);
        return FALSE;
    }
    guint result = 0;
    g_variant_get(reply, "(u)", &result);
    g_variant_unref(reply);
    if (result != 1u && result != 4u) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "The EVlink D-Bus name is already owned");
        evlink_service_stop(service);
        return FALSE;
    }
    service->notification_store = ev_notification_store_new(notification_store_changed, service);
    service->android_suppressed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    service->android_poll_source = g_timeout_add(1500, android_poll_tick, service);
    char *wireplumber_path = NULL;
    GError *wireplumber_error = NULL;
    if (!ev_call_setup_install_wireplumber_conf(&wireplumber_path, &wireplumber_error)) {
        g_warning("Could not install WirePlumber call routing: %s", wireplumber_error->message);
        g_clear_error(&wireplumber_error);
    }
    g_free(wireplumber_path);
    load_notification_preferences(service);
    notification_subscriptions_ensure(service);
    if (service->bluez.system_bus != NULL) {
        service->logind_sleep_subscription = g_dbus_connection_signal_subscribe(
            service->bluez.system_bus, "org.freedesktop.login1", "org.freedesktop.login1.Manager",
            "PrepareForSleep", "/org/freedesktop/login1", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
            logind_prepare_for_sleep, service, NULL);
    }
    service->last_auto_refresh_real = g_get_real_time();
    auto_refresh(service);
    service->auto_refresh_source = g_timeout_add_seconds(5, auto_refresh_cb, service);
    return TRUE;
}

void evlink_service_stop(EvlinkService *service) {
    if (service == NULL) return;
    service->stopping = TRUE;
    if (service->app_watch) {
        g_bus_unwatch_name(service->app_watch);
        service->app_watch = 0;
    }
    alerts_clear();
    service->notifications_enabled = FALSE;
    if (service->auto_refresh_source != 0) {
        g_source_remove(service->auto_refresh_source);
        service->auto_refresh_source = 0;
    }
    if (service->resume_reconnect_source != 0) {
        g_source_remove(service->resume_reconnect_source);
        service->resume_reconnect_source = 0;
    }
    if (service->auto_connect_cancel != NULL)
        g_cancellable_cancel(service->auto_connect_cancel);
    if (service->logind_sleep_subscription != 0 && service->bluez.system_bus != NULL) {
        g_dbus_connection_signal_unsubscribe(service->bluez.system_bus,
                                             service->logind_sleep_subscription);
        service->logind_sleep_subscription = 0;
    }
    if (service->notification_bluez_subscription != 0 && service->bluez.system_bus != NULL) {
        g_dbus_connection_signal_unsubscribe(service->bluez.system_bus,
                                             service->notification_bluez_subscription);
        service->notification_bluez_subscription = 0;
    }
    if (service->notification_om_subscription != 0 && service->bluez.system_bus != NULL) {
        g_dbus_connection_signal_unsubscribe(service->bluez.system_bus,
                                             service->notification_om_subscription);
        service->notification_om_subscription = 0;
    }
    if (service->notification_om_removed_subscription != 0 && service->bluez.system_bus != NULL) {
        g_dbus_connection_signal_unsubscribe(service->bluez.system_bus,
                                             service->notification_om_removed_subscription);
        service->notification_om_removed_subscription = 0;
    }
    stop_notification_sources(service, TRUE);
    g_clear_pointer(&service->notification_status, g_free);
    g_clear_pointer(&service->notification_target, g_free);
    if (service->notification_retry_source != 0) {
        g_source_remove(service->notification_retry_source);
        service->notification_retry_source = 0;
    }
    if (service->android_poll_source != 0) {
        g_source_remove(service->android_poll_source);
        service->android_poll_source = 0;
    }
    if (service->shutdown != NULL) g_cancellable_cancel(service->shutdown);
    if (service->connection != NULL && service->registration_id != 0) {
        g_dbus_connection_unregister_object(service->connection, service->registration_id);
    }
    service->registration_id = 0;
    g_clear_object(&service->connection);
    if (service->pair_lock_initialized && service->pair_jobs != NULL) {
        g_mutex_lock(&service->pair_lock);
        GHashTableIter pair_iterator;
        gpointer pair_value = NULL;
        g_hash_table_iter_init(&pair_iterator, service->pair_jobs);
        while (g_hash_table_iter_next(&pair_iterator, NULL, &pair_value)) {
            PairJob *job = pair_value;
            if (job->confirmation_pending && !job->confirmation_answered) {
                job->confirmation_answered = TRUE;
                job->confirmation_accepted = FALSE;
                g_cond_broadcast(&job->confirmation_cond);
            }
        }
        g_mutex_unlock(&service->pair_lock);
    }
    if (service->pair_jobs != NULL) {
        GHashTableIter iterator;
        gpointer value = NULL;
        g_hash_table_iter_init(&iterator, service->pair_jobs);
        while (g_hash_table_iter_next(&iterator, NULL, &value)) {
            PairJob *job = value;
            if (job->thread != NULL) {
                g_thread_join(job->thread);
                job->thread = NULL;
            }
        }
        g_hash_table_unref(service->pair_jobs);
        service->pair_jobs = NULL;
    }
    if (service->obex_lock_initialized) {
        g_mutex_lock(&service->obex_lock);
        g_cancellable_cancel(service->shutdown);
        while (service->active_obex_jobs > 0) g_cond_wait(&service->obex_cond, &service->obex_lock);
        g_mutex_unlock(&service->obex_lock);
    }
    g_clear_object(&service->shutdown);
    g_clear_object(&service->auto_connect_cancel);
    g_clear_pointer(&service->auto_connect_path, g_free);
    g_clear_pointer(&service->auto_connect_suppressed_path, g_free);
    g_clear_pointer(&service->auto_connect_connected_path, g_free);
    service->auto_connect_connected_since = 0;
    service->auto_connect_busy = FALSE;
    service->auto_connect_retry_delay = 0;
    service->auto_connect_next_at = 0;
    service->auto_connect_rapid_drops = 0;
    service->auto_connect_ios_dial_used = FALSE;
    g_clear_pointer(&service->clients, g_hash_table_unref);
    g_clear_pointer(&service->call_device, g_free);
    g_clear_pointer(&service->pending_open_kind, g_free);
    g_clear_pointer(&service->pending_open_device, g_free);
    g_clear_pointer(&service->pending_open_target, g_free);
    g_clear_pointer(&service->pending_open_notification, g_free);
    ev_bluez_close(&service->bluez);
    ev_mirror_clear(&service->mirror);
    g_clear_object(&service->calls);
    if (service->kde_notifications != NULL) ev_kdeconnect_monitor_free(service->kde_notifications);
    service->kde_notifications = NULL;
    if (service->ancs_clients != NULL) g_hash_table_unref(service->ancs_clients);
    service->ancs_clients = NULL;
    if (service->notification_store != NULL) ev_notification_store_free(service->notification_store);
    service->notification_store = NULL;
    if (service->android_suppressed != NULL) g_hash_table_unref(service->android_suppressed);
    service->android_suppressed = NULL;
    g_clear_pointer(&service->android_default_serial, g_free);
    g_clear_pointer(&service->android_verified_serial, g_free);
    g_clear_pointer(&service->android_last_error, g_free);
    ev_database_close(&service->database);
    if (service->pair_lock_initialized) {
        g_mutex_clear(&service->pair_lock);
        service->pair_lock_initialized = FALSE;
    }
    g_clear_pointer(&service->pairing_device_path, g_free);
    g_clear_pointer(&service->pairing_failed_path, g_free);
    if (service->obex_lock_initialized) {
        g_cond_clear(&service->obex_cond);
        g_mutex_clear(&service->obex_lock);
        service->obex_lock_initialized = FALSE;
    }
}
