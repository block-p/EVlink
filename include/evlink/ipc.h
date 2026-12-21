#ifndef EVLINK_IPC_H
#define EVLINK_IPC_H

#include <gio/gio.h>

#define EVLINK_BUS_NAME "org.evlink.Daemon1"
#define EVLINK_OBJECT_PATH "/org/evlink/Daemon1"
#define EVLINK_INTERFACE "org.evlink.Daemon1"

GDBusConnection *evlink_bus_connect(GError **error);
gboolean evlink_ipc_get_status(GDBusConnection *connection, guint *device_count, GError **error);
GVariant *evlink_ipc_list_devices(GDBusConnection *connection, GError **error);
gboolean evlink_ipc_add_mock_device(GDBusConnection *connection, char **id_out, GError **error);
gboolean evlink_ipc_remove_device(GDBusConnection *connection, const char *id, gboolean *removed, GError **error);
GVariant *evlink_ipc_get_bluetooth_adapters(GDBusConnection *connection, GError **error);
GVariant *evlink_ipc_list_nearby_devices(GDBusConnection *connection, GError **error);
gboolean evlink_ipc_set_bluetooth_power(GDBusConnection *connection, const char *adapter_path,
                                        gboolean powered, GError **error);
gboolean evlink_ipc_set_discovery(GDBusConnection *connection, const char *adapter_path,
                                  gboolean enabled, GError **error);
gboolean evlink_ipc_begin_pairing(GDBusConnection *connection, const char *device_path,
                                  const char *platform, guint *job_id, GError **error);
gboolean evlink_ipc_confirm_pairing(GDBusConnection *connection, guint job_id,
                                    gboolean accepted, GError **error);
gboolean evlink_ipc_get_pairing_status(GDBusConnection *connection, guint job_id,
                                       char **status, char **device_id, char **message, GError **error);
gboolean evlink_ipc_get_mirroring_status(GDBusConnection *connection, char **state,
                                         char **platform, char **pin, char **message, GError **error);
gboolean evlink_ipc_start_mirroring(GDBusConnection *connection, const char *platform,
                                    const char *device_id, gboolean hls, char **pin, GError **error);
gboolean evlink_ipc_start_android_mirroring(GDBusConnection *connection, const char *device_id,
                                            guint max_size, guint bitrate_mbps, guint max_fps,
                                            gboolean fullscreen, gboolean audio, gboolean control, gboolean clipboard, GError **error);
gboolean evlink_ipc_stop_mirroring(GDBusConnection *connection, GError **error);
gboolean evlink_ipc_get_mirroring_platform_status(GDBusConnection *connection, const char *platform,
                                                  char **state, char **pin, char **message, GError **error);
gboolean evlink_ipc_stop_mirroring_platform(GDBusConnection *connection, const char *platform, GError **error);
GVariant *evlink_ipc_list_android_devices(GDBusConnection *connection, GError **error);
GVariant *evlink_ipc_get_calls(GDBusConnection *connection, gboolean *available, GError **error);
gboolean evlink_ipc_dial(GDBusConnection *connection, const char *device, const char *number, char **call_path, GError **error);
gboolean evlink_ipc_call_action(GDBusConnection *connection, const char *device, const char *method, const char *call_path,
                                GError **error);
GVariant *evlink_ipc_get_contacts(GDBusConnection *connection, const char *device_path, GError **error);
GVariant *evlink_ipc_list_messages(GDBusConnection *connection, const char *device_path,
                                   const char *folder, GError **error);
GVariant *evlink_ipc_get_message(GDBusConnection *connection, const char *device_path,
                                 const char *message_path, GError **error);
gboolean evlink_ipc_send_message(GDBusConnection *connection, const char *device_path,
                                 const char *recipient, const char *body, GError **error);
gboolean evlink_ipc_set_notifications_enabled(GDBusConnection *connection, gboolean enabled,
                                               char **status, GError **error);
gboolean evlink_ipc_get_notifications_enabled(GDBusConnection *connection, gboolean *enabled,
                                               GError **error);
gboolean evlink_ipc_get_notification_status(GDBusConnection *connection, char **status, char **target,
                                            char **source, gboolean *enabled, GError **error);
GVariant *evlink_ipc_get_active_notifications(GDBusConnection *connection, GError **error);
gboolean evlink_ipc_notification_action(GDBusConnection *connection, const char *id,
                                        const char *action, GError **error);
gboolean evlink_ipc_dismiss_notification(GDBusConnection *connection, const char *id, GError **error);
gboolean evlink_ipc_clear_notifications(GDBusConnection *connection, GError **error);

/* Caller owns the returned reply. NULL target queries the current selection. */
GVariant *evlink_ipc_target(GDBusConnection *connection, const char *method, const char *target, GError **error);
#endif
