#ifndef EVLINK_OBEX_H
#define EVLINK_OBEX_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct EvObexClient EvObexClient;

/* MAP is a phone-provided mailbox view, not an account archive: iPhone MAP
 * commonly reports SMS and iMessage together as SMS_GSM and does not provide
 * stable conversation identifiers or complete iCloud history. Android MAP
 * coverage and remote send behavior vary by vendor and OS. Callers should
 * present capability errors and must not automatically retry unknown sends. */

typedef enum {
    EV_OBEX_ERROR_INVALID_ARGUMENT,
    EV_OBEX_ERROR_BUS_UNAVAILABLE,
    EV_OBEX_ERROR_PERMISSION_DENIED,
    EV_OBEX_ERROR_NOT_SUPPORTED,
    EV_OBEX_ERROR_TIMEOUT,
    EV_OBEX_ERROR_CANCELLED,
    EV_OBEX_ERROR_OUTCOME_UNKNOWN,
    EV_OBEX_ERROR_MALFORMED_DATA,
    EV_OBEX_ERROR_FAILED
} EvObexError;

#define EV_OBEX_ERROR (ev_obex_error_quark())
GQuark ev_obex_error_quark(void);

typedef struct {
    char *uid;
    char *display_name;
    char *family_name;
    char *given_name;
    GPtrArray *phone_numbers; /* owned strings */
    GPtrArray *email_addresses; /* owned strings */
} EvObexContact;

typedef struct {
    /* Current BlueZ Message1 object path. It is valid only for the active MAP
     * session; refresh it after reconnecting and do not persist it as a stable
     * conversation or message identifier. */
    char *id;
    char *folder;
    char *subject;
    char *timestamp;
    char *sender;
    char *sender_address;
    char *recipient;
    char *recipient_address;
    char *type;
    char *status;
    char *body;
    gboolean read;
    gboolean sent;
} EvObexMessage;

/* A client opens independent private D-Bus owners for PBAP and MAP. Pass the
 * Bluetooth address in canonical form, for example "AA:BB:CC:DD:EE:FF".
 * Sessions remain open until explicitly closed or the client is freed. */
EvObexClient *ev_obex_client_new(const char *device_address, GError **error);
void ev_obex_client_close_pbap(EvObexClient *client);
void ev_obex_client_close_map(EvObexClient *client);
void ev_obex_client_free(EvObexClient *client);

gboolean ev_obex_client_open_pbap(EvObexClient *client, guint timeout_ms,
                                  GCancellable *cancellable, GError **error);
gboolean ev_obex_client_open_map(EvObexClient *client, guint timeout_ms,
                                 GCancellable *cancellable, GError **error);

/* Ask BlueZ's OBEX session for the remote capability string. Returns owned
 * UTF-8 data, or EV_OBEX_ERROR_NOT_SUPPORTED when the PSE omits this feature. */
char *ev_obex_get_capabilities(EvObexClient *client, gboolean map_profile,
                               guint timeout_ms, GCancellable *cancellable,
                               GError **error);

/* skip_owner_card should be true for PSEs that reserve phonebook offset 0 for
 * their local owner card. This performs PBAP Select("int", "pb") followed by
 * PullAll and returns a GPtrArray of EvObexContact*. */
char *ev_obex_phonebook_version(EvObexClient *client, GCancellable *cancel);
GPtrArray *ev_obex_pull_contacts(EvObexClient *client, gboolean skip_owner_card,
                                 guint timeout_ms, GCancellable *cancellable,
                                 GError **error);

/* folder accepts inbox, outbox, sent, draft or deleted. max_count is clamped
 * to MAP's uint16 range. A returned array owns EvObexMessage*. */
GPtrArray *ev_obex_list_messages(EvObexClient *client, const char *folder, const char *since,
                                 guint max_count, guint timeout_ms,
                                 GCancellable *cancellable, GError **error);
EvObexMessage *ev_obex_get_message(EvObexClient *client, const char *message_path,
                                   guint timeout_ms, GCancellable *cancellable,
                                   GError **error);
gboolean ev_obex_set_message_read(EvObexClient *client, const char *message_path,
                                  gboolean read, guint timeout_ms,
                                  GCancellable *cancellable, GError **error);
gboolean ev_obex_update_inbox(EvObexClient *client, guint timeout_ms,
                              GCancellable *cancellable, GError **error);

/* Success means MAP reported the PushMessage transfer complete. It does not
 * mean the carrier delivered the text. An ambiguous transfer is surfaced as
 * EV_OBEX_ERROR_OUTCOME_UNKNOWN so callers do not retry automatically. */
gboolean ev_obex_send_message(EvObexClient *client, const char *recipient,
                              const char *utf8_body, guint timeout_ms,
                              GCancellable *cancellable, GError **error);

/* Pure parsers/builders are exposed for fixtures and fuzz tests. Input is
 * length-delimited UTF-8. vCard 2.1 quoted-printable data is rejected when it
 * cannot be decoded safely; vCard 3.0 escaping and folded lines are handled. */
GPtrArray *ev_obex_parse_vcards(const guint8 *data, gsize length, GError **error);
char *ev_obex_parse_bmessage(const guint8 *data, gsize length, GError **error);
char *ev_obex_build_sms_bmessage(const char *recipient, const char *utf8_body,
                                 GError **error);

void ev_obex_contact_free(EvObexContact *contact);
void ev_obex_message_free(EvObexMessage *message);

G_END_DECLS

#endif
