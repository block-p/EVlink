#ifndef EVLINK_DATABASE_H
#define EVLINK_DATABASE_H

#include <glib.h>
#include <sqlite3.h>
#include "evlink/obex.h"

typedef struct {
    sqlite3 *handle;
    char *path;
} EvDatabase;

gboolean ev_database_open(EvDatabase *database, GError **error);
void ev_database_close(EvDatabase *database);
gboolean ev_database_add_mock_device(EvDatabase *database, char **id_out, GError **error);
gboolean ev_database_store_device(EvDatabase *database, const char *id, const char *name,
                                  const char *platform, GError **error);
gboolean ev_database_remove_device(EvDatabase *database, const char *id, gboolean *removed, GError **error);
gboolean ev_database_count_devices(EvDatabase *database, guint *count, GError **error);
gboolean ev_database_list_devices(EvDatabase *database, GPtrArray **devices_out, GError **error);
gboolean ev_database_replace_contacts(EvDatabase *database, const char *device_id,
                                      const GPtrArray *contacts, GError **error);
char *ev_database_find_contact_name(EvDatabase *database, const char *device_id,
                                    const char *phone_number);
gboolean ev_database_store_messages(EvDatabase *database, const char *device_id,
                                    const GPtrArray *messages, GError **error);
gboolean ev_database_store_message(EvDatabase *database, const char *device_id,
                                   const EvObexMessage *message, GError **error);

gboolean ev_database_mark_viewed(sqlite3 *db,const char *device,GHashTable *items);

#endif
