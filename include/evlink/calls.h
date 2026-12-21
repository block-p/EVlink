#ifndef EVLINK_CALLS_H
#define EVLINK_CALLS_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _EvCallManager EvCallManager;
typedef struct _EvCallManagerClass EvCallManagerClass;

#define EV_TYPE_CALL_MANAGER (ev_call_manager_get_type())
#define EV_IS_CALL_MANAGER(object) (G_TYPE_CHECK_INSTANCE_TYPE((object), EV_TYPE_CALL_MANAGER))
GType ev_call_manager_get_type(void) G_GNUC_CONST;

typedef struct {
    /* Strings are owned by this structure. The manager owns event payloads
     * during callbacks; values returned from list() are owned by the caller. */
    gchar *path;
    gchar *number;
    gchar *name;
    gchar *state;
} EvCall;

typedef enum {
    EV_CALL_EVENT_AVAILABLE,
    EV_CALL_EVENT_UNAVAILABLE,
    EV_CALL_EVENT_ADDED,
    EV_CALL_EVENT_UPDATED,
    EV_CALL_EVENT_REMOVED,
    EV_CALL_EVENT_CONNECTING
} EvCallEvent;

typedef void (*EvCallEventFunc)(EvCallManager *manager,
                                EvCallEvent event,
                                /* Borrowed for the duration of this callback. */
                                const EvCall *call,
                                /* Borrowed optional diagnostic text. */
                                const gchar *message,
                                gpointer user_data);

typedef void (*EvCallOperationFunc)(EvCallManager *manager,
                                    /* Borrowed until the callback returns; set only for Dial. */
                                    const gchar *created_call_path,
                                    /* Borrowed until the callback returns. */
                                    const GError *error,
                                    gpointer user_data);

/* user_data is retained until manager finalization, then user_data_destroy runs. */
EvCallManager *ev_call_manager_new(EvCallEventFunc event_func,
                                   gpointer user_data,
                                   GDestroyNotify user_data_destroy);
/* Opens system-bus monitoring. Returns TRUE even when oFono/HFP is absent;
 * absence is reported by an UNAVAILABLE event and may recover at runtime. */
gboolean ev_call_manager_open(EvCallManager *manager, GError **error);
/* Binds calls to exactly the selected BlueZ Device1 path. NULL clears selection.
 * A non-NULL path must match an oFono Type="hfp" modem by Bluetooth address.
 * Activation is asynchronous; CONNECTING and availability events report progress. */
gboolean ev_call_manager_select_device(EvCallManager *manager,
                                       const gchar *bluez_path,
                                       GError **error);
gboolean ev_call_manager_is_available(EvCallManager *manager);
/* Borrowed path, valid until the selected modem changes or manager is destroyed. */
const gchar *ev_call_manager_get_modem_path(EvCallManager *manager);
/* Returns a caller-owned array of caller-owned EvCall copies. */
GPtrArray *ev_call_manager_list(EvCallManager *manager);
void ev_call_free(EvCall *call);

gboolean ev_call_number_is_valid(const gchar *number);

/* Phone-call backend setup helpers. EVlink never elevates privileges or edits
 * system-wide files; callers present or install these fragments explicitly. */
char *ev_call_setup_ofono_policy_xml(const char *username);
char *ev_call_setup_wireplumber_conf(void);
char *ev_call_setup_wireplumber_conf_path(void);
gboolean ev_call_setup_install_wireplumber_conf(char **path_written, GError **error);

/* Async methods return FALSE only when the request could not be queued. On TRUE,
 * callback is invoked once with the remote result. Manager is retained until then. */
gboolean ev_call_manager_dial_async(EvCallManager *manager,
                                    const gchar *number,
                                    GCancellable *cancellable,
                                    EvCallOperationFunc callback,
                                    gpointer user_data,
                                    GError **error);
gboolean ev_call_manager_answer_async(EvCallManager *manager,
                                      const gchar *call_path,
                                      GCancellable *cancellable,
                                      EvCallOperationFunc callback,
                                      gpointer user_data,
                                      GError **error);
gboolean ev_call_manager_hangup_async(EvCallManager *manager,
                                      const gchar *call_path,
                                      GCancellable *cancellable,
                                      EvCallOperationFunc callback,
                                      gpointer user_data,
                                      GError **error);

G_END_DECLS

#endif
