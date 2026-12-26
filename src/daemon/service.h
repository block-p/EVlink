#ifndef EVLINK_DAEMON_SERVICE_H
#define EVLINK_DAEMON_SERVICE_H

#include "evlink/database.h"
#include "evlink/bluez.h"
#include "evlink/mirroring.h"
#include "evlink/calls.h"
#include "evlink/notifications.h"

#include <gio/gio.h>

typedef struct {
    EvDatabase database;
    EvBluez bluez;
    EvMirror mirror;
    EvCallManager *calls;
    EvNotificationStore *notification_store;
    EvKdeConnectMonitor *kde_notifications;
    GHashTable *ancs_clients;
    gboolean notifications_enabled;
    gboolean stopping;
    guint android_poll_source;
    gboolean android_poll_busy;
    guint android_poll_generation;
    char *android_default_serial;
    char *android_verified_serial;
    char *android_last_error;
    GHashTable *android_suppressed;
    guint notification_retry_source;
    guint notification_reconnect_source;
    guint notification_bluez_subscription;
    guint notification_om_subscription;
    guint notification_om_removed_subscription;
    guint logind_sleep_subscription;
    guint resume_reconnect_source;
    guint auto_refresh_source;
    gint64 last_auto_refresh_real;
    gint64 auto_connect_next_at;
    guint auto_connect_retry_delay;
    gboolean auto_connect_busy;
    char *auto_connect_path;
    GCancellable *auto_connect_cancel;
    char *auto_connect_suppressed_path;
    char *auto_connect_connected_path;
    gint64 auto_connect_connected_since;
    guint auto_connect_rapid_drops;
    gboolean auto_connect_ios_dial_used;
    char *notification_target;
    char *notification_status;
    gboolean notification_target_manual;
    guint notification_generation;
    EvAncsSolicitation *ancs_solicitation;
    char *ancs_solicitation_device;
    char *ancs_solicitation_error;
    guint ancs_solicitation_generation;
    guint ancs_watchdog_source;
    gboolean ancs_solicitation_starting;
    GDBusConnection *connection;
    guint registration_id;
    GHashTable *pair_jobs;
    GMutex pair_lock;
    char *pairing_device_path;
    char *pairing_failed_path;
    char *call_device;
    guint app_watch;
    gboolean app_running;
    gint64 app_launch_until;
    char *pending_open_kind;
    char *pending_open_device;
    char *pending_open_target;
    char *pending_open_notification;
    GHashTable *clients;
    GCancellable *shutdown;
    GMutex obex_lock;
    GCond obex_cond;
    guint active_obex_jobs;
    guint next_pair_job_id;
    gboolean pair_lock_initialized;
    gboolean obex_lock_initialized;
} EvlinkService;

gboolean evlink_service_start(EvlinkService *service, GError **error);
void evlink_service_stop(EvlinkService *service);
char *set_notification_target(EvlinkService *service, const char *target, GError **error);
void notification_device_removed(EvlinkService *service, const char *id);
void evlink_service_request_open(EvlinkService *service, const char *kind, const char *device_id,
                                 const char *target_id, const char *notification_id);

void alerts_init(void);
void alert_phone(EvlinkService *service,const EvPhoneNotification *event);
void alert_call(EvlinkService *service);
void alert_sms(EvlinkService *service,const char *device,const char *number,const char *name,const char *body,const char *stamp);
void alerts_clear(void);
#endif
