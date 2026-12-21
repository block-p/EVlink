#include "evlink/obex.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#define OBEX_NAME "org.bluez.obex"
#define OBEX_ROOT "/org/bluez/obex"
#define CLIENT_IFACE "org.bluez.obex.Client1"
#define PBAP_IFACE "org.bluez.obex.PhonebookAccess1"
#define MAP_IFACE "org.bluez.obex.MessageAccess1"
#define MESSAGE_IFACE "org.bluez.obex.Message1"
#define TRANSFER_IFACE "org.bluez.obex.Transfer1"
#define PROPERTIES_IFACE "org.freedesktop.DBus.Properties"
#define MAX_DOCUMENT_SIZE (16U * 1024U * 1024U)

typedef struct {
    GDBusConnection *bus;
    char *path;
    GMutex mutex;
    gboolean folder_ready;
} ObexSession;

struct EvObexClient {
    char *address;
    ObexSession pbap;
    ObexSession map;
};

G_DEFINE_QUARK(ev-obex-error-quark, ev_obex_error)

static void set_error(EvObexError code, const char *message, GError **error) {
    g_set_error_literal(error, EV_OBEX_ERROR, code, message);
}

static gboolean is_remote_error(const GError *error, const char *suffix) {
    if (error == NULL) return FALSE;
    char *name = g_dbus_error_get_remote_error(error);
    gboolean matches = name != NULL && g_str_has_suffix(name, suffix);
    g_free(name);
    return matches;
}

static void map_error(GError **error, gboolean send_in_progress) {
    if (error == NULL || *error == NULL || (*error)->domain == EV_OBEX_ERROR) return;
    GError *cause = g_steal_pointer(error);
    EvObexError code = EV_OBEX_ERROR_FAILED;
    gboolean profile_access_rejected =
        g_strstr_len(cause->message, -1, "OBEX Connect failed with 0x41") != NULL ||
        g_strstr_len(cause->message, -1, "OBEX Connect failed with 0x43") != NULL;
    if (send_in_progress && (g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_CLOSED) ||
                             g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
                             g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ||
                             g_error_matches(cause, G_DBUS_ERROR, G_DBUS_ERROR_TIMEOUT) ||
                             g_error_matches(cause, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY) ||
                             g_error_matches(cause, G_DBUS_ERROR, G_DBUS_ERROR_DISCONNECTED)))
        code = EV_OBEX_ERROR_OUTCOME_UNKNOWN;
    else if (g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_CANCELLED)) code = EV_OBEX_ERROR_CANCELLED;
    else if (g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) code = EV_OBEX_ERROR_TIMEOUT;
    else if (g_error_matches(cause, G_DBUS_ERROR, G_DBUS_ERROR_TIMEOUT)) code = EV_OBEX_ERROR_TIMEOUT;
    else if (is_remote_error(cause, "Forbidden") || is_remote_error(cause, "NotAuthorized") ||
             is_remote_error(cause, "NotPermitted") || profile_access_rejected)
        code = EV_OBEX_ERROR_PERMISSION_DENIED;
    else if (is_remote_error(cause, "NotSupported") || is_remote_error(cause, "NotImplemented"))
        code = EV_OBEX_ERROR_NOT_SUPPORTED;
    char *message = profile_access_rejected
        ? g_strdup("Phone denied Bluetooth access. iPhone: Settings > Bluetooth > ⓘ by this computer > enable Sync Contacts (contacts) or Show Notifications (messages). Android: accept its access prompt. Retry; no re-pair needed.")
        : g_strdup(cause->message);
    g_error_free(cause);
    g_set_error(error, EV_OBEX_ERROR, code, "%s", message);
    g_free(message);
}

static gboolean valid_address(const char *address) {
    if (address == NULL || strlen(address) != 17U) return FALSE;
    for (gsize i = 0; i < 17U; i++) {
        if (i % 3U == 2U) {
            if (address[i] != ':') return FALSE;
        } else if (!g_ascii_isxdigit(address[i])) return FALSE;
    }
    return TRUE;
}

static gboolean valid_session(const ObexSession *session) {
    return session->bus != NULL && !g_dbus_connection_is_closed(session->bus) &&
        session->path != NULL && g_variant_is_object_path(session->path) &&
        g_str_has_prefix(session->path, OBEX_ROOT "/");
}

static void close_session(ObexSession *session);

static GVariant *dict_string(const char *key, const char *value) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", key, g_variant_new_string(value));
    return g_variant_builder_end(&b);
}

static GVariant *message_filters(const char *since, guint16 value) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "MaxCount", g_variant_new_uint16(value));
    if (since) g_variant_builder_add(&b, "{sv}", "PeriodBegin", g_variant_new_string(since));
    return g_variant_builder_end(&b);
}

static GVariant *bus_call(ObexSession *session, const char *path, const char *iface,
                          const char *method, GVariant *params, const GVariantType *reply_type,
                          guint timeout_ms, GCancellable *cancellable, GError **error) {
    GVariant *reply = g_dbus_connection_call_sync(session->bus, OBEX_NAME, path, iface, method,
        params, reply_type, G_DBUS_CALL_FLAGS_NONE, (gint)MIN(timeout_ms, (guint)G_MAXINT),
        cancellable, error);
    if (reply == NULL) map_error(error, g_str_equal(method, "PushMessage"));
    return reply;
}

static gboolean create_session(ObexSession *session, const char *address, const char *target,
                               guint timeout_ms, GCancellable *cancellable, GError **error) {
    if (valid_session(session)) return TRUE;
    close_session(session);
    GError *local = NULL;
    char *bus_address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, cancellable, &local);
    if (bus_address == NULL) {
        g_propagate_error(error, local);
        map_error(error, FALSE);
        return FALSE;
    }
    GDBusConnection *bus = g_dbus_connection_new_for_address_sync(bus_address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL, cancellable, &local);
    g_free(bus_address);
    if (bus == NULL) {
        g_propagate_error(error, local);
        map_error(error, FALSE);
        return FALSE;
    }
    GVariant *reply = g_dbus_connection_call_sync(bus, OBEX_NAME, OBEX_ROOT, CLIENT_IFACE,
        "CreateSession", g_variant_new("(s@a{sv})", address, dict_string("Target", target)),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
        (gint)MIN(timeout_ms, (guint)G_MAXINT), cancellable, &local);
    if (reply == NULL) {
        g_object_unref(bus);
        g_propagate_error(error, local);
        map_error(error, FALSE);
        return FALSE;
    }
    const char *path = NULL;
    g_variant_get(reply, "(&o)", &path);
    if (!g_variant_is_object_path(path) || !g_str_has_prefix(path, OBEX_ROOT "/")) {
        g_variant_unref(reply);
        g_dbus_connection_close_sync(bus, NULL, NULL);
        g_object_unref(bus);
        set_error(EV_OBEX_ERROR_FAILED, "BlueZ returned an invalid OBEX session path", error);
        return FALSE;
    }
    session->bus = bus;
    session->path = g_strdup(path);
    session->folder_ready = FALSE;
    g_variant_unref(reply);
    return TRUE;
}

static void close_session(ObexSession *session) {
    if (session->bus != NULL) {
        g_dbus_connection_close_sync(session->bus, NULL, NULL);
        g_clear_object(&session->bus);
    }
    g_clear_pointer(&session->path, g_free);
}

static gboolean is_session_child_path(const ObexSession *session, const char *path) {
    if (!valid_session(session) || path == NULL || !g_variant_is_object_path(path)) return FALSE;
    gsize base_length = strlen(session->path);
    if (!g_str_has_prefix(path, session->path) || path[base_length] != '/') return FALSE;
    return strchr(path + base_length + 1U, '/') == NULL;
}

EvObexClient *ev_obex_client_new(const char *device_address, GError **error) {
    if (!valid_address(device_address)) {
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "Bluetooth address must use AA:BB:CC:DD:EE:FF format", error);
        return NULL;
    }
    EvObexClient *client = g_new0(EvObexClient, 1);
    client->address = g_ascii_strup(device_address, -1);
    g_mutex_init(&client->pbap.mutex);
    g_mutex_init(&client->map.mutex);
    return client;
}

void ev_obex_client_close_pbap(EvObexClient *client) {
    if (client == NULL) return;
    g_mutex_lock(&client->pbap.mutex);
    close_session(&client->pbap);
    g_mutex_unlock(&client->pbap.mutex);
}

void ev_obex_client_close_map(EvObexClient *client) {
    if (client == NULL) return;
    g_mutex_lock(&client->map.mutex);
    close_session(&client->map);
    g_mutex_unlock(&client->map.mutex);
}

void ev_obex_client_free(EvObexClient *client) {
    if (client == NULL) return;
    ev_obex_client_close_pbap(client);
    ev_obex_client_close_map(client);
    g_mutex_clear(&client->pbap.mutex);
    g_mutex_clear(&client->map.mutex);
    g_free(client->address);
    g_free(client);
}

static gboolean open_session(EvObexClient *client, ObexSession *session, const char *target,
                             guint timeout_ms, GCancellable *cancellable, GError **error) {
    if (client == NULL || timeout_ms == 0U) {
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "Client and nonzero timeout are required", error);
        return FALSE;
    }
    g_mutex_lock(&session->mutex);
    gboolean result = create_session(session, client->address, target, timeout_ms, cancellable, error);
    g_mutex_unlock(&session->mutex);
    return result;
}

/* Acquire the profile lock and re-check the session in the same critical
 * section. A concurrent explicit close can otherwise invalidate the session
 * between open_session() and an operation taking its lock. */
static gboolean lock_session(EvObexClient *client, ObexSession *session, const char *target,
                             guint timeout_ms, GCancellable *cancellable, GError **error) {
    if (client == NULL || timeout_ms == 0U) {
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "Client and nonzero timeout are required", error);
        return FALSE;
    }
    g_mutex_lock(&session->mutex);
    if (!create_session(session, client->address, target, timeout_ms, cancellable, error)) {
        g_mutex_unlock(&session->mutex);
        return FALSE;
    }
    return TRUE;
}

gboolean ev_obex_client_open_pbap(EvObexClient *client, guint timeout_ms,
                                  GCancellable *cancellable, GError **error) {
    return open_session(client, client != NULL ? &client->pbap : NULL, "pbap", timeout_ms, cancellable, error);
}

gboolean ev_obex_client_open_map(EvObexClient *client, guint timeout_ms,
                                 GCancellable *cancellable, GError **error) {
    return open_session(client, client != NULL ? &client->map : NULL, "map", timeout_ms, cancellable, error);
}

char *ev_obex_get_capabilities(EvObexClient *client, gboolean map_profile,
                               guint timeout_ms, GCancellable *cancellable,
                               GError **error) {
    ObexSession *session = map_profile && client != NULL ? &client->map
        : (!map_profile && client != NULL ? &client->pbap : NULL);
    const char *target = map_profile ? "map" : "pbap";
    if (!open_session(client, session, target, timeout_ms, cancellable, error)) return NULL;
    if (!lock_session(client, session, target, timeout_ms, cancellable, error)) return NULL;
    GVariant *reply = bus_call(session, session->path, "org.bluez.obex.Session1", "GetCapabilities",
        NULL, G_VARIANT_TYPE("(s)"), timeout_ms, cancellable, error);
    g_mutex_unlock(&session->mutex);
    if (reply == NULL) return NULL;
    const char *capabilities = NULL;
    g_variant_get(reply, "(&s)", &capabilities);
    char *result = g_strdup(capabilities);
    g_variant_unref(reply);
    return result;
}

void ev_obex_contact_free(EvObexContact *contact) {
    if (contact == NULL) return;
    g_free(contact->uid);
    g_free(contact->display_name);
    g_free(contact->family_name);
    g_free(contact->given_name);
    g_clear_pointer(&contact->phone_numbers, g_ptr_array_unref);
    g_clear_pointer(&contact->email_addresses, g_ptr_array_unref);
    g_free(contact);
}

void ev_obex_message_free(EvObexMessage *message) {
    if (message == NULL) return;
    g_free(message->id);
    g_free(message->folder);
    g_free(message->subject);
    g_free(message->timestamp);
    g_free(message->sender);
    g_free(message->sender_address);
    g_free(message->recipient);
    g_free(message->recipient_address);
    g_free(message->type);
    g_free(message->status);
    g_free(message->body);
    g_free(message);
}

static char *unescape_vcard(const char *value) {
    GString *out = g_string_sized_new(strlen(value));
    for (gsize i = 0; value[i] != '\0'; i++) {
        if (value[i] == '\\' && value[i + 1U] != '\0') {
            i++;
            if (value[i] == 'n' || value[i] == 'N') g_string_append_c(out, '\n');
            else g_string_append_c(out, value[i]);
        } else g_string_append_c(out, value[i]);
    }
    return g_string_free(out, FALSE);
}

static char *decode_qp(const char *value, GError **error) {
    GByteArray *bytes = g_byte_array_new();
    for (gsize i = 0; value[i] != '\0'; i++) {
        guint8 byte = (guint8)value[i];
        if (byte == '=' && g_ascii_isxdigit(value[i + 1U]) && g_ascii_isxdigit(value[i + 2U])) {
            char hex[3] = { value[i + 1U], value[i + 2U], '\0' };
            byte = (guint8)g_ascii_strtoull(hex, NULL, 16);
            i += 2U;
        }
        g_byte_array_append(bytes, &byte, 1U);
    }
    g_byte_array_append(bytes, (const guint8 *)"\0", 1U);
    char *decoded = (char *)g_byte_array_free(bytes, FALSE);
    if (!g_utf8_validate(decoded, -1, NULL)) {
        g_free(decoded);
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "Quoted-printable vCard value is not valid UTF-8", error);
        return NULL;
    }
    return decoded;
}

static GPtrArray *unfold_lines(const guint8 *data, gsize length, GError **error) {
    if (data == NULL || length > MAX_DOCUMENT_SIZE || memchr(data, '\0', length) != NULL ||
        !g_utf8_validate((const char *)data, (gssize)length, NULL)) {
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "vCard document is invalid UTF-8 or exceeds 16 MiB", error);
        return NULL;
    }
    char *text = g_strndup((const char *)data, length);
    GPtrArray *lines = g_ptr_array_new_with_free_func(g_free);
    GString *logical = NULL;
    const char *cursor = text;
    while (*cursor != '\0') {
        const char *end = strchr(cursor, '\n');
        gsize n = end != NULL ? (gsize)(end - cursor) : strlen(cursor);
        if (n > 0U && cursor[n - 1U] == '\r') n--;
        if (n > 0U && (cursor[0] == ' ' || cursor[0] == '\t')) {
            if (logical != NULL) g_string_append_len(logical, cursor + 1, (gssize)(n - 1U));
        } else {
            if (logical != NULL) g_ptr_array_add(lines, g_string_free(logical, FALSE));
            logical = g_string_new_len(cursor, (gssize)n);
        }
        if (end == NULL) break;
        cursor = end + 1;
    }
    if (logical != NULL) g_ptr_array_add(lines, g_string_free(logical, FALSE));
    g_free(text);
    return lines;
}

static void split_name(EvObexContact *contact, const char *value) {
    char **parts = g_strsplit(value, ";", 5);
    if (parts[0] != NULL && *parts[0] != '\0') contact->family_name = unescape_vcard(parts[0]);
    if (parts[1] != NULL && *parts[1] != '\0') contact->given_name = unescape_vcard(parts[1]);
    g_strfreev(parts);
}

static gboolean add_vcard_property(EvObexContact *contact, const char *line, GError **error) {
    const char *colon = strchr(line, ':');
    if (colon == NULL) return TRUE;
    char *head = g_strndup(line, (gsize)(colon - line));
    char *value = g_strdup(colon + 1);
    char **parts = g_strsplit(head, ";", -1);
    char *name = g_strdup(parts[0]);
    char *dot = strrchr(name, '.');
    if (dot != NULL) memmove(name, dot + 1, strlen(dot + 1) + 1U);
    gboolean qp = FALSE;
    for (guint i = 1U; parts[i] != NULL; i++) {
        char *equal = strchr(parts[i], '=');
        if (equal != NULL && g_ascii_strcasecmp(equal + 1, "QUOTED-PRINTABLE") == 0) qp = TRUE;
    }
    char *decoded = qp ? decode_qp(value, error) : unescape_vcard(value);
    g_free(value);
    g_strfreev(parts);
    g_free(head);
    if (decoded == NULL) {
        g_free(name);
        return FALSE;
    }
    if (g_ascii_strcasecmp(name, "FN") == 0 && *decoded != '\0') {
        g_free(contact->display_name);
        contact->display_name = g_strdup(decoded);
    } else if (g_ascii_strcasecmp(name, "N") == 0) split_name(contact, colon + 1);
    else if (g_ascii_strcasecmp(name, "UID") == 0 && *decoded != '\0') {
        g_free(contact->uid);
        contact->uid = g_strdup(decoded);
    } else if (g_ascii_strcasecmp(name, "TEL") == 0 && *decoded != '\0') {
        g_ptr_array_add(contact->phone_numbers, g_strdup(decoded));
    } else if (g_ascii_strcasecmp(name, "EMAIL") == 0 && *decoded != '\0') {
        g_ptr_array_add(contact->email_addresses, g_strdup(decoded));
    }
    g_free(decoded);
    g_free(name);
    return TRUE;
}

GPtrArray *ev_obex_parse_vcards(const guint8 *data, gsize length, GError **error) {
    GPtrArray *lines = unfold_lines(data, length, error);
    if (lines == NULL) return NULL;
    GPtrArray *contacts = g_ptr_array_new_with_free_func((GDestroyNotify)ev_obex_contact_free);
    EvObexContact *current = NULL;
    for (guint i = 0U; i < lines->len; i++) {
        const char *line = g_ptr_array_index(lines, i);
        if (g_ascii_strcasecmp(line, "BEGIN:VCARD") == 0) {
            if (current != NULL) {
                set_error(EV_OBEX_ERROR_MALFORMED_DATA, "Nested vCard BEGIN marker", error);
                goto fail;
            }
            current = g_new0(EvObexContact, 1);
            current->phone_numbers = g_ptr_array_new_with_free_func(g_free);
            current->email_addresses = g_ptr_array_new_with_free_func(g_free);
        } else if (g_ascii_strcasecmp(line, "END:VCARD") == 0) {
            if (current == NULL) {
                set_error(EV_OBEX_ERROR_MALFORMED_DATA, "vCard END without BEGIN", error);
                goto fail;
            }
            if (current->display_name == NULL) {
                current->display_name = current->given_name != NULL
                    ? g_strdup(current->given_name) : g_strdup(current->family_name != NULL ? current->family_name : "");
            }
            g_ptr_array_add(contacts, current);
            current = NULL;
        } else if (current != NULL && !add_vcard_property(current, line, error)) goto fail;
    }
    if (current != NULL) {
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "Unterminated vCard", error);
        goto fail;
    }
    g_ptr_array_unref(lines);
    return contacts;
fail:
    ev_obex_contact_free(current);
    g_ptr_array_unref(lines);
    g_ptr_array_unref(contacts);
    return NULL;
}

static gboolean line_is_end_marker(const char *line, gsize *slashes) {
    gsize n = 0U;
    while (line[n] == '\\') n++;
    gboolean match = g_ascii_strcasecmp(line + n, "END:MSG") == 0;
    if (match && slashes != NULL) *slashes = n;
    return match;
}

char *ev_obex_parse_bmessage(const guint8 *data, gsize length, GError **error) {
    if (data == NULL || length > MAX_DOCUMENT_SIZE || memchr(data, '\0', length) != NULL ||
        !g_utf8_validate((const char *)data, (gssize)length, NULL)) {
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "bMessage is invalid UTF-8 or exceeds 16 MiB", error);
        return NULL;
    }
    char *text = g_strndup((const char *)data, length);
    char *marker = g_strstr_len(text, (gssize)length, "BEGIN:MSG");
    if (marker == NULL || (marker != text && marker[-1] != '\n')) {
        g_free(text);
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "bMessage does not contain a line-delimited BEGIN:MSG", error);
        return NULL;
    }
    char *body_start = strchr(marker, '\n');
    if (body_start == NULL) {
        g_free(text);
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "bMessage has no body", error);
        return NULL;
    }
    body_start++;
    if (body_start > text && body_start[-2] == '\r') body_start[-2] = '\0';
    GString *body = g_string_new(NULL);
    char *cursor = body_start;
    gboolean found_end = FALSE;
    while (*cursor != '\0') {
        char *end = strchr(cursor, '\n');
        gsize n = end != NULL ? (gsize)(end - cursor) : strlen(cursor);
        if (n > 0U && cursor[n - 1U] == '\r') n--;
        char *line = g_strndup(cursor, n);
        gsize slashes = 0U;
        if (line_is_end_marker(line, &slashes)) {
            if (slashes == 0U) {
                found_end = TRUE;
                g_free(line);
                break;
            }
            /* MAP escapes a body line by adding one slash before END:MSG. */
            g_string_append_len(body, line, (gssize)(slashes - 1U));
            g_string_append(body, line + slashes);
        } else g_string_append(body, line);
        g_free(line);
        if (end != NULL) g_string_append_c(body, '\n');
        if (end == NULL) break;
        cursor = end + 1;
    }
    g_free(text);
    if (!found_end) {
        g_string_free(body, TRUE);
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "bMessage has no terminal END:MSG", error);
        return NULL;
    }
    if (body->len > 0U && body->str[body->len - 1U] == '\n') g_string_truncate(body, body->len - 1U);
    return g_string_free(body, FALSE);
}

static char *escape_vcard(const char *value) {
    GString *out = g_string_new(NULL);
    for (const char *p = value; *p != '\0'; p++) {
        if (*p == '\\' || *p == ',' || *p == ';') g_string_append_c(out, '\\');
        if (*p == '\n') g_string_append(out, "\\n");
        else if (*p != '\r') g_string_append_c(out, *p);
    }
    return g_string_free(out, FALSE);
}

static char *normalize_body(const char *body) {
    GString *out = g_string_sized_new(strlen(body) + 8U);
    const char *cursor = body;
    while (*cursor != '\0') {
        const char *end = strchr(cursor, '\n');
        gsize n = end != NULL ? (gsize)(end - cursor) : strlen(cursor);
        if (n > 0U && cursor[n - 1U] == '\r') n--;
        char *line = g_strndup(cursor, n);
        gsize slashes = 0U;
        if (line_is_end_marker(line, &slashes)) g_string_append_c(out, '\\');
        g_string_append(out, line);
        g_string_append(out, "\r\n");
        g_free(line);
        if (end == NULL) break;
        cursor = end + 1;
    }
    return g_string_free(out, FALSE);
}

char *ev_obex_build_sms_bmessage(const char *recipient, const char *utf8_body,
                                 GError **error) {
    if (recipient == NULL || utf8_body == NULL || *recipient == '\0' ||
        !g_utf8_validate(recipient, -1, NULL) || !g_utf8_validate(utf8_body, -1, NULL) ||
        strpbrk(recipient, "\r\n") != NULL || strlen(utf8_body) > MAX_DOCUMENT_SIZE / 2U) {
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "Recipient and UTF-8 message body are invalid", error);
        return NULL;
    }
    char *to = escape_vcard(recipient);
    char *body = normalize_body(utf8_body);
    GString *message = g_string_new(NULL);
    g_string_append(message, "BEGIN:MSG\r\n");
    g_string_append(message, body);
    g_string_append(message, "END:MSG\r\n");
    gsize message_length = message->len;
    GString *result = g_string_new(NULL);
    g_string_append_printf(result,
        "BEGIN:BMSG\r\nVERSION:1.0\r\nSTATUS:UNREAD\r\nTYPE:SMS_GSM\r\nFOLDER:telecom/msg/outbox\r\n"
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:;\r\nEND:VCARD\r\nBEGIN:BENV\r\n"
        "BEGIN:VCARD\r\nVERSION:3.0\r\nN:;\r\nTEL:%s\r\nEND:VCARD\r\n"
        "BEGIN:BBODY\r\nCHARSET:UTF-8\r\nLENGTH:%" G_GSIZE_FORMAT "\r\n%s"
        "END:BBODY\r\nEND:BENV\r\nEND:BMSG\r\n", to, message_length, message->str);
    g_free(to);
    g_string_free(message, TRUE);
    g_free(body);
    return g_string_free(result, FALSE);
}

static const char *transfer_status(GVariant *properties) {
    const char *status = NULL;
    if (properties != NULL && g_variant_lookup(properties, "Status", "&s", &status)) return status;
    return NULL;
}

static void cancel_transfer(ObexSession *session, const char *path) {
    GError *ignored = NULL;
    GVariant *reply = g_dbus_connection_call_sync(session->bus, OBEX_NAME, path, TRANSFER_IFACE,
        "Cancel", NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &ignored);
    g_clear_pointer(&reply, g_variant_unref);
    g_clear_error(&ignored);
}

static gboolean transfer_status_is_terminal(const char *status, gboolean send, GError **error) {
    if (g_str_equal(status, "complete")) return TRUE;
    if (!g_str_equal(status, "error")) return FALSE;
    if (send) set_error(EV_OBEX_ERROR_OUTCOME_UNKNOWN,
                        "MAP reported an error after accepting the send request", error);
    else set_error(EV_OBEX_ERROR_FAILED, "OBEX transfer failed", error);
    return TRUE;
}

typedef struct {
    const char *path;
    char *status;
    gboolean complete;
    gboolean failed;
    gboolean removed;
} TransferWatch;

static void transfer_properties_changed(GDBusConnection *connection, const char *sender,
                                        const char *object_path, const char *interface_name,
                                        const char *signal_name, GVariant *parameters,
                                        gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)signal_name;
    TransferWatch *watch = user_data;
    if (g_strcmp0(object_path,watch->path)) return;
    const char *changed_interface = NULL;
    GVariant *changed = NULL;
    GVariant *invalidated = NULL;
    g_variant_get(parameters, "(&s@a{sv}@as)", &changed_interface, &changed, &invalidated);
    const char *status = NULL;
    if (g_str_equal(changed_interface, TRANSFER_IFACE) &&
        g_variant_lookup(changed, "Status", "&s", &status)) {
        g_free(watch->status);
        watch->status = g_strdup(status);
        if (g_str_equal(status, "complete")) watch->complete = TRUE;
        else if (g_str_equal(status, "error")) watch->failed = TRUE;
    }
    g_variant_unref(changed);
    g_variant_unref(invalidated);
}

static void transfer_interfaces_removed(GDBusConnection *connection, const char *sender,
                                        const char *object_path, const char *interface_name,
                                        const char *signal_name, GVariant *parameters,
                                        gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)signal_name;
    TransferWatch *watch = user_data;
    const char *removed_path = NULL;
    GVariant *interfaces = NULL;
    g_variant_get(parameters, "(&o@as)", &removed_path, &interfaces);
    gboolean transfer_interface = FALSE;
    GVariantIter iterator;
    const char *name = NULL;
    g_variant_iter_init(&iterator, interfaces);
    while (g_variant_iter_next(&iterator, "&s", &name)) {
        if (g_str_equal(name, TRANSFER_IFACE)) {
            transfer_interface = TRUE;
            break;
        }
    }
    g_variant_unref(interfaces);
    if (transfer_interface && g_str_equal(removed_path, watch->path)) watch->removed = TRUE;
}

static gboolean wait_transfer(ObexSession *session, const char *path, GVariant *initial_properties,
                              TransferWatch *submission, guint timeout_ms,
                              GCancellable *cancellable, GError **error) {
    gboolean send=submission!=NULL;
    if (!is_session_child_path(session, path)) {
        set_error(send ? EV_OBEX_ERROR_OUTCOME_UNKNOWN : EV_OBEX_ERROR_MALFORMED_DATA, "BlueZ returned a transfer path outside its OBEX session", error);
        return FALSE;
    }
    const char *initial_status = transfer_status(initial_properties);
    if (initial_status != NULL && transfer_status_is_terminal(initial_status, send, error)) {
        return g_strcmp0(initial_status, "complete") == 0;
    }

    /* obexd emits PropertiesChanged and then removes the transfer object almost
     * immediately on completion. Watch signals in a private context so a fast
     * transfer cannot vanish between synchronous property polls. */
    GMainContext *context = send ? g_main_context_ref_thread_default() : g_main_context_new();
    g_main_context_push_thread_default(context);
    TransferWatch receive = {0};
    TransferWatch *watch=send?submission:&receive;
    watch->path=path;
    guint properties_subscription = send?0:g_dbus_connection_signal_subscribe(session->bus,
        OBEX_NAME, PROPERTIES_IFACE, "PropertiesChanged", path, TRANSFER_IFACE,
        G_DBUS_SIGNAL_FLAGS_NONE, transfer_properties_changed, watch, NULL);
    guint removal_subscription = g_dbus_connection_signal_subscribe(session->bus,
        OBEX_NAME, "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved", "/", NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, transfer_interfaces_removed, watch, NULL);

    gboolean result = FALSE;
    gboolean terminal = FALSE;
    gint64 deadline = g_get_monotonic_time() + ((gint64)timeout_ms * 1000);

    /* Read the current status once; completion signals that arrive during this
     * call are queued on our private context and processed below. */
    GVariant *reply = g_dbus_connection_call_sync(session->bus, OBEX_NAME, path,
        PROPERTIES_IFACE, "Get", g_variant_new("(ss)", TRANSFER_IFACE, "Status"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1500, cancellable, error);
    /* A completed transfer can be removed before Get returns. Dispatch queued
     * signals for the exact PushMessage path before interpreting a missing object. */
    while (g_main_context_iteration(context,FALSE)) {}
    if (watch->complete && !watch->failed) {
        if (error) g_clear_error(error);
        g_clear_pointer(&reply,g_variant_unref);
        result=terminal=TRUE;
    } else if (reply != NULL) {
        GVariant *boxed = NULL;
        g_variant_get(reply, "(v)", &boxed);
        if (g_variant_is_of_type(boxed, G_VARIANT_TYPE_STRING)) {
            g_free(watch->status);
            watch->status = g_strdup(g_variant_get_string(boxed, NULL));
        }
        g_variant_unref(boxed);
        g_variant_unref(reply);
    } else {
        GError *cause = error != NULL ? *error : NULL;
        if (is_remote_error(cause, "UnknownObject")) {
            /* The transfer disappeared before we could subscribe. Receiving
             * callers validate the produced file; sends have an unknown outcome. */
            if (error != NULL) g_clear_error(error);
            if (send) {
                set_error(EV_OBEX_ERROR_OUTCOME_UNKNOWN,
                          "MAP transfer status disappeared; message may have been accepted", error);
            } else {
                watch->complete = TRUE;
                watch->removed = TRUE;
            }
            terminal = TRUE;
            result = !send;
        } else if (g_error_matches(cause, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            cancel_transfer(session, path);
            terminal = TRUE;
        } else {
            if (send) {
                if (error != NULL) g_clear_error(error);
                set_error(EV_OBEX_ERROR_OUTCOME_UNKNOWN,
                          "MAP transfer status disappeared; message may have been accepted", error);
            } else {
                map_error(error, FALSE);
            }
            terminal = TRUE;
        }
    }
    if (!terminal) {
        if (watch->status != NULL && transfer_status_is_terminal(watch->status, send, error)) {
            result = g_str_equal(watch->status, "complete");
            terminal = TRUE;
        }
    }
    while (!terminal) {
        while (g_main_context_iteration(context, FALSE)) {}
        if (watch->complete) {
            result = TRUE;
            terminal = TRUE;
            break;
        }
        if (watch->failed) {
            set_error(send ? EV_OBEX_ERROR_OUTCOME_UNKNOWN : EV_OBEX_ERROR_FAILED,
                      send ? "MAP reported an error after accepting the send request" : "OBEX transfer failed", error);
            terminal = TRUE;
            break;
        }
        if (watch->removed) {
            if (send) {
                set_error(EV_OBEX_ERROR_OUTCOME_UNKNOWN,
                          "MAP transfer disappeared before reporting a result; message may have been accepted", error);
            } else {
                /* obexd removes completed transfer objects immediately after the
                 * Status update. The receive caller validates the file contents. */
                result = TRUE;
            }
            terminal = TRUE;
            break;
        }
        if (cancellable != NULL && g_cancellable_is_cancelled(cancellable)) {
            cancel_transfer(session, path);
            set_error(send ? EV_OBEX_ERROR_OUTCOME_UNKNOWN : EV_OBEX_ERROR_CANCELLED,
                      send ? "Send was cancelled after the phone may have accepted it" : "Transfer cancelled", error);
            terminal = TRUE;
            break;
        }
        if (g_get_monotonic_time() >= deadline) {
            cancel_transfer(session, path);
            set_error(send ? EV_OBEX_ERROR_OUTCOME_UNKNOWN : EV_OBEX_ERROR_TIMEOUT,
                      send ? "Send timed out; delivery outcome is unknown" : "OBEX transfer timed out", error);
            terminal = TRUE;
            break;
        }
        if (!g_main_context_pending(context)) g_usleep(10000U);
    }
    if (properties_subscription) g_dbus_connection_signal_unsubscribe(session->bus, properties_subscription);
    g_dbus_connection_signal_unsubscribe(session->bus, removal_subscription);
    g_free(watch->status);
    g_main_context_pop_thread_default(context);
    g_main_context_unref(context);
    return result;
}

static char *make_temp_path(GError **error) {
    GError *local = NULL;
    char *directory = g_dir_make_tmp("evlink-obex-XXXXXX", &local);
    if (directory == NULL) {
        g_set_error(error, EV_OBEX_ERROR, EV_OBEX_ERROR_FAILED,
                    "Cannot create private OBEX transfer directory: %s", local->message);
        g_error_free(local);
        return NULL;
    }
    char *path = g_build_filename(directory, "transfer", NULL);
    g_free(directory);
    return path;
}

static void remove_temp_path(char *path) {
    if (path == NULL) return;
    char *directory = g_path_get_dirname(path);
    (void)g_unlink(path);
    (void)g_rmdir(directory);
    g_free(directory);
    g_free(path);
}

static gboolean read_file_limited(const char *path, guint8 **contents, gsize *length, GError **error) {
    GStatBuf st;
    if (g_stat(path, &st) != 0 || st.st_size < 0 || (guint64)st.st_size > MAX_DOCUMENT_SIZE) {
        set_error(EV_OBEX_ERROR_MALFORMED_DATA, "OBEX transfer file is missing or larger than 16 MiB", error);
        return FALSE;
    }
    if (!g_file_get_contents(path, (char **)contents, length, error)) {
        map_error(error, FALSE);
        return FALSE;
    }
    return TRUE;
}

char *ev_obex_phonebook_version(EvObexClient *client, GCancellable *cancel) {
    if (!ev_obex_client_open_pbap(client,10000,cancel,NULL) ||
        !lock_session(client,&client->pbap,"pbap",10000,cancel,NULL)) return NULL;
    ObexSession *session=&client->pbap;
    char *version=NULL;
    g_autoptr(GVariant) selected=bus_call(session,session->path,PBAP_IFACE,"Select",
        g_variant_new("(ss)","int","pb"),G_VARIANT_TYPE("()"),10000,cancel,NULL);
    g_autoptr(GVariant) size=selected?bus_call(session,session->path,PBAP_IFACE,"GetSize",
        NULL,G_VARIANT_TYPE("(q)"),10000,cancel,NULL):NULL;
    g_autoptr(GVariant) props=size?bus_call(session,session->path,PROPERTIES_IFACE,"GetAll",
        g_variant_new("(s)",PBAP_IFACE),G_VARIANT_TYPE("(a{sv})"),10000,cancel,NULL):NULL;
    if (props) {
        g_autoptr(GVariant) dict=g_variant_get_child_value(props,0);
        const char *primary,*secondary,*identifier;
        guint16 count;
        g_variant_get(size,"(q)",&count);
        if (g_variant_lookup(dict,"PrimaryCounter","&s",&primary) && *primary &&
            g_variant_lookup(dict,"SecondaryCounter","&s",&secondary) && *secondary &&
            g_variant_lookup(dict,"DatabaseIdentifier","&s",&identifier) && *identifier)
            version=g_strdup_printf("%s/%s/%s/%u",identifier,primary,secondary,count);
    }
    g_mutex_unlock(&client->pbap.mutex);
    return version;
}

GPtrArray *ev_obex_pull_contacts(EvObexClient *client, gboolean skip_owner_card,
                                 guint timeout_ms, GCancellable *cancellable, GError **error) {
    if (!ev_obex_client_open_pbap(client, timeout_ms, cancellable, error)) return NULL;
    if (!lock_session(client, &client->pbap, "pbap", timeout_ms, cancellable, error)) return NULL;
    ObexSession *session = &client->pbap;
    GVariant *reply = bus_call(session, session->path, PBAP_IFACE, "Select",
        g_variant_new("(ss)", "int", "pb"), G_VARIANT_TYPE("()"), timeout_ms, cancellable, error);
    if (reply == NULL) goto fail;
    g_variant_unref(reply);
    char *path = make_temp_path(error);
    if (path == NULL) goto fail;
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "Format", g_variant_new_string("vcard30"));
    g_variant_builder_add(&b, "{sv}", "Offset", g_variant_new_uint16(skip_owner_card ? 1U : 0U));
    g_variant_builder_add(&b, "{sv}", "MaxCount", g_variant_new_uint16(G_MAXUINT16));
    reply = bus_call(session, session->path, PBAP_IFACE, "PullAll",
        g_variant_new("(s@a{sv})", path, g_variant_builder_end(&b)), G_VARIANT_TYPE("(oa{sv})"),
        timeout_ms, cancellable, error);
    if (reply == NULL) { remove_temp_path(path); goto fail; }
    const char *transfer_path = NULL;
    GVariant *transfer_properties = NULL;
    g_variant_get(reply, "(&o@a{sv})", &transfer_path, &transfer_properties);
    char *transfer_copy = g_strdup(transfer_path);
    g_variant_unref(reply);
    gboolean completed = wait_transfer(session, transfer_copy, transfer_properties, NULL,
                                       timeout_ms, cancellable, error);
    g_variant_unref(transfer_properties);
    g_free(transfer_copy);
    guint8 *data = NULL;
    gsize length = 0U;
    GPtrArray *contacts = NULL;
    if (completed && read_file_limited(path, &data, &length, error)) contacts = ev_obex_parse_vcards(data, length, error);
    g_free(data);
    remove_temp_path(path);
    g_mutex_unlock(&client->pbap.mutex);
    return contacts;
fail:
    g_mutex_unlock(&client->pbap.mutex);
    return NULL;
}

static const char *normalize_folder(const char *folder) {
    if (folder == NULL) return NULL;
    if (g_ascii_strcasecmp(folder, "inbox") == 0) return "inbox";
    if (g_ascii_strcasecmp(folder, "outbox") == 0) return "outbox";
    if (g_ascii_strcasecmp(folder, "sent") == 0) return "sent";
    if (g_ascii_strcasecmp(folder, "draft") == 0) return "draft";
    if (g_ascii_strcasecmp(folder, "deleted") == 0) return "deleted";
    return NULL;
}

static char *variant_string(GVariant *props, const char *key) {
    const char *value = NULL;
    if (g_variant_lookup(props, key, "&s", &value)) return g_strdup(value);
    return NULL;
}

static EvObexMessage *message_from_properties(const char *path, GVariant *props) {
    EvObexMessage *message = g_new0(EvObexMessage, 1);
    message->id = g_strdup(path);
    message->folder = variant_string(props, "Folder");
    message->subject = variant_string(props, "Subject");
    message->timestamp = variant_string(props, "Timestamp");
    message->sender = variant_string(props, "Sender");
    message->sender_address = variant_string(props, "SenderAddress");
    message->recipient = variant_string(props, "Recipient");
    message->recipient_address = variant_string(props, "RecipientAddress");
    message->type = variant_string(props, "Type");
    message->status = variant_string(props, "Status");
    (void)g_variant_lookup(props, "Read", "b", &message->read);
    (void)g_variant_lookup(props, "Sent", "b", &message->sent);
    return message;
}

/* Called with the session lock held. Folder changes are relative to the current folder. */
static gboolean prepare_map(ObexSession *session, guint timeout_ms,
                            GCancellable *cancellable, GError **error) {
    if (session->folder_ready) return TRUE;
    GVariant *reply = bus_call(session, session->path, MAP_IFACE, "SetFolder",
        g_variant_new("(s)", "telecom/msg"), G_VARIANT_TYPE("()"), timeout_ms, cancellable, error);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    session->folder_ready = TRUE;
    return TRUE;
}

GPtrArray *ev_obex_list_messages(EvObexClient *client, const char *folder, const char *since,
                                 guint max_count, guint timeout_ms,
                                 GCancellable *cancellable, GError **error) {
    const char *name = normalize_folder(folder);
    if (name == NULL) {
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "MAP folder must be inbox, outbox, sent, draft or deleted", error);
        return NULL;
    }
    if (!ev_obex_client_open_map(client, timeout_ms, cancellable, error)) return NULL;
    if (!lock_session(client, &client->map, "map", timeout_ms, cancellable, error)) return NULL;
    ObexSession *session = &client->map;
    if (!prepare_map(session, timeout_ms, cancellable, error)) goto fail;
    GVariant *reply;
    guint16 count = (guint16)MIN(max_count, (guint)G_MAXUINT16);
    reply = bus_call(session, session->path, MAP_IFACE, "ListMessages",
        g_variant_new("(s@a{sv})", name, message_filters(since, count)),
        G_VARIANT_TYPE("(a{oa{sv}})"), timeout_ms, cancellable, error);
    if (reply == NULL) goto fail;
    GVariant *list = NULL;
    g_variant_get(reply, "(@a{oa{sv}})", &list);
    GPtrArray *messages = g_ptr_array_new_with_free_func((GDestroyNotify)ev_obex_message_free);
    GVariantIter iter;
    const char *path = NULL;
    GVariant *props = NULL;
    g_variant_iter_init(&iter, list);
    while (g_variant_iter_next(&iter, "{&o@a{sv}}", &path, &props)) {
        if (!is_session_child_path(session, path)) {
            g_variant_unref(props);
            g_ptr_array_unref(messages);
            g_variant_unref(list);
            g_variant_unref(reply);
            set_error(EV_OBEX_ERROR_MALFORMED_DATA, "BlueZ returned a message path outside its MAP session", error);
            goto fail;
        }
        g_ptr_array_add(messages, message_from_properties(path, props));
        g_variant_unref(props);
    }
    g_variant_unref(list);
    g_variant_unref(reply);
    g_mutex_unlock(&client->map.mutex);
    return messages;
fail:
    g_mutex_unlock(&client->map.mutex);
    return NULL;
}

EvObexMessage *ev_obex_get_message(EvObexClient *client, const char *message_path,
                                   guint timeout_ms, GCancellable *cancellable,
                                   GError **error) {
    if (client == NULL || message_path == NULL || !g_variant_is_object_path(message_path)) {
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "A MAP message object path is required", error);
        return NULL;
    }
    if (!ev_obex_client_open_map(client, timeout_ms, cancellable, error)) return NULL;
    if (!lock_session(client, &client->map, "map", timeout_ms, cancellable, error)) return NULL;
    if (!is_session_child_path(&client->map, message_path)) {
        g_mutex_unlock(&client->map.mutex);
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "Message path does not belong to this MAP session", error);
        return NULL;
    }
    GVariant *message_reply = bus_call(&client->map, message_path, PROPERTIES_IFACE, "GetAll",
        g_variant_new("(s)", MESSAGE_IFACE), G_VARIANT_TYPE("(a{sv})"), timeout_ms, cancellable, error);
    if (message_reply == NULL) {
        g_mutex_unlock(&client->map.mutex);
        return NULL;
    }
    GVariant *message_props = NULL;
    g_variant_get(message_reply, "(@a{sv})", &message_props);
    EvObexMessage *message = message_from_properties(message_path, message_props);
    g_variant_unref(message_props);
    g_variant_unref(message_reply);
    char *path = make_temp_path(error);
    if (path == NULL) {
        ev_obex_message_free(message);
        g_mutex_unlock(&client->map.mutex);
        return NULL;
    }
    GVariant *reply = bus_call(&client->map, message_path, MESSAGE_IFACE, "Get",
        g_variant_new("(sb)", path, FALSE), G_VARIANT_TYPE("(oa{sv})"), timeout_ms, cancellable, error);
    if (reply == NULL) {
        remove_temp_path(path);
        ev_obex_message_free(message);
        g_mutex_unlock(&client->map.mutex);
        return NULL;
    }
    const char *transfer = NULL;
    GVariant *transfer_properties = NULL;
    g_variant_get(reply, "(&o@a{sv})", &transfer, &transfer_properties);
    char *transfer_copy = g_strdup(transfer);
    g_variant_unref(reply);
    gboolean complete = wait_transfer(&client->map, transfer_copy, transfer_properties,
                                      NULL, timeout_ms, cancellable, error);
    g_variant_unref(transfer_properties);
    g_free(transfer_copy);
    guint8 *data = NULL;
    gsize length = 0U;
    if (complete && read_file_limited(path, &data, &length, error)) message->body = ev_obex_parse_bmessage(data, length, error);
    if (message->body == NULL) {
        ev_obex_message_free(message);
        message = NULL;
    }
    g_free(data);
    remove_temp_path(path);
    g_mutex_unlock(&client->map.mutex);
    return message;
}

gboolean ev_obex_set_message_read(EvObexClient *client, const char *message_path,
                                  gboolean read, guint timeout_ms,
                                  GCancellable *cancellable, GError **error) {
    if (client == NULL || message_path == NULL || !g_variant_is_object_path(message_path)) {
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "A MAP message object path is required", error);
        return FALSE;
    }
    if (!ev_obex_client_open_map(client, timeout_ms, cancellable, error)) return FALSE;
    if (!lock_session(client, &client->map, "map", timeout_ms, cancellable, error)) return FALSE;
    if (!is_session_child_path(&client->map, message_path)) {
        g_mutex_unlock(&client->map.mutex);
        set_error(EV_OBEX_ERROR_INVALID_ARGUMENT, "Message path does not belong to this MAP session", error);
        return FALSE;
    }
    GVariant *reply = bus_call(&client->map, message_path, PROPERTIES_IFACE, "Set",
        g_variant_new("(ssv)", MESSAGE_IFACE, "Read", g_variant_new_boolean(read)),
        G_VARIANT_TYPE("()"), timeout_ms, cancellable, error);
    g_mutex_unlock(&client->map.mutex);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

gboolean ev_obex_update_inbox(EvObexClient *client, guint timeout_ms,
                              GCancellable *cancellable, GError **error) {
    if (!ev_obex_client_open_map(client, timeout_ms, cancellable, error)) return FALSE;
    if (!lock_session(client, &client->map, "map", timeout_ms, cancellable, error)) return FALSE;
    GVariant *reply = bus_call(&client->map, client->map.path, MAP_IFACE, "UpdateInbox",
        NULL, G_VARIANT_TYPE("()"), timeout_ms, cancellable, error);
    g_mutex_unlock(&client->map.mutex);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

gboolean ev_obex_send_message(EvObexClient *client, const char *recipient,
                              const char *utf8_body, guint timeout_ms,
                              GCancellable *cancellable, GError **error) {
    if (!ev_obex_client_open_map(client, timeout_ms, cancellable, error)) return FALSE;
    if (cancellable != NULL && g_cancellable_is_cancelled(cancellable)) {
        set_error(EV_OBEX_ERROR_CANCELLED, "Send cancelled before MAP submission", error);
        return FALSE;
    }
    char *bmessage = ev_obex_build_sms_bmessage(recipient, utf8_body, error);
    if (bmessage == NULL) return FALSE;
    if (!lock_session(client, &client->map, "map", timeout_ms, cancellable, error)) {
        g_free(bmessage);
        return FALSE;
    }
    if (!prepare_map(&client->map, timeout_ms, cancellable, error)) {
        g_free(bmessage);
        g_mutex_unlock(&client->map.mutex);
        return FALSE;
    }
    char *path = make_temp_path(error);
    if (path == NULL) { g_mutex_unlock(&client->map.mutex); g_free(bmessage); return FALSE; }
    if (!g_file_set_contents(path, bmessage, -1, error)) {
        map_error(error, FALSE);
        remove_temp_path(path);
        g_free(bmessage);
        g_mutex_unlock(&client->map.mutex);
        return FALSE;
    }
    /* Subscribe before submission. This private context is not dispatched until
     * PushMessage gives us the unique transfer path to filter on. */
    GMainContext *signals=g_main_context_new();
    g_main_context_push_thread_default(signals);
    TransferWatch submission={0};
    guint subscription=g_dbus_connection_signal_subscribe(client->map.bus,
        OBEX_NAME,PROPERTIES_IFACE,"PropertiesChanged",NULL,TRANSFER_IFACE,
        G_DBUS_SIGNAL_FLAGS_NONE,transfer_properties_changed,&submission,NULL);
    GVariant *reply = bus_call(&client->map, client->map.path, MAP_IFACE, "PushMessage",
        g_variant_new("(ss@a{sv})", path, "outbox", dict_string("Charset", "utf8")),
        G_VARIANT_TYPE("(oa{sv})"), timeout_ms, cancellable, error);
    g_free(bmessage);
    gboolean result = FALSE;
    if (reply != NULL) {
        const char *transfer = NULL;
        GVariant *transfer_properties = NULL;
        g_variant_get(reply, "(&o@a{sv})", &transfer, &transfer_properties);
        char *transfer_copy = g_strdup(transfer);
        g_variant_unref(reply);
        result = wait_transfer(&client->map, transfer_copy, transfer_properties, &submission,
                               timeout_ms, cancellable, error);
        g_variant_unref(transfer_properties);
        g_free(transfer_copy);
    }
    g_dbus_connection_signal_unsubscribe(client->map.bus,subscription);
    g_main_context_pop_thread_default(signals);
    g_main_context_unref(signals);
    remove_temp_path(path);
    g_mutex_unlock(&client->map.mutex);
    return result;
}
