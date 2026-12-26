#include "evlink/notifications.h"

#include <string.h>

#define BLUEZ_NAME "org.bluez"
#define BLUEZ_ROOT "/"
#define BLUEZ_OM "org.freedesktop.DBus.ObjectManager"
#define BLUEZ_GATT "org.bluez.GattCharacteristic1"
#define DBUS_PROPERTIES "org.freedesktop.DBus.Properties"
#define ANCS_SERVICE "7905F431-B5CE-4E99-A40F-4B1E122D00D0"
#define ANCS_NS "9FBF120D-6301-42D9-8C58-25E699A21DBD"
#define ANCS_CP "69D1D8F3-45E1-49A8-9821-9BBDFDAAD9D9"
#define ANCS_DS "22EAC6E9-24D6-4BB5-BE44-B36ACE7C7BFB"
#define KDE_NAME "org.kde.kdeconnect"
#define KDE_DAEMON_PATH "/modules/kdeconnect"
#define KDE_DAEMON_IFACE "org.kde.kdeconnect.daemon"
#define KDE_DEVICE_IFACE "org.kde.kdeconnect.device"
#define KDE_NOTIFICATIONS_IFACE "org.kde.kdeconnect.device.notifications"
#define KDE_NOTIFICATION_IFACE "org.kde.kdeconnect.device.notifications.notification"

char *ev_extract_otp_code(const char *text) {
    if (!text || !g_utf8_validate(text, -1, NULL)) return NULL;
    g_autoptr(GString) norm = g_string_new(NULL);
    for (const char *p = text; *p; p = g_utf8_next_char(p)) {
        gunichar cp = g_utf8_get_char(p);
        int digit = g_unichar_digit_value(cp);
        if (digit >= 0) g_string_append_c(norm, (char)('0' + digit));
        else g_string_append_unichar(norm, cp);
    }
    const char *keyword = "(?:\\b(?:otp|code|verification|passcode|2fa|pin|auth|token|login)\\b|"
                          "کد|تایید|تأیید|رمز|ورود|اعتبارسنجی|یکبار|احراز)";
    const char *number = "(?<![0-9A-Za-z+])([0-9]{3}-[0-9]{3}|[0-9]{4,8})(?![0-9A-Za-z])";
    /* Prefer a labelled value over a number preceding a later keyword. */
    const char *gap = "[^0-9.!?\\n]{0,20}";
    g_autofree char *after = g_strconcat("(?:\\bG-|", keyword, gap, ")", number, NULL);
    g_autofree char *before = g_strconcat(number, gap, keyword, NULL);
    const char *patterns[] = {after, before};
    for (guint i = 0; i < G_N_ELEMENTS(patterns); i++) {
        g_autoptr(GRegex) regex = g_regex_new(patterns[i], G_REGEX_CASELESS, 0, NULL);
        g_autoptr(GMatchInfo) match = NULL;
        if (g_regex_match(regex, norm->str, 0, &match)) {
            char *code = g_match_info_fetch(match, 1);
            char *dash = strchr(code, '-');
            if (dash) memmove(dash, dash + 1, strlen(dash));
            return code;
        }
    }
    return NULL;
}

#define ANCS_TIMEOUT_SECONDS 8
#define ANCS_ADVERTISEMENT_MAX_SECONDS 180U

typedef struct {
    guint32 uid;
    guint8 event;
    guint8 flags;
} AncsPending;

struct _EvAncsClient {
    gatomicrefcount refs;
    GDBusConnection *bus;
    char *device_path;
    char *notification_path;
    char *control_path;
    char *data_path;
    guint notification_subscription;
    guint data_subscription;
    guint device_subscription;
    gboolean notification_notifying;
    gboolean data_notifying;
    gboolean started;
    gboolean fetching;
    gboolean attributes_supported;
    gboolean authorized;
    gboolean services_resolved;
    gboolean link_live;
    gboolean probe_active;
    char *authorization_error;
    guint probe_timeout_id;
    guint probe_retry_id;
    GByteArray *probe_response;
    gboolean has_current;
    guint timeout_id;
    GCancellable *cancellable;
    GQueue pending;
    GByteArray *response;
    guint32 response_uid;
    guint seen_attributes;
    char *attribute_values[8];
    GHashTable *known_flags;
    EvPhoneNotificationFunc callback;
    gpointer user_data;
    GDestroyNotify destroy;
};

typedef enum {
    ANCS_ADVERTISEMENT_IDLE,
    ANCS_ADVERTISEMENT_REGISTERING,
    ANCS_ADVERTISEMENT_ACTIVE,
    ANCS_ADVERTISEMENT_STOPPING
} AncsAdvertisementState;

struct _EvAncsSolicitation {
    gatomicrefcount refs;
    GDBusConnection *bus;
    char *adapter_path;
    char *object_path;
    GDBusNodeInfo *node;
    guint registration_id;
    guint16 timeout_seconds;
    AncsAdvertisementState state;
    gboolean stop_requested;
    gboolean registered;
    gboolean compact;
    gboolean fallback_attempted;
};

struct _EvNotificationStore {
    GHashTable *records;
    guint64 sequence;
    EvNotificationStoreChangedFunc changed;
    gpointer user_data;
};

struct _EvKdeConnectMonitor {
    gatomicrefcount refs;
    GDBusConnection *bus;
    GCancellable *cancellable;
    guint device_list_subscription;
    GHashTable *device_subscriptions;
    char *device_id;
    guint generation;
    gboolean started;
    EvPhoneNotificationFunc callback;
    gpointer user_data;
    GDestroyNotify destroy;
};

static GQuark notifications_error_quark(void) {
    return g_quark_from_static_string("evlink-notifications-error");
}

static void set_unavailable_error(GError **error, const char *what) {
    g_set_error(error, notifications_error_quark(), 1, "%s is unavailable", what);
}

static GVariant *bluez_managed_objects(GDBusConnection *bus, GError **error) {
    GVariant *reply = g_dbus_connection_call_sync(bus, BLUEZ_NAME, BLUEZ_ROOT, BLUEZ_OM,
        "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    if (reply == NULL) return NULL;
    GVariant *objects = NULL;
    g_variant_get(reply, "(@a{oa{sa{sv}}})", &objects);
    g_variant_unref(reply);
    return objects;
}

static char *find_characteristic(GVariant *objects, const char *device_path, const char *uuid) {
    GVariantIter iter;
    const char *path = NULL;
    GVariant *interfaces = NULL;
    g_variant_iter_init(&iter, objects);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        if (g_str_has_prefix(path, device_path) && path[strlen(device_path)] == '/') {
            GVariant *props = g_variant_lookup_value(interfaces, BLUEZ_GATT, G_VARIANT_TYPE("a{sv}"));
            if (props != NULL) {
                const char *candidate = NULL;
                gboolean matches = g_variant_lookup(props, "UUID", "&s", &candidate) &&
                    g_ascii_strcasecmp(candidate, uuid) == 0;
                g_variant_unref(props);
                if (matches) {
                    char *found = g_strdup(path);
                    g_variant_unref(interfaces);
                    return found;
                }
            }
        }
        g_variant_unref(interfaces);
    }
    return NULL;
}

static void ancs_unref(EvAncsClient *client);

static EvAncsClient *ancs_ref(EvAncsClient *client) {
    g_atomic_ref_count_inc(&client->refs);
    return client;
}

static void clear_attribute_values(EvAncsClient *client) {
    for (guint i = 0; i < G_N_ELEMENTS(client->attribute_values); i++) {
        g_clear_pointer(&client->attribute_values[i], g_free);
    }
    client->seen_attributes = 0;
    g_byte_array_set_size(client->response, 0);
}

static const char *ancs_friendly_app_name(const char *identifier) {
    if (identifier == NULL) return "";
    if (g_str_equal(identifier, "com.apple.MobileSMS")) return "Messages";
    if (g_str_equal(identifier, "com.apple.mobilemail")) return "Mail";
    if (g_str_equal(identifier, "com.apple.mobilephone")) return "Phone";
    if (g_str_equal(identifier, "com.apple.MobileCal")) return "Calendar";
    if (g_str_equal(identifier, "com.apple.reminders")) return "Reminders";
    if (g_str_equal(identifier, "com.apple.mobileslideshow")) return "Photos";
    if (g_str_equal(identifier, "com.apple.AppStore")) return "App Store";
    if (g_str_equal(identifier, "com.apple.Preferences")) return "Settings";
    if (g_str_equal(identifier, "com.apple.Maps")) return "Maps";
    if (g_str_equal(identifier, "com.apple.mobiletimer")) return "Clock";
    if (g_str_equal(identifier, "com.apple.Health")) return "Health";
    if (g_str_equal(identifier, "com.apple.mobilesafari")) return "Safari";
    if (g_str_equal(identifier, "com.apple.Music")) return "Music";
    if (g_str_equal(identifier, "com.apple.podcasts")) return "Podcasts";
    static const char *apps[][2]={
        {"ph.telegra.Telegraph","Telegram"},{"com.google.ios.youtube","YouTube"},
        {"net.whatsapp.WhatsApp","WhatsApp"},{"com.burbn.instagram","Instagram"},
        {"com.google.Gmail","Gmail"},{"com.google.GoogleMobile","Google"},
        {"com.atebits.Tweetie2","X"},{"com.facebook.Messenger","Messenger"},
        {"org.whispersystems.signal","Signal"},{"com.hammerandchisel.discord","Discord"},
        {"com.openai.chat","ChatGPT"},{"com.spotify.client","Spotify"}
    };
    for (guint i=0;i<G_N_ELEMENTS(apps);i++)
        if (!g_ascii_strcasecmp(identifier,apps[i][0])) return apps[i][1];
    return "iPhone";
}

static void emit_ancs_event(EvAncsClient *client, guint8 event, guint32 uid, guint8 flags) {
    if (client->callback == NULL) return;
    char uid_text[16];
    g_snprintf(uid_text, sizeof(uid_text), "%u", uid);
    EvPhoneNotification value = {
        .source = EV_NOTIFICATION_SOURCE_IOS_ANCS,
        .event = event == 0 ? EV_NOTIFICATION_ADDED :
                 event == 1 ? EV_NOTIFICATION_MODIFIED : EV_NOTIFICATION_REMOVED,
        .device_id = client->device_path,
        .remote_id = uid_text,
        .uid = uid,
        .event_flags = flags,
    };
    if (event != 2) {
        value.app_identifier = client->attribute_values[0];
        value.app_name = ancs_friendly_app_name(client->attribute_values[0]);
        value.title = client->attribute_values[1];
        value.subtitle = client->attribute_values[2];
        value.body = client->attribute_values[3];
        value.date = client->attribute_values[5];
        value.positive_action_label = client->attribute_values[6];
        value.negative_action_label = client->attribute_values[7];
    }
    client->callback(&value, client->user_data);
}

static void ancs_timeout(EvAncsClient *client) {
    if (client->timeout_id != 0) {
        g_source_remove(client->timeout_id);
        client->timeout_id = 0;
    }
}

static void ancs_finish_current(EvAncsClient *client, gboolean deliver) {
    ancs_timeout(client);
    if (deliver && client->has_current && !g_queue_is_empty(&client->pending)) {
        AncsPending *pending = g_queue_peek_head(&client->pending);
        emit_ancs_event(client, pending->event, pending->uid, pending->flags);
    }
    if (!g_queue_is_empty(&client->pending)) g_free(g_queue_pop_head(&client->pending));
    client->fetching = FALSE;
    client->has_current = FALSE;
    clear_attribute_values(client);
}

static void ancs_drain(EvAncsClient *client);

static gboolean ancs_request_timeout(gpointer data) {
    EvAncsClient *client = data;
    client->timeout_id = 0;
    if (client->fetching) ancs_finish_current(client, TRUE);
    ancs_drain(client);
    return G_SOURCE_REMOVE;
}

static guint attribute_bit(guint8 attr) {
    return 1U << attr;
}

void ev_ancs_build_attributes_request(guint32 uid,
                                      guint8 out[EV_ANCS_ATTRIBUTES_REQUEST_SIZE]) {
    g_return_if_fail(out != NULL);
    const guint8 request[EV_ANCS_ATTRIBUTES_REQUEST_SIZE] = {
        0, (guint8)(uid & 0xffU), (guint8)((uid >> 8U) & 0xffU),
        (guint8)((uid >> 16U) & 0xffU), (guint8)((uid >> 24U) & 0xffU),
        0,
        1, 0x00, 0x04,
        2, 0x00, 0x04,
        3, 0x00, 0x04,
        5, 6, 7
    };
    memcpy(out, request, sizeof request);
}

gboolean ev_ancs_action_supported(guint8 event_flags, EvNotificationAction action) {
    if (action == EV_NOTIFICATION_ACTION_POSITIVE) return (event_flags & (1U << 3U)) != 0;
    if (action == EV_NOTIFICATION_ACTION_NEGATIVE) return (event_flags & (1U << 4U)) != 0;
    return FALSE;
}

guint8 ev_ancs_action_id(EvNotificationAction action) {
    return action == EV_NOTIFICATION_ACTION_POSITIVE ? (guint8)0 : (guint8)1;
}

/* ANCS returns one tuple for every requested attribute, in request order, with
 * an empty value when an attribute is missing. Wait for all requested tuples
 * (including Date and both action labels) so a multi-fragment response is not
 * delivered before its trailing attributes arrive. */
static const guint expected_attribute_mask =
    (1U << 0) | (1U << 1) | (1U << 2) | (1U << 3) |
    (1U << 5) | (1U << 6) | (1U << 7);

static void ancs_parse_response(EvAncsClient *client) {
    guint8 header[5] = {0};
    guint32 uid = GUINT32_TO_LE(client->response_uid);
    memcpy(header + 1, &uid, sizeof uid);
    /* Discard stale fragments as soon as their prefix differs, including
     * short trailing fragments that could otherwise swallow the next header. */
    if (memcmp(client->response->data, header, MIN(client->response->len, sizeof header))) {
        g_byte_array_set_size(client->response, 0);
        return;
    }
    if (client->response->len < sizeof header) return;
    gsize offset = 5;
    while (offset + 3 <= client->response->len) {
        guint8 attr = client->response->data[offset];
        guint16 length = (guint16)client->response->data[offset + 1] |
                         (guint16)((guint16)client->response->data[offset + 2] << 8U);
        if (offset + 3U + length > client->response->len) break;
        if (attr < G_N_ELEMENTS(client->attribute_values)) {
            g_free(client->attribute_values[attr]);
            client->attribute_values[attr] = g_utf8_make_valid(
                (const char *)&client->response->data[offset + 3], (gssize)length);
            client->seen_attributes |= attribute_bit(attr);
        }
        offset += 3U + length;
    }
    if ((client->seen_attributes & expected_attribute_mask) == expected_attribute_mask) {
        ancs_finish_current(client, TRUE);
        ancs_drain(client);
    }
}

static gboolean ancs_probe_consume(EvAncsClient *client);
static void ancs_probe_idle(EvAncsClient *client);
static void ancs_probe_schedule_retry(EvAncsClient *client, guint seconds);
static void ancs_probe_record_error(EvAncsClient *client, const char *message);

static void ancs_update_link_live(EvAncsClient *client) {
    client->link_live = client != NULL && client->started && client->services_resolved &&
        client->notification_notifying &&
        (!client->attributes_supported || client->data_notifying);
}

static gboolean ancs_strings_contains(GVariant *strings, const char *needle) {
    if (strings == NULL || needle == NULL) return FALSE;
    GVariantIter iterator;
    const char *item = NULL;
    g_variant_iter_init(&iterator, strings);
    while (g_variant_iter_next(&iterator, "&s", &item)) {
        if (g_str_equal(item, needle)) return TRUE;
    }
    return FALSE;
}

static void ancs_device_changed(GDBusConnection *connection, const char *sender,
                                const char *object_path, const char *interface_name,
                                const char *signal_name, GVariant *parameters, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)signal_name;
    EvAncsClient *client = user_data;
    const char *changed_interface = NULL;
    GVariant *changed = NULL;
    GVariant *invalidated = NULL;
    g_variant_get(parameters, "(&s@a{sv}@as)", &changed_interface, &changed, &invalidated);
    if (g_str_equal(changed_interface, "org.bluez.Device1")) {
        gboolean value = FALSE;
        gboolean has_value = g_variant_lookup(changed, "ServicesResolved", "b", &value);
        if (has_value) {
            client->services_resolved = value;
        } else if (ancs_strings_contains(invalidated, "ServicesResolved")) {
            client->services_resolved = FALSE;
        }
        has_value = g_variant_lookup(changed, "Connected", "b", &value);
        if ((has_value && !value) || ancs_strings_contains(invalidated, "Connected"))
            client->services_resolved = FALSE;
        if (!client->services_resolved) {
            /* A cached Notifying flag can survive an LE bearer drop. Require
             * the service to be resolved again before treating it as live. */
            client->notification_notifying = FALSE;
            client->data_notifying = FALSE;
        }
        ancs_update_link_live(client);
    }
    g_variant_unref(changed);
    g_variant_unref(invalidated);
}

static void ancs_data_changed(GDBusConnection *connection, const char *sender,
                              const char *object_path, const char *interface_name,
                              const char *signal_name, GVariant *parameters, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)signal_name;
    EvAncsClient *client = user_data;
    const char *changed_interface = NULL;
    GVariant *changed = NULL;
    GVariant *invalidated = NULL;
    g_variant_get(parameters, "(&s@a{sv}@as)", &changed_interface, &changed, &invalidated);
    if (g_str_equal(changed_interface, BLUEZ_GATT)) {
        gboolean notifying = FALSE;
        if (g_variant_lookup(changed, "Notifying", "b", &notifying)) {
            client->data_notifying = notifying;
            ancs_update_link_live(client);
        }
        GVariant *value = g_variant_lookup_value(changed, "Value", G_VARIANT_TYPE("ay"));
        if (value != NULL) {
            gsize length = 0;
            const guint8 *bytes = g_variant_get_fixed_array(value, &length, sizeof(guint8));
            if (length > 0 && client->fetching) {
                g_byte_array_append(client->response, bytes, (guint)MIN(length, G_MAXUINT));
                if (client->response->len > 262144U) {
                    ancs_finish_current(client, FALSE);
                    ancs_drain(client);
                    if (!client->authorized) ancs_probe_schedule_retry(client, 1);
                } else {
                    ancs_parse_response(client);
                }
            } else if (length > 0 && client->probe_active && client->probe_response != NULL) {
                g_byte_array_append(client->probe_response, bytes, (guint)MIN(length, G_MAXUINT));
                if (client->probe_response->len > 4096U) {
                    client->probe_active = FALSE;
                    g_byte_array_set_size(client->probe_response, 0);
                    ancs_probe_record_error(client, "The iPhone sent an oversized ANCS response.");
                    ancs_probe_schedule_retry(client, 5);
                } else if (ancs_probe_consume(client)) {
                    if (client->probe_active) ancs_probe_idle(client);
                }
            }
            g_variant_unref(value);
        }
    }
    g_variant_unref(changed);
    g_variant_unref(invalidated);
}

typedef struct { EvAncsClient *client; guint32 uid; } AncsCallContext;

static void ancs_write_done(GObject *source, GAsyncResult *result, gpointer user_data) {
    AncsCallContext *context = user_data;
    EvAncsClient *client = context->client;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply != NULL) g_variant_unref(reply);
    if (error != NULL) {
        g_warning("ANCS attribute request failed: %s", error->message);
        g_error_free(error);
        if (client->fetching && client->response_uid == context->uid)
            ancs_finish_current(client, TRUE);
        ancs_drain(client);
    }
    ancs_unref(client);
    g_free(context);
}

static const char ancs_probe_app_identifier[] = "com.apple.MobileSMS";

static void ancs_probe_clear_buffers(EvAncsClient *client) {
    if (client->probe_timeout_id != 0) {
        g_source_remove(client->probe_timeout_id);
        client->probe_timeout_id = 0;
    }
    if (client->probe_retry_id != 0) {
        g_source_remove(client->probe_retry_id);
        client->probe_retry_id = 0;
    }
    if (client->probe_response != NULL) g_byte_array_set_size(client->probe_response, 0);
}

static void ancs_probe_idle(EvAncsClient *client) {
    client->authorized = TRUE;
    client->probe_active = FALSE;
    if (client->probe_timeout_id != 0) {
        g_source_remove(client->probe_timeout_id);
        client->probe_timeout_id = 0;
    }
    if (client->probe_retry_id != 0) {
        g_source_remove(client->probe_retry_id);
        client->probe_retry_id = 0;
    }
    g_clear_pointer(&client->authorization_error, g_free);
    if (client->probe_response != NULL) g_byte_array_set_size(client->probe_response, 0);
    ancs_drain(client);
}

static void ancs_probe_record_error(EvAncsClient *client, const char *message) {
    g_free(client->authorization_error);
    client->authorization_error = g_strdup(message != NULL ? message : "ANCS authorization is not available");
}

static void ancs_probe_fail_pending(EvAncsClient *client, const char *message) {
    if (client->probe_timeout_id != 0) {
        g_source_remove(client->probe_timeout_id);
        client->probe_timeout_id = 0;
    }
    client->probe_active = FALSE;
    if (client->probe_response != NULL) g_byte_array_set_size(client->probe_response, 0);
    ancs_probe_record_error(client, message);
    ancs_probe_schedule_retry(client, 5);
}

EvAncsProbeResult ev_ancs_probe_parse(const guint8 *data, gsize length, char **error_message) {
    if (error_message != NULL) *error_message = NULL;
    if (data == NULL || length == 0) return EV_ANCS_PROBE_INCOMPLETE;
    if (data[0] != 1) {
        if (error_message != NULL)
            *error_message = g_strdup("The iPhone sent an invalid ANCS authorization response.");
        return EV_ANCS_PROBE_FAILED;
    }
    if (length < 2) return EV_ANCS_PROBE_INCOMPLETE;
    gsize terminator = 1;
    while (terminator < length && data[terminator] != 0) terminator++;
    if (terminator >= length) return EV_ANCS_PROBE_INCOMPLETE;
    gsize app_length = terminator - 1;
    if (app_length != sizeof(ancs_probe_app_identifier) - 1U ||
        memcmp(&data[1], ancs_probe_app_identifier, app_length) != 0) {
        if (error_message != NULL)
            *error_message = g_strdup("The iPhone answered the ANCS probe for a different app.");
        return EV_ANCS_PROBE_FAILED;
    }
    gsize offset = terminator + 1;
    if (offset + 3U > length) return EV_ANCS_PROBE_INCOMPLETE;
    if (data[offset] != 0) {
        if (error_message != NULL)
            *error_message = g_strdup("The iPhone sent an unexpected ANCS app attribute.");
        return EV_ANCS_PROBE_FAILED;
    }
    gsize attribute_length = (gsize)data[offset + 1U] | ((gsize)data[offset + 2U] << 8U);
    if (offset + 3U + attribute_length > length) return EV_ANCS_PROBE_INCOMPLETE;
    if (offset + 3U + attribute_length != length) {
        if (error_message != NULL)
            *error_message = g_strdup("The iPhone sent an invalid ANCS authorization response.");
        return EV_ANCS_PROBE_FAILED;
    }
    return EV_ANCS_PROBE_AUTHORIZED;
}

/* Returns TRUE once the probe is no longer in flight (authorized or failed). */
static gboolean ancs_probe_consume(EvAncsClient *client) {
    if (client->probe_response == NULL || client->probe_response->len == 0) return FALSE;
    char *message = NULL;
    EvAncsProbeResult result = ev_ancs_probe_parse(client->probe_response->data,
        client->probe_response->len, &message);
    if (result == EV_ANCS_PROBE_INCOMPLETE) return FALSE;
    if (result == EV_ANCS_PROBE_FAILED)
        ancs_probe_fail_pending(client, message != NULL ? message :
            "The iPhone sent an invalid ANCS authorization response.");
    g_free(message);
    return TRUE;
}

static gboolean ancs_probe_timeout_cb(gpointer data) {
    EvAncsClient *client = data;
    client->probe_timeout_id = 0;
    if (client->probe_active && client->started) {
        client->probe_active = FALSE;
        if (client->probe_response != NULL) g_byte_array_set_size(client->probe_response, 0);
        ancs_probe_record_error(client, "No ANCS authorization response yet. Unlock the iPhone and allow Share System Notifications.");
        ancs_probe_schedule_retry(client, 5);
    }
    return G_SOURCE_REMOVE;
}

static void ancs_probe_write(EvAncsClient *client);

static gboolean ancs_probe_retry_cb(gpointer data) {
    EvAncsClient *client = data;
    client->probe_retry_id = 0;
    if (client->started && client->attributes_supported && !client->authorized)
        ancs_probe_write(client);
    return G_SOURCE_REMOVE;
}

static void ancs_probe_schedule_retry(EvAncsClient *client, guint seconds) {
    if (client->probe_retry_id != 0 || !client->started || client->authorized) return;
    client->probe_retry_id = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, seconds,
        ancs_probe_retry_cb, ancs_ref(client), (GDestroyNotify)ancs_unref);
}

static gboolean ancs_error_denies_permission(const GError *error) {
    if (error == NULL) return FALSE;
    g_autofree char *remote = g_dbus_error_get_remote_error(error);
    if (remote != NULL && (g_str_has_suffix(remote, "NotPermitted") ||
                           g_str_has_suffix(remote, "NotAuthorized")))
        return TRUE;
    if (error->message == NULL) return FALSE;
    char *message = g_ascii_strdown(error->message, -1);
    gboolean denied = strstr(message, "not permitted") != NULL ||
        strstr(message, "not authorized") != NULL ||
        strstr(message, "not authorised") != NULL;
    g_free(message);
    return denied;
}

static void ancs_probe_write_done(GObject *source, GAsyncResult *result, gpointer user_data) {
    AncsCallContext *context = user_data;
    EvAncsClient *client = context->client;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply != NULL) g_variant_unref(reply);
    if (error != NULL) {
        if (client->started && !client->authorized && client->probe_active) {
            g_autofree char *remote = g_dbus_error_get_remote_error(error);
            if (ancs_error_denies_permission(error)) {
                ancs_probe_record_error(client,
                    "Allow Share System Notifications for this computer on the iPhone.");
            } else if (remote != NULL && g_str_has_suffix(remote, "NotConnected")) {
                ancs_probe_record_error(client, "The iPhone LE link is not connected yet.");
            } else {
                char *message = g_strdup_printf("ANCS authorization probe failed: %.160s",
                                                error->message);
                ancs_probe_record_error(client, message);
                g_free(message);
            }
            if (client->probe_timeout_id != 0) {
                g_source_remove(client->probe_timeout_id);
                client->probe_timeout_id = 0;
            }
            client->probe_active = FALSE;
            if (client->probe_response != NULL) g_byte_array_set_size(client->probe_response, 0);
            ancs_probe_schedule_retry(client, 5);
        }
        g_clear_error(&error);
    }
    ancs_unref(client);
    g_free(context);
}

static void ancs_probe_write(EvAncsClient *client) {
    if (!client->started || !client->attributes_supported || client->control_path == NULL ||
        client->authorized || client->probe_active) return;
    if (client->fetching) {
        ancs_probe_schedule_retry(client, 1);
        return;
    }
    if (client->probe_retry_id != 0) {
        g_source_remove(client->probe_retry_id);
        client->probe_retry_id = 0;
    }
    if (client->probe_response == NULL) client->probe_response = g_byte_array_new();
    else g_byte_array_set_size(client->probe_response, 0);
    GByteArray *request = g_byte_array_new();
    guint8 command = 1;
    g_byte_array_append(request, &command, 1);
    g_byte_array_append(request, (const guint8 *)ancs_probe_app_identifier,
                        (guint)(sizeof ancs_probe_app_identifier));
    guint8 attribute = 0;
    g_byte_array_append(request, &attribute, 1);
    client->probe_active = TRUE;
    client->probe_timeout_id = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, ANCS_TIMEOUT_SECONDS,
        ancs_probe_timeout_cb, ancs_ref(client), (GDestroyNotify)ancs_unref);
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "type", g_variant_new_string("request"));
    AncsCallContext *context = g_new0(AncsCallContext, 1);
    context->client = ancs_ref(client);
    g_dbus_connection_call(client->bus, BLUEZ_NAME, client->control_path, BLUEZ_GATT,
        "WriteValue", g_variant_new("(@ay@a{sv})", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE,
            request->data, request->len, sizeof(guint8)), g_variant_builder_end(&options)),
        G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, client->cancellable,
        ancs_probe_write_done, context);
    g_byte_array_unref(request);
}

static void ancs_drain(EvAncsClient *client) {
    if (!client->started || client->fetching || g_queue_is_empty(&client->pending)) return;
    AncsPending *pending = g_queue_peek_head(&client->pending);
    if (pending->event == 2 || !client->attributes_supported) {
        emit_ancs_event(client, pending->event, pending->uid, pending->flags);
        g_free(g_queue_pop_head(&client->pending));
        ancs_drain(client);
        return;
    }
    /* ANCS allows only one outstanding Control Point request. Wait for the
     * authorization probe or its scheduled retry before fetching content. */
    if (client->probe_active) return;
    if (!client->authorized) {
        if (client->probe_retry_id == 0) ancs_probe_schedule_retry(client, 1);
        return;
    }
    client->fetching = TRUE;
    client->has_current = TRUE;
    client->response_uid = pending->uid;
    clear_attribute_values(client);
    guint8 request[EV_ANCS_ATTRIBUTES_REQUEST_SIZE];
    ev_ancs_build_attributes_request(pending->uid, request);
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "type", g_variant_new_string("request"));
    AncsCallContext *context = g_new0(AncsCallContext, 1);
    context->uid = pending->uid;
    context->client = ancs_ref(client);
    g_dbus_connection_call(client->bus, BLUEZ_NAME, client->control_path, BLUEZ_GATT,
        "WriteValue", g_variant_new("(@ay@a{sv})", g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE,
            request, G_N_ELEMENTS(request), sizeof(guint8)), g_variant_builder_end(&options)),
        G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, client->cancellable,
        ancs_write_done, context);
    client->timeout_id = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, ANCS_TIMEOUT_SECONDS,
        ancs_request_timeout, ancs_ref(client), (GDestroyNotify)ancs_unref);
}

static void ancs_notification_changed(GDBusConnection *connection, const char *sender,
                                      const char *object_path, const char *interface_name,
                                      const char *signal_name, GVariant *parameters, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)signal_name;
    EvAncsClient *client = user_data;
    const char *changed_interface = NULL;
    GVariant *changed = NULL;
    GVariant *invalidated = NULL;
    g_variant_get(parameters, "(&s@a{sv}@as)", &changed_interface, &changed, &invalidated);
    if (g_str_equal(changed_interface, BLUEZ_GATT)) {
        gboolean notifying = FALSE;
        if (g_variant_lookup(changed, "Notifying", "b", &notifying)) {
            client->notification_notifying = notifying;
            ancs_update_link_live(client);
        }
        GVariant *value = g_variant_lookup_value(changed, "Value", G_VARIANT_TYPE("ay"));
        if (value != NULL) {
            gsize length = 0;
            const guint8 *bytes = g_variant_get_fixed_array(value, &length, sizeof(guint8));
            for (gsize offset = 0; length >= offset + 8; offset += 8) {
                guint8 event = bytes[offset];
                guint8 flags = bytes[offset + 1];
                guint32 uid = (guint32)bytes[offset + 4] |
                    ((guint32)bytes[offset + 5] << 8U) | ((guint32)bytes[offset + 6] << 16U) |
                    ((guint32)bytes[offset + 7] << 24U);
                if (event <= 2) {
                    /* The head belongs to the active Control Point request. */
                    GList *waiting = client->pending.head;
                    if (client->fetching) waiting = waiting->next;
                    if (event == 2) {
                        g_hash_table_remove(client->known_flags, GUINT_TO_POINTER(uid));
                        if (client->fetching && client->response_uid == uid)
                            client->has_current = FALSE;
                        for (GList *it = waiting, *next; it; it = next) {
                            next = it->next;
                            AncsPending *item = it->data;
                            if (item->uid == uid) {
                                g_queue_delete_link(&client->pending, it);
                                g_free(item);
                            }
                        }
                        emit_ancs_event(client, event, uid, flags);
                        continue;
                    }
                    g_hash_table_insert(client->known_flags, GUINT_TO_POINTER(uid),
                                        GUINT_TO_POINTER((guint)flags + 1U));
                    AncsPending *pending = g_new0(AncsPending, 1);
                    pending->uid = uid;
                    pending->event = event;
                    pending->flags = flags;
                    GList *backlog = waiting;
                    while (backlog && !(((AncsPending *)backlog->data)->flags & 4U))
                        backlog = backlog->next;
                    g_queue_insert_before(&client->pending, (flags & 4U) ? NULL : backlog, pending);
                    if (client->pending.length > 256U) {
                        GList *drop = backlog ? backlog : ((flags & 4U) ? client->pending.tail : waiting);
                        g_free(drop->data);
                        g_queue_delete_link(&client->pending, drop);
                    }
                    ancs_drain(client);
                }
            }
            g_variant_unref(value);
        }
    }
    g_variant_unref(changed);
    g_variant_unref(invalidated);
}

EvAncsClient *ev_ancs_client_new(GDBusConnection *system_bus, const char *device_path,
                                 EvPhoneNotificationFunc callback, gpointer user_data,
                                 GDestroyNotify destroy) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(system_bus), NULL);
    g_return_val_if_fail(g_variant_is_object_path(device_path), NULL);
    EvAncsClient *client = g_new0(EvAncsClient, 1);
    g_atomic_ref_count_init(&client->refs);
    client->bus = g_object_ref(system_bus);
    client->device_path = g_strdup(device_path);
    client->callback = callback;
    client->user_data = user_data;
    client->destroy = destroy;
    client->response = g_byte_array_new();
    client->known_flags = g_hash_table_new(g_direct_hash, g_direct_equal);
    client->cancellable = g_cancellable_new();
    g_queue_init(&client->pending);
    return client;
}

gboolean ev_ancs_client_start(EvAncsClient *client, GError **error) {
    g_return_val_if_fail(client != NULL, FALSE);
    if (client->started) return TRUE;
    if (g_cancellable_is_cancelled(client->cancellable)) {
        g_clear_object(&client->cancellable);
        client->cancellable = g_cancellable_new();
    }
    GVariant *objects = bluez_managed_objects(client->bus, error);
    if (objects == NULL) return FALSE;
    client->notification_path = find_characteristic(objects, client->device_path, ANCS_NS);
    client->control_path = find_characteristic(objects, client->device_path, ANCS_CP);
    client->data_path = find_characteristic(objects, client->device_path, ANCS_DS);
    gboolean device_present = FALSE;
    gboolean device_connected = TRUE;
    gboolean device_resolved = TRUE;
    GVariant *interfaces = g_variant_lookup_value(objects, client->device_path,
                                                  G_VARIANT_TYPE("a{sa{sv}}"));
    if (interfaces != NULL) {
        GVariant *device_props = g_variant_lookup_value(interfaces, "org.bluez.Device1",
                                                        G_VARIANT_TYPE("a{sv}"));
        if (device_props != NULL) {
            device_present = TRUE;
            if (!g_variant_lookup(device_props, "Connected", "b", &device_connected))
                device_connected = TRUE;
            if (!g_variant_lookup(device_props, "ServicesResolved", "b", &device_resolved))
                device_resolved = TRUE;
            g_variant_unref(device_props);
        }
        g_variant_unref(interfaces);
    }
    g_variant_unref(objects);
    if (device_present && (!device_connected || !device_resolved)) {
        g_set_error_literal(error, notifications_error_quark(), 2,
                            "The phone LE link is not ready (services are not resolved)");
        return FALSE;
    }
    client->services_resolved = device_present ? device_resolved : TRUE;
    if (client->notification_path == NULL) {
        g_set_error_literal(error, notifications_error_quark(), 2,
                            "The connected phone does not expose the ANCS Notification Source");
        return FALSE;
    }
    client->attributes_supported = client->control_path != NULL && client->data_path != NULL;
    if (client->attributes_supported) {
        client->data_subscription = g_dbus_connection_signal_subscribe(client->bus, BLUEZ_NAME,
            DBUS_PROPERTIES, "PropertiesChanged", client->data_path, NULL,
            G_DBUS_SIGNAL_FLAGS_NONE, ancs_data_changed, client, NULL);
    }
    client->notification_subscription = g_dbus_connection_signal_subscribe(client->bus, BLUEZ_NAME,
        DBUS_PROPERTIES, "PropertiesChanged", client->notification_path, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, ancs_notification_changed, client, NULL);
    const char *paths[2];
    guint count = 0;
    if (client->attributes_supported) {
        paths[0] = client->data_path;
        paths[1] = client->notification_path;
        count = 2;
    } else {
        paths[0] = client->notification_path;
        paths[1] = NULL;
        count = 1;
    }
    for (guint i = 0; i < count; i++) {
        GVariant *reply = g_dbus_connection_call_sync(client->bus, BLUEZ_NAME, paths[i], BLUEZ_GATT,
            "StartNotify", NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
        if (reply == NULL) {
            ev_ancs_client_stop(client);
            return FALSE;
        }
        g_variant_unref(reply);
        if (client->attributes_supported && i == 0) client->data_notifying = TRUE;
        else client->notification_notifying = TRUE;
    }
    client->started = TRUE;
    ancs_update_link_live(client);
    client->device_subscription = g_dbus_connection_signal_subscribe(client->bus, BLUEZ_NAME,
        DBUS_PROPERTIES, "PropertiesChanged", client->device_path, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, ancs_device_changed, client, NULL);
    if (client->attributes_supported) ancs_probe_write(client);
    return TRUE;
}

gboolean ev_ancs_client_supports_attributes(const EvAncsClient *client) {
    return client != NULL && client->attributes_supported;
}

gboolean ev_ancs_client_is_live(const EvAncsClient *client) {
    return client != NULL && client->link_live;
}

gboolean ev_ancs_client_is_authorized(const EvAncsClient *client) {
    return client != NULL && client->authorized;
}

const char *ev_ancs_client_authorization_error(const EvAncsClient *client) {
    return client != NULL ? client->authorization_error : NULL;
}

void ev_ancs_client_stop(EvAncsClient *client) {
    if (client == NULL) return;
    if (client->notification_subscription != 0) {
        g_dbus_connection_signal_unsubscribe(client->bus, client->notification_subscription);
        client->notification_subscription = 0;
    }
    if (client->data_subscription != 0) {
        g_dbus_connection_signal_unsubscribe(client->bus, client->data_subscription);
        client->data_subscription = 0;
    }
    if (client->device_subscription != 0) {
        g_dbus_connection_signal_unsubscribe(client->bus, client->device_subscription);
        client->device_subscription = 0;
    }
    ancs_timeout(client);
    ancs_probe_clear_buffers(client);
    client->authorized = FALSE;
    client->probe_active = FALSE;
    g_clear_pointer(&client->authorization_error, g_free);
    if (client->cancellable != NULL) g_cancellable_cancel(client->cancellable);
    const char *paths[2] = {client->data_notifying ? client->data_path : NULL,
                            client->notification_notifying ? client->notification_path : NULL};
    for (guint i = 0; i < G_N_ELEMENTS(paths); i++) {
        if (paths[i] == NULL) continue;
        GError *error = NULL;
        GVariant *reply = g_dbus_connection_call_sync(client->bus, BLUEZ_NAME, paths[i], BLUEZ_GATT,
            "StopNotify", NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &error);
        if (reply != NULL) g_variant_unref(reply);
        g_clear_error(&error);
    }
    while (!g_queue_is_empty(&client->pending)) g_free(g_queue_pop_head(&client->pending));
    client->started = FALSE;
    client->notification_notifying = FALSE;
    client->data_notifying = FALSE;
    client->services_resolved = TRUE;
    client->link_live = FALSE;
    client->fetching = FALSE;
    client->has_current = FALSE;
}

static void ancs_unref(EvAncsClient *client) {
    if (!g_atomic_ref_count_dec(&client->refs)) return;
    ev_ancs_client_stop(client);
    if (client->destroy != NULL) client->destroy(client->user_data);
    g_clear_object(&client->bus);
    g_clear_object(&client->cancellable);
    clear_attribute_values(client);
    g_clear_pointer(&client->response, g_byte_array_unref);
    g_clear_pointer(&client->probe_response, g_byte_array_unref);
    g_clear_pointer(&client->authorization_error, g_free);
    g_clear_pointer(&client->known_flags, g_hash_table_unref);
    g_free(client->device_path);
    g_free(client->notification_path);
    g_free(client->control_path);
    g_free(client->data_path);
    g_free(client);
}

void ev_ancs_client_free(EvAncsClient *client) {
    if (client == NULL) return;
    ev_ancs_client_stop(client);
    ancs_unref(client);
}

gboolean ev_ancs_client_perform_action(EvAncsClient *client, guint32 uid,
                                       EvNotificationAction action, GError **error) {
    g_return_val_if_fail(client != NULL, FALSE);
    if (!client->started || client->control_path == NULL) {
        set_unavailable_error(error, "ANCS notification actions");
        return FALSE;
    }
    if (action != EV_NOTIFICATION_ACTION_POSITIVE && action != EV_NOTIFICATION_ACTION_NEGATIVE) {
        g_set_error_literal(error, notifications_error_quark(), 3, "Unknown ANCS notification action");
        return FALSE;
    }
    gpointer encoded = g_hash_table_lookup(client->known_flags, GUINT_TO_POINTER(uid));
    guint8 flags = encoded != NULL ? (guint8)(GPOINTER_TO_UINT(encoded) - 1U) : 0;
    if (!ev_ancs_action_supported(flags, action)) {
        g_set_error_literal(error, notifications_error_quark(), 3,
                            "The phone did not advertise this notification action");
        return FALSE;
    }
    guint8 action_id = ev_ancs_action_id(action);
    guint8 request[] = {2, (guint8)(uid & 0xffU), (guint8)((uid >> 8U) & 0xffU),
        (guint8)((uid >> 16U) & 0xffU), (guint8)((uid >> 24U) & 0xffU), action_id};
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "type", g_variant_new_string("request"));
    GVariant *reply = g_dbus_connection_call_sync(client->bus, BLUEZ_NAME, client->control_path,
        BLUEZ_GATT, "WriteValue", g_variant_new("(@ay@a{sv})",
            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, request, G_N_ELEMENTS(request), sizeof(guint8)),
            g_variant_builder_end(&options)), G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

static const char ancs_advertisement_xml[] =
    "<node><interface name='org.bluez.LEAdvertisement1'>"
    "<method name='Release'/>"
    "<property name='Type' type='s' access='read'/>"
    "<property name='SolicitUUIDs' type='as' access='read'/>"
    "<property name='ManufacturerData' type='a{qv}' access='read'/>"
    "<property name='ServiceData' type='a{sv}' access='read'/>"
    "<property name='Includes' type='as' access='read'/>"
    "<property name='LocalName' type='s' access='read'/>"
    "<property name='Discoverable' type='b' access='read'/>"
    "<property name='DiscoverableTimeout' type='q' access='read'/>"
    "<property name='MinInterval' type='u' access='read'/>"
    "<property name='MaxInterval' type='u' access='read'/>"
    "</interface></node>";

static const char *const ancs_solicitation_uuids[] = {ANCS_SERVICE, NULL};

static EvAncsSolicitation *ancs_solicitation_ref(EvAncsSolicitation *advertisement) {
    g_atomic_ref_count_inc(&advertisement->refs);
    return advertisement;
}

static void ancs_solicitation_unref(EvAncsSolicitation *advertisement) {
    if (!g_atomic_ref_count_dec(&advertisement->refs)) return;
    if (advertisement->registration_id != 0)
        g_dbus_connection_unregister_object(advertisement->bus, advertisement->registration_id);
    g_clear_pointer(&advertisement->node, g_dbus_node_info_unref);
    g_clear_object(&advertisement->bus);
    g_free(advertisement->adapter_path);
    g_free(advertisement->object_path);
    g_free(advertisement);
}

static gboolean adapter_has_advertising_manager(GVariant *objects, const char *adapter_path) {
    GVariantIter iter;
    const char *path = NULL;
    GVariant *interfaces = NULL;
    gboolean found = FALSE;
    g_variant_iter_init(&iter, objects);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        if (g_str_equal(path, adapter_path)) {
            GVariant *manager = g_variant_lookup_value(interfaces,
                "org.bluez.LEAdvertisingManager1", G_VARIANT_TYPE("a{sv}"));
            found = manager != NULL;
            g_clear_pointer(&manager, g_variant_unref);
            g_variant_unref(interfaces);
            break;
        }
        g_variant_unref(interfaces);
    }
    return found;
}

static GVariant *ancs_advertisement_get_property(GDBusConnection *connection, const char *sender,
                                                 const char *object_path, const char *interface_name,
                                                 const char *property_name, GError **error,
                                                 gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name;
    EvAncsSolicitation *advertisement = user_data;
    if (g_str_equal(property_name, "Type")) return g_variant_new_string("peripheral");
    if (g_str_equal(property_name, "SolicitUUIDs"))
        return g_variant_new_strv(ancs_solicitation_uuids, 1);
    if (g_str_equal(property_name, "ManufacturerData")) {
        static const guint8 bytes[] = {0x50, 0xb0, 0x13, 0xf0};
        GVariantBuilder data;
        g_variant_builder_init(&data, G_VARIANT_TYPE("a{qv}"));
        g_variant_builder_add(&data, "{qv}", (guint16)0xffff,
            g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes, G_N_ELEMENTS(bytes), sizeof(guint8)));
        return g_variant_builder_end(&data);
    }
    if (g_str_equal(property_name, "ServiceData")) {
        GVariantBuilder data;
        g_variant_builder_init(&data, G_VARIANT_TYPE("a{sv}"));
        if (!advertisement->compact) {
            static const guint8 bytes[] = {0x9e, 0x85, 0x39, 0x96};
            g_variant_builder_add(&data, "{sv}", "00009999-0000-1000-8000-00805f9b34fb",
                g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, bytes, G_N_ELEMENTS(bytes), sizeof(guint8)));
        }
        return g_variant_builder_end(&data);
    }
    if (g_str_equal(property_name, "Includes")) {
        if (advertisement->compact) return g_variant_new_strv(NULL, 0);
        const char *includes[] = {"tx-power", NULL};
        return g_variant_new_strv(includes, 1);
    }
    if (g_str_equal(property_name, "LocalName")) return g_variant_new_string("EVlink");
    if (g_str_equal(property_name, "Discoverable")) return g_variant_new_boolean(TRUE);
    if (g_str_equal(property_name, "DiscoverableTimeout"))
        return g_variant_new_uint16(advertisement->timeout_seconds);
    /* Apple QA1931: solicit ANCS at the fast 20 ms advertising interval so a
     * sleeping or out-of-range iPhone sees the request promptly. */
    if (g_str_equal(property_name, "MinInterval") ||
        g_str_equal(property_name, "MaxInterval"))
        return g_variant_new_uint32(20);
    g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY,
                "Unknown ANCS advertisement property %s", property_name);
    return NULL;
}

static void ancs_advertisement_method_call(GDBusConnection *connection, const char *sender,
                                           const char *object_path, const char *interface_name,
                                           const char *method_name, GVariant *parameters,
                                           GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)parameters;
    EvAncsSolicitation *advertisement = user_data;
    if (g_str_equal(method_name, "Release")) {
        advertisement->registered = FALSE;
        if (advertisement->state == ANCS_ADVERTISEMENT_ACTIVE)
            advertisement->state = ANCS_ADVERTISEMENT_IDLE;
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown LE advertisement method: %s", method_name);
}

static const GDBusInterfaceVTable ancs_advertisement_vtable = {
    .method_call = ancs_advertisement_method_call,
    .get_property = ancs_advertisement_get_property,
    .set_property = NULL
};

static void ancs_advertisement_assign_path(EvAncsSolicitation *advertisement) {
    char *uuid = g_uuid_string_random();
    for (char *cursor = uuid; *cursor != '\0'; cursor++) {
        if (*cursor == '-') *cursor = '_';
    }
    g_free(advertisement->object_path);
    advertisement->object_path = g_strdup_printf("/org/evlink/ancs/advert_%s", uuid);
    g_free(uuid);
}

EvAncsSolicitation *ev_ancs_solicitation_new(GDBusConnection *system_bus,
                                             const char *adapter_path,
                                             guint timeout_seconds, GError **error) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(system_bus), NULL);
    if (!g_variant_is_object_path(adapter_path) || !g_str_has_prefix(adapter_path, "/org/bluez/")) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "ANCS solicitation requires a BlueZ adapter object path");
        return NULL;
    }
    if (timeout_seconds == 0) timeout_seconds = ANCS_ADVERTISEMENT_MAX_SECONDS;
    if (timeout_seconds > ANCS_ADVERTISEMENT_MAX_SECONDS) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                    "ANCS advertisement timeout must not exceed %u seconds",
                    ANCS_ADVERTISEMENT_MAX_SECONDS);
        return NULL;
    }
    GVariant *objects = bluez_managed_objects(system_bus, error);
    if (objects == NULL) return NULL;
    gboolean available = adapter_has_advertising_manager(objects, adapter_path);
    g_variant_unref(objects);
    if (!available) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                            "The selected BlueZ adapter does not expose LE advertising");
        return NULL;
    }
    EvAncsSolicitation *advertisement = g_new0(EvAncsSolicitation, 1);
    g_atomic_ref_count_init(&advertisement->refs);
    advertisement->bus = g_object_ref(system_bus);
    advertisement->adapter_path = g_strdup(adapter_path);
    advertisement->timeout_seconds = (guint16)timeout_seconds;
    advertisement->state = ANCS_ADVERTISEMENT_IDLE;
    advertisement->node = g_dbus_node_info_new_for_xml(ancs_advertisement_xml, error);
    if (advertisement->node == NULL) {
        ancs_solicitation_unref(advertisement);
        return NULL;
    }
    ancs_advertisement_assign_path(advertisement);
    return advertisement;
}

typedef struct {
    EvAncsSolicitation *advertisement;
    GTask *task;
} AncsAdvertisementStart;

typedef struct { EvAncsSolicitation *advertisement; } AncsAdvertisementStop;

static void ancs_advertisement_stop_done(GObject *source, GAsyncResult *result, gpointer user_data) {
    AncsAdvertisementStop *context = user_data;
    EvAncsSolicitation *advertisement = context->advertisement;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply != NULL) g_variant_unref(reply);
    g_clear_error(&error);
    advertisement->registered = FALSE;
    advertisement->state = ANCS_ADVERTISEMENT_IDLE;
    if (advertisement->registration_id != 0) {
        g_dbus_connection_unregister_object(advertisement->bus, advertisement->registration_id);
        advertisement->registration_id = 0;
    }
    ancs_solicitation_unref(advertisement);
    g_free(context);
}

static void ancs_solicitation_unexport(EvAncsSolicitation *advertisement) {
    if (advertisement->registration_id != 0) {
        g_dbus_connection_unregister_object(advertisement->bus, advertisement->registration_id);
        advertisement->registration_id = 0;
    }
}

static void ancs_solicitation_unregister(EvAncsSolicitation *advertisement) {
    if (!advertisement->registered) {
        advertisement->state = ANCS_ADVERTISEMENT_IDLE;
        ancs_solicitation_unexport(advertisement);
        return;
    }
    advertisement->state = ANCS_ADVERTISEMENT_STOPPING;
    AncsAdvertisementStop *context = g_new0(AncsAdvertisementStop, 1);
    context->advertisement = ancs_solicitation_ref(advertisement);
    g_dbus_connection_call(advertisement->bus, BLUEZ_NAME, advertisement->adapter_path,
        "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
        g_variant_new("(o)", advertisement->object_path), G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 3000, NULL, ancs_advertisement_stop_done, context);
}

static gboolean ancs_advertisement_can_fallback(const GError *error) {
    if (error == NULL) return FALSE;
    char *remote = g_dbus_error_get_remote_error(error);
    gboolean invalid_length = remote != NULL && g_str_equal(remote, "org.bluez.Error.InvalidLength");
    gboolean controller_refused = FALSE;
    if (remote != NULL && g_str_equal(remote, "org.bluez.Error.Failed")) {
        char *message = g_ascii_strdown(error->message, -1);
        controller_refused = strstr(message, "failed to register advertisement") != NULL;
        g_free(message);
    }
    g_free(remote);
    return invalid_length || controller_refused;
}

static gboolean ancs_advertisement_export(EvAncsSolicitation *advertisement, GError **error) {
    if (advertisement->registration_id != 0) return TRUE;
    advertisement->registration_id = g_dbus_connection_register_object(advertisement->bus,
        advertisement->object_path, advertisement->node->interfaces[0],
        &ancs_advertisement_vtable, advertisement, NULL, error);
    return advertisement->registration_id != 0;
}

static void ancs_advertisement_register_call(AncsAdvertisementStart *context);

static gboolean ancs_dbus_error_equals(const GError *error, const char *name) {
    if (error == NULL || !g_dbus_error_is_remote_error(error)) return FALSE;
    g_autofree char *remote = g_dbus_error_get_remote_error(error);
    return remote != NULL && g_str_equal(remote, name);
}

static gboolean ancs_advertisement_error_timed_out(const GError *error) {
    return error != NULL &&
        (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ||
         g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY));
}

static void ancs_advertisement_release_discard_done(GObject *source, GAsyncResult *result,
                                                    gpointer user_data) {
    (void)user_data;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply != NULL) g_variant_unref(reply);
    g_clear_error(&error);
}

static void ancs_advertisement_release_timed_out(EvAncsSolicitation *advertisement) {
    /* BlueZ keeps a client after our D-Bus call times out. Ask it to drop the
     * registration for this path so the watchdog can register a fresh one. */
    g_dbus_connection_call(advertisement->bus, BLUEZ_NAME, advertisement->adapter_path,
        "org.bluez.LEAdvertisingManager1", "UnregisterAdvertisement",
        g_variant_new("(o)", advertisement->object_path), G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 3000, NULL,
        ancs_advertisement_release_discard_done, NULL);
}

static void ancs_advertisement_register_done(GObject *source, GAsyncResult *result, gpointer user_data) {
    AncsAdvertisementStart *context = user_data;
    EvAncsSolicitation *advertisement = context->advertisement;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply == NULL && ancs_dbus_error_equals(error, "org.bluez.Error.AlreadyExists")) {
        /* BlueZ still holds this path, usually because an earlier registration
         * reply timed out while its asynchronous parse was still pending. */
        g_clear_error(&error);
        advertisement->registered = TRUE;
        advertisement->state = ANCS_ADVERTISEMENT_ACTIVE;
        gboolean cancelled = g_task_return_error_if_cancelled(context->task);
        if (advertisement->stop_requested || cancelled) {
            if (!cancelled)
                g_task_return_new_error(context->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                        "ANCS advertisement was stopped during registration");
            advertisement->stop_requested = FALSE;
            ancs_solicitation_unregister(advertisement);
        } else {
            g_task_return_boolean(context->task, TRUE);
        }
        goto completed;
    }
    if (reply == NULL) {
        if (ancs_advertisement_error_timed_out(error))
            ancs_advertisement_release_timed_out(advertisement);
        gboolean cancelled = g_task_return_error_if_cancelled(context->task);
        if (advertisement->stop_requested || cancelled) {
            advertisement->stop_requested = FALSE;
            advertisement->state = ANCS_ADVERTISEMENT_IDLE;
            ancs_solicitation_unexport(advertisement);
            if (!cancelled)
                g_task_return_new_error(context->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                        "ANCS advertisement was stopped during registration");
            g_clear_error(&error);
            goto completed;
        }
        if (!advertisement->compact && !advertisement->fallback_attempted &&
            ancs_advertisement_can_fallback(error)) {
            advertisement->compact = TRUE;
            advertisement->fallback_attempted = TRUE;
            g_clear_error(&error);
            ancs_solicitation_unexport(advertisement);
            ancs_advertisement_assign_path(advertisement);
            if (ancs_advertisement_export(advertisement, &error)) {
                advertisement->state = ANCS_ADVERTISEMENT_REGISTERING;
                ancs_advertisement_register_call(context);
                return;
            }
        }
        advertisement->state = ANCS_ADVERTISEMENT_IDLE;
        ancs_solicitation_unexport(advertisement);
        if (error == NULL) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                                        "LE advertisement registration failed");
        g_task_return_error(context->task, error);
    } else {
        g_variant_unref(reply);
        advertisement->registered = TRUE;
        advertisement->state = ANCS_ADVERTISEMENT_ACTIVE;
        gboolean cancelled = g_task_return_error_if_cancelled(context->task);
        if (advertisement->stop_requested || cancelled) {
            if (!cancelled)
                g_task_return_new_error(context->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                        "ANCS advertisement was stopped during registration");
            advertisement->stop_requested = FALSE;
            ancs_solicitation_unregister(advertisement);
        } else {
            g_task_return_boolean(context->task, TRUE);
        }
    }
completed:
    g_object_unref(context->task);
    ancs_solicitation_unref(advertisement);
    g_free(context);
}

static void ancs_advertisement_register_call(AncsAdvertisementStart *context) {
    EvAncsSolicitation *advertisement = context->advertisement;
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_dbus_connection_call(advertisement->bus, BLUEZ_NAME, advertisement->adapter_path,
        "org.bluez.LEAdvertisingManager1", "RegisterAdvertisement",
        g_variant_new("(o@a{sv})", advertisement->object_path, g_variant_builder_end(&options)),
        G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 15000, NULL,
        ancs_advertisement_register_done, context);
}

void ev_ancs_solicitation_start_async(EvAncsSolicitation *advertisement,
                                      GCancellable *cancellable,
                                      GAsyncReadyCallback callback, gpointer user_data) {
    g_return_if_fail(advertisement != NULL);
    GTask *task = g_task_new(NULL, cancellable, callback, user_data);
    if (g_task_return_error_if_cancelled(task)) {
        g_object_unref(task);
        return;
    }
    if (advertisement->state == ANCS_ADVERTISEMENT_ACTIVE) {
        g_task_return_boolean(task, TRUE);
        g_object_unref(task);
        return;
    }
    if (advertisement->state != ANCS_ADVERTISEMENT_IDLE) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING,
                                "ANCS advertisement registration is already in progress");
        g_object_unref(task);
        return;
    }
    GError *error = NULL;
    if (!ancs_advertisement_export(advertisement, &error)) {
        if (error == NULL) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                                                       "Could not export ANCS solicitation advertisement");
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
    }
    advertisement->state = ANCS_ADVERTISEMENT_REGISTERING;
    advertisement->stop_requested = FALSE;
    AncsAdvertisementStart *context = g_new0(AncsAdvertisementStart, 1);
    context->advertisement = ancs_solicitation_ref(advertisement);
    context->task = g_object_ref(task);
    ancs_advertisement_register_call(context);
    g_object_unref(task);
}

gboolean ev_ancs_solicitation_start_finish(EvAncsSolicitation *advertisement,
                                           GAsyncResult *result, GError **error) {
    g_return_val_if_fail(advertisement != NULL, FALSE);
    g_return_val_if_fail(G_IS_TASK(result), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean ev_ancs_solicitation_is_active(const EvAncsSolicitation *advertisement) {
    return advertisement != NULL && advertisement->state == ANCS_ADVERTISEMENT_ACTIVE &&
        advertisement->registered;
}

void ev_ancs_solicitation_stop(EvAncsSolicitation *advertisement) {
    if (advertisement == NULL) return;
    if (advertisement->state == ANCS_ADVERTISEMENT_REGISTERING) {
        advertisement->stop_requested = TRUE;
        return;
    }
    if (advertisement->state == ANCS_ADVERTISEMENT_STOPPING) return;
    ancs_solicitation_unregister(advertisement);
}

void ev_ancs_solicitation_free(EvAncsSolicitation *advertisement) {
    if (advertisement == NULL) return;
    ev_ancs_solicitation_stop(advertisement);
    ancs_solicitation_unref(advertisement);
}

const char *ev_notification_source_name(EvNotificationSource source) {
    switch (source) {
        case EV_NOTIFICATION_SOURCE_IOS_ANCS: return "ios";
        case EV_NOTIFICATION_SOURCE_ANDROID_ADB: return "android";
        case EV_NOTIFICATION_SOURCE_KDE_CONNECT: return "kde";
    }
    return "unknown";
}

const char *ev_notification_source_label(EvNotificationSource source) {
    switch (source) {
        case EV_NOTIFICATION_SOURCE_IOS_ANCS: return "iPhone (ANCS)";
        case EV_NOTIFICATION_SOURCE_ANDROID_ADB: return "Android (ADB)";
        case EV_NOTIFICATION_SOURCE_KDE_CONNECT: return "KDE Connect";
    }
    return "Phone";
}

void ev_stored_notification_free(EvStoredNotification *notification) {
    if (notification == NULL) return;
    g_free(notification->id);
    g_free(notification->device_id);
    g_free(notification->remote_id);
    g_free(notification->app_identifier);
    g_free(notification->app_name);
    g_free(notification->title);
    g_free(notification->subtitle);
    g_free(notification->body);
    g_free(notification->date);
    g_free(notification->positive_action_label);
    g_free(notification->negative_action_label);
    g_free(notification->received_at);
    g_free(notification);
}

static char *stored_notification_id(EvNotificationSource source, const char *device_id,
                                     const char *remote_id) {
    return g_strdup_printf("%s|%s|%s", ev_notification_source_name(source),
                           device_id != NULL ? device_id : "",
                           remote_id != NULL ? remote_id : "");
}

static void replace_string(char **target, const char *value) {
    g_free(*target);
    *target = g_strdup(value != NULL ? value : "");
}

static EvStoredNotification *stored_notification_from_event(const EvPhoneNotification *event,
                                                             const char *received_at) {
    EvStoredNotification *stored = g_new0(EvStoredNotification, 1);
    stored->source = event->source;
    stored->id = stored_notification_id(event->source, event->device_id, event->remote_id);
    stored->device_id = g_strdup(event->device_id != NULL ? event->device_id : "");
    stored->remote_id = g_strdup(event->remote_id != NULL ? event->remote_id : "");
    stored->uid = event->uid;
    stored->event_flags = event->event_flags;
    stored->app_identifier = g_strdup(event->app_identifier != NULL ? event->app_identifier : "");
    stored->app_name = g_strdup(event->app_name != NULL ? event->app_name : "");
    stored->title = g_strdup(event->title != NULL ? event->title : "");
    stored->subtitle = g_strdup(event->subtitle != NULL ? event->subtitle : "");
    stored->body = g_strdup(event->body != NULL ? event->body : "");
    stored->date = g_strdup(event->date != NULL ? event->date : "");
    stored->positive_action_label = g_strdup(event->positive_action_label != NULL ? event->positive_action_label : "");
    stored->negative_action_label = g_strdup(event->negative_action_label != NULL ? event->negative_action_label : "");
    GDateTime *now = g_date_time_new_now_utc();
    if (received_at != NULL) stored->received_at = g_strdup(received_at);
    else stored->received_at = g_date_time_format_iso8601(now);
    g_date_time_unref(now);
    return stored;
}

static EvStoredNotification *stored_notification_copy(const EvStoredNotification *source) {
    EvStoredNotification *copy = g_new0(EvStoredNotification, 1);
    copy->source = source->source;
    copy->uid = source->uid;
    copy->event_flags = source->event_flags;
    copy->id = g_strdup(source->id);
    copy->device_id = g_strdup(source->device_id);
    copy->remote_id = g_strdup(source->remote_id);
    copy->app_identifier = g_strdup(source->app_identifier);
    copy->app_name = g_strdup(source->app_name);
    copy->title = g_strdup(source->title);
    copy->subtitle = g_strdup(source->subtitle);
    copy->body = g_strdup(source->body);
    copy->date = g_strdup(source->date);
    copy->positive_action_label = g_strdup(source->positive_action_label);
    copy->negative_action_label = g_strdup(source->negative_action_label);
    copy->received_at = g_strdup(source->received_at);
    return copy;
}

static gboolean stored_notification_same_content(const EvStoredNotification *left,
                                                 const EvStoredNotification *right) {
    return left->source == right->source && left->uid == right->uid &&
        left->event_flags == right->event_flags &&
        g_strcmp0(left->device_id, right->device_id) == 0 &&
        g_strcmp0(left->remote_id, right->remote_id) == 0 &&
        g_strcmp0(left->app_identifier, right->app_identifier) == 0 &&
        g_strcmp0(left->app_name, right->app_name) == 0 &&
        g_strcmp0(left->title, right->title) == 0 &&
        g_strcmp0(left->subtitle, right->subtitle) == 0 &&
        g_strcmp0(left->body, right->body) == 0 &&
        g_strcmp0(left->date, right->date) == 0 &&
        g_strcmp0(left->positive_action_label, right->positive_action_label) == 0 &&
        g_strcmp0(left->negative_action_label, right->negative_action_label) == 0;
}

static void stored_notification_assign_content(EvStoredNotification *target,
                                               const EvStoredNotification *source) {
    target->source = source->source;
    target->uid = source->uid;
    target->event_flags = source->event_flags;
    replace_string(&target->device_id, source->device_id);
    replace_string(&target->remote_id, source->remote_id);
    replace_string(&target->app_identifier, source->app_identifier);
    replace_string(&target->app_name, source->app_name);
    replace_string(&target->title, source->title);
    replace_string(&target->subtitle, source->subtitle);
    replace_string(&target->body, source->body);
    replace_string(&target->date, source->date);
    replace_string(&target->positive_action_label, source->positive_action_label);
    replace_string(&target->negative_action_label, source->negative_action_label);
    replace_string(&target->id, source->id);
}

typedef struct {
    EvStoredNotification *notification;
    guint64 sequence;
} StoredEntry;

static void stored_entry_free(gpointer data) {
    StoredEntry *entry = data;
    if (entry == NULL) return;
    ev_stored_notification_free(entry->notification);
    g_free(entry);
}

static void store_changed(EvNotificationStore *store) {
    if (store->changed != NULL) store->changed(store->user_data);
}

EvNotificationStore *ev_notification_store_new(EvNotificationStoreChangedFunc changed,
                                               gpointer user_data) {
    EvNotificationStore *store = g_new0(EvNotificationStore, 1);
    store->records = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, stored_entry_free);
    store->changed = changed;
    store->user_data = user_data;
    return store;
}

void ev_notification_store_free(EvNotificationStore *store) {
    if (store == NULL) return;
    g_hash_table_unref(store->records);
    g_free(store);
}

static gboolean notification_has_content(const EvPhoneNotification *notification) {
    return (notification->title != NULL && *notification->title != '\0') ||
        (notification->body != NULL && *notification->body != '\0');
}

gboolean ev_notification_store_apply(EvNotificationStore *store,
                                     const EvPhoneNotification *notification) {
    g_return_val_if_fail(store != NULL && notification != NULL, FALSE);
    if (notification->event == EV_NOTIFICATION_ADDED || notification->event == EV_NOTIFICATION_MODIFIED) {
        if (!notification_has_content(notification)) return FALSE;
        char *id = stored_notification_id(notification->source, notification->device_id,
                                          notification->remote_id);
        StoredEntry *existing = g_hash_table_lookup(store->records, id);
        if (existing == NULL) {
            StoredEntry *entry = g_new0(StoredEntry, 1);
            entry->notification = stored_notification_from_event(notification, NULL);
            entry->sequence = ++store->sequence;
            g_hash_table_insert(store->records, id, entry);
            store_changed(store);
            return TRUE;
        }
        EvStoredNotification *incoming = stored_notification_from_event(notification,
            existing->notification->received_at);
        if (stored_notification_same_content(existing->notification, incoming)) {
            ev_stored_notification_free(incoming);
            g_free(id);
            return FALSE;
        }
        stored_notification_assign_content(existing->notification, incoming);
        ev_stored_notification_free(incoming);
        g_free(id);
        store_changed(store);
        return TRUE;
    }
    if (notification->event == EV_NOTIFICATION_REMOVED) {
        char *id = stored_notification_id(notification->source, notification->device_id,
                                          notification->remote_id);
        gboolean removed = g_hash_table_remove(store->records, id);
        g_free(id);
        if (removed) store_changed(store);
        return removed;
    }
    if (notification->event == EV_NOTIFICATION_CLEARED) {
        GHashTableIter iterator;
        gpointer value = NULL;
        GPtrArray *keys = g_ptr_array_new_with_free_func(g_free);
        g_hash_table_iter_init(&iterator, store->records);
        while (g_hash_table_iter_next(&iterator, NULL, &value)) {
            StoredEntry *entry = value;
            EvStoredNotification *stored = entry->notification;
            if (stored->source != notification->source) continue;
            if (notification->device_id != NULL && *notification->device_id != '\0' &&
                !g_str_equal(stored->device_id, notification->device_id)) continue;
            g_ptr_array_add(keys, g_strdup(stored->id));
        }
        for (guint index = 0; index < keys->len; index++)
            g_hash_table_remove(store->records, g_ptr_array_index(keys, index));
        gboolean changed = keys->len > 0;
        g_ptr_array_unref(keys);
        if (changed) store_changed(store);
        return changed;
    }
    return FALSE;
}

gboolean ev_notification_store_remove_id(EvNotificationStore *store, const char *id) {
    g_return_val_if_fail(store != NULL, FALSE);
    if (id == NULL || *id == '\0') return FALSE;
    gboolean removed = g_hash_table_remove(store->records, id);
    if (removed) store_changed(store);
    return removed;
}

gboolean ev_notification_store_prune(EvNotificationStore *store, EvNotificationSource source,
                                     const char *device_id, GHashTable *keep_remote_ids) {
    g_return_val_if_fail(store != NULL, FALSE);
    GHashTableIter iterator;
    gpointer value = NULL;
    GPtrArray *keys = g_ptr_array_new_with_free_func(g_free);
    g_hash_table_iter_init(&iterator, store->records);
    while (g_hash_table_iter_next(&iterator, NULL, &value)) {
        StoredEntry *entry = value;
        EvStoredNotification *stored = entry->notification;
        if (stored->source != source) continue;
        if (device_id != NULL && *device_id != '\0' && !g_str_equal(stored->device_id, device_id))
            continue;
        if (keep_remote_ids != NULL && g_hash_table_contains(keep_remote_ids, stored->remote_id))
            continue;
        g_ptr_array_add(keys, g_strdup(stored->id));
    }
    for (guint index = 0; index < keys->len; index++)
        g_hash_table_remove(store->records, g_ptr_array_index(keys, index));
    gboolean changed = keys->len > 0;
    g_ptr_array_unref(keys);
    if (changed) store_changed(store);
    return changed;
}

void ev_notification_store_clear(EvNotificationStore *store) {
    if (store == NULL) return;
    if (g_hash_table_size(store->records) == 0) return;
    g_hash_table_remove_all(store->records);
    store_changed(store);
}

static gint compare_entry_sequence(gconstpointer left, gconstpointer right) {
    const StoredEntry *left_entry = *(const StoredEntry *const *)left;
    const StoredEntry *right_entry = *(const StoredEntry *const *)right;
    if (left_entry->sequence < right_entry->sequence) return 1;
    if (left_entry->sequence > right_entry->sequence) return -1;
    return 0;
}

GPtrArray *ev_notification_store_list(EvNotificationStore *store) {
    g_return_val_if_fail(store != NULL, NULL);
    GPtrArray *entries = g_ptr_array_new();
    GHashTableIter iterator;
    gpointer value = NULL;
    g_hash_table_iter_init(&iterator, store->records);
    while (g_hash_table_iter_next(&iterator, NULL, &value))
        g_ptr_array_add(entries, value);
    g_ptr_array_sort(entries, compare_entry_sequence);
    GPtrArray *result = g_ptr_array_new_with_free_func((GDestroyNotify)ev_stored_notification_free);
    for (guint index = 0; index < entries->len; index++) {
        StoredEntry *entry = g_ptr_array_index(entries, index);
        g_ptr_array_add(result, stored_notification_copy(entry->notification));
    }
    g_ptr_array_unref(entries);
    return result;
}

EvStoredNotification *ev_notification_store_get(EvNotificationStore *store, const char *id) {
    g_return_val_if_fail(store != NULL, NULL);
    if (id == NULL) return NULL;
    StoredEntry *entry = g_hash_table_lookup(store->records, id);
    return entry != NULL ? stored_notification_copy(entry->notification) : NULL;
}

gboolean ev_kdeconnect_notifications_available(GDBusConnection *session_bus) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), FALSE);
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(session_bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
        g_variant_new("(s)", KDE_NAME), G_VARIANT_TYPE("(b)"), G_DBUS_CALL_FLAGS_NONE,
        2000, NULL, &error);
    if (reply == NULL) { g_clear_error(&error); return FALSE; }
    gboolean available = FALSE;
    g_variant_get(reply, "(b)", &available);
    g_variant_unref(reply);
    return available;
}

GVariant *ev_kdeconnect_notification_devices(GDBusConnection *session_bus, GError **error) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), NULL);
    GVariant *reply = g_dbus_connection_call_sync(session_bus, KDE_NAME, KDE_DAEMON_PATH,
        KDE_DAEMON_IFACE, "devices", g_variant_new("(bb)", TRUE, TRUE), G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    if (reply == NULL) return NULL;
    GVariant *devices = NULL;
    g_variant_get(reply, "(@as)", &devices);
    g_variant_unref(reply);
    return devices;
}

static char *kde_device_path(const char *device_id);

gboolean ev_kdeconnect_device_is_paired(GDBusConnection *session_bus, const char *device_id,
                                        GError **error) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), FALSE);
    char *validated_path = kde_device_path(device_id);
    if (validated_path == NULL) {
        g_set_error_literal(error, notifications_error_quark(), 4, "Invalid KDE Connect device id");
        return FALSE;
    }
    g_free(validated_path);
    GVariant *reply = g_dbus_connection_call_sync(session_bus, KDE_NAME, KDE_DAEMON_PATH,
        KDE_DAEMON_IFACE, "devices", g_variant_new("(bb)", FALSE, TRUE), G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    if (reply == NULL) return FALSE;
    GVariant *devices = NULL;
    g_variant_get(reply, "(@as)", &devices);
    g_variant_unref(reply);
    gboolean found = FALSE;
    GVariantIter iter;
    const char *candidate = NULL;
    g_variant_iter_init(&iter, devices);
    while (g_variant_iter_next(&iter, "&s", &candidate)) {
        if (g_str_equal(candidate, device_id)) { found = TRUE; break; }
    }
    g_variant_unref(devices);
    if (!found) g_set_error_literal(error, notifications_error_quark(), 7,
                                    "The KDE Connect device is not paired");
    return found;
}

static char *kde_device_path(const char *device_id) {
    if (device_id == NULL || *device_id == '\0' || strchr(device_id, '/') != NULL) return NULL;
    char *path = g_strdup_printf("%s/devices/%s", KDE_DAEMON_PATH, device_id);
    if (!g_variant_is_object_path(path)) { g_free(path); return NULL; }
    return path;
}

static char *kde_notifications_path(const char *device_id) {
    char *base = kde_device_path(device_id);
    if (base == NULL) return NULL;
    char *path = g_strconcat(base, "/notifications", NULL);
    g_free(base);
    return path;
}

GVariant *ev_kdeconnect_active_notifications(GDBusConnection *session_bus,
                                             const char *device_id, GError **error) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), NULL);
    char *path = kde_notifications_path(device_id);
    if (path == NULL) {
        g_set_error_literal(error, notifications_error_quark(), 4, "Invalid KDE Connect device id");
        return NULL;
    }
    GVariant *reply = g_dbus_connection_call_sync(session_bus, KDE_NAME, path,
        KDE_NOTIFICATIONS_IFACE, "activeNotifications", NULL, G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    g_free(path);
    if (reply == NULL) return NULL;
    GVariant *ids = NULL;
    g_variant_get(reply, "(@as)", &ids);
    g_variant_unref(reply);
    return ids;
}

GVariant *ev_kdeconnect_notification_properties(GDBusConnection *session_bus,
                                                const char *device_id, const char *remote_id,
                                                GError **error) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), NULL);
    char *base = kde_notifications_path(device_id);
    if (base == NULL || remote_id == NULL || *remote_id == '\0' || strchr(remote_id, '/') != NULL) {
        g_free(base);
        g_set_error_literal(error, notifications_error_quark(), 5, "Invalid KDE Connect notification id");
        return NULL;
    }
    char *path = g_strconcat(base, "/", remote_id, NULL);
    g_free(base);
    if (!g_variant_is_object_path(path)) {
        g_free(path);
        g_set_error_literal(error, notifications_error_quark(), 5, "Invalid KDE Connect notification id");
        return NULL;
    }
    GVariant *reply = g_dbus_connection_call_sync(session_bus, KDE_NAME, path, DBUS_PROPERTIES,
        "GetAll", g_variant_new("(s)", KDE_NOTIFICATION_IFACE), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    g_free(path);
    if (reply == NULL) return NULL;
    GVariant *properties = NULL;
    g_variant_get(reply, "(@a{sv})", &properties);
    g_variant_unref(reply);
    return properties;
}

gboolean ev_kdeconnect_send_reply(GDBusConnection *session_bus, const char *device_id,
                                  const char *reply_id, const char *text, GError **error) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), FALSE);
    char *path = kde_notifications_path(device_id);
    if (path == NULL || reply_id == NULL || text == NULL) {
        g_free(path);
        g_set_error_literal(error, notifications_error_quark(), 6, "Invalid KDE Connect reply arguments");
        return FALSE;
    }
    GVariant *reply = g_dbus_connection_call_sync(session_bus, KDE_NAME, path,
        KDE_NOTIFICATIONS_IFACE, "sendReply", g_variant_new("(ss)", reply_id, text),
        G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    g_free(path);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

gboolean ev_kdeconnect_dismiss(GDBusConnection *session_bus, const char *device_id,
                               const char *remote_id, GError **error) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), FALSE);
    char *base = kde_notifications_path(device_id);
    if (base == NULL || remote_id == NULL || *remote_id == '\0' || strchr(remote_id, '/') != NULL) {
        g_free(base);
        g_set_error_literal(error, notifications_error_quark(), 5, "Invalid KDE Connect notification id");
        return FALSE;
    }
    char *path = g_strconcat(base, "/", remote_id, NULL);
    g_free(base);
    if (!g_variant_is_object_path(path)) {
        g_free(path);
        g_set_error_literal(error, notifications_error_quark(), 5, "Invalid KDE Connect notification id");
        return FALSE;
    }
    GVariant *reply = g_dbus_connection_call_sync(session_bus, KDE_NAME, path,
        KDE_NOTIFICATION_IFACE, "dismiss", NULL, G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    g_free(path);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

static void monitor_unref(EvKdeConnectMonitor *monitor);

static EvKdeConnectMonitor *monitor_ref(EvKdeConnectMonitor *monitor) {
    g_atomic_ref_count_inc(&monitor->refs);
    return monitor;
}

typedef struct {
    EvKdeConnectMonitor *monitor;
    char *device_id;
    char *remote_id;
    EvNotificationEvent event;
    guint generation;
} KdeFetchContext;

static void kde_fetch_context_free(KdeFetchContext *context) {
    monitor_unref(context->monitor);
    g_free(context->device_id);
    g_free(context->remote_id);
    g_free(context);
}

static void kde_emit_removed(EvKdeConnectMonitor *monitor, const char *device_id, const char *remote_id) {
    if (monitor->callback == NULL) return;
    EvPhoneNotification value = {.source = EV_NOTIFICATION_SOURCE_KDE_CONNECT,
        .event = EV_NOTIFICATION_REMOVED, .device_id = device_id, .remote_id = remote_id};
    monitor->callback(&value, monitor->user_data);
}

static void kde_emit_cleared(EvKdeConnectMonitor *monitor, const char *device_id) {
    if (monitor->callback == NULL) return;
    EvPhoneNotification value = {.source = EV_NOTIFICATION_SOURCE_KDE_CONNECT,
        .event = EV_NOTIFICATION_CLEARED, .device_id = device_id, .remote_id = ""};
    monitor->callback(&value, monitor->user_data);
}

static void kde_fetch_done(GObject *source, GAsyncResult *result, gpointer user_data) {
    KdeFetchContext *context = user_data;
    EvKdeConnectMonitor *monitor = context->monitor;
    if (!monitor->started || context->generation != monitor->generation) {
        kde_fetch_context_free(context);
        return;
    }
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply != NULL) {
        GVariant *properties = NULL;
        g_variant_get(reply, "(@a{sv})", &properties);
        const char *app = NULL, *title = NULL, *text = NULL, *ticker = NULL;
        (void)g_variant_lookup(properties, "appName", "&s", &app);
        (void)g_variant_lookup(properties, "title", "&s", &title);
        (void)g_variant_lookup(properties, "text", "&s", &text);
        (void)g_variant_lookup(properties, "ticker", "&s", &ticker);
        if (monitor->callback != NULL) {
            EvPhoneNotification value = {.source = EV_NOTIFICATION_SOURCE_KDE_CONNECT,
                .event = context->event, .device_id = context->device_id,
                .remote_id = context->remote_id, .app_identifier = app, .app_name = app,
                .title = title, .body = text != NULL && *text != '\0' ? text : ticker};
            monitor->callback(&value, monitor->user_data);
        }
        g_variant_unref(properties);
        g_variant_unref(reply);
    }
    g_clear_error(&error);
    kde_fetch_context_free(context);
}

static void kde_fetch_notification(EvKdeConnectMonitor *monitor, const char *device_id,
                                   const char *remote_id, EvNotificationEvent event) {
    char *base = kde_notifications_path(device_id);
    if (base == NULL || remote_id == NULL || *remote_id == '\0' || strchr(remote_id, '/') != NULL) {
        g_free(base); return;
    }
    char *path = g_strconcat(base, "/", remote_id, NULL);
    g_free(base);
    if (!g_variant_is_object_path(path)) { g_free(path); return; }
    KdeFetchContext *context = g_new0(KdeFetchContext, 1);
    context->monitor = monitor_ref(monitor);
    context->device_id = g_strdup(device_id);
    context->remote_id = g_strdup(remote_id);
    context->event = event;
    context->generation = monitor->generation;
    g_dbus_connection_call(monitor->bus, KDE_NAME, path, DBUS_PROPERTIES, "GetAll",
        g_variant_new("(s)", KDE_NOTIFICATION_IFACE), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 5000, monitor->cancellable, kde_fetch_done, context);
    g_free(path);
}

static void kde_plugin_signal(GDBusConnection *connection, const char *sender, const char *path,
                              const char *interface_name, const char *signal_name,
                              GVariant *parameters, gpointer user_data) {
    (void)connection; (void)sender; (void)interface_name;
    EvKdeConnectMonitor *monitor = user_data;
    const char *marker = strstr(path, "/devices/");
    if (marker == NULL) return;
    marker += strlen("/devices/");
    const char *end = strchr(marker, '/');
    if (end == NULL) return;
    char *device_id = g_strndup(marker, (gsize)(end - marker));
    if (g_str_equal(signal_name, "notificationPosted") || g_str_equal(signal_name, "notificationUpdated")) {
        const char *id = NULL;
        g_variant_get(parameters, "(&s)", &id);
        kde_fetch_notification(monitor, device_id, id,
            g_str_equal(signal_name, "notificationUpdated") ? EV_NOTIFICATION_MODIFIED : EV_NOTIFICATION_ADDED);
    } else if (g_str_equal(signal_name, "notificationRemoved")) {
        const char *id = NULL;
        g_variant_get(parameters, "(&s)", &id);
        kde_emit_removed(monitor, device_id, id);
    } else if (g_str_equal(signal_name, "allNotificationsRemoved")) {
        kde_emit_cleared(monitor, device_id);
    }
    g_free(device_id);
}

static gboolean kde_device_has_plugin(GDBusConnection *bus, const char *id) {
    char *path = kde_device_path(id);
    if (path == NULL) return FALSE;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bus, KDE_NAME, path, KDE_DEVICE_IFACE,
        "hasPlugin", g_variant_new("(s)", "kdeconnect_notifications"), G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE, 2500, NULL, &error);
    g_free(path);
    if (reply == NULL) { g_clear_error(&error); return FALSE; }
    gboolean found = FALSE;
    g_variant_get(reply, "(b)", &found);
    g_variant_unref(reply);
    return found;
}

static void monitor_remove_device(EvKdeConnectMonitor *monitor, const char *id) {
    gpointer stored = g_hash_table_lookup(monitor->device_subscriptions, id);
    if (stored == NULL) return;
    monitor->generation++;
    guint subscription = GPOINTER_TO_UINT(stored);
    if (subscription != 0) g_dbus_connection_signal_unsubscribe(monitor->bus, subscription);
    kde_emit_cleared(monitor, id);
    g_hash_table_remove(monitor->device_subscriptions, id);
}

static void monitor_add_device(EvKdeConnectMonitor *monitor, const char *id) {
    if (g_hash_table_contains(monitor->device_subscriptions, id) || !kde_device_has_plugin(monitor->bus, id)) return;
    char *path = kde_notifications_path(id);
    if (path == NULL) return;
    monitor->generation++;
    guint sub = g_dbus_connection_signal_subscribe(monitor->bus, KDE_NAME, KDE_NOTIFICATIONS_IFACE,
        NULL, path, NULL, G_DBUS_SIGNAL_FLAGS_NONE, kde_plugin_signal, monitor, NULL);
    g_hash_table_insert(monitor->device_subscriptions, g_strdup(id), GUINT_TO_POINTER(sub));
    g_free(path);
    GError *error = NULL;
    GVariant *ids = ev_kdeconnect_active_notifications(monitor->bus, id, &error);
    if (ids != NULL) {
        GVariantIter iter;
        const char *remote_id = NULL;
        g_variant_iter_init(&iter, ids);
        while (g_variant_iter_next(&iter, "&s", &remote_id))
            kde_fetch_notification(monitor, id, remote_id, EV_NOTIFICATION_ADDED);
        g_variant_unref(ids);
    }
    g_clear_error(&error);
}

static void kde_devices_changed(GDBusConnection *connection, const char *sender, const char *path,
                                const char *interface_name, const char *signal_name,
                                GVariant *parameters, gpointer user_data) {
    (void)connection; (void)sender; (void)path; (void)interface_name; (void)signal_name; (void)parameters;
    EvKdeConnectMonitor *monitor = user_data;
    GError *error = NULL;
    GVariant *devices = ev_kdeconnect_notification_devices(monitor->bus, &error);
    if (devices == NULL) { g_clear_error(&error); return; }
    gboolean target_reachable = FALSE;
    GVariantIter iter;
    const char *id = NULL;
    g_variant_iter_init(&iter, devices);
    while (g_variant_iter_next(&iter, "&s", &id)) {
        if (g_str_equal(id, monitor->device_id)) target_reachable = TRUE;
    }
    if (target_reachable) monitor_add_device(monitor, monitor->device_id);
    else monitor_remove_device(monitor, monitor->device_id);
    g_variant_unref(devices);
}

EvKdeConnectMonitor *ev_kdeconnect_monitor_new(GDBusConnection *session_bus,
                                               const char *device_id,
                                               EvPhoneNotificationFunc callback,
                                               gpointer user_data, GDestroyNotify destroy) {
    g_return_val_if_fail(G_IS_DBUS_CONNECTION(session_bus), NULL);
    char *validated_path = kde_device_path(device_id);
    if (validated_path == NULL) return NULL;
    g_free(validated_path);
    EvKdeConnectMonitor *monitor = g_new0(EvKdeConnectMonitor, 1);
    g_atomic_ref_count_init(&monitor->refs);
    monitor->bus = g_object_ref(session_bus);
    monitor->cancellable = g_cancellable_new();
    monitor->device_subscriptions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    monitor->device_id = g_strdup(device_id);
    monitor->callback = callback;
    monitor->user_data = user_data;
    monitor->destroy = destroy;
    return monitor;
}

gboolean ev_kdeconnect_monitor_start(EvKdeConnectMonitor *monitor, GError **error) {
    g_return_val_if_fail(monitor != NULL, FALSE);
    if (monitor->started) return TRUE;
    if (!ev_kdeconnect_notifications_available(monitor->bus)) {
        set_unavailable_error(error, "KDE Connect D-Bus service");
        return FALSE;
    }
    if (!ev_kdeconnect_device_is_paired(monitor->bus, monitor->device_id, error)) return FALSE;
    if (g_cancellable_is_cancelled(monitor->cancellable)) {
        g_clear_object(&monitor->cancellable);
        monitor->cancellable = g_cancellable_new();
    }
    monitor->device_list_subscription = g_dbus_connection_signal_subscribe(monitor->bus, KDE_NAME,
        KDE_DAEMON_IFACE, "deviceListChanged", KDE_DAEMON_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, kde_devices_changed, monitor, NULL);
    monitor->started = TRUE;
    kde_devices_changed(monitor->bus, KDE_NAME, KDE_DAEMON_PATH, KDE_DAEMON_IFACE,
                        "deviceListChanged", g_variant_new("()"), monitor);
    return TRUE;
}

void ev_kdeconnect_monitor_stop(EvKdeConnectMonitor *monitor) {
    if (monitor == NULL || !monitor->started) return;
    if (monitor->device_list_subscription != 0) {
        g_dbus_connection_signal_unsubscribe(monitor->bus, monitor->device_list_subscription);
        monitor->device_list_subscription = 0;
    }
    GHashTableIter iter;
    gpointer key = NULL;
    gpointer value = NULL;
    g_hash_table_iter_init(&iter, monitor->device_subscriptions);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        guint subscription = GPOINTER_TO_UINT(value);
        if (subscription != 0) g_dbus_connection_signal_unsubscribe(monitor->bus, subscription);
    }
    g_hash_table_remove_all(monitor->device_subscriptions);
    g_cancellable_cancel(monitor->cancellable);
    monitor->started = FALSE;
}

static void monitor_unref(EvKdeConnectMonitor *monitor) {
    if (!g_atomic_ref_count_dec(&monitor->refs)) return;
    ev_kdeconnect_monitor_stop(monitor);
    if (monitor->destroy != NULL) monitor->destroy(monitor->user_data);
    g_hash_table_unref(monitor->device_subscriptions);
    g_clear_object(&monitor->cancellable);
    g_clear_object(&monitor->bus);
    g_free(monitor->device_id);
    g_free(monitor);
}

void ev_kdeconnect_monitor_free(EvKdeConnectMonitor *monitor) {
    if (monitor == NULL) return;
    ev_kdeconnect_monitor_stop(monitor);
    monitor_unref(monitor);
}

char *ev_app_prefix(const char *device,const char *bundle) {
    g_autofree char *key=g_strconcat(device,"|",bundle,NULL);
    g_autofree char *hash=g_compute_checksum_for_string(G_CHECKSUM_SHA256,key,-1);
    return g_build_filename(g_get_user_cache_dir(),"evlink","apps",hash,NULL);
}
