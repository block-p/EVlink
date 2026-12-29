#ifndef EVLINK_ANDROID_H
#define EVLINK_ANDROID_H

#include <gio/gio.h>

/* Return a(ss) entries containing the ADB serial and state. */
GVariant *ev_android_list_adb_devices(GError **error);
GVariant *ev_android_parse_adb_devices(const char *output);

/* One active Android notification parsed from `dumpsys notification --noredact`.
 * This backend needs only ADB debugging authorization, not an on-phone helper app. */
typedef struct {
    char *key;
    char *package;
    char *app_name;
    char *title;
    char *subtitle;
    char *text;
    char *positive_label;
    char *negative_label;
    gboolean ongoing;
} EvAndroidNotification;

void ev_android_notification_free(EvAndroidNotification *notification);
GPtrArray *ev_android_parse_notifications(const char *output);
/* Runs adb synchronously with a bounded timeout. Intended for worker threads. */
GPtrArray *ev_android_list_notifications(const char *serial, GError **error);

char *ev_android_reply(const char *serial,const char *key,const char *stamp,const char *body,GError **error);
char *ev_android_power(const char *serial);
#endif
