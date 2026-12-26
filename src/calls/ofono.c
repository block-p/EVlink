#include "evlink/calls.h"

#include <string.h>

#define OFONO_NAME "org.ofono"
#define OFONO_ROOT "/"
#define OFONO_MANAGER "org.ofono.Manager"
#define OFONO_CALL_MANAGER "org.ofono.VoiceCallManager"
#define OFONO_VOICE_CALL "org.ofono.VoiceCall"
#define OFONO_MODEM "org.ofono.Modem"

typedef enum {
    CALL_MODEM_IDLE,
    CALL_MODEM_WAIT_POWERED,
    CALL_MODEM_WAIT_ONLINE,
    CALL_MODEM_WAIT_INTERFACES,
    CALL_MODEM_LOADING_CALLS,
    CALL_MODEM_READY
} CallModemPhase;

struct _EvCallManager {
    GObject parent_instance;
    GDBusConnection *system_bus;
    gchar *modem_path;
    gchar *bluez_device_path;
    GHashTable *calls;
    guint manager_added_subscription;
    guint manager_removed_subscription;
    guint call_added_subscription;
    guint call_removed_subscription;
    guint call_property_subscription;
    guint modem_property_subscription;
    guint name_owner_subscription;
    guint activation_timeout_source;
    guint activation_retry_source;
    guint activation_generation;
    guint activation_retries;
    gboolean opened;
    gboolean available;
    gboolean modem_powered;
    gboolean modem_online;
    gboolean modem_has_call_manager;
    CallModemPhase activation_phase;
    GCancellable *activation_cancellable;
    EvCallEventFunc event_func;
    gpointer user_data;
    GDestroyNotify user_data_destroy;
};

struct _EvCallManagerClass {
    GObjectClass parent_class;
};

G_DEFINE_TYPE(EvCallManager, ev_call_manager, G_TYPE_OBJECT)

typedef struct {
    EvCallManager *manager;
    EvCallOperationFunc callback;
    gpointer user_data;
    gboolean expect_call_path;
} CallOperation;

typedef struct {
    EvCallManager *manager;
    guint generation;
    gchar *property;
} ActivationRequest;

static void emit_event(EvCallManager *manager, EvCallEvent event, const EvCall *call, const gchar *message) {
    if (manager->event_func != NULL) manager->event_func(manager, event, call, message, manager->user_data);
}

void ev_call_free(EvCall *call) {
    if (call == NULL) return;
    g_free(call->path);
    g_free(call->number);
    g_free(call->name);
    g_free(call->state);
    g_free(call);
}

static EvCall *call_copy(const EvCall *call) {
    EvCall *copy = g_new0(EvCall, 1);
    copy->path = g_strdup(call->path);
    copy->number = g_strdup(call->number);
    copy->name = g_strdup(call->name);
    copy->state = g_strdup(call->state);
    return copy;
}

static gchar *dict_get_string(GVariant *dict, const gchar *key) {
    GVariant *value = g_variant_lookup_value(dict, key, G_VARIANT_TYPE_STRING);
    if (value == NULL) return g_strdup("");
    gchar *result = g_variant_dup_string(value, NULL);
    g_variant_unref(value);
    return result;
}

static gboolean dict_get_boolean(GVariant *dict, const gchar *key) {
    GVariant *value = g_variant_lookup_value(dict, key, G_VARIANT_TYPE_BOOLEAN);
    if (value == NULL) return FALSE;
    gboolean result = g_variant_get_boolean(value);
    g_variant_unref(value);
    return result;
}

static void call_apply_properties(EvCall *call, GVariant *properties) {
    const gchar *keys[] = { "LineIdentification", "Name", "State" };
    gchar **fields[] = { &call->number, &call->name, &call->state };
    for (gsize index = 0; index < G_N_ELEMENTS(keys); index++) {
        gchar *value = dict_get_string(properties, keys[index]);
        if (*value != '\0') {
            g_free(*fields[index]);
            *fields[index] = value;
        } else {
            g_free(value);
        }
    }
}

static gboolean string_array_has(GVariant *value, const gchar *needle) {
    if (value == NULL || !g_variant_is_of_type(value, G_VARIANT_TYPE("as"))) return FALSE;
    GVariantIter iter;
    const gchar *item = NULL;
    g_variant_iter_init(&iter, value);
    while (g_variant_iter_next(&iter, "&s", &item)) {
        if (g_str_equal(item, needle)) return TRUE;
    }
    return FALSE;
}

static gboolean modem_supports_calls(GVariant *properties) {
    GVariant *interfaces = g_variant_lookup_value(properties, "Interfaces", G_VARIANT_TYPE("as"));
    gboolean supported = string_array_has(interfaces, OFONO_CALL_MANAGER);
    g_clear_pointer(&interfaces, g_variant_unref);
    return supported;
}

static gchar *bluez_path_to_address(const gchar *bluez_path) {
    if (bluez_path == NULL || !g_variant_is_object_path(bluez_path)) return NULL;
    const gchar *device_name = strrchr(bluez_path, '/');
    if (device_name == NULL || !g_str_has_prefix(bluez_path, "/org/bluez/hci")) return NULL;
    device_name++;
    if (strlen(device_name) != 21U || !g_str_has_prefix(device_name, "dev_")) return NULL;
    gchar *adapter_path = g_strndup(bluez_path, (gsize)(device_name - bluez_path - 1));
    const gchar *adapter_index = adapter_path + strlen("/org/bluez/hci");
    gboolean valid_adapter = *adapter_index != '\0';
    for (const gchar *cursor = adapter_index; *cursor != '\0'; cursor++)
        valid_adapter = valid_adapter && g_ascii_isdigit(*cursor);
    g_free(adapter_path);
    if (!valid_adapter) return NULL;

    gchar address[18];
    for (gsize octet = 0; octet < 6U; octet++) {
        gsize source = 4U + octet * 3U;
        if (!g_ascii_isxdigit(device_name[source]) || !g_ascii_isxdigit(device_name[source + 1U]))
            return NULL;
        address[octet * 3U] = g_ascii_toupper(device_name[source]);
        address[octet * 3U + 1U] = g_ascii_toupper(device_name[source + 1U]);
        if (octet != 5U) address[octet * 3U + 2U] = ':';
    }
    address[17] = '\0';
    for (gsize octet = 0; octet < 5U; octet++) {
        if (device_name[6U + octet * 3U] != '_') return NULL;
    }
    return g_strdup(address);
}

static gboolean modem_matches_device(GVariant *properties, const gchar *modem_path,
                                     const gchar *bluez_path, const gchar *address) {
    gchar *type = dict_get_string(properties, "Type");
    gchar *serial = dict_get_string(properties, "Serial");
    /* oFono's BlueZ HFP plugin names the modem "hfp" + the BlueZ device path
     * (oFono mounts it at "/hfp" + device path) and does not publish a Serial
     * property. Match that path, and keep the Serial match for other HFP modem
     * implementations. */
    gchar *expected_path = g_strdup_printf("/hfp%s", bluez_path);
    gboolean matches = g_str_equal(type, "hfp") &&
        (g_strcmp0(modem_path, expected_path) == 0 ||
         g_ascii_strcasecmp(serial, address) == 0);
    g_free(expected_path);
    g_free(type);
    g_free(serial);
    return matches;
}

static gchar *find_selected_modem(EvCallManager *manager, GVariant **selected_properties, GError **error) {
    if (selected_properties != NULL) *selected_properties = NULL;
    if (manager->bluez_device_path == NULL) return NULL;
    gchar *address = bluez_path_to_address(manager->bluez_device_path);
    if (address == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "The selected path is not a valid BlueZ device object path");
        return NULL;
    }
    GVariant *reply = g_dbus_connection_call_sync(manager->system_bus, OFONO_NAME, OFONO_ROOT,
        OFONO_MANAGER, "GetModems", NULL, G_VARIANT_TYPE("(a(oa{sv}))"),
        G_DBUS_CALL_FLAGS_NONE, 8000, NULL, error);
    if (reply == NULL) {
        g_free(address);
        return NULL;
    }
    GVariant *modems = NULL;
    g_variant_get(reply, "(@a(oa{sv}))", &modems);
    g_variant_unref(reply);
    GVariantIter iter;
    const gchar *path = NULL;
    GVariant *properties = NULL;
    gchar *selected = NULL;
    g_variant_iter_init(&iter, modems);
    while (g_variant_iter_next(&iter, "(&o@a{sv})", &path, &properties)) {
        if (modem_matches_device(properties, path, manager->bluez_device_path, address)) {
            selected = g_strdup(path);
            if (selected_properties != NULL) *selected_properties = g_variant_ref(properties);
        }
        g_variant_unref(properties);
        if (selected != NULL) break;
    }
    g_variant_unref(modems);
    g_free(address);
    if (selected == NULL)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                    "No oFono HFP modem matches Bluetooth device %s",
                    manager->bluez_device_path);
    return selected;
}

static void clear_call_cache(EvCallManager *manager, const gchar *reason) {
    GPtrArray *removed = g_ptr_array_new_with_free_func((GDestroyNotify)ev_call_free);
    GHashTableIter iter;
    gpointer value = NULL;
    g_hash_table_iter_init(&iter, manager->calls);
    while (g_hash_table_iter_next(&iter, NULL, &value)) g_ptr_array_add(removed, call_copy(value));
    g_hash_table_remove_all(manager->calls);
    for (guint index = 0; index < removed->len; index++) {
        emit_event(manager, EV_CALL_EVENT_REMOVED, g_ptr_array_index(removed, index), reason);
    }
    g_ptr_array_unref(removed);
}

static void unsubscribe_call_signals(EvCallManager *manager);
static void cancel_activation(EvCallManager *manager);

static void detach_current_modem(EvCallManager *manager, const gchar *reason, gboolean emit_unavailable) {
    if (manager->available) clear_call_cache(manager, reason);
    cancel_activation(manager);
    unsubscribe_call_signals(manager);
    manager->available = FALSE;
    g_clear_pointer(&manager->modem_path, g_free);
    if (emit_unavailable) emit_event(manager, EV_CALL_EVENT_UNAVAILABLE, NULL, reason);
}

static void on_call_added(GDBusConnection *connection, const gchar *sender_name, const gchar *object_path,
                          const gchar *interface_name, const gchar *signal_name, GVariant *parameters,
                          gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)object_path;
    (void)interface_name;
    (void)signal_name;
    EvCallManager *manager = user_data;
    const gchar *path = NULL;
    GVariant *properties = NULL;
    g_variant_get(parameters, "(&o@a{sv})", &path, &properties);
    EvCall *call = g_hash_table_lookup(manager->calls, path);
    gboolean added = call == NULL;
    if (added) {
        call = g_new0(EvCall, 1);
        call->path = g_strdup(path);
        call->number = g_strdup("");
        call->name = g_strdup("");
        call->state = g_strdup("");
        g_hash_table_insert(manager->calls, g_strdup(path), call);
    }
    call_apply_properties(call, properties);
    emit_event(manager, added ? EV_CALL_EVENT_ADDED : EV_CALL_EVENT_UPDATED, call, NULL);
    g_variant_unref(properties);
}

static void on_call_removed(GDBusConnection *connection, const gchar *sender_name, const gchar *object_path,
                            const gchar *interface_name, const gchar *signal_name, GVariant *parameters,
                            gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)object_path;
    (void)interface_name;
    (void)signal_name;
    EvCallManager *manager = user_data;
    const gchar *path = NULL;
    g_variant_get(parameters, "(&o)", &path);
    EvCall *call = g_hash_table_lookup(manager->calls, path);
    if (call != NULL) {
        EvCall *snapshot = call_copy(call);
        g_hash_table_remove(manager->calls, path);
        emit_event(manager, EV_CALL_EVENT_REMOVED, snapshot, NULL);
        ev_call_free(snapshot);
    }
}

static void on_call_property_changed(GDBusConnection *connection, const gchar *sender_name,
                                     const gchar *object_path, const gchar *interface_name,
                                     const gchar *signal_name, GVariant *parameters, gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)interface_name;
    (void)signal_name;
    EvCallManager *manager = user_data;
    EvCall *call = g_hash_table_lookup(manager->calls, object_path);
    if (call == NULL) return;
    const gchar *property = NULL;
    GVariant *boxed = NULL;
    g_variant_get(parameters, "(&s@v)", &property, &boxed);
    GVariant *value = g_variant_get_variant(boxed);
    if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
        gchar *text = g_variant_dup_string(value, NULL);
        gchar **field = NULL;
        if (g_str_equal(property, "State")) field = &call->state;
        else if (g_str_equal(property, "LineIdentification")) field = &call->number;
        else if (g_str_equal(property, "Name")) field = &call->name;
        if (field != NULL) {
            g_free(*field);
            *field = text;
        } else {
            g_free(text);
        }
    }
    g_variant_unref(value);
    g_variant_unref(boxed);
    emit_event(manager, EV_CALL_EVENT_UPDATED, call, NULL);
}

static void unsubscribe_call_signals(EvCallManager *manager) {
    if (manager->system_bus == NULL) return;
    if (manager->call_added_subscription != 0)
        g_dbus_connection_signal_unsubscribe(manager->system_bus, manager->call_added_subscription);
    if (manager->call_removed_subscription != 0)
        g_dbus_connection_signal_unsubscribe(manager->system_bus, manager->call_removed_subscription);
    if (manager->call_property_subscription != 0)
        g_dbus_connection_signal_unsubscribe(manager->system_bus, manager->call_property_subscription);
    manager->call_added_subscription = 0;
    manager->call_removed_subscription = 0;
    manager->call_property_subscription = 0;
}

static void activation_fail(EvCallManager *manager, const gchar *message);
static void activation_request_online(EvCallManager *manager);
static void activation_maybe_ready(EvCallManager *manager);

static gboolean activation_timeout_cb(gpointer user_data) {
    EvCallManager *manager = user_data;
    manager->activation_timeout_source = 0;
    const gchar *message = "oFono did not finish activating the selected HFP modem";
    if (manager->activation_phase == CALL_MODEM_WAIT_POWERED) {
        message = "Timed out waiting for oFono to confirm Powered=true. Check whether another Bluetooth HFP service is holding the phone's RFCOMM channel.";
    } else if (manager->activation_phase == CALL_MODEM_WAIT_ONLINE) {
        message = "Timed out waiting for oFono to confirm Online=true for the selected HFP modem";
    } else if (manager->activation_phase == CALL_MODEM_WAIT_INTERFACES) {
        message = "The HFP modem is online but oFono did not expose VoiceCallManager";
    } else if (manager->activation_phase == CALL_MODEM_LOADING_CALLS) {
        message = "Timed out while loading active calls from the online HFP modem";
    }
    activation_fail(manager, message);
    return G_SOURCE_REMOVE;
}

static void set_activation_timeout(EvCallManager *manager) {
    if (manager->activation_timeout_source != 0)
        g_source_remove(manager->activation_timeout_source);
    manager->activation_timeout_source = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, 15,
        activation_timeout_cb, g_object_ref(manager), g_object_unref);
}

static void clear_activation_timeout(EvCallManager *manager) {
    if (manager->activation_timeout_source != 0) {
        g_source_remove(manager->activation_timeout_source);
        manager->activation_timeout_source = 0;
    }
}

static void cancel_activation(EvCallManager *manager) {
    manager->activation_generation++;
    clear_activation_timeout(manager);
    if (manager->activation_retry_source != 0) {
        g_source_remove(manager->activation_retry_source);
        manager->activation_retry_source = 0;
    }
    if (manager->activation_cancellable != NULL) {
        g_cancellable_cancel(manager->activation_cancellable);
        g_clear_object(&manager->activation_cancellable);
    }
    manager->activation_phase = CALL_MODEM_IDLE;
    manager->modem_powered = FALSE;
    manager->modem_online = FALSE;
    manager->modem_has_call_manager = FALSE;
}

static void activation_fail(EvCallManager *manager, const gchar *message) {
    manager->activation_retries = 0;
    detach_current_modem(manager, message, TRUE);
}

static ActivationRequest *activation_request_new(EvCallManager *manager, const gchar *property) {
    ActivationRequest *request = g_new0(ActivationRequest, 1);
    request->manager = g_object_ref(manager);
    request->generation = manager->activation_generation;
    request->property = g_strdup(property);
    return request;
}

static void activation_request_free(ActivationRequest *request) {
    g_object_unref(request->manager);
    g_free(request->property);
    g_free(request);
}

static gchar *activation_dbus_error_message(const gchar *property, const GError *error) {
    g_autofree gchar *remote_error = g_dbus_error_get_remote_error(error);
    if (remote_error != NULL && g_str_has_suffix(remote_error, ".Timedout"))
        return g_strdup("oFono timed out activating the HFP modem. Another Bluetooth hands-free service may be holding the phone's RFCOMM channel; check the bluetoothd HFP plugin setup.");
    if (remote_error != NULL && g_str_has_suffix(remote_error, ".AccessDenied"))
        return g_strdup_printf("oFono denied the %s modem request. The system D-Bus policy may need to grant this desktop user access to org.ofono.", property);
    return g_strdup_printf("oFono could not set modem property %s: %s", property, error->message);
}

static gboolean activation_retry_cb(gpointer user_data) {
    EvCallManager *manager = user_data;
    manager->activation_retry_source = 0;
    if (manager->bluez_device_path && manager->modem_path && !manager->available)
        activation_maybe_ready(manager);
    return G_SOURCE_REMOVE;
}

static void activation_set_property_done(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    ActivationRequest *request = user_data;
    EvCallManager *manager = request->manager;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), result, &error);
    if (request->generation == manager->activation_generation && reply == NULL) {
        gboolean already_done =
            (g_str_equal(request->property, "Powered") && manager->modem_powered) ||
            (g_str_equal(request->property, "Online") && manager->modem_online);
        g_autofree gchar *remote_error = g_dbus_error_get_remote_error(error);
        gboolean permanent = remote_error &&
            (g_str_has_suffix(remote_error, ".AccessDenied") ||
             g_str_has_suffix(remote_error, ".NotSupported") ||
             g_str_has_suffix(remote_error, ".InvalidArguments") ||
             g_str_has_suffix(remote_error, ".InvalidArgs") ||
             g_str_has_suffix(remote_error, ".UnknownObject") ||
             g_str_has_suffix(remote_error, ".UnknownMethod") ||
             g_str_has_suffix(remote_error, ".NotImplemented"));
        if (already_done) {
            activation_maybe_ready(manager);
        } else if (!permanent && manager->activation_retries < 4) {
            manager->activation_retries++;
            clear_activation_timeout(manager);
            manager->activation_phase = CALL_MODEM_IDLE;
            emit_event(manager, EV_CALL_EVENT_CONNECTING, NULL,
                       "Waiting for phone HFP channel to settle, retrying…");
            if (manager->activation_retry_source != 0)
                g_source_remove(manager->activation_retry_source);
            manager->activation_retry_source = g_timeout_add_full(
                G_PRIORITY_DEFAULT, 1500, activation_retry_cb,
                g_object_ref(manager), g_object_unref);
        } else {
            g_autofree gchar *message = activation_dbus_error_message(request->property, error);
            activation_fail(manager, message);
        }
    }
    g_clear_pointer(&reply, g_variant_unref);
    g_clear_error(&error);
    activation_request_free(request);
}

static void activation_request_set_property(EvCallManager *manager, const gchar *property,
                                            CallModemPhase phase, const gchar *status) {
    manager->activation_phase = phase;
    emit_event(manager, EV_CALL_EVENT_CONNECTING, NULL, status);
    set_activation_timeout(manager);
    ActivationRequest *request = activation_request_new(manager, property);
    g_autoptr(GVariant) parameters = g_variant_ref_sink(
        g_variant_new("(sv)", property, g_variant_new_boolean(TRUE)));
    g_dbus_connection_call(manager->system_bus, OFONO_NAME, manager->modem_path, OFONO_MODEM,
        "SetProperty", parameters, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE,
        20000, manager->activation_cancellable, activation_set_property_done, request);
}

static void activation_load_calls_done(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    ActivationRequest *request = user_data;
    EvCallManager *manager = request->manager;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), result, &error);
    if (request->generation != manager->activation_generation) {
        g_clear_pointer(&reply, g_variant_unref);
        g_clear_error(&error);
        activation_request_free(request);
        return;
    }
    if (reply == NULL) {
        g_autofree gchar *message = g_strdup_printf("oFono could not enumerate active calls: %s", error->message);
        activation_fail(manager, message);
        g_clear_error(&error);
        activation_request_free(request);
        return;
    }
    GVariant *calls = NULL;
    g_variant_get(reply, "(@a(oa{sv}))", &calls);
    GVariantIter iter;
    const gchar *path = NULL;
    GVariant *properties = NULL;
    g_variant_iter_init(&iter, calls);
    while (g_variant_iter_next(&iter, "(&o@a{sv})", &path, &properties)) {
        EvCall *call = g_hash_table_lookup(manager->calls, path);
        gboolean added = call == NULL;
        if (added) {
            call = g_new0(EvCall, 1);
            call->path = g_strdup(path);
            call->number = g_strdup("");
            call->name = g_strdup("");
            call->state = g_strdup("");
            g_hash_table_insert(manager->calls, g_strdup(path), call);
        }
        call_apply_properties(call, properties);
        emit_event(manager, added ? EV_CALL_EVENT_ADDED : EV_CALL_EVENT_UPDATED, call, NULL);
        g_variant_unref(properties);
    }
    g_variant_unref(calls);
    g_variant_unref(reply);
    manager->available = TRUE;
    manager->activation_retries = 0;
    manager->activation_phase = CALL_MODEM_READY;
    clear_activation_timeout(manager);
    g_clear_object(&manager->activation_cancellable);
    emit_event(manager, EV_CALL_EVENT_AVAILABLE, NULL, "HFP call control is ready");
    activation_request_free(request);
}

static void activation_load_calls(EvCallManager *manager) {
    if (manager->activation_phase == CALL_MODEM_LOADING_CALLS || manager->available) return;
    manager->activation_phase = CALL_MODEM_LOADING_CALLS;
    emit_event(manager, EV_CALL_EVENT_CONNECTING, NULL, "HFP is online; loading active calls");
    set_activation_timeout(manager);
    g_hash_table_remove_all(manager->calls);
    manager->call_added_subscription = g_dbus_connection_signal_subscribe(manager->system_bus,
        OFONO_NAME, OFONO_CALL_MANAGER, "CallAdded", manager->modem_path, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_call_added, manager, NULL);
    manager->call_removed_subscription = g_dbus_connection_signal_subscribe(manager->system_bus,
        OFONO_NAME, OFONO_CALL_MANAGER, "CallRemoved", manager->modem_path, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_call_removed, manager, NULL);
    manager->call_property_subscription = g_dbus_connection_signal_subscribe(manager->system_bus,
        OFONO_NAME, OFONO_VOICE_CALL, "PropertyChanged", NULL, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_call_property_changed, manager, NULL);
    if (manager->call_added_subscription == 0 || manager->call_removed_subscription == 0 ||
        manager->call_property_subscription == 0) {
        activation_fail(manager, "Could not subscribe to oFono call signals");
        return;
    }
    ActivationRequest *request = activation_request_new(manager, NULL);
    g_dbus_connection_call(manager->system_bus, OFONO_NAME, manager->modem_path,
        OFONO_CALL_MANAGER, "GetCalls", NULL, G_VARIANT_TYPE("(a(oa{sv}))"),
        G_DBUS_CALL_FLAGS_NONE, 15000, manager->activation_cancellable,
        activation_load_calls_done, request);
}

static void activation_maybe_ready(EvCallManager *manager) {
    if (!manager->modem_powered) {
        activation_request_online(manager);
        return;
    }
    if (!manager->modem_online) {
        activation_request_online(manager);
        return;
    }
    if (!manager->modem_has_call_manager) {
        manager->activation_phase = CALL_MODEM_WAIT_INTERFACES;
        emit_event(manager, EV_CALL_EVENT_CONNECTING, NULL,
                   "HFP modem is online; waiting for oFono VoiceCallManager");
        set_activation_timeout(manager);
        return;
    }
    activation_load_calls(manager);
}

static void activation_request_online(EvCallManager *manager) {
    if (manager->activation_phase == CALL_MODEM_WAIT_POWERED ||
        manager->activation_phase == CALL_MODEM_WAIT_ONLINE) return;
    if (!manager->modem_powered) {
        activation_request_set_property(manager, "Powered", CALL_MODEM_WAIT_POWERED,
                                        "Requesting oFono to power on the HFP modem");
        return;
    }
    if (manager->modem_online) {
        activation_maybe_ready(manager);
        return;
    }
    activation_request_set_property(manager, "Online", CALL_MODEM_WAIT_ONLINE,
                                    "oFono powered the modem; requesting Online=true");
}

static gboolean activation_begin(EvCallManager *manager, const gchar *modem_path,
                                 GVariant *properties) {
    if (manager->available && g_strcmp0(manager->modem_path, modem_path) == 0) return TRUE;
    if (manager->modem_path != NULL) detach_current_modem(manager, "Selected HFP modem changed", TRUE);
    else cancel_activation(manager);
    g_free(manager->modem_path);
    manager->modem_path = g_strdup(modem_path);
    manager->activation_retries = 0;
    manager->activation_cancellable = g_cancellable_new();
    manager->modem_powered = dict_get_boolean(properties, "Powered");
    manager->modem_online = dict_get_boolean(properties, "Online");
    manager->modem_has_call_manager = modem_supports_calls(properties);
    emit_event(manager, EV_CALL_EVENT_CONNECTING, NULL, "Preparing the selected phone's HFP modem");
    activation_maybe_ready(manager);
    return TRUE;
}

static gboolean selected_device_matches_properties(EvCallManager *manager, const gchar *modem_path,
                                                   GVariant *properties) {
    if (manager->bluez_device_path == NULL) return FALSE;
    gchar *address = bluez_path_to_address(manager->bluez_device_path);
    if (address == NULL) return FALSE;
    gboolean matches = modem_matches_device(properties, modem_path, manager->bluez_device_path, address);
    g_free(address);
    return matches;
}

static void reconcile_selected_modem(EvCallManager *manager) {
    if (manager->bluez_device_path == NULL) return;
    GError *error = NULL;
    GVariant *properties = NULL;
    gchar *path = find_selected_modem(manager, &properties, &error);
    if (path == NULL) {
        if (manager->modem_path != NULL)
            detach_current_modem(manager, "Selected HFP modem became unavailable", TRUE);
        g_clear_error(&error);
        return;
    }
    if (g_strcmp0(manager->modem_path, path) == 0) {
        g_free(path);
        g_variant_unref(properties);
        return;
    }
    activation_begin(manager, path, properties);
    g_variant_unref(properties);
    g_free(path);
}

static void on_modem_added(GDBusConnection *connection, const gchar *sender_name, const gchar *object_path,
                           const gchar *interface_name, const gchar *signal_name, GVariant *parameters,
                           gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)object_path;
    (void)interface_name;
    (void)signal_name;
    EvCallManager *manager = user_data;
    const gchar *path = NULL;
    GVariant *properties = NULL;
    g_variant_get(parameters, "(&o@a{sv})", &path, &properties);
    if (manager->bluez_device_path != NULL && manager->modem_path == NULL &&
        selected_device_matches_properties(manager, path, properties))
        activation_begin(manager, path, properties);
    g_variant_unref(properties);
}

static void on_modem_removed(GDBusConnection *connection, const gchar *sender_name, const gchar *object_path,
                             const gchar *interface_name, const gchar *signal_name, GVariant *parameters,
                             gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)object_path;
    (void)interface_name;
    (void)signal_name;
    EvCallManager *manager = user_data;
    const gchar *path = NULL;
    g_variant_get(parameters, "(&o)", &path);
    if (manager->modem_path != NULL && g_strcmp0(manager->modem_path, path) == 0)
        detach_current_modem(manager, "The selected oFono modem was removed", TRUE);
}

static void on_modem_property_changed(GDBusConnection *connection, const gchar *sender_name,
                                      const gchar *object_path, const gchar *interface_name,
                                      const gchar *signal_name, GVariant *parameters, gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)interface_name;
    (void)signal_name;
    EvCallManager *manager = user_data;
    if (manager->modem_path != NULL && g_strcmp0(manager->modem_path, object_path) != 0) return;
    const gchar *property = NULL;
    GVariant *boxed = NULL;
    g_variant_get(parameters, "(&s@v)", &property, &boxed);
    if (!g_str_equal(property, "Interfaces") && !g_str_equal(property, "Type") &&
        !g_str_equal(property, "Serial") && !g_str_equal(property, "Powered") &&
        !g_str_equal(property, "Online")) {
        g_variant_unref(boxed);
        return;
    }
    GVariant *value = g_variant_get_variant(boxed);
    g_variant_unref(boxed);
    if (manager->modem_path == NULL) {
        g_variant_unref(value);
        if (manager->bluez_device_path != NULL) reconcile_selected_modem(manager);
        return;
    }
    if (g_str_equal(property, "Powered") && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
        manager->modem_powered = g_variant_get_boolean(value);
        if (manager->modem_powered && manager->activation_phase == CALL_MODEM_WAIT_POWERED) {
            clear_activation_timeout(manager);
            manager->activation_phase = CALL_MODEM_IDLE;
            activation_request_online(manager);
        } else if (!manager->modem_powered && manager->activation_phase != CALL_MODEM_WAIT_POWERED) {
            activation_fail(manager, "oFono powered off the selected HFP modem");
        }
    } else if (g_str_equal(property, "Online") && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
        manager->modem_online = g_variant_get_boolean(value);
        if (!manager->modem_online && manager->available)
            activation_fail(manager, "The selected HFP modem went offline");
        else if (manager->modem_online)
            activation_maybe_ready(manager);
    } else if (g_str_equal(property, "Interfaces") && g_variant_is_of_type(value, G_VARIANT_TYPE("as"))) {
        manager->modem_has_call_manager = string_array_has(value, OFONO_CALL_MANAGER);
        if (!manager->modem_has_call_manager && manager->available)
            activation_fail(manager, "oFono removed VoiceCallManager from the selected HFP modem");
        else if (manager->modem_has_call_manager)
            activation_maybe_ready(manager);
    } else if (g_str_equal(property, "Type") || g_str_equal(property, "Serial")) {
        reconcile_selected_modem(manager);
    }
    g_variant_unref(value);
}

static void on_name_owner_changed(GDBusConnection *connection, const gchar *sender_name, const gchar *object_path,
                                  const gchar *interface_name, const gchar *signal_name, GVariant *parameters,
                                  gpointer user_data) {
    (void)connection;
    (void)sender_name;
    (void)object_path;
    (void)interface_name;
    (void)signal_name;
    EvCallManager *manager = user_data;
    const gchar *name = NULL;
    const gchar *old_owner = NULL;
    const gchar *new_owner = NULL;
    g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (!g_str_equal(name, OFONO_NAME)) return;
    if (*new_owner == '\0' && manager->modem_path != NULL)
        detach_current_modem(manager, "oFono stopped", TRUE);
    else if (*new_owner != '\0' && *old_owner == '\0' && manager->bluez_device_path != NULL)
        reconcile_selected_modem(manager);
}

static void ev_call_manager_dispose(GObject *object) {
    EvCallManager *manager = (EvCallManager *)object;
    if (manager->system_bus != NULL) {
        const guint subscriptions[] = {
            manager->manager_added_subscription,
            manager->manager_removed_subscription,
            manager->call_added_subscription,
            manager->call_removed_subscription,
            manager->call_property_subscription,
            manager->modem_property_subscription,
            manager->name_owner_subscription
        };
        for (gsize index = 0; index < G_N_ELEMENTS(subscriptions); index++) {
            if (subscriptions[index] != 0)
                g_dbus_connection_signal_unsubscribe(manager->system_bus, subscriptions[index]);
        }
    }
    g_clear_object(&manager->system_bus);
    G_OBJECT_CLASS(ev_call_manager_parent_class)->dispose(object);
}

static void ev_call_manager_finalize(GObject *object) {
    EvCallManager *manager = (EvCallManager *)object;
    if (manager->user_data_destroy != NULL) manager->user_data_destroy(manager->user_data);
    g_free(manager->modem_path);
    g_free(manager->bluez_device_path);
    g_hash_table_unref(manager->calls);
    G_OBJECT_CLASS(ev_call_manager_parent_class)->finalize(object);
}

static void ev_call_manager_class_init(EvCallManagerClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = ev_call_manager_dispose;
    object_class->finalize = ev_call_manager_finalize;
}

static void ev_call_manager_init(EvCallManager *manager) {
    manager->calls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)ev_call_free);
}

EvCallManager *ev_call_manager_new(EvCallEventFunc event_func, gpointer user_data, GDestroyNotify user_data_destroy) {
    EvCallManager *manager = g_object_new(EV_TYPE_CALL_MANAGER, NULL);
    manager->event_func = event_func;
    manager->user_data = user_data;
    manager->user_data_destroy = user_data_destroy;
    return manager;
}

gboolean ev_call_manager_open(EvCallManager *manager, GError **error) {
    g_return_val_if_fail(EV_IS_CALL_MANAGER(manager), FALSE);
    if (manager->opened) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "Call manager is already open");
        return FALSE;
    }
    manager->system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, error);
    if (manager->system_bus == NULL) return FALSE;
    manager->opened = TRUE;
    manager->name_owner_subscription = g_dbus_connection_signal_subscribe(manager->system_bus,
        "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus",
        OFONO_NAME, G_DBUS_SIGNAL_FLAGS_NONE, on_name_owner_changed, manager, NULL);
    manager->manager_added_subscription = g_dbus_connection_signal_subscribe(manager->system_bus,
        OFONO_NAME, OFONO_MANAGER, "ModemAdded", OFONO_ROOT, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_modem_added, manager, NULL);
    manager->manager_removed_subscription = g_dbus_connection_signal_subscribe(manager->system_bus,
        OFONO_NAME, OFONO_MANAGER, "ModemRemoved", OFONO_ROOT, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_modem_removed, manager, NULL);
    manager->modem_property_subscription = g_dbus_connection_signal_subscribe(manager->system_bus,
        OFONO_NAME, "org.ofono.Modem", "PropertyChanged", NULL, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_modem_property_changed, manager, NULL);
    emit_event(manager, EV_CALL_EVENT_UNAVAILABLE, NULL, "No Bluetooth call device is selected");
    return TRUE;
}

gboolean ev_call_manager_select_device(EvCallManager *manager, const gchar *bluez_path, GError **error) {
    g_return_val_if_fail(EV_IS_CALL_MANAGER(manager), FALSE);
    if (bluez_path != NULL) {
        gchar *address = bluez_path_to_address(bluez_path);
        if (address == NULL) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "The selected path is not a valid BlueZ device object path");
            return FALSE;
        }
        g_free(address);
    }
    if (!manager->opened || manager->system_bus == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                            "Open the call manager before selecting a Bluetooth device");
        return FALSE;
    }
    if (bluez_path == NULL) {
        gboolean had_selection = manager->bluez_device_path != NULL;
        g_clear_pointer(&manager->bluez_device_path, g_free);
        if (manager->available || manager->modem_path != NULL)
            detach_current_modem(manager, "No Bluetooth call device is selected", TRUE);
        else if (had_selection)
            emit_event(manager, EV_CALL_EVENT_UNAVAILABLE, NULL, "No Bluetooth call device is selected");
        return TRUE;
    }

    gchar *old_selection = g_strdup(manager->bluez_device_path);
    g_free(manager->bluez_device_path);
    manager->bluez_device_path = g_strdup(bluez_path);
    GVariant *properties = NULL;
    gchar *modem_path = find_selected_modem(manager, &properties, error);
    if (modem_path == NULL) {
        g_free(manager->bluez_device_path);
        manager->bluez_device_path = old_selection;
        return FALSE;
    }
    g_free(old_selection);

    if (g_strcmp0(manager->modem_path, modem_path) == 0) {
        g_free(modem_path);
        g_variant_unref(properties);
        return TRUE;
    }
    gboolean result = activation_begin(manager, modem_path, properties);
    g_free(modem_path);
    g_variant_unref(properties);
    return result;
}

gboolean ev_call_manager_is_available(EvCallManager *manager) {
    g_return_val_if_fail(EV_IS_CALL_MANAGER(manager), FALSE);
    return manager->available;
}

const gchar *ev_call_manager_get_modem_path(EvCallManager *manager) {
    g_return_val_if_fail(EV_IS_CALL_MANAGER(manager), NULL);
    return manager->modem_path;
}

GPtrArray *ev_call_manager_list(EvCallManager *manager) {
    g_return_val_if_fail(EV_IS_CALL_MANAGER(manager), NULL);
    GPtrArray *result = g_ptr_array_new_with_free_func((GDestroyNotify)ev_call_free);
    GHashTableIter iter;
    gpointer value = NULL;
    g_hash_table_iter_init(&iter, manager->calls);
    while (g_hash_table_iter_next(&iter, NULL, &value)) g_ptr_array_add(result, call_copy(value));
    return result;
}

gboolean ev_call_number_is_valid(const gchar *number) {
    if (number == NULL || *number == '\0') return FALSE;
    const gchar *cursor = number;
    if (*cursor == '+') cursor++;
    gsize length = strlen(cursor);
    if (length == 0 || length > 80) return FALSE;
    for (; *cursor != '\0'; cursor++) {
        if (!g_ascii_isdigit(*cursor) && *cursor != '*' && *cursor != '#') return FALSE;
    }
    return TRUE;
}

static void call_operation_finished(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    CallOperation *operation = user_data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), result, &error);
    gchar *created_path = NULL;
    if (reply != NULL && operation->expect_call_path) {
        const gchar *path = NULL;
        g_variant_get(reply, "(&o)", &path);
        created_path = g_strdup(path);
    }
    if (reply != NULL) g_variant_unref(reply);
    if (operation->callback != NULL)
        operation->callback(operation->manager, created_path, error, operation->user_data);
    g_free(created_path);
    g_clear_error(&error);
    g_object_unref(operation->manager);
    g_free(operation);
}

static gboolean start_operation(EvCallManager *manager, const gchar *path, const gchar *interface_name,
                                const gchar *method_name, GVariant *parameters, const GVariantType *reply_type,
                                gboolean expect_call_path, GCancellable *cancellable,
                                EvCallOperationFunc callback, gpointer user_data, GError **error) {
    g_autoptr(GVariant) owned_parameters = parameters != NULL ? g_variant_ref_sink(parameters) : NULL;
    if (!manager->available || manager->system_bus == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
            "oFono voice calls are unavailable. Check that oFono is running and a modem exposes VoiceCallManager.");
        return FALSE;
    }
    CallOperation *operation = g_new0(CallOperation, 1);
    operation->manager = g_object_ref(manager);
    operation->callback = callback;
    operation->user_data = user_data;
    operation->expect_call_path = expect_call_path;
    g_dbus_connection_call(manager->system_bus, OFONO_NAME, path, interface_name, method_name,
        owned_parameters, reply_type, G_DBUS_CALL_FLAGS_NONE, 15000, cancellable,
        call_operation_finished, operation);
    return TRUE;
}

gboolean ev_call_manager_dial_async(EvCallManager *manager, const gchar *number, GCancellable *cancellable,
                                    EvCallOperationFunc callback, gpointer user_data, GError **error) {
    g_return_val_if_fail(EV_IS_CALL_MANAGER(manager), FALSE);
    if (!ev_call_number_is_valid(number)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "Phone number must contain 1 to 80 digits, '*' or '#', optionally prefixed by '+'.");
        return FALSE;
    }
    return start_operation(manager, manager->modem_path, OFONO_CALL_MANAGER, "Dial",
        g_variant_new("(ss)", number, "default"), G_VARIANT_TYPE("(o)"), TRUE,
        cancellable, callback, user_data, error);
}

static gboolean call_path_is_known(EvCallManager *manager, const gchar *call_path) {
    return call_path != NULL && g_variant_is_object_path(call_path) &&
           g_hash_table_contains(manager->calls, call_path);
}

static gboolean call_action_async(EvCallManager *manager, const gchar *call_path, const gchar *method_name,
                                  GCancellable *cancellable, EvCallOperationFunc callback,
                                  gpointer user_data, GError **error) {
    g_return_val_if_fail(EV_IS_CALL_MANAGER(manager), FALSE);
    if (!manager->available || manager->system_bus == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
            "oFono voice calls are unavailable. Check that oFono is running and a modem exposes VoiceCallManager.");
        return FALSE;
    }
    if (!call_path_is_known(manager, call_path)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "The requested voice call is not active");
        return FALSE;
    }
    return start_operation(manager, call_path, OFONO_VOICE_CALL, method_name,
        NULL, G_VARIANT_TYPE("()"), FALSE, cancellable, callback, user_data, error);
}

gboolean ev_call_manager_answer_async(EvCallManager *manager, const gchar *call_path, GCancellable *cancellable,
                                      EvCallOperationFunc callback, gpointer user_data, GError **error) {
    return call_action_async(manager, call_path, "Answer", cancellable, callback, user_data, error);
}

gboolean ev_call_manager_hangup_async(EvCallManager *manager, const gchar *call_path, GCancellable *cancellable,
                                      EvCallOperationFunc callback, gpointer user_data, GError **error) {
    return call_action_async(manager, call_path, "Hangup", cancellable, callback, user_data, error);
}
