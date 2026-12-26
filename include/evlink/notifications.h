#ifndef EVLINK_NOTIFICATIONS_H
#define EVLINK_NOTIFICATIONS_H

#include <gio/gio.h>

char *ev_extract_otp_code(const char *text);

typedef enum {
    EV_NOTIFICATION_SOURCE_IOS_ANCS,
    EV_NOTIFICATION_SOURCE_KDE_CONNECT,
    EV_NOTIFICATION_SOURCE_ANDROID_ADB
} EvNotificationSource;

typedef enum {
    EV_NOTIFICATION_ADDED,
    EV_NOTIFICATION_MODIFIED,
    EV_NOTIFICATION_REMOVED,
    EV_NOTIFICATION_CLEARED
} EvNotificationEvent;

typedef enum {
    EV_NOTIFICATION_ACTION_POSITIVE,
    EV_NOTIFICATION_ACTION_NEGATIVE
} EvNotificationAction;

typedef struct {
    EvNotificationSource source;
    EvNotificationEvent event;
    const char *device_id;
    const char *remote_id;
    guint32 uid;
    guint8 event_flags;
    const char *app_identifier;
    const char *app_name;
    const char *title;
    const char *subtitle;
    const char *body;
    const char *date;
    const char *positive_action_label;
    const char *negative_action_label;
} EvPhoneNotification;

typedef void (*EvPhoneNotificationFunc)(const EvPhoneNotification *notification, gpointer user_data);

typedef struct _EvAncsClient EvAncsClient;

/* Requires a connected BlueZ Device1 whose resolved GATT objects expose ANCS. */
EvAncsClient *ev_ancs_client_new(GDBusConnection *system_bus, const char *device_path,
                                 EvPhoneNotificationFunc callback, gpointer user_data,
                                 GDestroyNotify destroy);
gboolean ev_ancs_client_start(EvAncsClient *client, GError **error);
gboolean ev_ancs_client_supports_attributes(const EvAncsClient *client);
gboolean ev_ancs_client_is_live(const EvAncsClient *client);
gboolean ev_ancs_client_is_authorized(const EvAncsClient *client);
const char *ev_ancs_client_authorization_error(const EvAncsClient *client);
void ev_ancs_client_stop(EvAncsClient *client);
void ev_ancs_client_free(EvAncsClient *client);
gboolean ev_ancs_client_perform_action(EvAncsClient *client, guint32 uid,
                                       EvNotificationAction action, GError **error);

/* Parses the incremental ANCS Control Point probe response (GetAppAttributes
 * with CommandID 1). The caller appends GATT DataSource chunks and calls this
 * again while it returns EV_ANCS_PROBE_INCOMPLETE. */
typedef enum {
    EV_ANCS_PROBE_INCOMPLETE = 0,
    EV_ANCS_PROBE_AUTHORIZED,
    EV_ANCS_PROBE_FAILED
} EvAncsProbeResult;
EvAncsProbeResult ev_ancs_probe_parse(const guint8 *data, gsize length, char **error_message);

/* Length of a GetNotificationAttributes request for AppIdentifier, Title,
 * Subtitle, Message, Date, and both action labels (canonical 1024-byte strings). */
#define EV_ANCS_ATTRIBUTES_REQUEST_SIZE 18U
void ev_ancs_build_attributes_request(guint32 uid,
                                      guint8 out[EV_ANCS_ATTRIBUTES_REQUEST_SIZE]);
gboolean ev_ancs_action_supported(guint8 event_flags, EvNotificationAction action);
guint8 ev_ancs_action_id(EvNotificationAction action);

typedef struct _EvAncsSolicitation EvAncsSolicitation;
/* Call only after the iPhone is bonded and the Classic bearer is connected.
 * timeout_seconds bounds temporary discoverability (1..180; zero selects 180).
 * BlueZ registration is stopped explicitly; active means only registered, not
 * that iOS notification permission or ANCS authorization has been granted. */
EvAncsSolicitation *ev_ancs_solicitation_new(GDBusConnection *system_bus,
                                             const char *adapter_path,
                                             guint timeout_seconds, GError **error);
void ev_ancs_solicitation_start_async(EvAncsSolicitation *advertisement,
                                      GCancellable *cancellable,
                                      GAsyncReadyCallback callback, gpointer user_data);
gboolean ev_ancs_solicitation_start_finish(EvAncsSolicitation *advertisement,
                                           GAsyncResult *result, GError **error);
gboolean ev_ancs_solicitation_is_active(const EvAncsSolicitation *advertisement);
void ev_ancs_solicitation_stop(EvAncsSolicitation *advertisement);
void ev_ancs_solicitation_free(EvAncsSolicitation *advertisement);

/* EVlink-owned in-app notification store. No desktop notification service
 * (org.freedesktop.Notifications) is contacted; the daemon exposes these
 * records to EVlink's own UI over its session D-Bus interface. */
typedef struct _EvNotificationStore EvNotificationStore;
typedef struct {
    char *id;
    EvNotificationSource source;
    char *device_id;
    char *remote_id;
    guint32 uid;
    guint8 event_flags;
    char *app_identifier;
    char *app_name;
    char *title;
    char *subtitle;
    char *body;
    char *date;
    char *positive_action_label;
    char *negative_action_label;
    char *received_at;
} EvStoredNotification;

typedef void (*EvNotificationStoreChangedFunc)(gpointer user_data);
EvNotificationStore *ev_notification_store_new(EvNotificationStoreChangedFunc changed,
                                               gpointer user_data);
void ev_notification_store_free(EvNotificationStore *store);
/* Applies an add/modify/remove/clear event. Returns TRUE when stored state changed. */
gboolean ev_notification_store_apply(EvNotificationStore *store,
                                     const EvPhoneNotification *notification);
/* Removes a record by its composite id. Returns TRUE when a record existed. */
gboolean ev_notification_store_remove_id(EvNotificationStore *store, const char *id);
/* Drops records for source/device whose remote_id is not in keep_remote_ids. */
gboolean ev_notification_store_prune(EvNotificationStore *store, EvNotificationSource source,
                                     const char *device_id, GHashTable *keep_remote_ids);
void ev_notification_store_clear(EvNotificationStore *store);
/* Copies newest-first. Free the array and records with the matching helpers. */
GPtrArray *ev_notification_store_list(EvNotificationStore *store);
EvStoredNotification *ev_notification_store_get(EvNotificationStore *store, const char *id);
void ev_stored_notification_free(EvStoredNotification *notification);
const char *ev_notification_source_name(EvNotificationSource source);
const char *ev_notification_source_label(EvNotificationSource source);

/* KDE Connect is an optional Android companion path. No service is activated or
 * installed by these helpers. */
gboolean ev_kdeconnect_notifications_available(GDBusConnection *session_bus);
gboolean ev_kdeconnect_device_is_paired(GDBusConnection *session_bus, const char *device_id,
                                        GError **error);
GVariant *ev_kdeconnect_notification_devices(GDBusConnection *session_bus, GError **error);
GVariant *ev_kdeconnect_active_notifications(GDBusConnection *session_bus,
                                             const char *device_id, GError **error);
GVariant *ev_kdeconnect_notification_properties(GDBusConnection *session_bus,
                                                const char *device_id, const char *remote_id,
                                                GError **error);
gboolean ev_kdeconnect_send_reply(GDBusConnection *session_bus, const char *device_id,
                                  const char *reply_id, const char *text, GError **error);
gboolean ev_kdeconnect_dismiss(GDBusConnection *session_bus, const char *device_id,
                               const char *remote_id, GError **error);

typedef struct _EvKdeConnectMonitor EvKdeConnectMonitor;
EvKdeConnectMonitor *ev_kdeconnect_monitor_new(GDBusConnection *session_bus,
                                               const char *device_id,
                                               EvPhoneNotificationFunc callback,
                                               gpointer user_data, GDestroyNotify destroy);
gboolean ev_kdeconnect_monitor_start(EvKdeConnectMonitor *monitor, GError **error);
void ev_kdeconnect_monitor_stop(EvKdeConnectMonitor *monitor);
void ev_kdeconnect_monitor_free(EvKdeConnectMonitor *monitor);

char *ev_app_prefix(const char *device,const char *bundle);
#endif
