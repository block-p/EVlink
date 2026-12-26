#ifndef EVLINK_AIRDROP_H
#define EVLINK_AIRDROP_H

#include <gio/gio.h>

typedef struct {
    GSubprocess *receive_proc;
    GSubprocess *owl_proc;
    gboolean receiving;
    char *last_error;
    char *last_received;
    char *download_dir;
} EvAirDropManager;

void ev_airdrop_init(EvAirDropManager *mgr);
void ev_airdrop_clear(EvAirDropManager *mgr);

void ev_airdrop_status(EvAirDropManager *mgr, gboolean *available, gboolean *receiving,
                       gboolean *awdl_up, char **detail, char **last_received);

/* Returns a(sss): (id, name, model). */
GVariant *ev_airdrop_find(GError **error);
gboolean ev_airdrop_send(const char *receiver, const char *file_path, GError **error);
gboolean ev_airdrop_start_receive(EvAirDropManager *mgr, const char *download_dir, GError **error);
void ev_airdrop_stop_receive(EvAirDropManager *mgr);
gboolean ev_airdrop_setup(GError **error);

#endif
