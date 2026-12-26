#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <unistd.h>
#include "evlink/database.h"

#include "evlink/device.h"

#include <glib/gstdio.h>
#include <errno.h>
#include <sys/stat.h>

static GQuark ev_database_error_quark(void) {
    return g_quark_from_static_string("evlink-database-error");
}

static void set_sqlite_error(GError **error, sqlite3 *handle, const char *operation) {
    g_set_error(error, ev_database_error_quark(), sqlite3_errcode(handle), "%s: %s", operation,
                sqlite3_errmsg(handle));
}

static void free_device_record(gpointer data) {
    EvDevice *device = data;
    ev_device_clear(device);
    g_free(device);
}

gboolean ev_database_open(EvDatabase *database, GError **error) {
    g_return_val_if_fail(database != NULL, FALSE);
    const char *data_home = g_get_user_data_dir();
    char *directory = g_build_filename(data_home, "evlink", NULL);
    if (g_mkdir_with_parents(directory, 0700) != 0) {
        int saved_errno = errno;
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved_errno), "Cannot create %s: %s",
                    directory, g_strerror(saved_errno));
        g_free(directory);
        return FALSE;
    }
    int dirfd = open(directory, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    struct stat info;
    gboolean secure = dirfd >= 0 && fstat(dirfd, &info) == 0 &&
                      info.st_uid == geteuid() && fchmod(dirfd, 0700) == 0;
    int fd = secure ? openat(dirfd, "evlink.db",
        O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600) : -1;
    secure = fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
             info.st_uid == geteuid() && info.st_nlink == 1 && fchmod(fd, 0600) == 0;
    if (fd >= 0) close(fd);
    if (dirfd >= 0) close(dirfd);
    if (!secure) {
        g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_ACCES,
                            "EVlink requires a private data directory and database owned by this user");
        g_free(directory);
        return FALSE;
    }
    database->path = g_build_filename(directory, "evlink.db", NULL);
    g_free(directory);
    int rc = sqlite3_open_v2(database->path, &database->handle,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Open database");
        ev_database_close(database);
        return FALSE;
    }
    sqlite3_busy_timeout(database->handle, 3000);
    const char *schema =
        "PRAGMA foreign_keys=ON; PRAGMA secure_delete=ON;"
        "CREATE TABLE IF NOT EXISTS devices ("
        " id TEXT PRIMARY KEY NOT NULL, name TEXT NOT NULL, platform TEXT NOT NULL,"
        " battery_percent INTEGER NOT NULL CHECK(battery_percent BETWEEN -1 AND 100),"
        " connected INTEGER NOT NULL CHECK(connected IN (0,1)),"
        " is_mock INTEGER NOT NULL CHECK(is_mock IN (0,1)), created_at INTEGER NOT NULL DEFAULT(unixepoch())"
        ");"
        "CREATE TABLE IF NOT EXISTS contacts ("
        " device_id TEXT NOT NULL REFERENCES devices(id) ON DELETE CASCADE,"
        " uid TEXT NOT NULL, display_name TEXT NOT NULL, family_name TEXT NOT NULL, given_name TEXT NOT NULL,"
        " PRIMARY KEY(device_id,uid));"
        "CREATE TABLE IF NOT EXISTS contact_values ("
        " device_id TEXT NOT NULL, uid TEXT NOT NULL, kind TEXT NOT NULL, value TEXT NOT NULL,"
        " FOREIGN KEY(device_id,uid) REFERENCES contacts(device_id,uid) ON DELETE CASCADE);"
        "CREATE TABLE IF NOT EXISTS messages ("
        " device_id TEXT NOT NULL REFERENCES devices(id) ON DELETE CASCADE, message_id TEXT NOT NULL,"
        " folder TEXT NOT NULL, subject TEXT NOT NULL, timestamp TEXT NOT NULL, sender TEXT NOT NULL,"
        " sender_address TEXT NOT NULL, recipient TEXT NOT NULL, recipient_address TEXT NOT NULL,"
        " type TEXT NOT NULL, status TEXT NOT NULL, body TEXT NOT NULL, read INTEGER NOT NULL, sent INTEGER NOT NULL,"
        " updated_at INTEGER NOT NULL DEFAULT(unixepoch()), PRIMARY KEY(device_id,message_id));"
        "CREATE TABLE IF NOT EXISTS viewed_messages ("
        " device_id TEXT NOT NULL, message_id TEXT NOT NULL, timestamp TEXT NOT NULL,"
        " PRIMARY KEY(device_id,message_id), FOREIGN KEY(device_id,message_id)"
        " REFERENCES messages(device_id,message_id) ON DELETE CASCADE);"
        "CREATE TABLE IF NOT EXISTS phonebook_sync(device_id TEXT PRIMARY KEY REFERENCES devices(id) ON DELETE CASCADE,revision TEXT);"
        "CREATE INDEX IF NOT EXISTS contact_lookup ON contact_values(device_id,uid);"
        "CREATE INDEX IF NOT EXISTS contact_name ON contacts(device_id,display_name COLLATE NOCASE);"
        "CREATE INDEX IF NOT EXISTS msg_time ON messages(device_id,folder,timestamp DESC);";
    char *message = NULL;
    rc = sqlite3_exec(database->handle, schema, NULL, NULL, &message);
    if (rc != SQLITE_OK) {
        g_set_error(error, ev_database_error_quark(), rc, "Create database schema: %s",
                    message != NULL ? message : sqlite3_errmsg(database->handle));
        sqlite3_free(message);
        ev_database_close(database);
        return FALSE;
    }
    return TRUE;
}

void ev_database_close(EvDatabase *database) {
    if (database == NULL) return;
    if (database->handle != NULL) sqlite3_close(database->handle);
    g_clear_pointer(&database->path, g_free);
    database->handle = NULL;
}

gboolean ev_database_add_mock_device(EvDatabase *database, char **id_out, GError **error) {
    g_return_val_if_fail(database != NULL && database->handle != NULL, FALSE);
    const char *sql = "INSERT INTO devices(id,name,platform,battery_percent,connected,is_mock) VALUES(?1,?2,?3,?4,?5,?6)";
    sqlite3_stmt *statement = NULL;
    int rc = sqlite3_prepare_v2(database->handle, sql, -1, &statement, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Prepare mock device");
        return FALSE;
    }
    char *id = g_uuid_string_random();
    (void)sqlite3_bind_text(statement, 1, id, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(statement, 2, "EVlink Demo Phone", -1, SQLITE_STATIC);
    (void)sqlite3_bind_text(statement, 3, "mock", -1, SQLITE_STATIC);
    (void)sqlite3_bind_int(statement, 4, 87);
    (void)sqlite3_bind_int(statement, 5, 1);
    (void)sqlite3_bind_int(statement, 6, 1);
    rc = sqlite3_step(statement);
    sqlite3_finalize(statement);
    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, database->handle, "Insert mock device");
        g_free(id);
        return FALSE;
    }
    if (id_out != NULL) *id_out = id;
    else g_free(id);
    return TRUE;
}

gboolean ev_database_store_device(EvDatabase *database, const char *id, const char *name,
                                  const char *platform, GError **error) {
    g_return_val_if_fail(database != NULL && database->handle != NULL, FALSE);
    sqlite3_stmt *statement = NULL;
    const char *sql = "INSERT INTO devices(id,name,platform,battery_percent,connected,is_mock) "
                      "VALUES(?1,?2,?3,-1,0,0) ON CONFLICT(id) DO UPDATE SET "
                      "name=excluded.name,platform=excluded.platform,is_mock=0";
    int rc = sqlite3_prepare_v2(database->handle, sql, -1, &statement, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Prepare paired device");
        return FALSE;
    }
    (void)sqlite3_bind_text(statement, 1, id, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(statement, 2, name, -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_text(statement, 3, platform, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(statement);
    sqlite3_finalize(statement);
    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, database->handle, "Store paired device");
        return FALSE;
    }
    return TRUE;
}

gboolean ev_database_remove_device(EvDatabase *database, const char *id, gboolean *removed, GError **error) {
    g_return_val_if_fail(database != NULL && database->handle != NULL && id != NULL, FALSE);
    sqlite3_stmt *statement = NULL;
    int rc = sqlite3_prepare_v2(database->handle, "DELETE FROM devices WHERE id=?1", -1, &statement, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Prepare device removal");
        return FALSE;
    }
    (void)sqlite3_bind_text(statement, 1, id, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(statement);
    sqlite3_finalize(statement);
    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, database->handle, "Remove device");
        return FALSE;
    }
    if (removed != NULL) *removed = sqlite3_changes(database->handle) > 0;
    return TRUE;
}

gboolean ev_database_count_devices(EvDatabase *database, guint *count, GError **error) {
    g_return_val_if_fail(database != NULL && database->handle != NULL && count != NULL, FALSE);
    sqlite3_stmt *statement = NULL;
    int rc = sqlite3_prepare_v2(database->handle, "SELECT count(*) FROM devices", -1, &statement, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Prepare device count");
        return FALSE;
    }
    rc = sqlite3_step(statement);
    if (rc == SQLITE_ROW) *count = (guint)sqlite3_column_int(statement, 0);
    sqlite3_finalize(statement);
    if (rc != SQLITE_ROW) {
        set_sqlite_error(error, database->handle, "Read device count");
        return FALSE;
    }
    return TRUE;
}

gboolean ev_database_list_devices(EvDatabase *database, GPtrArray **devices_out, GError **error) {
    g_return_val_if_fail(database != NULL && database->handle != NULL && devices_out != NULL, FALSE);
    GPtrArray *devices = g_ptr_array_new_with_free_func(free_device_record);
    sqlite3_stmt *statement = NULL;
    const char *sql = "SELECT id,name,platform,battery_percent,connected,is_mock FROM devices ORDER BY created_at,id";
    int rc = sqlite3_prepare_v2(database->handle, sql, -1, &statement, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Prepare device listing");
        g_ptr_array_unref(devices);
        return FALSE;
    }
    while ((rc = sqlite3_step(statement)) == SQLITE_ROW) {
        EvDevice *device = g_new0(EvDevice, 1);
        device->id = g_strdup((const char *)sqlite3_column_text(statement, 0));
        device->name = g_strdup((const char *)sqlite3_column_text(statement, 1));
        device->platform = g_strdup((const char *)sqlite3_column_text(statement, 2));
        device->battery_percent = sqlite3_column_int(statement, 3);
        device->connected = sqlite3_column_int(statement, 4) != 0;
        device->is_mock = sqlite3_column_int(statement, 5) != 0;
        g_ptr_array_add(devices, device);
    }
    sqlite3_finalize(statement);
    if (rc != SQLITE_DONE) {
        set_sqlite_error(error, database->handle, "Read device listing");
        g_ptr_array_unref(devices);
        return FALSE;
    }
    *devices_out = devices;
    return TRUE;
}

static const char *safe_string(const char *value) {
    return value != NULL ? value : "";
}

static gboolean step_done(EvDatabase *database, sqlite3_stmt *statement, const char *operation, GError **error) {
    int rc = sqlite3_step(statement);
    if (rc == SQLITE_DONE) return TRUE;
    set_sqlite_error(error, database->handle, operation);
    return FALSE;
}

static gboolean replace_contacts(EvDatabase *database, const char *device_id,
                                      const GPtrArray *contacts, GError **error) {
    g_return_val_if_fail(database != NULL && database->handle != NULL && device_id != NULL && contacts != NULL, FALSE);
    if (sqlite3_exec(database->handle, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Begin contact synchronization");
        return FALSE;
    }
    sqlite3_stmt *delete_stmt = NULL;
    sqlite3_stmt *insert_contact = NULL;
    sqlite3_stmt *insert_value = NULL;
    gboolean success = FALSE;
    int rc = sqlite3_prepare_v2(database->handle, "DELETE FROM contacts WHERE device_id=?1", -1, &delete_stmt, NULL);
    if (rc != SQLITE_OK) goto sqlite_fail;
    (void)sqlite3_bind_text(delete_stmt, 1, device_id, -1, SQLITE_TRANSIENT);
    if (!step_done(database, delete_stmt, "Clear previous contacts", error)) goto done;
    rc = sqlite3_prepare_v2(database->handle,
        "INSERT INTO contacts(device_id,uid,display_name,family_name,given_name) VALUES(?1,?2,?3,?4,?5)",
        -1, &insert_contact, NULL);
    if (rc != SQLITE_OK) goto sqlite_fail;
    rc = sqlite3_prepare_v2(database->handle,
        "INSERT INTO contact_values(device_id,uid,kind,value) VALUES(?1,?2,?3,?4)", -1, &insert_value, NULL);
    if (rc != SQLITE_OK) goto sqlite_fail;
    for (guint index = 0; index < contacts->len; index++) {
        const EvObexContact *contact = g_ptr_array_index((GPtrArray *)contacts, index);
        g_autofree char *fallback = g_strdup_printf("local:%u", index);
        const char *uid = contact->uid && *contact->uid ? contact->uid : fallback;
        (void)sqlite3_bind_text(insert_contact, 1, device_id, -1, SQLITE_TRANSIENT);
        (void)sqlite3_bind_text(insert_contact, 2, uid, -1, SQLITE_TRANSIENT);
        (void)sqlite3_bind_text(insert_contact, 3, safe_string(contact->display_name), -1, SQLITE_TRANSIENT);
        (void)sqlite3_bind_text(insert_contact, 4, safe_string(contact->family_name), -1, SQLITE_TRANSIENT);
        (void)sqlite3_bind_text(insert_contact, 5, safe_string(contact->given_name), -1, SQLITE_TRANSIENT);
        if (!step_done(database, insert_contact, "Store contact", error)) goto done;
        (void)sqlite3_reset(insert_contact);
        (void)sqlite3_clear_bindings(insert_contact);
        const GPtrArray *arrays[] = {contact->phone_numbers, contact->email_addresses};
        const char *kinds[] = {"phone", "email"};
        for (guint kind = 0; kind < G_N_ELEMENTS(arrays); kind++) {
            const GPtrArray *values = arrays[kind];
            if (values == NULL) continue;
            for (guint value_index = 0; value_index < values->len; value_index++) {
                (void)sqlite3_bind_text(insert_value, 1, device_id, -1, SQLITE_TRANSIENT);
                (void)sqlite3_bind_text(insert_value, 2, uid, -1, SQLITE_TRANSIENT);
                (void)sqlite3_bind_text(insert_value, 3, kinds[kind], -1, SQLITE_STATIC);
                (void)sqlite3_bind_text(insert_value, 4, safe_string(g_ptr_array_index((GPtrArray *)values, value_index)), -1, SQLITE_TRANSIENT);
                if (!step_done(database, insert_value, "Store contact value", error)) goto done;
                (void)sqlite3_reset(insert_value);
                (void)sqlite3_clear_bindings(insert_value);
            }
        }
    }
    success = TRUE;
    goto done;
sqlite_fail:
    set_sqlite_error(error, database->handle, "Prepare contact synchronization");
done:
    if (delete_stmt != NULL) sqlite3_finalize(delete_stmt);
    if (insert_contact != NULL) sqlite3_finalize(insert_contact);
    if (insert_value != NULL) sqlite3_finalize(insert_value);
    if (success) {
        if (sqlite3_exec(database->handle, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
            set_sqlite_error(error, database->handle, "Commit contact synchronization");
            (void)sqlite3_exec(database->handle, "ROLLBACK", NULL, NULL, NULL);
            return FALSE;
        }
        return TRUE;
    }
    (void)sqlite3_exec(database->handle, "ROLLBACK", NULL, NULL, NULL);
    return FALSE;
}

gboolean ev_database_store_message(EvDatabase *database, const char *device_id,
                                   const EvObexMessage *message, GError **error) {
    g_return_val_if_fail(database != NULL && database->handle != NULL && device_id != NULL && message != NULL, FALSE);
    const char *sql = "INSERT INTO messages(device_id,message_id,folder,subject,timestamp,sender,sender_address,recipient,recipient_address,type,status,body,read,sent,updated_at) "
                      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,unixepoch()) "
                      "ON CONFLICT(device_id,message_id) DO UPDATE SET folder=excluded.folder,subject=excluded.subject,"
                      "timestamp=excluded.timestamp,sender=excluded.sender,sender_address=excluded.sender_address,"
                      "recipient=excluded.recipient,recipient_address=excluded.recipient_address,type=excluded.type,"
                      "status=excluded.status,body=CASE WHEN ?15 OR timestamp<>excluded.timestamp THEN excluded.body ELSE messages.body END,"
                      "read=excluded.read,sent=excluded.sent,updated_at=unixepoch() "
                      "WHERE (folder,subject,timestamp,sender,sender_address,recipient,recipient_address,type,status,read,sent) IS NOT "
                      "(excluded.folder,excluded.subject,excluded.timestamp,excluded.sender,excluded.sender_address,excluded.recipient,excluded.recipient_address,excluded.type,excluded.status,excluded.read,excluded.sent)"
                      " OR (?15 AND body<>excluded.body)";
    sqlite3_stmt *statement = NULL;
    int rc = sqlite3_prepare_v2(database->handle, sql, -1, &statement, NULL);
    if (rc != SQLITE_OK) {
        set_sqlite_error(error, database->handle, "Prepare message storage");
        return FALSE;
    }
    // BlueZ allocates a new session prefix on every reconnect.
    const char *key = message->id ? strrchr(message->id, '/') : NULL;
    const char *values[] = {device_id, key ? key + 1 : message->id, message->folder, message->subject, message->timestamp,
        message->sender, message->sender_address, message->recipient, message->recipient_address,
        message->type, message->status, message->body};
    for (int index = 0; index < 12; index++)
        (void)sqlite3_bind_text(statement, index + 1, safe_string(values[index]), -1, SQLITE_TRANSIENT);
    (void)sqlite3_bind_int(statement, 13, message->read ? 1 : 0);
    (void)sqlite3_bind_int(statement, 14, message->sent ? 1 : 0);
    sqlite3_bind_int(statement, 15, message->body != NULL);
    gboolean success = step_done(database, statement, "Store message", error);
    sqlite3_finalize(statement);
    return success;
}

gboolean ev_database_store_messages(EvDatabase *database, const char *device_id,
                                    const GPtrArray *messages, GError **error) {
    g_return_val_if_fail(messages != NULL, FALSE);
    for (guint index = 0; index < messages->len; index++) {
        if (!ev_database_store_message(database, device_id, g_ptr_array_index((GPtrArray *)messages, index), error))
            return FALSE;
    }
    return TRUE;
}

// FULLMUTEX serializes individual calls. Hold its recursive lock across the transaction.
gboolean ev_database_replace_contacts(EvDatabase *database, const char *device_id,
                                      const GPtrArray *contacts, GError **error) {
    sqlite3_mutex *lock = sqlite3_db_mutex(database->handle);
    sqlite3_mutex_enter(lock);
    gboolean ok = replace_contacts(database, device_id, contacts, error);
    sqlite3_mutex_leave(lock);
    return ok;
}

static char *phone_digits(const char *number) {
    if (!number || !g_utf8_validate(number, -1, NULL)) return NULL;
    GString *digits = g_string_new(NULL);
    for (const char *p = number; *p; p = g_utf8_next_char(p)) {
        int digit = g_unichar_digit_value(g_utf8_get_char(p));
        if (digit >= 0) g_string_append_c(digits, (char)('0' + digit));
    }
    if (g_str_has_prefix(digits->str, "00")) g_string_erase(digits, 0, 2);
    return g_string_free(digits, FALSE);
}

char *ev_database_find_contact_name(EvDatabase *database, const char *device_id,
                                    const char *phone_number) {
    if (database == NULL || database->handle == NULL || phone_number == NULL || *phone_number == '\0')
        return NULL;
    g_autofree char *target = phone_digits(phone_number);
    if (!target || strlen(target) < 3) return NULL;
    size_t len = strlen(target);
    const char *sql =
        "SELECT c.display_name, c.given_name, c.family_name, cv.value "
        "FROM contacts c JOIN contact_values cv ON c.device_id=cv.device_id AND c.uid=cv.uid "
        "WHERE cv.kind='phone' AND (?1='' OR c.device_id=?1)";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(database->handle, sql, -1, &stmt, NULL) != SQLITE_OK) return NULL;
    (void)sqlite3_bind_text(stmt, 1, device_id ? device_id : "", -1, SQLITE_TRANSIENT);
    char *found = NULL;
    int best = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        g_autofree char *digits = phone_digits((const char *)sqlite3_column_text(stmt, 3));
        if (!digits) continue;
        size_t n = strlen(digits);
        int score = 0;
        if (g_str_equal(target, digits)) score = 3;
        else if (len >= 10 && n >= 10 &&
                 (len == 10 || n == 10 || target[0] == '0' || digits[0] == '0') &&
                 strcmp(target + len - 10, digits + n - 10) == 0) {
            /* Iranian trunk prefix 0 corresponds to +98. */
            score = ((len == 11 && target[0] == '0' && n == 12 && g_str_has_prefix(digits, "98")) ||
                     (n == 11 && digits[0] == '0' && len == 12 && g_str_has_prefix(target, "98"))) ? 2 : 1;
        }
        if (score <= best) continue;
        const char *disp = (const char *)sqlite3_column_text(stmt, 0);
        const char *given = (const char *)sqlite3_column_text(stmt, 1);
        const char *family = (const char *)sqlite3_column_text(stmt, 2);
        if (!(disp && *disp) && !(given && *given) && !(family && *family)) continue;
        g_free(found);
        best = score;
        if (disp && *disp) found = g_strdup(disp);
        else if ((given && *given) || (family && *family))
            found = g_strstrip(g_strdup_printf("%s %s", given ? given : "", family ? family : ""));
        if (best == 3) break;
    }
    sqlite3_finalize(stmt);
    return found && *found ? found : (g_free(found), NULL);
}

/* A phone's read flag can stay false across MAP syncs. Never change that flag
 * just because this desktop displayed a message. */
gboolean ev_database_mark_viewed(sqlite3 *db,const char *device,GHashTable *items) {
    sqlite3_stmt *st=NULL;
    const char *sql="INSERT OR REPLACE INTO viewed_messages(device_id,message_id,timestamp) "
        "SELECT device_id,message_id,timestamp FROM messages "
        "WHERE device_id=?1 AND message_id=?2 AND timestamp=?3 AND sent=0";
    if (sqlite3_exec(db,"BEGIN IMMEDIATE",NULL,NULL,NULL)!=SQLITE_OK) return FALSE;
    gboolean ok=sqlite3_prepare_v2(db,sql,-1,&st,NULL)==SQLITE_OK;
    GHashTableIter iter;
    gpointer id,stamp;
    g_hash_table_iter_init(&iter,items);
    while (ok && g_hash_table_iter_next(&iter,&id,&stamp)) {
        sqlite3_bind_text(st,1,device,-1,SQLITE_STATIC);
        sqlite3_bind_text(st,2,id,-1,SQLITE_STATIC);
        sqlite3_bind_text(st,3,stamp,-1,SQLITE_STATIC);
        ok=sqlite3_step(st)==SQLITE_DONE;
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    if (ok && sqlite3_exec(db,"COMMIT",NULL,NULL,NULL)==SQLITE_OK) return TRUE;
    sqlite3_exec(db,"ROLLBACK",NULL,NULL,NULL);
    return FALSE;
}
