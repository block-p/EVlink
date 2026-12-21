#include "evlink/ipc.h"

GDBusConnection *evlink_bus_connect(GError **error) {
    return g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, error);
}

static GVariant *call_method(GDBusConnection *connection, const char *method, GVariant *parameters, GError **error) {
    return g_dbus_connection_call_sync(connection, EVLINK_BUS_NAME, EVLINK_OBJECT_PATH, EVLINK_INTERFACE,
                                       method, parameters, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, error);
}

static GVariant *call_method_with_timeout(GDBusConnection *connection, const char *method, GVariant *parameters,
                                          gint timeout_ms, GError **error) {
    return g_dbus_connection_call_sync(connection, EVLINK_BUS_NAME, EVLINK_OBJECT_PATH, EVLINK_INTERFACE,
                                       method, parameters, NULL, G_DBUS_CALL_FLAGS_NONE, timeout_ms, NULL, error);
}

gboolean evlink_ipc_get_status(GDBusConnection *connection, guint *device_count, GError **error) {
    GVariant *reply = call_method(connection, "GetStatus", NULL, error);
    if (reply == NULL) return FALSE;
    g_variant_get(reply, "(u)", device_count);
    g_variant_unref(reply);
    return TRUE;
}

GVariant *evlink_ipc_list_devices(GDBusConnection *connection, GError **error) {
    GVariant *reply = call_method(connection, "ListDevices", NULL, error);
    if (reply == NULL) return NULL;
    GVariant *array = g_variant_get_child_value(reply, 0);
    g_variant_unref(reply);
    return array;
}

gboolean evlink_ipc_add_mock_device(GDBusConnection *connection, char **id_out, GError **error) {
    GVariant *reply = call_method(connection, "AddMockDevice", NULL, error);
    if (reply == NULL) return FALSE;
    const char *id = NULL;
    g_variant_get(reply, "(&s)", &id);
    if (id_out != NULL) *id_out = g_strdup(id);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_remove_device(GDBusConnection *connection, const char *id, gboolean *removed, GError **error) {
    GVariant *reply = call_method(connection, "RemoveDevice", g_variant_new("(s)", id), error);
    if (reply == NULL) return FALSE;
    g_variant_get(reply, "(b)", removed);
    g_variant_unref(reply);
    return TRUE;
}

static GVariant *call_array(GDBusConnection *connection, const char *method, GError **error) {
    GVariant *reply = call_method_with_timeout(connection, method, NULL, 8000, error);
    if (reply == NULL) return NULL;
    GVariant *array = g_variant_get_child_value(reply, 0);
    g_variant_unref(reply);
    return array;
}

GVariant *evlink_ipc_get_bluetooth_adapters(GDBusConnection *connection, GError **error) {
    return call_array(connection, "GetBluetoothAdapters", error);
}

GVariant *evlink_ipc_list_nearby_devices(GDBusConnection *connection, GError **error) {
    return call_array(connection, "ListNearbyDevices", error);
}

static gboolean call_empty_method(GDBusConnection *connection, const char *method, GVariant *parameters,
                                  GError **error) {
    GVariant *reply = call_method_with_timeout(connection, method, parameters, 15000, error);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_set_bluetooth_power(GDBusConnection *connection, const char *adapter_path,
                                        gboolean powered, GError **error) {
    return call_empty_method(connection, "SetBluetoothPower", g_variant_new("(ob)", adapter_path, powered), error);
}

gboolean evlink_ipc_set_discovery(GDBusConnection *connection, const char *adapter_path,
                                  gboolean enabled, GError **error) {
    return call_empty_method(connection, "SetDiscovery", g_variant_new("(ob)", adapter_path, enabled), error);
}

gboolean evlink_ipc_begin_pairing(GDBusConnection *connection, const char *device_path,
                                  const char *platform, guint *job_id, GError **error) {
    GVariant *reply = call_method(connection, "BeginPairing", g_variant_new("(os)", device_path, platform), error);
    if (reply == NULL) return FALSE;
    g_variant_get(reply, "(u)", job_id);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_confirm_pairing(GDBusConnection *connection, guint job_id,
                                    gboolean accepted, GError **error) {
    return call_empty_method(connection, "ConfirmPairing", g_variant_new("(ub)", job_id, accepted), error);
}

gboolean evlink_ipc_get_pairing_status(GDBusConnection *connection, guint job_id,
                                       char **status, char **device_id, char **message, GError **error) {
    GVariant *reply = call_method(connection, "GetPairingStatus", g_variant_new("(u)", job_id), error);
    if (reply == NULL) return FALSE;
    const char *status_value = NULL;
    const char *id_value = NULL;
    const char *message_value = NULL;
    g_variant_get(reply, "(&s&s&s)", &status_value, &id_value, &message_value);
    *status = g_strdup(status_value);
    *device_id = g_strdup(id_value);
    *message = g_strdup(message_value);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_get_mirroring_status(GDBusConnection *connection, char **state,
                                         char **platform, char **pin, char **message, GError **error) {
    GVariant *reply = call_method(connection, "GetMirroringStatus", NULL, error);
    if (reply == NULL) return FALSE;
    const char *state_value = NULL;
    const char *platform_value = NULL;
    const char *pin_value = NULL;
    const char *message_value = NULL;
    g_variant_get(reply, "(&s&s&s&s)", &state_value, &platform_value, &pin_value, &message_value);
    *state = g_strdup(state_value);
    *platform = g_strdup(platform_value);
    *pin = g_strdup(pin_value);
    *message = g_strdup(message_value);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_start_mirroring(GDBusConnection *connection, const char *platform,
                                    const char *device_id, gboolean hls, char **pin, GError **error) {
    GVariant *reply = call_method(connection, "StartMirroring", g_variant_new("(ssb)", platform, device_id, hls), error);
    if (reply == NULL) return FALSE;
    const char *pin_value = NULL;
    g_variant_get(reply, "(&s)", &pin_value);
    *pin = g_strdup(pin_value);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_start_android_mirroring(GDBusConnection *connection, const char *device_id,
                                            guint max_size, guint bitrate_mbps, guint max_fps,
                                            gboolean fullscreen, gboolean audio, gboolean control, gboolean clipboard, GError **error) {
    return call_empty_method(connection, "StartAndroidMirroring",
        g_variant_new("(suuubbbb)", device_id, max_size, bitrate_mbps, max_fps, fullscreen, audio, control, clipboard), error);
}

gboolean evlink_ipc_stop_mirroring(GDBusConnection *connection, GError **error) {
    return call_empty_method(connection, "StopMirroring", NULL, error);
}

gboolean evlink_ipc_get_mirroring_platform_status(GDBusConnection *connection, const char *platform,
                                                  char **state, char **pin, char **message, GError **error) {
    GVariant *reply = call_method(connection, "GetMirroringPlatformStatus", g_variant_new("(s)", platform), error);
    if (reply == NULL) return FALSE;
    const char *state_value = NULL;
    const char *pin_value = NULL;
    const char *message_value = NULL;
    g_variant_get(reply, "(&s&s&s)", &state_value, &pin_value, &message_value);
    *state = g_strdup(state_value);
    *pin = g_strdup(pin_value);
    *message = g_strdup(message_value);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_stop_mirroring_platform(GDBusConnection *connection, const char *platform, GError **error) {
    return call_empty_method(connection, "StopMirroringPlatform", g_variant_new("(s)", platform), error);
}

GVariant *evlink_ipc_list_android_devices(GDBusConnection *connection, GError **error) {
    GVariant *reply = call_method_with_timeout(connection, "ListAndroidDevices", NULL, 10000, error);
    if (reply == NULL) return NULL;
    GVariant *devices = g_variant_get_child_value(reply, 0);
    g_variant_unref(reply);
    return devices;
}

GVariant *evlink_ipc_get_calls(GDBusConnection *connection, gboolean *available, GError **error) {
    GVariant *reply = call_method(connection, "GetCalls", NULL, error);
    if (reply == NULL) return NULL;
    GVariant *calls = NULL;
    g_variant_get(reply, "(b@a(ssss))", available, &calls);
    g_variant_unref(reply);
    return calls;
}

gboolean evlink_ipc_dial(GDBusConnection *connection, const char *device, const char *number, char **call_path, GError **error) {
    GVariant *reply = call_method_with_timeout(connection, "Dial", g_variant_new("(ss)", device, number), 18000, error);
    if (reply == NULL) return FALSE;
    const char *path = NULL;
    g_variant_get(reply, "(&o)", &path);
    if (call_path != NULL) *call_path = g_strdup(path);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_call_action(GDBusConnection *connection, const char *device, const char *method, const char *call_path,
                                GError **error) {
    if (!g_str_equal(method, "Answer") && !g_str_equal(method, "Hangup")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Unknown call action");
        return FALSE;
    }
    return call_empty_method(connection, method, g_variant_new("(so)", device, call_path), error);
}

static GVariant *call_array_with_parameters(GDBusConnection *connection, const char *method,
                                             GVariant *parameters, gint timeout_ms, GError **error) {
    GVariant *reply = call_method_with_timeout(connection, method, parameters, timeout_ms, error);
    if (reply == NULL) return NULL;
    GVariant *array = g_variant_get_child_value(reply, 0);
    g_variant_unref(reply);
    return array;
}

GVariant *evlink_ipc_get_contacts(GDBusConnection *connection, const char *device_path, GError **error) {
    return call_array_with_parameters(connection, "GetContacts", g_variant_new("(o)", device_path), 135000, error);
}

GVariant *evlink_ipc_list_messages(GDBusConnection *connection, const char *device_path,
                                   const char *folder, GError **error) {
    return call_array_with_parameters(connection, "ListMessages", g_variant_new("(os)", device_path, folder),
                                      135000, error);
}

GVariant *evlink_ipc_get_message(GDBusConnection *connection, const char *device_path,
                                 const char *message_path, GError **error) {
    return call_method_with_timeout(connection, "GetMessage", g_variant_new("(oo)", device_path, message_path),
                                    135000, error);
}

gboolean evlink_ipc_send_message(GDBusConnection *connection, const char *device_path,
                                 const char *recipient, const char *body, GError **error) {
    GVariant *reply = call_method_with_timeout(connection, "SendMessage",
        g_variant_new("(oss)", device_path, recipient, body), 135000, error);
    if (!reply && error && *error && (g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ||
            g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_CLOSED) ||
            g_error_matches(*error, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY) ||
            g_error_matches(*error, G_DBUS_ERROR, G_DBUS_ERROR_DISCONNECTED))) {
        g_prefix_error(error, "Send outcome unknown. Check the phone before sending again. ");
    }
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_set_notifications_enabled(GDBusConnection *connection, gboolean enabled,
                                               char **status, GError **error) {
    GVariant *reply = call_method_with_timeout(connection, "SetNotificationsEnabled",
        g_variant_new("(b)", enabled), 15000, error);
    if (reply == NULL) return FALSE;
    const char *message = NULL;
    g_variant_get(reply, "(&s)", &message);
    if (status != NULL) *status = g_strdup(message);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_get_notifications_enabled(GDBusConnection *connection, gboolean *enabled,
                                               GError **error) {
    GVariant *reply = call_method(connection, "GetNotificationsEnabled", NULL, error);
    if (reply == NULL) return FALSE;
    g_variant_get(reply, "(b)", enabled);
    g_variant_unref(reply);
    return TRUE;
}

gboolean evlink_ipc_get_notification_status(GDBusConnection *connection, char **status, char **target,
                                            char **source, gboolean *enabled, GError **error) {
    GVariant *reply = call_method(connection, "GetNotificationStatus", NULL, error);
    if (reply == NULL) return FALSE;
    const char *status_value = NULL;
    const char *target_value = NULL;
    const char *source_value = NULL;
    gboolean enabled_value = FALSE;
    g_variant_get(reply, "(&s&s&sb)", &status_value, &target_value, &source_value, &enabled_value);
    if (status != NULL) *status = g_strdup(status_value);
    if (target != NULL) *target = g_strdup(target_value);
    if (source != NULL) *source = g_strdup(source_value);
    if (enabled != NULL) *enabled = enabled_value;
    g_variant_unref(reply);
    return TRUE;
}

GVariant *evlink_ipc_get_active_notifications(GDBusConnection *connection, GError **error) {
    GVariant *reply = call_method(connection, "GetActiveNotifications", NULL, error);
    if (reply == NULL) return NULL;
    GVariant *notifications = NULL;
    g_variant_get(reply, "(@a(sssssssssssss))", &notifications);
    g_variant_unref(reply);
    return notifications;
}

gboolean evlink_ipc_notification_action(GDBusConnection *connection, const char *id,
                                        const char *action, GError **error) {
    return call_empty_method(connection, "NotificationAction", g_variant_new("(ss)", id, action), error);
}

gboolean evlink_ipc_dismiss_notification(GDBusConnection *connection, const char *id, GError **error) {
    return call_empty_method(connection, "DismissNotification", g_variant_new("(s)", id), error);
}

gboolean evlink_ipc_clear_notifications(GDBusConnection *connection, GError **error) {
    return call_empty_method(connection, "ClearNotifications", NULL, error);
}

GVariant *evlink_ipc_target(GDBusConnection *connection, const char *method, const char *target, GError **error) {
    return call_method_with_timeout(connection, method, target ? g_variant_new("(s)", target) : NULL, 30000, error);
}
