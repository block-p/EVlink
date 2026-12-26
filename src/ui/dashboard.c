#include "evlink/ui.h"
#include "evlink/database.h"
#include "evlink/android.h"
#include "evlink/notifications.h"


#include "evlink/ipc.h"

#include <cui/cui.h>
#include <cui/cui_app.h>
#include <cui/cui_icons.h>

#include <stdio.h>
#include <string.h>

typedef enum {
    PAGE_OVERVIEW,
    PAGE_DEVICES,
    PAGE_MESSAGES,
    PAGE_CALLS,
    PAGE_CONTACTS,
    PAGE_NOTIFICATIONS,
    PAGE_SCREEN
} DashboardPage;

typedef struct {
    DashboardPage page;
    int tab;
} Location;

typedef struct {
    bool running;
    char pin[8];
    char message[256];
} MirrorView;

typedef struct {
    GDBusConnection *connection;
    cui_ctx *ui;
    DashboardPage page;
    GHashTable *app_icons;
    int tab;
    bool composing, scroll_inbox_top;
    bool picking, escape_down, back_requested, from_contact;
    Location history[32];
    guint depth;
    char query[128];
    char search[128], battery_id[64], charge[32];
    int capacity;
    bool power_busy;
    char android_power[100],power_serial[256];
    gint64 next_power;
    bool dark;
    guint device_count;
    bool loaded;
    char status[256];
    char incoming_call[256];
    char incoming_call_path[256];
    GVariant *devices;
    GVariant *adapters;
    GVariant *nearby;
    GVariant *calls;
    GVariant *contacts;
    GVariant *messages;
    GVariant *conversation;
    GVariant *active_notifications;
    gboolean calls_available;
    gboolean conversation_scroll_pending;
    bool calls_loaded;
    bool show_mirror_settings;
    char dial_number[96];
    char selected_device[256];
    char selected_device_name[128];
    char confirm_remove_device[256];
    char selected_message[256];
    char selected_message_name[128];
    char selected_message_address[128];
    char message_recipient[96];
    char message_search[128];
    char sms_text[2048];
    /* Owned by the main loop. A dispatched request belongs to its GTask. */
    GQueue sms_queue;
    bool sms_connection_stale;
    struct UiDataRequest *active_sms;
    GPtrArray *failed_sends;
    bool data_busy, refreshing_contacts, refresh_pending, edit_failed_sms;
    GVariant *indexed_contacts;
    GPtrArray *people;
    GHashTable *contact_names;
    GHashTable *viewed, *pending_views;
    gint64 retry_views;
    bool thread_pending;
    guint preview_tasks;
    GCancellable *detail_reads;
    GHashTable *drafts;
    char draft_to[96];
    int search_epoch, search_applied, compose_epoch, picker_epoch, message_epoch;
    bool dial_selected;
    unsigned dial_cursor;
    bool notifications_loaded, calls_enabled;
    bool notification_enabled_ui;
    bool messages_auto, contacts_auto;
    bool phone_selected_manually;
    bool selected_was_connected;
    char notification_status[512];
    char notification_source[24];
    char focused_notification_id[256];
    bool raise_window_pending;
    char messages_error[256];
    char contacts_error[256];
    char iphone_mirror_error[256];
    char android_mirror_error[256];
    MirrorView ios_mirror;
    MirrorView android_mirror;
    gint64 next_mirror_refresh;
    gint64 next_auto_refresh;
    gint64 next_inbox_refresh;
    gint64 next_contacts_refresh;
    gint64 next_notification_poll;
    gint64 next_calls_refresh;
    bool text_font_initialized;
    guint pairing_job_id;
    char pairing_state[32];
    char pairing_message[256];
    GCancellable *connect_cancel;
    char connecting_device[256];
    bool connecting_state;
    bool mirror_hls;
    char bluetooth_error[256];
    char android_serial[256];
    float android_max_size;
    float android_bitrate;
    float android_fps;
    bool android_fullscreen;
    bool android_audio, control, clipboard, adb_busy, refresh_saved;
    GVariant *adb_devices;
    GError *adb_error;
    gint64 next_adb;
    guint generation;
    char kde[128];
    char notification_target[300];
} DashboardState;

typedef enum { UI_DATA_CONTACTS, UI_DATA_MESSAGES, UI_DATA_THREAD, UI_DATA_SEND } UiDataOperation;
typedef struct UiDataRequest {
    DashboardState *state;
    UiDataOperation operation;
    guint generation;
    char *device_path;
    char *peer_address;
    GVariant *messages_snapshot;
    GVariant *updated_messages;
    GHashTable *unread;
    char *recipient;
    char *body;
    bool background, preview, unconfirmed;
    GCancellable *detail_reads;
} UiDataRequest;

static void ui_data_request_free(gpointer data) {
    UiDataRequest *request = data;
    g_clear_object(&request->detail_reads);
    g_free(request->device_path);
    g_free(request->peer_address);
    g_clear_pointer(&request->unread,g_hash_table_unref);
    g_clear_pointer(&request->messages_snapshot, g_variant_unref);
    g_clear_pointer(&request->updated_messages, g_variant_unref);
    g_free(request->recipient);
    g_free(request->body);
    g_free(request);
}

static gint compare_thread_message_time(GVariant *left, GVariant *right) {
    const char *left_body = NULL, *left_time = NULL, *left_status = NULL;
    const char *right_body = NULL, *right_time = NULL, *right_status = NULL;
    gboolean left_sent = FALSE, right_sent = FALSE;
    g_variant_get(left, "(&s&s&sb)", &left_body, &left_time, &left_status, &left_sent);
    g_variant_get(right, "(&s&s&sb)", &right_body, &right_time, &right_status, &right_sent);
    if (*left_time == '\0' || *right_time == '\0') return 0;
    return g_strcmp0(left_time, right_time);
}


static char *peer_key(const char *raw);

/* Reconcile local acceptances with MAP copies, consuming each match once.
 * Phone timestamps have second precision and may precede the acknowledgement. */
typedef struct {
    guint index;
    gint64 time;
    char *peer, *text;
    bool local, matched;
} SentCopy;

static GVariant *merge_sent_copies(GVariant *rows) {
    guint count=(guint)g_variant_n_children(rows);
    g_autofree SentCopy *copies=g_new0(SentCopy,count);
    g_autofree bool *skip=g_new0(bool,count);
    g_autoptr(GTimeZone) zone=g_time_zone_new_local();
    guint used=0;
    for (guint i=0;i<count;i++) {
        g_autoptr(GVariant) row=g_variant_get_child_value(rows,i);
        gboolean sent;
        g_variant_get_child(row,12,"b",&sent);
        if (!sent) continue;
        const char *folder,*stamp,*to,*subject,*body;
        g_variant_get_child(row,1,"&s",&folder);
        g_variant_get_child(row,2,"&s",&subject);
        g_variant_get_child(row,3,"&s",&stamp);
        g_variant_get_child(row,7,"&s",&to);
        g_variant_get_child(row,10,"&s",&body);
        g_autoptr(GDateTime) time=g_date_time_new_from_iso8601(stamp,zone);
        if (!time || !*to) continue;
        SentCopy *cur=&copies[used++];
        cur->index=i;
        cur->local=!strcmp(folder,"outbox");
        cur->time=g_date_time_to_unix(time);
        cur->peer=peer_key(to);
        cur->text=g_strdup(*body?body:subject);
        g_strstrip(cur->text);
        if (!*cur->text) continue;
        for (guint j=used-1;j>0;j--) {
            SentCopy *other=&copies[j-1];
            if (llabs(other->time-cur->time)>30) continue;
            if (other->matched || other->local==cur->local ||
                strcmp(other->peer,cur->peer) || strcmp(other->text,cur->text)) continue;
            other->matched=cur->matched=true;
            skip[cur->local?i:other->index]=true;
            break;
        }
    }
    for (guint i=0;i<used;i++) {
        g_free(copies[i].peer);
        g_free(copies[i].text);
    }
    GVariantBuilder b;
    g_variant_builder_init(&b,g_variant_get_type(rows));
    for (guint i=0;i<count;i++) {
        if (skip[i]) continue;
        g_autoptr(GVariant) row=g_variant_get_child_value(rows,i);
        g_variant_builder_add_value(&b,row);
    }
    return g_variant_ref_sink(g_variant_builder_end(&b));
}

static GVariant *cached_phone(const char *device, gboolean contacts, GVariant *live) {
    g_autofree char *path = g_build_filename(g_get_user_data_dir(),"evlink","evlink.db",NULL);
    sqlite3 *db = NULL;
    sqlite3_stmt *st = NULL, *values = NULL;
    GVariant *result = NULL;
    if (sqlite3_open_v2(path,&db,SQLITE_OPEN_READONLY|SQLITE_OPEN_NOFOLLOW,NULL)!=SQLITE_OK) goto done;
    const char *sql = contacts ?
        "SELECT uid,display_name,family_name,given_name FROM contacts WHERE device_id=? ORDER BY display_name COLLATE NOCASE" :
        "SELECT message_id,folder,subject,CASE WHEN folder='outbox' THEN "
        "strftime('%Y%m%dT%H%M%S',timestamp,'localtime') ELSE timestamp END,"
        "sender,sender_address,recipient,recipient_address,type,status,body,"
        "read OR EXISTS(SELECT 1 FROM viewed_messages v WHERE v.device_id=messages.device_id "
        "AND v.message_id=messages.message_id AND v.timestamp=messages.timestamp),sent "
        "FROM messages WHERE device_id=? AND (folder IN ('/telecom/msg/inbox','/telecom/msg/sent','inbox','sent') "
        "OR (folder='outbox' AND sent=1 AND message_id LIKE 'local:%')) ORDER BY 4 DESC,rowid DESC LIMIT 2000";
    if (sqlite3_prepare_v2(db,sql,-1,&st,NULL)!=SQLITE_OK) goto done;
    if (contacts && sqlite3_prepare_v2(db,"SELECT kind,value FROM contact_values WHERE device_id=? AND uid=?",-1,&values,NULL)!=SQLITE_OK) goto done;
    sqlite3_bind_text(st,1,device,-1,SQLITE_STATIC);
    GVariantBuilder b;
    g_variant_builder_init(&b,G_VARIANT_TYPE(contacts?"a(ssssasas)":"a(sssssssssssbb)"));
    GHashTable *paths = g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    if (live) {
        GVariantIter it;
        g_variant_iter_init(&it, live);
        GVariant *item;
        while ((item=g_variant_iter_next_value(&it))) {
            const char *id;
            g_variant_get_child(item,0,"&s",&id);
            if (*id=='/') g_hash_table_replace(paths,g_path_get_basename(id),g_strdup(id));
            g_variant_unref(item);
        }
    }
    int rc;
    while ((rc=sqlite3_step(st))==SQLITE_ROW) {
        const char *v[11];
        for (int i=0;i<(contacts?4:11);i++) v[i]=(const char *)sqlite3_column_text(st,i);
        if (contacts) {
            GVariantBuilder phones, emails;
            g_variant_builder_init(&phones,G_VARIANT_TYPE("as"));
            g_variant_builder_init(&emails,G_VARIANT_TYPE("as"));
            sqlite3_bind_text(values,1,device,-1,SQLITE_STATIC);
            sqlite3_bind_text(values,2,v[0],-1,SQLITE_TRANSIENT);
            while (sqlite3_step(values)==SQLITE_ROW)
                g_variant_builder_add(g_str_equal(sqlite3_column_text(values,0),"phone")?&phones:&emails,
                    "s",(const char *)sqlite3_column_text(values,1));
            sqlite3_reset(values);
            g_variant_builder_add(&b,"(ssssasas)",v[0],v[1],v[2],v[3],&phones,&emails);
        } else {
            const char *id=g_hash_table_lookup(paths,v[0]);
            g_variant_builder_add(&b,"(sssssssssssbb)",id?id:v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],
                sqlite3_column_int(st,11),sqlite3_column_int(st,12));
        }
    }
    g_hash_table_unref(paths);
    if (rc==SQLITE_DONE) result=g_variant_ref_sink(g_variant_builder_end(&b));
    else g_variant_builder_clear(&b);
done:
    sqlite3_finalize(st);
    sqlite3_finalize(values);
    sqlite3_close(db);
    if (result && !contacts) {
        GVariant *merged=merge_sent_copies(result);
        g_variant_unref(result);
        result=merged;
    }
    if (result && !g_variant_n_children(result)) g_clear_pointer(&result,g_variant_unref);
    return result;
}

static GVariant *fetch_folder(UiDataRequest *request,const char *folder,GError **error) {
    if (!request->background)
        return evlink_ipc_list_messages(request->state->connection,request->device_path,folder,error);
    g_autoptr(GVariant) r=g_dbus_connection_call_sync(request->state->connection,EVLINK_BUS_NAME,
        EVLINK_OBJECT_PATH,EVLINK_INTERFACE,"SyncMessages",g_variant_new("(os)",request->device_path,folder),
        G_VARIANT_TYPE("(a(sssssssssssbb))"),G_DBUS_CALL_FLAGS_NONE,135000,NULL,error);
    return r?g_variant_get_child_value(r,0):NULL;
}

/* Keep non-numeric sender IDs intact. Only fold complete Iranian mobile numbers. */
static char *sms_number(const char *raw) {
    char *buf=g_malloc(strlen(raw)+1), *out=buf;
    for (const char *it=raw;*it;it=g_utf8_next_char(it)) {
        gunichar c=g_utf8_get_char(it);
        int digit=g_unichar_digit_value(c);
        if (digit>=0) *out++=(char)('0'+digit);
        else if (c=='+' && out==buf) *out++='+';
        else if (!g_unichar_isspace(c) && c!='-' && c!='(' && c!=')' && c!='.' &&
                 c!=0x200e && c!=0x200f && !(c>=0x202a && c<=0x202e)) {
            g_free(buf);
            return NULL;
        }
    }
    *out=0;
    if (!*buf || !strcmp(buf,"+")) { g_free(buf); return NULL; }
    return buf;
}

static char *peer_key(const char *raw) {
    g_autofree char *num=sms_number(raw);
    if (!num) return g_strdup(raw);
    size_t n=strlen(num);
    if (n==11 && g_str_has_prefix(num,"09")) return g_strconcat("+98",num+1,NULL);
    if (n==12 && g_str_has_prefix(num,"989")) return g_strconcat("+",num,NULL);
    if (n==14 && g_str_has_prefix(num,"00989")) return g_strconcat("+",num+2,NULL);
    return g_steal_pointer(&num);
}

static const char *sms_peer(bool sent,const char *sender,const char *sender_addr,
                            const char *recipient,const char *recipient_addr) {
    const char *address=sent?recipient_addr:sender_addr;
    if (*address) return address;
    const char *label=sent?recipient:sender;
    g_autofree char *number=sms_number(label);
    return number?label:"";
}

static void load_live_folder_paths(GDBusConnection *connection, const char *device_path,
                                   const char *folder, GHashTable *live_paths,
                                   GPtrArray *live_rows) {
    GError *list_error = NULL;
    g_autoptr(GVariant) rows = evlink_ipc_list_messages(connection, device_path, folder, &list_error);
    if (rows == NULL) {
        g_clear_error(&list_error);
        return;
    }
    GVariantIter it;
    GVariant *row = NULL;
    g_variant_iter_init(&it, rows);
    while ((row = g_variant_iter_next_value(&it)) != NULL) {
        const char *row_id = NULL;
        g_variant_get_child(row, 0, "&s", &row_id);
        if (row_id != NULL && *row_id == '/') {
            g_hash_table_replace(live_paths, g_path_get_basename(row_id), g_strdup(row_id));
            g_ptr_array_add(live_rows, g_variant_ref(row));
        }
        g_variant_unref(row);
    }
}

static void ui_data_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable) {
    (void)source_object;
    (void)cancellable;
    UiDataRequest *request = task_data;
    GError *error = NULL;
    GVariant *result = NULL;
    switch (request->operation) {
        case UI_DATA_CONTACTS:
            if (request->background) {
                g_autoptr(GVariant) r=g_dbus_connection_call_sync(request->state->connection,EVLINK_BUS_NAME,
                    EVLINK_OBJECT_PATH,EVLINK_INTERFACE,"SyncContacts",g_variant_new("(o)",request->device_path),
                    G_VARIANT_TYPE("(a(ssssasas))"),G_DBUS_CALL_FLAGS_NONE,135000,NULL,&error);
                if (r) {
                    result=g_variant_get_child_value(r,0);
                    if (!g_variant_n_children(result)) {
                        GVariant *cache=cached_phone(request->device_path,TRUE,NULL);
                        if (cache) { g_variant_unref(result); result=cache; }
                    }
                }
            } else result = evlink_ipc_get_contacts(request->state->connection, request->device_path, &error);
            break;
        case UI_DATA_MESSAGES: {
            GVariant *inbox = fetch_folder(request, "inbox", &error);
            if (inbox == NULL) break;
            GError *sent_error = NULL;
            GVariant *sent_messages = fetch_folder(request, "sent", &sent_error);
            GVariantBuilder combined;
            g_variant_builder_init(&combined, G_VARIANT_TYPE("a(sssssssssssbb)"));
            GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
            GVariant *sources[] = { inbox, sent_messages };
            for (guint source = 0; source < G_N_ELEMENTS(sources); source++) {
                if (sources[source] == NULL) continue;
                GVariantIter iterator;
                GVariant *item = NULL;
                g_variant_iter_init(&iterator, sources[source]);
                while ((item = g_variant_iter_next_value(&iterator)) != NULL) {
                    GVariant *id_value = g_variant_get_child_value(item, 0);
                    const char *id = g_variant_get_string(id_value, NULL);
                    if (g_hash_table_add(seen, g_strdup(id)))
                        g_variant_builder_add_value(&combined, item);
                   
                    g_variant_unref(item);
                    g_variant_unref(id_value);
                }
            }
            g_hash_table_unref(seen);
            gboolean empty_inbox = g_variant_n_children(inbox) == 0;
            g_variant_unref(inbox);
            if (sent_messages == NULL) {
                g_clear_pointer(&sent_messages, g_variant_unref);
                if (empty_inbox && sent_error != NULL) {
                    g_propagate_error(&error, g_steal_pointer(&sent_error));
                    GVariant *discard = g_variant_ref_sink(g_variant_builder_end(&combined));
                    g_variant_unref(discard);
                    break;
                }
                g_clear_error(&sent_error);
            } else {
                g_clear_pointer(&sent_messages, g_variant_unref);
                g_clear_error(&sent_error);
            }
            result = g_variant_ref_sink(g_variant_builder_end(&combined));
            GVariant *merged=cached_phone(request->device_path,FALSE,result);
            if (merged) { g_variant_unref(result); result=merged; }
            break;
        }
        case UI_DATA_THREAD: {
            GPtrArray *thread = g_ptr_array_new_with_free_func((GDestroyNotify)g_variant_unref);
            g_autoptr(GHashTable) live_paths = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
            g_autoptr(GPtrArray) live_rows = g_ptr_array_new_with_free_func((GDestroyNotify)g_variant_unref);
            gboolean tried_inbox = FALSE, tried_sent = FALSE, hydrated = FALSE;
            guint fetched = 0U;
            GVariantIter iterator;
            const char *id = NULL, *folder = NULL, *subject = NULL, *timestamp = NULL;
            const char *sender = NULL, *sender_address = NULL, *recipient = NULL, *recipient_address = NULL;
            const char *type = NULL, *delivery = NULL, *body = NULL;
            gboolean read = FALSE, sent = FALSE;
            g_autofree char *wanted=peer_key(request->peer_address);
            g_variant_iter_init(&iterator, request->messages_snapshot);
            while (g_variant_iter_next(&iterator, "(&s&s&s&s&s&s&s&s&s&s&sbb)", &id, &folder,
                &subject, &timestamp, &sender, &sender_address, &recipient, &recipient_address,
                &type, &delivery, &body, &read, &sent)) {
                const char *address=sms_peer(sent,sender,sender_address,recipient,recipient_address);
                const char *identity = address != NULL && *address != '\0' ? address : id;
                g_autofree char *key=peer_key(identity);
                if (strcmp(key,wanted) || thread->len >= 100U) continue;
                if (!sent && !read) {
                    const char *leaf=strrchr(id,'/');
                    g_hash_table_replace(request->unread,g_strdup(leaf?leaf+1:id),g_strdup(timestamp));
                }
                /* Stop starting optional detail reads when the user changes threads
                 * or sends. Let the active OBEX transfer finish before reusing it. */
                if (request->preview || *body || g_str_has_prefix(id, "local:") || fetched >= 12U ||
                    g_cancellable_is_cancelled(request->detail_reads)) {
                    g_ptr_array_add(thread,g_variant_ref_sink(g_variant_new("(sssb)",*body?body:subject,timestamp,delivery,sent)));
                    continue;
                }
                gboolean is_sent = sent || (folder != NULL && strstr(folder, "sent") != NULL);
                const char *folder_name = is_sent ? "sent" : "inbox";
                gboolean *tried_folder = is_sent ? &tried_sent : &tried_inbox;
                const char *leaf = strrchr(id, '/');
                const char *lookup_key = leaf != NULL ? leaf + 1 : id;
                const char *target_path = *id == '/' ? id : g_hash_table_lookup(live_paths, lookup_key);
                if (target_path == NULL && !*tried_folder) {
                    *tried_folder = TRUE;
                    load_live_folder_paths(request->state->connection, request->device_path,
                                           folder_name, live_paths, live_rows);
                    target_path = g_hash_table_lookup(live_paths, lookup_key);
                }
                if (target_path == NULL) {
                    g_ptr_array_add(thread, g_variant_ref_sink(g_variant_new("(sssb)", subject, timestamp, delivery, sent)));
                    continue;
                }
                fetched++;
                GVariant *detail = evlink_ipc_get_message(request->state->connection,
                    request->device_path, target_path, &error);
                if (detail == NULL && *id == '/' && !*tried_folder &&
                    !g_cancellable_is_cancelled(request->detail_reads)) {
                    /* Reconnects rotate obexd session paths; refresh once before falling back. */
                    g_clear_error(&error);
                    *tried_folder = TRUE;
                    load_live_folder_paths(request->state->connection, request->device_path,
                                           folder_name, live_paths, live_rows);
                    const char *fresh_path = g_hash_table_lookup(live_paths, lookup_key);
                    if (fresh_path != NULL) {
                        detail = evlink_ipc_get_message(request->state->connection,
                            request->device_path, fresh_path, &error);
                    }
                }
                if (detail == NULL) {
                    g_ptr_array_add(thread,g_variant_ref_sink(g_variant_new("(sssb)",subject,timestamp,delivery,sent)));
                    g_clear_error(&error);
                    continue;
                }
                const char *detail_time = NULL, *detail_status = NULL, *detail_body = NULL;
                gboolean detail_sent = FALSE;
                g_variant_get(detail, "(&s&s&s&s&s&s&s&s&s&s&sbb)", &id, &folder, &subject,
                    &detail_time, &sender, &sender_address, &recipient, &recipient_address,
                    &type, &detail_status, &detail_body, &read, &detail_sent);
                const char *text = (detail_body != NULL && *detail_body != '\0') ? detail_body : subject;
                g_ptr_array_add(thread, g_variant_ref_sink(g_variant_new("(sssb)",
                    text, detail_time, detail_status, detail_sent)));
                hydrated = TRUE;
                g_variant_unref(detail);
            }
            if (hydrated) {
                g_autoptr(GVariant) live_merged = NULL;
                if (live_rows->len > 0U) {
                    GVariantBuilder lb;
                    g_variant_builder_init(&lb, G_VARIANT_TYPE("a(sssssssssssbb)"));
                    for (guint i = 0U; i < live_rows->len; i++)
                        g_variant_builder_add_value(&lb, g_ptr_array_index(live_rows, i));
                    live_merged = g_variant_ref_sink(g_variant_builder_end(&lb));
                }
                request->updated_messages = cached_phone(request->device_path, FALSE,
                    live_merged != NULL ? live_merged : request->messages_snapshot);
            }
            /* Cache is newest first, including rowid ties within one second. */
            for (guint index = 1U; index < thread->len; index++) {
                gpointer current = thread->pdata[index];
                guint position = index;
                while (position > 0U && compare_thread_message_time(thread->pdata[position - 1U], current) >= 0) {
                    thread->pdata[position] = thread->pdata[position - 1U];
                    position--;
                }
                thread->pdata[position] = current;
            }
            GVariantBuilder builder;
            g_variant_builder_init(&builder, G_VARIANT_TYPE("a(sssb)"));
            for (guint index = 0U; index < thread->len; index++)
                g_variant_builder_add_value(&builder, g_ptr_array_index(thread, index));
            g_ptr_array_unref(thread);
            result = g_variant_ref_sink(g_variant_builder_end(&builder));
            break;
        }
        case UI_DATA_SEND:
            if (evlink_ipc_send_message(request->state->connection, request->device_path,
                                        request->recipient, request->body, &error))
            {
                result=cached_phone(request->device_path,FALSE,NULL);
                if (!result) result=g_variant_ref_sink(g_variant_new("()"));
            } else if (error) {
                g_autofree char *remote=g_dbus_error_get_remote_error(error);
                if (!g_strcmp0(remote,"org.evlink.Error.SendUnknownStored")) {
                    request->unconfirmed=true;
                    result=cached_phone(request->device_path,FALSE,NULL);
                    if (result) g_clear_error(&error);
                }
            }
            break;
    }
    if (result != NULL) g_task_return_pointer(task, result, (GDestroyNotify)g_variant_unref);
    else if (error != NULL) g_task_return_error(task, error);
    else g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Phone data request failed");
}

static void append_accepted_message(DashboardState *state, const char *recipient, const char *body) {
    g_autofree char *key=peer_key(recipient);
    gboolean same_peer = !strcmp(state->selected_message_address,key);
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(sssb)"));
    if (same_peer && state->conversation != NULL) {
        GVariantIter iterator;
        const char *old_body = NULL, *old_time = NULL, *old_status = NULL;
        gboolean old_sent = FALSE;
        g_variant_iter_init(&iterator, state->conversation);
        while (g_variant_iter_next(&iterator, "(&s&s&sb)", &old_body, &old_time, &old_status, &old_sent))
            g_variant_builder_add(&builder, "(sssb)", old_body, old_time, old_status, old_sent);
    }
    GDateTime *now = g_date_time_new_now_utc();
    g_autofree char *timestamp = g_date_time_format_iso8601(now);
    g_date_time_unref(now);
    g_variant_builder_add(&builder, "(sssb)", body, timestamp ? timestamp : "", "Accepted by phone", TRUE);
    g_clear_pointer(&state->conversation, g_variant_unref);
    state->conversation = g_variant_ref_sink(g_variant_builder_end(&builder));
    g_strlcpy(state->selected_message_address, key, sizeof state->selected_message_address);
    if (!same_peer) {
        const char *known=g_hash_table_lookup(state->contact_names,key);
        g_strlcpy(state->selected_message_name,known?known:recipient,sizeof state->selected_message_name);
    }
    g_strlcpy(state->selected_message, "local:accepted", sizeof state->selected_message);
}



typedef struct {
    char body[2048], peer[96];
    bool unknown;
} FailedSend;

static void ui_data_complete(GObject *source_object, GAsyncResult *result, gpointer user_data) {
    (void)source_object;
    (void)user_data;
    GTask *task = G_TASK(result);
    UiDataRequest *request = g_task_get_task_data(task);
    DashboardState *state = request->state;
    GError *error = NULL;
    GVariant *reply = g_task_propagate_pointer(task, &error);
    if (request->preview) state->preview_tasks--;
    else {
        state->data_busy=state->refreshing_contacts=false;
        if (state->active_sms==request) state->active_sms=NULL;
    }
    if (request->generation != state->generation || g_strcmp0(request->device_path, state->selected_device)) {
        g_clear_pointer(&reply, g_variant_unref);
        g_clear_error(&error);
        return;
    }
    if (request->preview && (!reply || state->conversation ||
        state->messages!=request->messages_snapshot)) {
        g_clear_pointer(&reply,g_variant_unref);
        g_clear_error(&error);
        return;
    }
    if (reply == NULL) {
        g_autofree char *remote = g_dbus_error_get_remote_error(error);
        if (request->operation == UI_DATA_MESSAGES)
            g_snprintf(state->messages_error, sizeof state->messages_error, "%.250s", error->message);
        else if (request->operation == UI_DATA_CONTACTS)
            g_snprintf(state->contacts_error, sizeof state->contacts_error, "%.250s", error->message);
        if (request->operation==UI_DATA_SEND) {
            state->sms_connection_stale=true;
            state->refresh_saved=true;
            FailedSend *failed=g_new0(FailedSend,1);
            g_strlcpy(failed->body,request->body,sizeof failed->body);
            g_autofree char *failed_key=peer_key(request->recipient);
            g_strlcpy(failed->peer,failed_key,sizeof failed->peer);
            g_ptr_array_add(state->failed_sends,failed);
            failed->unknown=request->unconfirmed || g_strcmp0(remote,"org.evlink.Error.SendUnknown")==0 ||
                g_str_has_prefix(error->message,"Send outcome unknown") ||
                g_error_matches(error,G_IO_ERROR,G_IO_ERROR_TIMED_OUT) ||
                g_error_matches(error,G_IO_ERROR,G_IO_ERROR_CLOSED) ||
                g_error_matches(error,G_DBUS_ERROR,G_DBUS_ERROR_NO_REPLY) ||
                g_error_matches(error,G_DBUS_ERROR,G_DBUS_ERROR_DISCONNECTED);
            if (!strcmp(failed->peer,state->selected_message_address)) state->conversation_scroll_pending=TRUE;
            else g_strlcpy(state->status,failed->unknown?"SMS status unknown. Check your phone.":"SMS not sent. Reopen the conversation to retry.",sizeof state->status);
        } else if (!request->background) {
                g_snprintf(state->status, sizeof state->status, "Phone request failed: %.190s", error->message);
        }
        g_error_free(error);
        return;
    }
    if (request->operation == UI_DATA_CONTACTS) {
        g_clear_pointer(&state->contacts, g_variant_unref);
        state->contacts = reply;
        state->contacts_error[0] = '\0';

    } else if (request->operation == UI_DATA_MESSAGES) {
        gboolean keep_open = state->selected_message_address[0] != '\0';
        gboolean changed_list=!state->messages || !g_variant_equal(state->messages,reply);
        g_clear_pointer(&state->messages, g_variant_unref);
        state->messages = reply;
        if (keep_open && changed_list) state->thread_pending=true;
        state->messages_error[0] = '\0';
        if (!keep_open) {
            state->selected_message[0] = '\0';
            g_clear_pointer(&state->conversation, g_variant_unref);
        }
        if (!request->background)
            g_snprintf(state->status, sizeof state->status, "Loaded %u inbox entries from the phone",
                       (guint)g_variant_n_children(reply));
    } else if (request->operation == UI_DATA_THREAD) {
        if (request->updated_messages != NULL &&
            strcmp(request->device_path, state->selected_device) == 0) {
            g_clear_pointer(&state->messages, g_variant_unref);
            state->messages = g_steal_pointer(&request->updated_messages);
        }
        if (strcmp(request->peer_address,state->selected_message_address)) {
            g_variant_unref(reply);
            return;
        }
        g_clear_pointer(&state->conversation, g_variant_unref);
        state->conversation = reply;
        g_clear_pointer(&state->pending_views,g_hash_table_unref);
        state->pending_views=g_steal_pointer(&request->unread);
        state->conversation_scroll_pending = TRUE;

    } else {
        if (g_variant_is_of_type(reply,G_VARIANT_TYPE("a(sssssssssssbb)"))) {
            g_clear_pointer(&state->messages,g_variant_unref);
            state->messages=reply;
        } else g_variant_unref(reply);
        g_autofree char *sent_key=peer_key(request->recipient);
        if (request->unconfirmed) {
            state->sms_connection_stale=true;
            state->refresh_saved=true;
            if (!strcmp(sent_key,state->selected_message_address)) state->thread_pending=true;
            else g_strlcpy(state->status,"SMS unconfirmed. Check your phone.",sizeof state->status);
        } else if (!strcmp(sent_key,state->selected_message_address)) {
            append_accepted_message(state,request->recipient,request->body);
            state->message_search[0]=0;
            state->scroll_inbox_top=true;
            state->conversation_scroll_pending=TRUE;
        }
        state->next_inbox_refresh=0;
    }
}

static void launch_phone_request(UiDataRequest *request) {
    DashboardState *s=request->state;
    g_assert(!s->data_busy);
    s->data_busy=true;
    s->refreshing_contacts=request->operation==UI_DATA_CONTACTS;
    GTask *task=g_task_new(NULL,NULL,ui_data_complete,NULL);
    g_task_set_task_data(task,request,ui_data_request_free);
    g_task_run_in_thread(task,ui_data_worker);
    g_object_unref(task);
}

static void start_phone_data_request(DashboardState *s,UiDataOperation operation,bool background) {
    if (s->data_busy || s->sms_queue.length || !*s->selected_device) return;
    UiDataRequest *r=g_new0(UiDataRequest,1);
    r->state=s;
    r->operation=operation;
    r->generation=s->generation;
    r->device_path=g_strdup(s->selected_device);
    r->background=background;
    if (!background) g_strlcpy(s->status,"Contacting the phone…",sizeof s->status);
    launch_phone_request(r);
}

/* Never rebuild a queued destination from current selection. Pop before dispatch
 * and never put a submitted request back, even if the phone times out. */
static gboolean device_connected(const DashboardState *,const char *,gboolean *);

static bool sms_online(const DashboardState *s) {
    return !s->sms_connection_stale && device_connected(s,s->selected_device,NULL);
}

static void dispatch_sms(DashboardState *s) {
    if (s->data_busy || s->active_sms || !s->sms_queue.length || !sms_online(s)) return;
    UiDataRequest *r;
    while ((r=g_queue_pop_head(&s->sms_queue))) {
        if (r->generation!=s->generation || strcmp(r->device_path,s->selected_device)) {
            ui_data_request_free(r);
            continue;
        }
        s->active_sms=r;
        launch_phone_request(r);
        break;
    }
}

static bool queue_sms(DashboardState *s) {
    g_autofree char *to=sms_number(s->message_recipient);
    if (!to || !*s->selected_device || s->picking ||
        !s->sms_text[strspn(s->sms_text," \r\n\t")]) return false;
    g_autofree char *key=peer_key(to);
    if (*s->selected_message_address && strcmp(key,s->selected_message_address)) {
        g_strlcpy(s->status,"Recipient changed. Select the conversation again.",sizeof s->status);
        return false;
    }
    UiDataRequest *r=g_new0(UiDataRequest,1);
    r->state=s;
    r->operation=UI_DATA_SEND;
    r->generation=s->generation;
    r->device_path=g_strdup(s->selected_device);
    r->recipient=g_strdup(to);
    r->peer_address=g_strdup(key);
    r->body=g_strdup(s->sms_text);
    g_queue_push_tail(&s->sms_queue,r);
    g_strlcpy(s->message_recipient,to,sizeof s->message_recipient);
    if (!*s->selected_message_address) {
        g_strlcpy(s->selected_message_address,key,sizeof s->selected_message_address);
        const char *known=g_hash_table_lookup(s->contact_names,key);
        g_strlcpy(s->selected_message_name,known?known:to,sizeof s->selected_message_name);
        s->composing=false;
        s->draft_to[0]=0;
        g_hash_table_remove(s->drafts,"");
    }
    g_hash_table_remove(s->drafts,key);
    g_cancellable_cancel(s->detail_reads);
    s->conversation_scroll_pending=TRUE;
    s->sms_text[0]=s->status[0]=0;
    s->compose_epoch++;
    dispatch_sms(s);
    return true;
}

static void start_thread_request(DashboardState *state, const char *peer_address,bool preview) {
    if ((!preview && state->data_busy) || !*state->selected_device || !state->messages) return;
    UiDataRequest *request = g_new0(UiDataRequest, 1);
    request->state = state;
    request->operation = UI_DATA_THREAD;
    request->preview=preview;
    if (!preview) {
        g_clear_object(&state->detail_reads);
        state->detail_reads=g_cancellable_new();
        request->detail_reads=g_object_ref(state->detail_reads);
    }
    request->generation = state->generation;
    request->device_path = g_strdup(state->selected_device);
    request->peer_address = g_strdup(peer_address);
    request->unread=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    request->messages_snapshot = g_variant_ref(state->messages);
    GTask *task = g_task_new(NULL, NULL, ui_data_complete, NULL);
    g_task_set_task_data(task, request, ui_data_request_free);
    if (preview) state->preview_tasks++;
    else state->data_busy=true;

    g_task_run_in_thread(task, ui_data_worker);
    g_object_unref(task);
}

static const char *page_title(DashboardPage page) {
    static const char *const titles[] = {
        "My Devices", "Add Device", "Messages", "Phone", "Contacts", "Notifications", "Screen"
    };
    return titles[(size_t)page];
}

static void refresh_bluetooth(DashboardState *state) {
    GError *error = NULL;
    GVariant *adapters = evlink_ipc_get_bluetooth_adapters(state->connection, &error);
    if (adapters == NULL) {
        g_autofree char *remote = g_dbus_error_get_remote_error(error);
        if (g_strcmp0(remote, "org.freedesktop.DBus.Error.ServiceUnknown") == 0) {
            g_strlcpy(state->status, "Bluetooth service is unavailable. Start BlueZ and refresh Devices.", sizeof state->status);
            g_strlcpy(state->bluetooth_error, "BlueZ is not running. Start the Bluetooth service, then refresh.", sizeof state->bluetooth_error);
        } else {
            g_strlcpy(state->status, "Bluetooth is unavailable. Check the service and adapter, then try again.", sizeof state->status);
            g_strlcpy(state->bluetooth_error, "Bluetooth could not be reached. Check the service and adapter.", sizeof state->bluetooth_error);
        }
        g_error_free(error);
        g_clear_pointer(&state->adapters, g_variant_unref);
        g_clear_pointer(&state->nearby, g_variant_unref);
        return;
    }
    g_clear_pointer(&state->adapters, g_variant_unref);
    state->adapters = adapters;
    state->bluetooth_error[0] = '\0';
    GVariant *nearby = evlink_ipc_list_nearby_devices(state->connection, &error);
    if (nearby == NULL) {
        g_strlcpy(state->status, "Nearby phones could not be loaded. Refresh Devices to try again.", sizeof state->status);
        g_strlcpy(state->bluetooth_error, "Nearby phones could not be loaded. Check Bluetooth permissions.", sizeof state->bluetooth_error);
        g_error_free(error);
        g_clear_pointer(&state->nearby, g_variant_unref);
        return;
    }
    g_clear_pointer(&state->nearby, g_variant_unref);
    state->nearby = nearby;
    state->bluetooth_error[0] = '\0';
}

static void ensure_rtl_font(cui_ctx *ui, DashboardState *state) {
    if (state->text_font_initialized) return;
    state->text_font_initialized = true;
    const char *font_path = g_getenv("EVLINK_ARABIC_FONT");
    g_autofree char *local_vazir = g_build_filename(g_get_user_data_dir(), "fonts", "Vazirmatn-Regular.ttf", NULL);
    g_autofree char *dot_vazir = g_build_filename(g_get_home_dir(), ".fonts", "Vazirmatn-Regular.ttf", NULL);
    const char *const candidates[] = {
        local_vazir,
        dot_vazir,
        "/usr/share/fonts/truetype/vazirmatn/Vazirmatn-Regular.ttf",
        "/usr/local/share/fonts/Vazirmatn-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansArabic-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoNaskhArabic-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
    };
    cui_font font = -1;
    if (font_path != NULL && g_file_test(font_path, G_FILE_TEST_IS_REGULAR)) {
        font = cui_font_load_file(ui, font_path);
    }
    for (size_t index = 0; font < 0 && index < G_N_ELEMENTS(candidates); index++) {
        if (g_file_test(candidates[index], G_FILE_TEST_IS_REGULAR)) font = cui_font_load_file(ui, candidates[index]);
    }
    if (font >= 0) {
        cui_font_add_fallback(ui, CUI_FONT_BODY, font);
        cui_font_add_fallback(ui, CUI_FONT_MEDIUM, font);
        cui_font_add_fallback(ui, CUI_FONT_DISPLAY, font);
    }
}

static void index_people(DashboardState *s);

static void select_phone(DashboardState *state, const char *path) {
    g_cancellable_cancel(state->detail_reads);
    state->generation++;
    g_hash_table_remove_all(state->drafts);
    state->draft_to[0]=0;
    state->composing=false;
    g_hash_table_remove_all(state->viewed);
    g_clear_pointer(&state->pending_views,g_hash_table_unref);
    g_ptr_array_set_size(state->failed_sends,0);
    state->refresh_pending=state->dial_selected=false;
    state->thread_pending=false;
    if (state->sms_queue.length) {
        g_snprintf(state->status,sizeof state->status,"Phone changed. Cancelled %u queued SMS.",state->sms_queue.length);
        g_queue_clear_full(&state->sms_queue,ui_data_request_free);
    }
    state->search[0]=0;
    g_strlcpy(state->selected_device, path, sizeof state->selected_device);
    state->selected_device_name[0] = '\0';
    if (*path && state->devices != NULL) {
        GVariantIter devices;
        const char *device_id = NULL, *device_name = NULL, *platform = NULL;
        int battery = -1;
        gboolean connected = FALSE;
        GVariant *snapshot = g_variant_ref(state->devices);
        g_variant_iter_init(&devices, snapshot);
        while (g_variant_iter_next(&devices, "(&s&s&sib)", &device_id, &device_name, &platform, &battery, &connected)) {
            if (g_str_equal(device_id, path)) {
                g_strlcpy(state->selected_device_name, device_name, sizeof state->selected_device_name);
                break;
            }
        }
        g_variant_unref(snapshot);
    }
    g_clear_pointer(&state->contacts, g_variant_unref);
    g_clear_pointer(&state->messages, g_variant_unref);
    g_clear_pointer(&state->conversation, g_variant_unref);
    g_clear_pointer(&state->calls, g_variant_unref);
    state->calls_available = FALSE;
    state->calls_loaded = false;
    state->notifications_loaded = false;
    state->selected_message[0] = 0;
    state->selected_message_name[0] = 0;
    state->selected_message_address[0] = 0;
    state->message_recipient[0] = state->sms_text[0] = state->dial_number[0] = 0;
    state->incoming_call[0] = state->incoming_call_path[0] = 0;
    state->messages_error[0] = '\0';
    state->contacts_error[0] = '\0';
    state->next_inbox_refresh = 0;
    state->next_contacts_refresh = 0;
    state->selected_was_connected = false;
    if (*path) {
        state->contacts=cached_phone(path,TRUE,NULL);
        state->messages=cached_phone(path,FALSE,NULL);
    }
    index_people(state);
}

static void format_call_caller(char *buffer, gsize size, const char *name, const char *number) {
    if (*name != '\0' && *number != '\0') g_snprintf(buffer, size, "%s (%s)", name, number);
    else if (*name != '\0') g_strlcpy(buffer, name, size);
    else if (*number != '\0') g_strlcpy(buffer, number, size);
    else g_strlcpy(buffer, "Unknown caller", size);
}

static void open_sms(DashboardState *s,const char *name,const char *address,const char *id);

static void apply_open_target(DashboardState *state, const char *kind, const char *device_id,
                              const char *target_id, const char *notification_id) {
    if (device_id && *device_id && g_str_has_prefix(device_id, "/org/bluez/") &&
        g_strcmp0(state->selected_device, device_id) != 0) {
        select_phone(state, device_id);
    }
    if (g_str_equal(kind, "sms")) {
        state->page = PAGE_CALLS;
        state->tab = 2;
        if (target_id && *target_id) {
            g_autofree char *key = peer_key(target_id);
            const char *known = g_hash_table_lookup(state->contact_names, key);
            open_sms(state, known ? known : target_id, target_id, "");
        }
    } else if (g_str_equal(kind, "notification")) {
        state->page = PAGE_NOTIFICATIONS;
        state->tab = -1;
        g_strlcpy(state->focused_notification_id, notification_id ? notification_id : "",
                  sizeof state->focused_notification_id);
        state->notifications_loaded = false;
        state->next_notification_poll = 0;
    } else if (g_str_equal(kind, "calls")) {
        state->page = PAGE_CALLS;
        state->tab = 0;
    }
    state->raise_window_pending = true;
}

static void changed(GDBusConnection *bus, const char *sender, const char *path, const char *iface,
                    const char *signal, GVariant *args, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface;
    DashboardState *state = data;
    if (g_str_equal(signal, "OpenTarget") && args != NULL &&
        g_variant_is_of_type(args, G_VARIANT_TYPE("(ssss)"))) {
        const char *kind = NULL, *device_id = NULL, *target_id = NULL, *notification_id = NULL;
        g_variant_get(args, "(&s&s&s&s)", &kind, &device_id, &target_id, &notification_id);
        apply_open_target(state, kind, device_id, target_id, notification_id);
        return;
    }
    if (g_str_equal(signal, "NotificationChanged")) {
        state->next_notification_poll = 0;
        state->notifications_loaded = false;
    }
    if (g_str_equal(signal, "CallChanged")) {
        state->calls_loaded = false;
        state->next_calls_refresh = 0;
        if (args != NULL && g_variant_is_of_type(args, G_VARIANT_TYPE("(ssssss)"))) {
            const char *event = NULL, *call_path = NULL, *number = NULL, *name = NULL;
            const char *call_state = NULL, *message = NULL;
            g_variant_get(args, "(&s&s&s&s&s&s)", &event, &call_path, &number, &name,
                          &call_state, &message);
            gboolean same_call = *state->incoming_call_path != '\0' &&
                g_str_equal(state->incoming_call_path, call_path);
            if (!g_str_equal(event, "removed") && g_str_equal(call_state, "incoming")) {
                char caller[160];
                format_call_caller(caller, sizeof caller, name, number);
                g_strlcpy(state->incoming_call_path, call_path, sizeof state->incoming_call_path);
                g_snprintf(state->incoming_call, sizeof state->incoming_call, "Call from %.140s", caller);
                g_snprintf(state->status, sizeof state->status, "Incoming call from %.180s", caller);
            } else if (same_call && (g_str_equal(event, "removed") ||
                                     !g_str_equal(call_state, "incoming"))) {
                state->incoming_call_path[0] = '\0';
                state->incoming_call[0] = '\0';
                if (g_str_equal(event, "removed"))
                    g_strlcpy(state->status, "Call ended", sizeof state->status);
            }
            if (g_str_equal(event, "unavailable") && *message != '\0' &&
                !g_str_equal(message, "No Bluetooth call device is selected"))
                g_snprintf(state->status, sizeof state->status, "Call control unavailable: %.180s", message);
            else if (g_str_equal(event, "unavailable") &&
                     (g_str_has_prefix(state->status, "Call control unavailable:") ||
                      g_str_has_prefix(state->status, "Calls:")))
                state->status[0] = '\0';
            else if (g_str_equal(event, "connecting") && *message != '\0')
                g_snprintf(state->status, sizeof state->status, "Calls: %.200s", message);
            else if (g_str_equal(event, "available") &&
                     (g_str_has_prefix(state->status, "Call control unavailable:") ||
                      g_str_has_prefix(state->status, "Calls:")))
                state->status[0] = '\0';
        }
    }
    if (g_str_equal(signal, "DeviceRemoved")) {
        const char *removed;
        g_variant_get(args, "(&s)", &removed);
        if (g_str_equal(removed, state->selected_device)) {
            state->phone_selected_manually = false;
            select_phone(state, "");
        }
        state->refresh_saved = true;
        state->notifications_loaded = false;
    }
}

static void refresh_devices(DashboardState *state, gboolean quiet) {
    GError *error = NULL;
    GVariant *devices = evlink_ipc_list_devices(state->connection, &error);
    state->sms_connection_stale = devices == NULL;
    if (devices == NULL) {
        g_snprintf(state->status, sizeof state->status, "Daemon unavailable: %.180s", error->message);
        g_error_free(error);
        return;
    }
    g_clear_pointer(&state->devices, g_variant_unref);
    state->devices = devices;
    state->device_count = (guint)g_variant_n_children(devices);
    gboolean was_loaded = state->loaded;
    state->loaded = TRUE;
    if (!quiet || !was_loaded)
        state->status[0]=0;
}

static gboolean device_connected(const DashboardState *state, const char *path, gboolean *found) {
    gboolean connected = FALSE;
    if (found != NULL) *found = FALSE;
    if (state->devices == NULL || path == NULL || *path == '\0') return FALSE;
    GVariantIter iterator;
    const char *id = NULL, *name = NULL, *platform = NULL;
    gboolean is_connected = FALSE;
    int battery = -1;
    g_variant_iter_init(&iterator, state->devices);
    while (g_variant_iter_next(&iterator, "(&s&s&sib)", &id, &name, &platform, &battery, &is_connected)) {
        if (g_str_equal(id, path)) {
            if (found != NULL) *found = TRUE;
            connected = is_connected;
            break;
        }
    }
    return connected;
}

static void auto_select_phone(DashboardState *state) {
    if (state->devices == NULL || state->sms_queue.length || state->active_sms) return;
    gboolean current_found = FALSE;
    gboolean current_connected = FALSE;
    char *connected_id = NULL;
    char *any_id = NULL;
    GVariantIter iterator;
    const char *id = NULL, *name = NULL, *platform = NULL;
    gboolean is_connected = FALSE;
    int battery = -1;
    g_variant_iter_init(&iterator, state->devices);
    while (g_variant_iter_next(&iterator, "(&s&s&sib)", &id, &name, &platform, &battery, &is_connected)) {
        if (!g_variant_is_object_path(id)) continue;
        if (!g_str_equal(platform, "iphone") && !g_str_equal(platform, "android")) continue;
        if (any_id == NULL) any_id = g_strdup(id);
        if (g_str_equal(id, state->selected_device)) {
            current_found = TRUE;
            current_connected = is_connected;
        }
        if (is_connected && connected_id == NULL) connected_id = g_strdup(id);
    }
    const char *choice = "";
    if (current_found && (state->phone_selected_manually || current_connected || connected_id == NULL))
        choice = state->selected_device;
    else if (connected_id != NULL)
        choice = connected_id;
    else if (any_id != NULL)
        choice = any_id;
    if (!current_found && state->selected_device[0] != '\0') state->phone_selected_manually = false;
    if (g_strcmp0(choice, state->selected_device) != 0) select_phone(state, choice);
    g_free(connected_id);
    g_free(any_id);
}

static const char *friendly_call_state(const char *state) {
    if (state == NULL || *state == '\0') return "Call";
    if (g_str_equal(state, "incoming")) return "Incoming call";
    if (g_str_equal(state, "dialing")) return "Dialing…";
    if (g_str_equal(state, "alerting")) return "Ringing…";
    if (g_str_equal(state, "active")) return "In call";
    if (g_str_equal(state, "held")) return "On hold";
    if (g_str_equal(state, "waiting")) return "Waiting";
    if (g_str_equal(state, "multiparty")) return "Conference call";
    if (g_str_equal(state, "disconnected") || g_str_equal(state, "released")) return "Call ended";
    if (g_str_equal(state, "connecting")) return "Connecting…";
    return state;
}

static gboolean call_is_incoming(const char *state) {
    return state != NULL && g_str_equal(state, "incoming");
}

static gboolean call_has_hangup(const char *state) {
    if (state == NULL || *state == '\0') return FALSE;
    return !g_str_equal(state, "disconnected") && !g_str_equal(state, "released");
}

static void perform_call_action(DashboardState *state, const char *method, const char *call_path,
                                const char *success_message) {
    GError *error = NULL;
    if (!evlink_ipc_call_action(state->connection, "", method, call_path, &error)) {
        g_snprintf(state->status, sizeof state->status, "%s failed: %.160s",
                   g_str_equal(method, "Answer") ? "Answer" : "Hang up",
                   error != NULL ? error->message : "daemon unavailable");
        g_clear_error(&error);
        return;
    }
    g_strlcpy(state->status, success_message, sizeof state->status);
    if (g_str_equal(state->incoming_call_path, call_path)) {
        state->incoming_call[0] = '\0';
        state->incoming_call_path[0] = '\0';
    }
    state->calls_loaded = false;
    state->next_calls_refresh = 0;
}

static void refresh_calls(DashboardState *state) {
    GError *error = NULL;
    state->calls_loaded = true;
    state->calls_available = FALSE;
    GVariant *calls = evlink_ipc_get_calls(state->connection, &state->calls_available, &error);
    if (calls == NULL) {
        g_snprintf(state->status, sizeof state->status, "Call status unavailable: %.175s",
                   error != NULL ? error->message : "daemon unavailable");
        g_clear_error(&error);
        g_clear_pointer(&state->calls, g_variant_unref);
        return;
    }
    g_clear_pointer(&state->calls, g_variant_unref);
    state->calls = calls;
    state->calls_loaded = true;
}

static void handset(cui_ctx *ui,cui_rect r,void *data) {
    cui_color ink=*(cui_color *)data;
    float x=r.x+r.w/2, y=r.y+r.h/2;
    cui_draw_rect_border(ui,(cui_rect){x-7,y-11,14,22},CUI_CORNERS(3.5),
                         CUI_RGBA(0x00000000),ink,1.8f);
    cui_draw_rect(ui,(cui_rect){x-3,y-9,6,2},CUI_CORNERS(1),ink);
    cui_draw_line(ui,(cui_vec2){x-3,y+8},(cui_vec2){x+3,y+8},1.4f,ink);
}

static void device_icon(cui_ctx *ui) {
    cui_color ink=CUI_COLOR_ACCENT;
    cui_canvas(ui,"mobile",CUI_PX(28),CUI_PX(28),handset,&ink,sizeof ink);
}

typedef struct {
    const char *label,*glyph;
    DashboardPage page;
    int tab;
    bool active,dark;
} Destination;

static void paint_destination(cui_ctx *ui,cui_rect r,void *data) {
    Destination *d=data;
    cui_color ink=d->active ? (d->dark?CUI_RGBA(0x53a9ffff):CUI_RGBA(0x005ac1ff)) :
                              (d->dark?CUI_RGBA(0xf2f2f7ff):CUI_RGBA(0x242427ff));
    if (d->active) cui_draw_rect(ui,r,CUI_CORNERS(25),
        d->dark?CUI_RGBA(0x38383aff):CUI_RGBA(0xffffffff));
    cui_rect icon={r.x+(r.w-24)/2,r.y+(r.w<72?13:5),24,24};
    if (d->glyph) cui_draw_icon(ui,d->glyph,icon,21,ink);
    else handset(ui,icon,&ink);
    if (r.w<72) return;
    float w=cui_measure_text(ui,CUI_FONT_MEDIUM,12,d->label,-1).width;
    cui_draw_text(ui,CUI_FONT_MEDIUM,12,(cui_vec2){r.x+(r.w-w)/2,r.y+31},ink,d->label,-1);
}

static void phone_art(cui_ctx *ui,cui_rect r,void *data) {
    bool ios=*(bool *)data;
    float x=r.x+4,y=r.y+2;
    cui_draw_rect_border(ui,(cui_rect){x,y,62,120},CUI_CORNERS(14),
        CUI_RGBA(0x0a0c14ff),CUI_RGBA(0x8d96a8ff),1.5f);
    cui_draw_rect_gradient(ui,(cui_rect){x+4,y+4,54,112},CUI_CORNERS(10),
        CUI_RGBA(0x80e5ffff),CUI_RGBA(0x2547ceff));
    for (int i=0;i<3;i++)
        cui_draw_rect_gradient(ui,(cui_rect){x+4,y+23+23.f*(float)i,54,47},CUI_CORNERS(23),
            i==0?CUI_RGBA(0xbcefffff):CUI_RGBA(0x85a0ffff),CUI_RGBA(0x20259aff));
    float w=ios?19:6;
    cui_draw_rect(ui,(cui_rect){x+31-w/2,y+7,w,6},CUI_CORNERS(3),CUI_RGBA(0x070812ff));
    cui_draw_rect(ui,(cui_rect){x+20,y+111,22,2},CUI_CORNERS(1),CUI_RGBA(0xffffffdd));
}

static bool phone_layout(cui_ctx *ui) {
    return cui_viewport_size(ui).x<680;
}

static bool thread_open(const DashboardState *s) {
    return s->composing || *s->selected_message_address || *s->message_recipient;
}

static bool wide_layout(cui_ctx *ui) {
    cui_vec2 size=cui_viewport_size(ui);
    return size.x>=990 && size.y>=510;
}

static void brand(cui_ctx *ui,cui_rect r,void *data) {
    const DashboardState *state = data;
    float u = r.w / 36.0f;
    float t = 1.8f * u;
    cui_color ink = CUI_RGBA(0x808690ff);
    cui_color bg = (state && state->dark) ? CUI_RGBA(0x1d1e23ff) : CUI_RGBA(0xedeff5ff);
    cui_rect mon = { r.x + 3.0f * u, r.y + 6.0f * u, 22.0f * u, 15.0f * u };
    cui_draw_rect_border(ui, mon, CUI_CORNERS(3.0f * u), CUI_RGBA(0), ink, t);
    cui_draw_line(ui, (cui_vec2){ r.x + 14.0f * u, r.y + 21.0f * u },
                  (cui_vec2){ r.x + 14.0f * u, r.y + 24.5f * u }, t, ink);
    cui_draw_line(ui, (cui_vec2){ r.x + 10.0f * u, r.y + 24.5f * u },
                  (cui_vec2){ r.x + 18.0f * u, r.y + 24.5f * u }, t, ink);
    cui_rect cutout = { r.x + 19.5f * u, r.y + 11.0f * u, 13.0f * u, 20.0f * u };
    cui_draw_rect(ui, cutout, CUI_CORNERS(3.5f * u), bg);
    cui_rect phone = { r.x + 21.5f * u, r.y + 13.0f * u, 9.0f * u, 16.0f * u };
    cui_draw_rect_border(ui, phone, CUI_CORNERS(2.5f * u), CUI_RGBA(0), ink, t);
    cui_draw_line(ui, (cui_vec2){ r.x + 24.8f * u, r.y + 26.4f * u },
                  (cui_vec2){ r.x + 27.2f * u, r.y + 26.4f * u }, 1.4f * u, ink);
}

static void dock(cui_ctx *ui,DashboardState *state) {
    Destination items[]={
        {"Devices",NULL,PAGE_OVERVIEW,-1,false,false},
        {"Keypad",CUI_ICON_GRID_3X3,PAGE_CALLS,0,false,false},
        {"Contacts",CUI_ICON_CIRCLE_USER,PAGE_CALLS,1,false,false},
        {"Messages",CUI_ICON_MESSAGE_SQUARE,PAGE_CALLS,2,false,false},
        {"Alerts",CUI_ICON_BELL,PAGE_NOTIFICATIONS,-1,false,false},
        {"Screen",CUI_ICON_MONITOR,PAGE_SCREEN,-1,false,false}
    };
    if (wide_layout(ui)) {
        cui_column(ui,.width=CUI_PX(196),.height=CUI_FILL,.pad_x=12,.pad_y=22,.gap=5,
                   .bg=state->dark?CUI_RGBA(0x1d1e23ff):CUI_RGBA(0xedeff5ff)) {
            cui_row(ui,.pad_x=9,.gap=10,.pad_bottom=20) {
                cui_canvas(ui,"brand",CUI_PX(36),CUI_PX(36),brand,state,0);
                cui_text(ui,"EVlink",.size=21,.font=CUI_FONT_MEDIUM);
            }
            for (guint i=0;i<G_N_ELEMENTS(items);i++) {
                Destination d=items[i];
                if (i==1 || i==4) {
                    cui_row(ui,.pad_top=16,.pad_x=10,.pad_bottom=4) {
                        cui_text(ui,i==1?"Phone":"Tools",.size=12,.font=CUI_FONT_MEDIUM,.color=CUI_COLOR_TEXT_SECONDARY);
                    }
                }
                bool selected=(d.page==state->page && (d.tab<0 || d.tab==state->tab)) ||
                    (!i && state->page==PAGE_DEVICES);
                if (cui_nav_item(ui,i==4?"Notifications":d.label,
                        .icon=i?d.glyph:CUI_ICON_LAYOUT_DASHBOARD,.selected=selected)) {
                    if (d.tab==1) state->search_epoch++;
                    state->page=d.page;
                    if (d.tab>=0) state->tab=d.tab;
                }
            }
        }
        return;
    }
    cui_row(ui,.width=CUI_FILL,.justify=CUI_JUSTIFY_CENTER) {
        cui_row(ui,.pad=5,.radius=31,.bg=CUI_COLOR_SURFACE_MUTED,.gap=2) {
            for (guint i=0;i<G_N_ELEMENTS(items);i++) {
                Destination d=items[i];
                d.dark=state->dark;
                d.active=(d.page==state->page && (d.tab<0 || d.tab==state->tab)) ||
                    (!i && state->page==PAGE_DEVICES);
                cui_canvas_opts opts={.focusable=true};
                if (cui_canvas_ex(ui,d.label,CUI_PX(MIN(96.f,(cui_viewport_size(ui).x-(phone_layout(ui)?46:64))/6)),CUI_PX(50),paint_destination,
                        &d,sizeof d,&opts).clicked) {
                    if (d.tab==1) state->search_epoch++;
                    state->page=d.page;
                    if (d.tab>=0) state->tab=d.tab;
                }
                if (cui_last_hovered(ui)) cui_tooltip(ui,d.label);
            }
        }
    }
}

static void pair_device(DashboardState *state, const char *path) {
    GError *error = NULL;
    guint job_id = 0;
    if (!evlink_ipc_begin_pairing(state->connection, path, "auto", &job_id, &error)) {
        g_snprintf(state->status, sizeof state->status, "Pairing failed: %.190s", error->message);
        g_error_free(error);
        return;
    }
    state->pairing_job_id = job_id;
    g_strlcpy(state->pairing_state, "pairing", sizeof state->pairing_state);
    g_strlcpy(state->pairing_message, "Connecting to your phone. Confirm the same code on both devices.",
              sizeof state->pairing_message);
    g_snprintf(state->status, sizeof state->status, "Confirm the pairing request on your phone");
}

static void answer_pairing_confirmation(DashboardState *state, gboolean accepted) {
    GError *error = NULL;
    if (!evlink_ipc_confirm_pairing(state->connection, state->pairing_job_id, accepted, &error)) {
        g_snprintf(state->status, sizeof state->status, "Pairing confirmation failed: %.160s",
                   error != NULL ? error->message : "daemon unavailable");
        g_clear_error(&error);
        return;
    }
    g_strlcpy(state->pairing_state, "pairing", sizeof state->pairing_state);
    g_strlcpy(state->pairing_message, accepted ? "Code confirmed. Finishing Bluetooth pairing…" :
              "Pairing declined. Waiting for Bluetooth to stop…", sizeof state->pairing_message);
}

static void poll_pairing(DashboardState *state) {
    if (state->pairing_job_id == 0) return;
    GError *error = NULL;
    char *status = NULL;
    char *device_id = NULL;
    char *message = NULL;
    if (!evlink_ipc_get_pairing_status(state->connection, state->pairing_job_id,
                                       &status, &device_id, &message, &error)) {
        g_snprintf(state->status, sizeof state->status, "Pairing status unavailable: %.170s", error->message);
        g_error_free(error);
        state->pairing_job_id = 0;
    } else if (g_str_equal(status, "done")) {
        g_snprintf(state->status, sizeof state->status, "Phone paired with EVlink");
        state->pairing_job_id = 0;
        state->pairing_state[0] = '\0';
        state->pairing_message[0] = '\0';
        refresh_devices(state, TRUE);
        refresh_bluetooth(state);
        state->page=PAGE_OVERVIEW;
    } else if (g_str_equal(status, "error")) {
        g_snprintf(state->status, sizeof state->status, "Pairing failed: %.180s", message);
        state->pairing_job_id = 0;
        state->pairing_state[0] = '\0';
        state->pairing_message[0] = '\0';
    } else {
        g_strlcpy(state->pairing_state, status, sizeof state->pairing_state);
        g_strlcpy(state->pairing_message, message, sizeof state->pairing_message);
    }
    g_free(status);
    g_free(device_id);
    g_free(message);
}

static void connect_device_done(GObject *source, GAsyncResult *result, gpointer data) {
    DashboardState *state = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    bool was_connect = state->connecting_state;
    state->connecting_device[0] = '\0';
    if (g_cancellable_is_cancelled(state->connect_cancel)) return;
    if (reply == NULL) {
        g_dbus_error_strip_remote_error(error);
        g_snprintf(state->status, sizeof state->status, "Bluetooth %s failed: %.160s",
                   was_connect ? "connect" : "disconnect",
                   error != NULL ? error->message : "unknown error");
    } else {
        g_strlcpy(state->status, was_connect ? "Phone connected over Bluetooth" : "Phone disconnected",
                  sizeof state->status);
    }
    state->refresh_saved = true;
    refresh_bluetooth(state);
    if (state->ui) cui_request_redraw(state->ui);
}

static void connect_bluetooth_device(DashboardState *state, const char *device_path, gboolean connect) {
    if (!device_path || !*device_path || state->connecting_device[0] != '\0') return;
    g_strlcpy(state->connecting_device, device_path, sizeof state->connecting_device);
    state->connecting_state = connect;
    g_strlcpy(state->status, connect ? "Connecting over Bluetooth…" : "Disconnecting Bluetooth…",
              sizeof state->status);
    g_dbus_connection_call(state->connection, EVLINK_BUS_NAME, EVLINK_OBJECT_PATH, EVLINK_INTERFACE,
        "SetDeviceConnected", g_variant_new("(ob)", device_path, connect), G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 35000, state->connect_cancel, connect_device_done, state);
}

static void toggle_bluetooth_power(DashboardState *state, const char *adapter_path, gboolean powered) {
    GError *error = NULL;
    if (!evlink_ipc_set_bluetooth_power(state->connection, adapter_path, powered, &error)) {
        g_snprintf(state->status, sizeof state->status, "Could not %s Bluetooth: %.170s",
                   powered ? "enable" : "disable", error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
    } else {
        g_strlcpy(state->status, powered ? "Bluetooth enabled" : "Bluetooth disabled", sizeof state->status);
    }
    state->refresh_saved = true;
    refresh_bluetooth(state);
}

static bool first_bluetooth_adapter(DashboardState *state, char *path_out, size_t path_cap, gboolean *powered_out) {
    if (state->adapters == NULL) return false;
    GVariantIter it;
    const char *path = NULL, *name = NULL;
    gboolean powered = FALSE, discovering = FALSE;
    g_variant_iter_init(&it, state->adapters);
    if (g_variant_iter_next(&it, "(&o&sbb)", &path, &name, &powered, &discovering)) {
        if (path_out && path_cap > 0) g_strlcpy(path_out, path, path_cap);
        if (powered_out) *powered_out = powered;
        return true;
    }
    return false;
}

static void bluetooth_section(cui_ctx *ui, DashboardState *state) {
    cui_row(ui, .width = CUI_FILL) {
        cui_column(ui, .width = CUI_FILL, .gap = 3) {
            cui_secondary(ui,"Keep Bluetooth settings open on your phone.");
        }
        if (cui_button(ui,"Done",.variant=CUI_BUTTON_GHOST,.color=CUI_COLOR_ACCENT))
            state->page=PAGE_OVERVIEW;
    }
    if (state->pairing_job_id != 0) {
        cui_card(ui, .width = CUI_FILL, .pad = 16) {
            if (g_str_equal(state->pairing_state, "confirming")) {
                cui_text(ui, state->pairing_message, .font = CUI_FONT_MEDIUM, .size = 13,
                         .color = CUI_COLOR_FOREGROUND);
                cui_text(ui, "Compare every digit on this computer and the phone before confirming.",
                         .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                cui_row(ui, .gap = 8, .pad_y = 8) {
                    if (cui_button(ui, "The codes match", .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM))
                        answer_pairing_confirmation(state, TRUE);
                    if (cui_button(ui, "Decline", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM))
                        answer_pairing_confirmation(state, FALSE);
                }
            } else {
                cui_row(ui, .gap = 12) {
                    cui_spinner(ui, 20, .color = CUI_COLOR_ACCENT);
                    cui_text(ui, state->pairing_message[0] != '\0' ? state->pairing_message :
                             "Waiting for the iPhone to begin pairing…", .size = 13);
                }
            }
        }
    }
    if (state->adapters == NULL || g_variant_n_children(state->adapters) == 0) {
        cui_card(ui, .width = CUI_FILL, .pad = 20) {
            cui_text(ui, state->bluetooth_error[0] != '\0' ? "Cannot inspect Bluetooth" : "No Bluetooth adapter is available",
                     .font = CUI_FONT_MEDIUM, .size = 15);
            cui_text(ui, state->bluetooth_error[0] != '\0' ? state->bluetooth_error :
                     "Connect or enable a Bluetooth adapter, then refresh this page.", .size = 12,
                     .color = CUI_COLOR_TEXT_SECONDARY);
        }
        return;
    }
    GVariantIter adapter_iterator;
    const char *adapter_path = NULL;
    const char *adapter_name = NULL;
    gboolean powered = FALSE;
    gboolean discovering = FALSE;
    g_autoptr(GVariant) snapshot = g_variant_ref(state->adapters);
    g_variant_iter_init(&adapter_iterator, snapshot);
    while (g_variant_iter_next(&adapter_iterator, "(&o&sbb)", &adapter_path, &adapter_name, &powered, &discovering)) {
        cui_card(ui, .width = CUI_FILL, .pad = 16, .gap = 10) {
            cui_row(ui, .width = CUI_FILL, .gap = 10) {
                cui_icon(ui, CUI_ICON_RADIO, 20, powered ? CUI_COLOR_SUCCESS : CUI_COLOR_TEXT_SECONDARY);
                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                    cui_text(ui, adapter_name, .font = CUI_FONT_MEDIUM, .size = 14);
                    cui_text(ui, powered ? "Bluetooth is on" : "Bluetooth is off", .size = 12,
                             .color = CUI_COLOR_TEXT_SECONDARY);
                }
                if (!powered) {
                    if (cui_button(ui, "Turn on", .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM)) {
                        toggle_bluetooth_power(state, adapter_path, TRUE);
                    }
                } else {
                    if (cui_button(ui, "Turn off", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) {
                        toggle_bluetooth_power(state, adapter_path, FALSE);
                    }
                    if (cui_button(ui, discovering ? "Stop scan" : "Scan for phones",
                                   .variant = discovering ? CUI_BUTTON_SECONDARY : CUI_BUTTON_PRIMARY,
                                   .size = CUI_SIZE_SM)) {
                        GError *error = NULL;
                        gboolean enabled = !discovering;
                        if (!evlink_ipc_set_discovery(state->connection, adapter_path, enabled, &error)) {
                            g_snprintf(state->status, sizeof state->status, "Bluetooth scan failed: %.170s", error->message);
                            g_error_free(error);
                        } else {
                            g_strlcpy(state->status, enabled ? "Scanning for nearby phones" : "Bluetooth scan stopped",
                                      sizeof state->status);
                        }
                        refresh_bluetooth(state);
                    }
                }
            }
        }
    }
    if (state->nearby == NULL || g_variant_n_children(state->nearby) == 0) {
        cui_card(ui, .width = CUI_FILL, .pad = 18) {
            cui_text(ui, discovering ? "Looking for phones…" : "No phones found yet", .font = CUI_FONT_MEDIUM, .size = 14);
            cui_text(ui, "Keep your phone nearby and visible.",
                     .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        }
        return;
    }
    GVariantIter device_iterator;
    const char *device_path = NULL;
    const char *device_name = NULL;
    gboolean paired = FALSE;
    gboolean connected = FALSE;
    g_variant_iter_init(&device_iterator, state->nearby);
    int row = 0;
    while (g_variant_iter_next(&device_iterator, "(&o&sbb)", &device_path, &device_name, &paired, &connected)) {
        gboolean saved=FALSE;
        device_connected(state,device_path,&saved);
        bool busy = state->connecting_device[0] != '\0';
        bool this_busy = busy && g_str_equal(state->connecting_device, device_path);
        cui_push_id_int(ui, row++);
        cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 10) {
            cui_row(ui, .width = CUI_FILL, .gap = 10) {
                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                    cui_text(ui, device_name, .font = CUI_FONT_MEDIUM, .size = 14);
                    cui_text(ui, connected ? "Connected" : (saved && paired ? "Saved · Disconnected" : (paired ? "Paired with Linux" : "Nearby device")),
                             .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                }
                if (saved && paired) {
                    const char *label = this_busy ? (state->connecting_state ? "Connecting…" : "Disconnecting…")
                                                  : (connected ? "Disconnect" : "Connect");
                    if (cui_button(ui, label, .variant = connected ? CUI_BUTTON_GHOST : CUI_BUTTON_PRIMARY,
                            .size = CUI_SIZE_SM, .disabled = busy))
                        connect_bluetooth_device(state, device_path, !connected);
                } else {
                    if (cui_button(ui,paired?"Add":"Pair",.variant=CUI_BUTTON_GHOST,
                            .color=CUI_COLOR_ACCENT,.disabled=state->pairing_job_id!=0))
                        pair_device(state,device_path);
                }
            }
        }
        cui_pop_id(ui);
    }
}

static gboolean android_start_mirror(DashboardState *state, gboolean manual) {
    if (state->android_serial[0] == '\0') {
        if (manual) g_strlcpy(state->status, "No authorized Android device is connected", sizeof state->status);
        return FALSE;
    }
    GError *error = NULL;
    if (!evlink_ipc_start_android_mirroring(state->connection, state->android_serial,
            (guint)state->android_max_size, (guint)state->android_bitrate,
            (guint)state->android_fps, state->android_fullscreen, state->android_audio,
            state->control, state->clipboard, &error)) {
        g_snprintf(state->android_mirror_error, sizeof state->android_mirror_error, "%.250s",
                   error != NULL ? error->message : "scrcpy could not start");
        if (manual)
            g_snprintf(state->status, sizeof state->status, "Cannot start scrcpy: %.170s",
                       error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        return FALSE;
    }
    state->android_mirror_error[0] = '\0';
    state->control = state->clipboard = false;
    if (manual) g_strlcpy(state->status, "Android mirror started", sizeof state->status);
    return TRUE;
}

static void adb_ready(GObject *source, GAsyncResult *result, gpointer data) {
    DashboardState *state = data;
    state->adb_busy = false;
    g_clear_error(&state->adb_error);
    g_clear_pointer(&state->adb_devices, g_variant_unref);
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &state->adb_error);
    g_autofree char *first_authorized = NULL;
    gboolean selected_authorized = FALSE;
    if (reply) {
        state->adb_devices = g_variant_get_child_value(reply, 0);
        GVariantIter iter;
        const char *serial, *status;
        g_variant_iter_init(&iter, state->adb_devices);
        while (g_variant_iter_next(&iter, "(&s&s)", &serial, &status)) {
            if (!g_str_equal(status, "device")) continue;
            if (first_authorized == NULL) first_authorized = g_strdup(serial);
            if (g_str_equal(serial, state->android_serial)) selected_authorized = TRUE;
        }
        if (!selected_authorized) {
            const char *chosen = first_authorized != NULL ? first_authorized : "";
            if (!g_str_equal(state->android_serial, chosen)) {
                state->control = state->clipboard = false;
                state->android_mirror_error[0] = '\0';
            }
            g_strlcpy(state->android_serial, chosen, sizeof state->android_serial);
        }
    }
    state->next_adb = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
}

static void mirror_view_load(DashboardState *state, const char *platform, MirrorView *view) {
    char *mirror_state = NULL;
    char *pin = NULL;
    char *message = NULL;
    GError *error = NULL;
    view->running = false;
    view->pin[0] = '\0';
    view->message[0] = '\0';
    if (!evlink_ipc_get_mirroring_platform_status(state->connection, platform, &mirror_state, &pin,
                                                  &message, &error)) {
        g_snprintf(view->message, sizeof view->message, "%.190s",
                   error != NULL ? error->message : "mirroring service unavailable");
        g_clear_error(&error);
    } else {
        view->running = mirror_state != NULL && g_str_equal(mirror_state, "running");
        g_strlcpy(view->pin, pin != NULL ? pin : "", sizeof view->pin);
        g_strlcpy(view->message, message != NULL ? message : "", sizeof view->message);
    }
    g_free(mirror_state);
    g_free(pin);
    g_free(message);
}

static void start_iphone_mirror(DashboardState *state) {
    char *new_pin = NULL;
    GError *error = NULL;
    if (!evlink_ipc_start_mirroring(state->connection, "iphone", "", state->mirror_hls, &new_pin, &error)) {
        g_snprintf(state->iphone_mirror_error, sizeof state->iphone_mirror_error, "%.250s",
                   error != NULL ? error->message : "UxPlay could not start");
        g_snprintf(state->status, sizeof state->status, "Cannot start UxPlay: %.170s",
                   error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
    } else {
        state->iphone_mirror_error[0] = '\0';
        g_strlcpy(state->status, "iPhone AirPlay receiver started", sizeof state->status);
    }
    g_free(new_pin);
}

static void screen_section(cui_ctx *ui, DashboardState *state) {
    MirrorView *ios = &state->ios_mirror;
    MirrorView *android = &state->android_mirror;

    cui_card(ui, .width = CUI_FILL, .pad = 22, .gap = 12) {
        cui_row(ui, .width = CUI_FILL, .gap = 12) {
            cui_icon(ui, CUI_ICON_MONITOR, 22, ios->running ? CUI_COLOR_SUCCESS : CUI_COLOR_ACCENT);
            cui_column(ui, .width = CUI_FILL, .gap = 3) {
                cui_text(ui, "iPhone AirPlay receiver", .font = CUI_FONT_MEDIUM, .size = 16);
                cui_text(ui, ios->running ? "Ready for your iPhone." :
                         "Start AirPlay, then choose EVlink in Screen Mirroring.",
                         .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            }
            cui_badge(ui, ios->running ? "Ready" : "Stopped",
                      .tone = ios->running ? CUI_TONE_SUCCESS : CUI_TONE_NEUTRAL);
        }
        if (ios->running) {
            if (ios->pin[0] != '\0') {
                cui_row(ui, .gap = 8) {
                    cui_text(ui, "Enter this PIN on the iPhone:", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
                    cui_text(ui, ios->pin, .font = CUI_FONT_MONO, .size = 18, .color = CUI_COLOR_ACCENT);
                }
            }
            cui_text(ui, "Open Control Center → Screen Mirroring → EVlink, then enter the PIN if asked.",
                     .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        } else {
            if (ios->message[0] != '\0')
                cui_text(ui, ios->message, .size = 12, .color = CUI_COLOR_WARNING);
            if (state->iphone_mirror_error[0] != '\0')
                cui_text(ui, state->iphone_mirror_error, .size = 12, .color = CUI_COLOR_WARNING);
        }
        cui_row(ui, .gap = 10, .wrap = true) {
            cui_switch(ui, "Experimental HLS playback", &state->mirror_hls);
            if (!ios->running && cui_button(ui, "Start AirPlay receiver", .icon = CUI_ICON_PLAY,
                                           .variant = CUI_BUTTON_PRIMARY)) {
                start_iphone_mirror(state);
                state->next_mirror_refresh = 0;
            }
            if (ios->running && cui_button(ui,"Restart",.variant=CUI_BUTTON_GHOST)) {
                if (ios->running) evlink_ipc_stop_mirroring_platform(state->connection, "iphone", NULL);
                start_iphone_mirror(state);
                state->next_mirror_refresh = 0;
            }
            if (ios->running && cui_button(ui, "Stop AirPlay", .icon = CUI_ICON_X, .variant = CUI_BUTTON_DANGER)) {
                GError *error = NULL;
                if (!evlink_ipc_stop_mirroring_platform(state->connection, "iphone", &error)) {
                    g_snprintf(state->status, sizeof state->status, "Could not stop AirPlay: %.170s", error->message);
                    g_error_free(error);
                } else {
                    g_strlcpy(state->status, "iPhone AirPlay receiver stopped", sizeof state->status);
                }
                state->next_mirror_refresh = 0;
            }
        }
    }

    if (!state->adb_busy && g_get_monotonic_time() >= state->next_adb) {
        state->adb_busy = true;
        g_dbus_connection_call(state->connection, EVLINK_BUS_NAME, EVLINK_OBJECT_PATH, EVLINK_INTERFACE,
            "ListAndroidDevices", NULL, G_VARIANT_TYPE("(a(ss))"), G_DBUS_CALL_FLAGS_NONE, 8000, NULL, adb_ready, state);
    }
    cui_card(ui, .width = CUI_FILL, .pad = 22, .gap = 12) {
        cui_row(ui, .width = CUI_FILL, .gap = 12) {
            cui_icon(ui, CUI_ICON_MONITOR, 22, android->running ? CUI_COLOR_SUCCESS : CUI_COLOR_ACCENT);
            cui_column(ui, .width = CUI_FILL, .gap = 3) {
                cui_text(ui, "Android screen", .font = CUI_FONT_MEDIUM, .size = 16);
                cui_text(ui, android->running ? "scrcpy is showing your Android phone on this computer." :
                         "Select a connected device to start mirroring.",
                         .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            }
            cui_badge(ui, android->running ? "Running" : (*state->android_serial?"Ready":"Waiting"),
                      .tone = android->running ? CUI_TONE_SUCCESS : CUI_TONE_NEUTRAL);
        }
        if (android->message[0] != '\0')
            cui_text(ui, android->message, .size = 12, .color = CUI_COLOR_WARNING);
        GError *adb_error = state->adb_error;
        GVariant *android_devices = state->adb_devices;
        if (adb_error != NULL) {
            cui_text(ui, adb_error->message, .size = 12, .color = CUI_COLOR_WARNING);
        } else if (android_devices == NULL) {
            cui_text(ui, "Checking Android devices…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        } else if (g_variant_n_children(android_devices) == 0) {
            cui_text(ui, "No Android device is visible to ADB. Connect USB or enable wireless debugging; EVlink connects it automatically.",
                     .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        } else {
            GVariantIter android_iterator;
            const char *serial = NULL;
            const char *adb_state = NULL;
            g_variant_iter_init(&android_iterator, android_devices);
            while (g_variant_iter_next(&android_iterator, "(&s&s)", &serial, &adb_state)) {
                cui_push_id(ui, serial);
                cui_row(ui, .width = CUI_FILL, .gap = 10) {
                    cui_column(ui, .width = CUI_FILL, .gap = 2) {
                        cui_text(ui, serial, .font = CUI_FONT_MONO, .size = 12);
                        cui_text(ui, g_str_equal(adb_state, "device") ? "Authorized" : adb_state,
                                 .size = 11, .color = CUI_COLOR_TEXT_SECONDARY);
                    }
                    if (g_str_equal(adb_state, "device")) {
                        if (g_str_equal(state->android_serial, serial))
                            cui_badge(ui, "Selected", .tone = CUI_TONE_SUCCESS);
                        else if (cui_button(ui, "Use this device", .size = CUI_SIZE_SM)) {
                            g_strlcpy(state->android_serial, serial, sizeof state->android_serial);
                            state->control = state->clipboard = false;
                            state->android_mirror_error[0] = '\0';
                        }
                    } else if (g_str_equal(adb_state, "unauthorized")) {
                        cui_text(ui, "Approve this computer on the phone", .size = 11, .color = CUI_COLOR_WARNING);
                    }
                }
                cui_pop_id(ui);
            }
        }
        if (state->android_mirror_error[0] != '\0')
            cui_text(ui, state->android_mirror_error, .size = 12, .color = CUI_COLOR_WARNING);
        cui_row(ui, .gap = 10, .wrap = true) {
            if (cui_button(ui, android->running ? "Restart Android mirror" : "Start Android mirror",
                           .icon = CUI_ICON_MONITOR, .variant = CUI_BUTTON_PRIMARY)) {
                if (android->running) evlink_ipc_stop_mirroring_platform(state->connection, "android", NULL);
                android_start_mirror(state, TRUE);
                state->next_mirror_refresh = 0;
            }
            if (android->running && cui_button(ui, "Stop Android mirror", .icon = CUI_ICON_X, .variant = CUI_BUTTON_DANGER)) {
                GError *error = NULL;
                if (!evlink_ipc_stop_mirroring_platform(state->connection, "android", &error)) {
                    g_snprintf(state->status, sizeof state->status, "Could not stop scrcpy: %.170s", error->message);
                    g_error_free(error);
                } else {
                    g_strlcpy(state->status, "Android mirror stopped", sizeof state->status);
                }
                state->next_mirror_refresh = 0;
            }
        }
        if (cui_button(ui,"Mirror settings",.variant=CUI_BUTTON_GHOST,.color=CUI_COLOR_ACCENT,
                .icon_right=state->show_mirror_settings?CUI_ICON_CHEVRON_UP:CUI_ICON_CHEVRON_DOWN))
            state->show_mirror_settings=!state->show_mirror_settings;
        if (state->show_mirror_settings) {
            cui_slider(ui, "Maximum resolution", &state->android_max_size, 480, 4096,
                       .step = 160, .show_value = true, .format = "%.0f px");
            cui_slider(ui, "Video bitrate", &state->android_bitrate, 1, 32,
                       .step = 1, .show_value = true, .format = "%.0f Mbps");
            cui_slider(ui, "Frame rate", &state->android_fps, 15, 120,
                       .step = 15, .show_value = true, .format = "%.0f fps");
            cui_switch(ui, "Fullscreen Android mirror", &state->android_fullscreen);
            cui_switch(ui, "Forward Android audio", &state->android_audio);
            cui_switch(ui, "Allow mouse and keyboard control", &state->control);
            if (state->control) cui_switch(ui, "Sync clipboard automatically", &state->clipboard);
            else state->clipboard = false;
            cui_secondary(ui,"Changes apply the next time mirroring starts.");
        }
    }
}


/* Drafts never cross devices, and a pending send owns separate immutable buffers. */
static void stash_draft(DashboardState *s) {
    const char *key=s->selected_message_address;
    if (!*key && !s->composing) return;
    if (*s->sms_text) g_hash_table_replace(s->drafts,g_strdup(key),g_strdup(s->sms_text));
    else g_hash_table_remove(s->drafts,key);
    if (!*key) g_strlcpy(s->draft_to,s->message_recipient,sizeof s->draft_to);
    s->sms_text[0]=0;
}

static void restore_draft(DashboardState *s) {
    const char *draft=g_hash_table_lookup(s->drafts,s->selected_message_address);
    g_strlcpy(s->sms_text,draft?draft:"",sizeof s->sms_text);
    if (*s->sms_text) s->edit_failed_sms=true;
}

static void open_sms(DashboardState *s,const char *name,const char *address,const char *id) {
    g_autofree char *number=sms_number(address);
    g_autofree char *key=peer_key(*address?address:id);
    bool carry=s->picking && s->composing && !*s->message_recipient && *s->sms_text;
    if (!carry) stash_draft(s);
    else {
        g_hash_table_remove(s->drafts,"");
        s->draft_to[0]=0;
    }
    g_strlcpy(s->selected_message,id,sizeof s->selected_message);
    g_strlcpy(s->selected_message_name,name,sizeof s->selected_message_name);
    g_strlcpy(s->selected_message_address,key,sizeof s->selected_message_address);
    g_strlcpy(s->message_recipient,number && strlen(number)<sizeof s->message_recipient?number:"",
              sizeof s->message_recipient);
    g_clear_pointer(&s->conversation,g_variant_unref);
    s->composing=false;
    s->from_contact=s->tab==1;
    g_clear_pointer(&s->pending_views,g_hash_table_unref);
    if (!carry) restore_draft(s);
    g_cancellable_cancel(s->detail_reads);
    s->thread_pending=true;
    start_thread_request(s,key,true);
    s->compose_epoch++;
    s->tab=2;
    s->status[0]=0;
}

static void open_people(DashboardState *state) {
    state->picker_epoch++;
    state->query[0]=0;
    state->picking=true;
}

typedef struct { const char *key,*letters; bool dark,enabled; } DialKey;
static void paint_key(cui_ctx *ui,cui_rect r,void *data) {
    DialKey *k=data;
    bool phone=!k->key;
    cui_color fg=phone || k->dark?CUI_RGBA(0xffffffff):CUI_RGBA(0x171719ff);
    cui_color bg=k->dark?CUI_RGBA(0x343438ff):CUI_RGBA(0xe9e9eeff);
    if (phone) bg=k->enabled?CUI_RGBA(0x26b956ff):CUI_RGBA(0x277543ff);
    float x=r.x+r.w/2.f,y=r.y+r.h/2.f;
    cui_draw_circle(ui,(cui_vec2){x,y},r.w/2.f-1.f,bg);
    const char *glyph=phone?CUI_ICON_PHONE:k->key;
    cui_font font=phone?CUI_FONT_ICONS:CUI_FONT_BODY;
    float w=cui_measure_text(ui,font,26,glyph,-1).width;
    cui_draw_text(ui,font,26,(cui_vec2){x-w/2.f,y-(*k->letters?21.f:15.f)},fg,glyph,-1);
    if (*k->letters) {
        float width=cui_measure_text(ui,CUI_FONT_MEDIUM,10,k->letters,-1).width;
        cui_draw_text(ui,CUI_FONT_MEDIUM,10,(cui_vec2){x-width/2.f,y+9},fg,k->letters,-1);
    }
}

typedef struct {
    char *name, *fold, *label, *number, *sort, *email;
} Person;

static void person_free(gpointer ptr) {
    Person *p=ptr;
    g_free(p->name); g_free(p->fold); g_free(p->label); g_free(p->number); g_free(p->sort); g_free(p->email);
    g_free(p);
}

static char *dial_text(const char *text) {
    char *result=g_malloc(strlen(text)+1), *out=result;
    for (const char *c=text;*c;c=g_utf8_next_char(c)) {
        int n=g_unichar_digit_value(g_utf8_get_char(c));
        if (n>=0) *out++=(char)('0'+n);
        else if (*c=='*' || *c=='#' || (*c=='+' && out==result)) *out++=*c;
    }
    *out=0;
    return result;
}

static gint person_compare(gconstpointer a,gconstpointer b) {
    const Person *x=*(Person *const *)a,*y=*(Person *const *)b;
    int order=strcmp(x->sort,y->sort);
    return order?order:strcmp(x->number,y->number);
}

static void index_people(DashboardState *s) {
    if (s->contacts==s->indexed_contacts) return;
    g_clear_pointer(&s->indexed_contacts,g_variant_unref);
    g_ptr_array_set_size(s->people,0);
    g_hash_table_remove_all(s->contact_names);
    if (!s->contacts) return;
    s->indexed_contacts=g_variant_ref(s->contacts);
    g_autoptr(GHashTable) seen=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,NULL);
    GVariantIter it;
    g_variant_iter_init(&it,s->contacts);
    const char *uid,*display,*family,*given;
    GVariant *phones,*emails;
    while (g_variant_iter_next(&it,"(&s&s&s&s@as@as)",&uid,&display,&family,&given,&phones,&emails)) {
        GVariantIter values;
        const char *raw;
        const char *email="";
        if (g_variant_n_children(emails)) g_variant_get_child(emails,0,"&s",&email);
        bool has_phone=g_variant_n_children(phones)>0;
        g_variant_iter_init(&values,has_phone?phones:emails);
        while (g_variant_iter_next(&values,"&s",&raw)) {
            g_autofree char *num=has_phone?dial_text(raw):g_strdup("");
            if ((has_phone && !*num) || strlen(num)>=sizeof s->dial_number) continue;
            Person *p=g_new0(Person,1);
            p->number=g_steal_pointer(&num);
            p->name=g_strdup(*display?display:(*given?given:(*family?family:raw)));
            g_strstrip(p->name);
            if (!*p->name) {
                g_free(p->name);
                p->name=g_strdup(raw);
            }
            p->fold=g_utf8_casefold(p->name,-1);
            if (has_phone) {
                g_autofree char *key=peer_key(raw);
                g_autofree char *number=sms_number(p->name);
                if (!number && !g_hash_table_contains(s->contact_names,key))
                    g_hash_table_insert(s->contact_names,g_steal_pointer(&key),g_strdup(p->name));
            }
            if (!g_hash_table_add(seen,g_strdup_printf("%s\t%s",p->fold,has_phone?p->number:raw))) {
                person_free(p);
                continue;
            }
            p->email=g_strdup(has_phone?email:"");
            p->label=g_strdup(raw);
            p->sort=g_utf8_collate_key(p->fold,-1);
            g_ptr_array_add(s->people,p);
        }
        g_variant_unref(phones);
        g_variant_unref(emails);
    }
    g_ptr_array_sort(s->people,person_compare);
    const char *known=g_hash_table_lookup(s->contact_names,s->selected_message_address);
    if (known) g_strlcpy(s->selected_message_name,known,sizeof s->selected_message_name);
}

static bool number_matches(const char *number,const char *q) {
    if (!*q) return false;
    if (strstr(number,q)) return true;
    if (g_str_has_prefix(number,"+98") && q[0]=='0') return g_str_has_prefix(number+3,q+1);
    if (number[0]=='0' && g_str_has_prefix(q,"+98")) return g_str_has_prefix(number+1,q+3);
    return false;
}

static void person_avatar(cui_ctx *ui,const char *name,float size) {
    const char *start=name;
    while (*start && (g_unichar_isspace(g_utf8_get_char(start)) ||
           g_unichar_type(g_utf8_get_char(start))==G_UNICODE_FORMAT))
        start=g_utf8_next_char(start);
    if (*start && g_unichar_isalpha(g_utf8_get_char(start))) {
        cui_avatar(ui,start,.size=size);
    } else {
        cui_box(ui,.width=CUI_PX(size),.height=CUI_PX(size),.radius=size/2,
            .bg=CUI_COLOR_SURFACE_RAISED,.align=CUI_ALIGN_CENTER,.justify=CUI_JUSTIFY_CENTER) {
            cui_icon(ui,CUI_ICON_CIRCLE_USER,size*0.65f,CUI_COLOR_TEXT_SECONDARY);
        }
    }
}

static void people_picker(cui_ctx *ui,DashboardState *state) {
    cui_dialog(ui,"New message",&state->picking,.width=MIN(410.f,cui_viewport_size(ui).x-24)) {
        cui_push_id_int(ui,state->picker_epoch);
        int edit=cui_search(ui,"lookup",state->query,sizeof state->query,
                            .placeholder="Name or phone number",.width=CUI_FILL,.autofocus=true);
        cui_pop_id(ui);
        if (edit&CUI_CHANGED) cui_scroll_to(ui,"lookup-results",0);
        g_autofree char *q=g_utf8_casefold(state->query,-1);
        g_autofree char *digits=dial_text(q);
        cui_scroll(ui,.id="lookup-results",.height=CUI_PX(280),.width=CUI_FILL,.gap=5) {
            guint matches=0;
            for (guint i=0;i<state->people->len;i++) {
                Person *p=g_ptr_array_index(state->people,i);
                if (!*p->number || (*q && !strstr(p->fold,q) && !number_matches(p->number,digits))) continue;
                matches++;
                cui_push_id_int(ui,(int)i);
                bool chosen=cui_card_begin(ui,&(cui_card_opts){.id="person",.width=CUI_FILL,.pad=9,
                    .gap=12,.hoverable=true,.dir=CUI_ROW,.align=CUI_ALIGN_CENTER});
                person_avatar(ui,p->name,34);
                cui_column(ui,.gap=2,.width=CUI_FILL) {
                    cui_text(ui,p->name,.size=14,.font=CUI_FONT_MEDIUM,.direction=CUI_DIRECTION_AUTO);
                    cui_secondary(ui,p->label);
                }
                cui_icon(ui,CUI_ICON_MESSAGE_SQUARE,16,CUI_COLOR_ACCENT);
                cui_card_end(ui);
                cui_pop_id(ui);
                if (chosen) {
                    open_sms(state,p->name,p->number,"");
                    state->picking=false;
                }
            }
            if (!matches) cui_secondary(ui,state->contacts?"No matching numbers":"No contacts synced yet");
        }
    }
}

static void set_dial(DashboardState *s,const char *number) {
    g_strlcpy(s->dial_number,number,sizeof s->dial_number);
    s->dial_cursor=(unsigned)strlen(s->dial_number);
    s->dial_selected=false;
}

static void dial_insert(DashboardState *s,const char *text) {
    g_autofree char *digits=dial_text(text);
    if (!*digits) return;
    if (s->dial_selected) set_dial(s,"");
    char *buf=s->dial_number;
    unsigned pos=MIN(s->dial_cursor,(unsigned)strlen(buf));
    if ((*digits=='+' && (pos || *buf=='+')) || (!pos && *buf=='+')) return;
    size_t n=strlen(digits);
    if (n+strlen(buf)>=sizeof s->dial_number) return;
    memmove(buf+pos+n,buf+pos,strlen(buf+pos)+1);
    memcpy(buf+pos,digits,n);
    s->dial_cursor=pos+(unsigned)n;
}

static void dial_delete(DashboardState *s,bool back) {
    if (s->dial_selected) { set_dial(s,""); return; }
    unsigned len=(unsigned)strlen(s->dial_number);
    if (back && s->dial_cursor) s->dial_cursor--;
    else if (back || s->dial_cursor>=len) return;
    char *pos=s->dial_number+s->dial_cursor;
    memmove(pos,pos+1,strlen(pos));
}

static bool dial_input(cui_ctx *ui,const cui_input_event *e,void *user) {
    DashboardState *s=user;
    if (e->kind==CUI_INPUT_FOCUS && !e->focused) s->escape_down=false;
    if (e->kind==CUI_INPUT_KEY && e->key==CUI_KEY_ESCAPE) {
        if (e->down && !s->escape_down && cui_window_focused(ui)) s->back_requested=true;
        s->escape_down=e->down;
        return true;
    }
    if (s->page!=PAGE_CALLS || s->tab!=0 || s->picking || !cui_window_focused(ui)) return false;
    if (e->kind==CUI_INPUT_TEXT) { dial_insert(s,e->text); return true; }
    if (e->kind!=CUI_INPUT_KEY || !e->down) return false;
    unsigned len=(unsigned)strlen(s->dial_number);
    if (e->mods&CUI_MOD_CTRL) {
        if (e->key==CUI_KEY_V) {
            const char *clip=cui_get_clipboard_text(ui);
            if (clip) dial_insert(s,clip);
        } else if (e->key==CUI_KEY_A) s->dial_selected=len>0;
        else if (e->key==CUI_KEY_C) cui_set_clipboard_text(ui,s->dial_number);
        else return false;
        return true;
    }
    switch(e->key) {
        case CUI_KEY_BACKSPACE: dial_delete(s,true); break;
        case CUI_KEY_DELETE: dial_delete(s,false); break;
        case CUI_KEY_HOME: s->dial_cursor=0; break;
        case CUI_KEY_END: s->dial_cursor=len; break;
        case CUI_KEY_LEFT: if (s->dial_cursor) s->dial_cursor--; break;
        case CUI_KEY_RIGHT: if (s->dial_cursor<len) s->dial_cursor++; break;
        default: return false;
    }
    s->dial_selected=false;
    return true;
}

static void dial_suggestions(cui_ctx *ui,DashboardState *s) {
    unsigned shown=0;
    if (!*s->dial_number) return;
    cui_row(ui,.gap=8,.justify=CUI_JUSTIFY_CENTER,.width=CUI_FILL) {
        for (guint i=0;i<s->people->len && shown<(cui_viewport_size(ui).x<480?1u:phone_layout(ui)?2u:3u);i++) {
            Person *p=g_ptr_array_index(s->people,i);
            if (!*p->number || !number_matches(p->number,s->dial_number)) continue;
            shown++;
            cui_push_id_int(ui,(int)i);
            bool pick=cui_card_begin(ui,&(cui_card_opts){.id="match",.width=CUI_PX(205),
                .pad=9,.gap=9,.hoverable=true,.dir=CUI_ROW,.align=CUI_ALIGN_CENTER});
            person_avatar(ui,p->name,34);
            cui_column(ui,.width=CUI_FILL,.gap=2) {
                cui_text(ui,p->name,.font=CUI_FONT_MEDIUM,.size=14,.direction=CUI_DIRECTION_AUTO);
                cui_secondary(ui,p->label);
            }
            cui_card_end(ui);
            cui_pop_id(ui);
            if (pick) set_dial(s,p->number);
        }
    }
}

static void calls_section(cui_ctx *ui, DashboardState *state) {
    if (!state->calls_loaded) refresh_calls(state);
    const char *keys[]={"1","2","3","4","5","6","7","8","9","*","0","#"};
    const char *letters[]={"","A B C","D E F","G H I","J K L","M N O","P Q R S","T U V","W X Y Z","","+",""};
    cui_canvas_opts opts={.focusable=true};
    cui_column(ui,.width=CUI_FILL,.align=CUI_ALIGN_CENTER,.gap=9) {
        char visible[104];
        unsigned pos=MIN(state->dial_cursor,(unsigned)strlen(state->dial_number));
        g_snprintf(visible,sizeof visible,"%.*s%s%s",(int)pos,state->dial_number,
            pos<strlen(state->dial_number) && !state->dial_selected?"|":"",state->dial_number+pos);
        cui_text(ui,*visible?visible:"Type a number",.size=*visible?30:18,
            .color=state->dial_selected?CUI_COLOR_ACCENT:(*visible?CUI_COLOR_FOREGROUND:CUI_COLOR_TEXT_SECONDARY));
        cui_box(ui,.width=CUI_FILL,.height=CUI_PX(64),.align=CUI_ALIGN_CENTER,.justify=CUI_JUSTIFY_CENTER) {
            dial_suggestions(ui,state);
        }
        for (int row=0;row<4;row++) {
            cui_row(ui,.gap=20) {
                for (int col=0;col<3;col++) {
                    int i=row*3+col;
                    DialKey key={keys[i],letters[i],state->dark,true};
                    if (cui_canvas_ex(ui,keys[i],CUI_PX(66),CUI_PX(66),paint_key,&key,sizeof key,&opts).clicked)
                        dial_insert(state,keys[i]);
                }
            }
        }
        cui_row(ui,.gap=20,.align=CUI_ALIGN_CENTER) {
            if (cui_button(ui,"+",.width=CUI_PX(66),.variant=CUI_BUTTON_GHOST,.disabled=*state->dial_number!=0))
                set_dial(state,"+");
            DialKey key={NULL,"",state->dark,state->calls_available && *state->dial_number};
            if (cui_canvas_ex(ui,"dial",CUI_PX(66),CUI_PX(66),paint_key,&key,sizeof key,&opts).clicked && key.enabled) {
                g_autoptr(GError) error=NULL;
                if (!evlink_ipc_dial(state->connection,state->selected_device,state->dial_number,NULL,&error))
                    g_snprintf(state->status,sizeof state->status,"Call failed: %.160s",error->message);
                else state->next_calls_refresh=0;
            }
            cui_box(ui,.width=CUI_PX(66),.align=CUI_ALIGN_CENTER,.justify=CUI_JUSTIFY_CENTER) {
                if (cui_icon_button(ui,CUI_ICON_ARROW_LEFT,.tooltip="Delete last digit",.variant=CUI_BUTTON_GHOST) &&
                    *state->dial_number) dial_delete(state,true);
            }
        }
        if (!state->calls_available) cui_secondary(ui,"Connect a phone with Bluetooth calling enabled");
    }
    if (!state->calls) return;
    GVariantIter iterator;
    const char *path = NULL;
    const char *number = NULL;
    const char *name = NULL;
    const char *call_state = NULL;
    g_variant_iter_init(&iterator, state->calls);
    while (g_variant_iter_next(&iterator, "(&s&s&s&s)", &path, &number, &name, &call_state)) {
        char caller[160];
        format_call_caller(caller, sizeof caller, name, number);
        gboolean incoming = call_is_incoming(call_state);
        cui_push_id(ui, path);
        cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 9) {
            cui_row(ui, .width = CUI_FILL, .gap = 10) {
                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                    cui_text(ui, caller, .font = CUI_FONT_MEDIUM, .size = 14, .direction = CUI_DIRECTION_AUTO);
                    cui_text(ui, friendly_call_state(call_state), .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                    if (*name != '\0' && *number != '\0')
                        cui_text(ui, number, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY);
                }
                if (incoming && cui_button(ui, "Answer", .variant = CUI_BUTTON_PRIMARY)) {
                    perform_call_action(state, "Answer", path, "Call answered");
                }
                if (incoming && cui_button(ui, "Decline", .variant = CUI_BUTTON_DANGER)) {
                    perform_call_action(state, "Hangup", path, "Incoming call declined");
                } else if (!incoming && call_has_hangup(call_state) &&
                           cui_button(ui, "Hang up", .variant = CUI_BUTTON_DANGER)) {
                    perform_call_action(state, "Hangup", path, "Call ended");
                }
            }
        }
        cui_pop_id(ui);
    }
}

static void contacts_section(cui_ctx *ui, DashboardState *state) {
    cui_row(ui,.width=CUI_FILL,.align=CUI_ALIGN_CENTER,.gap=12) {
        if (cui_shortcut(ui,CUI_MOD_CTRL,CUI_KEY_F)) state->search_epoch++;
        if (state->search_applied!=state->search_epoch) {
            state->search_applied=state->search_epoch;
            if (*state->search) {
                cui_input_key(ui,CUI_KEY_END,true,0);
                cui_input_key(ui,CUI_KEY_END,false,0);
            }
        }
        cui_push_id_int(ui,state->search_epoch);
        int edit=cui_search(ui,"people",state->search,sizeof state->search,.placeholder="Search by name or number",
                            .width=CUI_FILL,.autofocus=true,.size=CUI_SIZE_LG);
        cui_pop_id(ui);
        if (edit&CUI_CHANGED) cui_scroll_to(ui,"directory",0);
        bool busy=state->refreshing_contacts || state->refresh_pending;
        if (cui_icon_button(ui,CUI_ICON_REFRESH_CW,.variant=CUI_BUTTON_GHOST,.tooltip="Refresh contacts",
                .size=CUI_SIZE_LG,.loading=busy,.disabled=busy || !*state->selected_device)) {
            state->search_epoch++;
            state->refresh_pending=true;
        }
    }
    if (state->refresh_pending && !state->data_busy && !state->sms_queue.length) {
        state->refresh_pending=false;
        state->next_contacts_refresh=g_get_monotonic_time()+900*G_USEC_PER_SEC;
        start_phone_data_request(state,UI_DATA_CONTACTS,true);
    }
    if (!*state->selected_device) { cui_secondary(ui,"Connect a phone to see contacts."); return; }
    if (*state->contacts_error) cui_secondary(ui,"Couldn’t refresh contacts. Check contact sharing on your phone.");
    if (!state->contacts) {
        if (!*state->contacts_error) cui_secondary(ui,"Loading contacts…");
        return;
    }
    g_autofree char *q=g_utf8_casefold(state->search,-1);
    g_autofree char *digits=dial_text(q);
    g_autoptr(GPtrArray) matches=g_ptr_array_new();
    for (guint i=0;i<state->people->len;i++) {
        Person *p=g_ptr_array_index(state->people,i);
        if (!*q || strstr(p->fold,q) || strstr(p->email,q) || number_matches(p->number,digits)) g_ptr_array_add(matches,p);
    }
    if (!matches->len) { cui_secondary(ui,*q?"No matching contacts":"No contacts yet"); return; }
    int first,last;
    cui_virtual_list_begin(ui,"directory",(int)matches->len,72,CUI_FILL,&first,&last);
    for (int i=first;i<last;i++) {
        Person *p=g_ptr_array_index(matches,(guint)i);
        cui_push_id(ui,p->number);
        cui_push_id_int(ui,i);
        cui_row(ui,.height=CUI_PX(71),.width=CUI_FILL,.pad_x=14,.gap=14,.align=CUI_ALIGN_CENTER) {
            person_avatar(ui,p->name,44);
            cui_column(ui,.width=CUI_FILL,.gap=4) {
                cui_text(ui,p->name,.font=CUI_FONT_MEDIUM,.size=17,.direction=CUI_DIRECTION_AUTO);
                cui_text(ui,p->label,.size=14,.color=CUI_COLOR_TEXT_SECONDARY);
                if (*p->email) cui_secondary(ui,p->email);
            }
            if (*p->number && cui_icon_button(ui,CUI_ICON_MESSAGE_SQUARE,.tooltip="Message",.color=CUI_COLOR_ACCENT,
                    .size=CUI_SIZE_LG)) {
                open_sms(state,p->name,p->number,"");
            }
            if (*p->number && cui_icon_button(ui,CUI_ICON_PHONE,.tooltip="Open keypad",.color=CUI_COLOR_ACCENT,.size=CUI_SIZE_LG)) {
                set_dial(state,p->number);
                state->tab=0;
            }
        }
        cui_separator(ui);
        cui_pop_id(ui);
        cui_pop_id(ui);
    }
    cui_virtual_list_end(ui);
}

static char *message_time(const char *text) {
    g_autoptr(GTimeZone) zone=g_time_zone_new_local();
    g_autoptr(GDateTime) parsed=g_date_time_new_from_iso8601(text,zone);
    if (!parsed) return g_strdup(text);
    g_autoptr(GDateTime) date=g_date_time_to_local(parsed);
    g_autoptr(GDateTime) now=g_date_time_new_now_local();
    bool today=g_date_time_get_year(date)==g_date_time_get_year(now) &&
        g_date_time_get_day_of_year(date)==g_date_time_get_day_of_year(now);
    return g_date_time_format(date,today?"%H:%M":"%d %b · %H:%M");
}

static void mark_visible_thread(DashboardState *s) {
    if (!s->pending_views || !s->conversation || !*s->selected_message_address || s->picking) return;
    if (g_get_monotonic_time()<s->retry_views) return;
    GHashTableIter iter;
    gpointer id,stamp;
    g_hash_table_iter_init(&iter,s->pending_views);
    while (g_hash_table_iter_next(&iter,&id,&stamp))
        g_hash_table_replace(s->viewed,g_strdup(id),g_strdup(stamp));
    if (g_hash_table_size(s->pending_views)) {
        g_autofree char *path=g_build_filename(g_get_user_data_dir(),"evlink","evlink.db",NULL);
        sqlite3 *db=NULL;
        int rc=sqlite3_open_v2(path,&db,SQLITE_OPEN_READWRITE|SQLITE_OPEN_NOFOLLOW,NULL);
        gboolean ok=rc==SQLITE_OK && ev_database_mark_viewed(db,s->selected_device,s->pending_views);
        sqlite3_close(db);
        if (!ok) {
            s->retry_views=g_get_monotonic_time()+G_USEC_PER_SEC;
            return;
        }
    }
    g_clear_pointer(&s->pending_views,g_hash_table_unref);
}

static void message_actions(cui_ctx *ui,DashboardState *state) {
    cui_row(ui,.gap=4,.align=CUI_ALIGN_CENTER) {
        if (cui_icon_button(ui,CUI_ICON_SQUARE_PEN,.tooltip="New message",.color=CUI_COLOR_ACCENT,
                .size=CUI_SIZE_LG)) {
            stash_draft(state);
            g_cancellable_cancel(state->detail_reads);
            state->composing=true;
            state->from_contact=false;
            state->thread_pending=false;
            g_clear_pointer(&state->pending_views,g_hash_table_unref);
            state->selected_message_name[0]=state->selected_message_address[0]=0;
            state->selected_message[0]=0;
            g_strlcpy(state->message_recipient,state->draft_to,sizeof state->message_recipient);
            restore_draft(state);
            state->compose_epoch++;
            g_clear_pointer(&state->conversation,g_variant_unref);
        }

        if (cui_icon_button(ui,CUI_ICON_REFRESH_CW,.tooltip="Refresh messages",.variant=CUI_BUTTON_GHOST,.disabled=state->data_busy)) {
            state->next_inbox_refresh = 0;
            start_phone_data_request(state,UI_DATA_MESSAGES,false);
        }
    }

}

int evlink_composer(cui_ctx *,char *,size_t,const cui_input_opts *);

static void send_arrow(cui_ctx *ui,cui_rect r,void *data) {
    bool enabled=*(bool *)data;
    cui_draw_circle(ui,(cui_vec2){r.x+17,r.y+17},16,
        enabled?CUI_RGBA(0x148447ff):CUI_COLOR_SURFACE_RAISED);
    cui_draw_icon(ui,CUI_ICON_ARROW_UP,r,21,enabled?CUI_RGBA(0xffffffff):CUI_COLOR_TEXT_SECONDARY);
}

static void messages_section(cui_ctx *ui, DashboardState *state) {
    if (cui_window_focused(ui)) mark_visible_thread(state);
    if (state->selected_device[0] == '\0') {
        cui_card(ui, .width = CUI_FILL, .pad = 24, .gap = 10) {
            cui_icon(ui, CUI_ICON_MESSAGE_SQUARE, 26, CUI_COLOR_ACCENT);
            cui_text(ui, "Waiting for a connected phone", .font = CUI_FONT_MEDIUM, .size = 16);
            cui_text(ui, "Connect a saved iPhone or Android phone. EVlink selects it automatically and loads messages without any setup. iPhone: enable Show Message Notifications in Settings > Bluetooth > ⓘ. Android: accept the message access prompt.",
                     .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
        }
        return;
    }

    if (state->messages_error[0] != '\0') {
        cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 4) {
            cui_text(ui, "Last messages refresh failed; showing the previous copy", .font = CUI_FONT_MEDIUM, .size = 13);
            cui_text(ui, state->messages_error, .size = 12, .color = CUI_COLOR_WARNING);
        }
    }
    bool phone=phone_layout(ui);
    bool detail=thread_open(state);
    cui_row(ui,.width=CUI_FILL,.height=CUI_FILL,.gap=phone?0:18) {
        if (!phone || !detail)
        cui_column(ui,.width=phone?CUI_FILL:CUI_PCT(34),.height=CUI_FILL,.min_width=252,.max_width=phone?0:360,.gap=10) {
            if (!state->picking && cui_shortcut(ui,CUI_MOD_CTRL,CUI_KEY_F)) state->message_epoch++;
            cui_push_id_int(ui,state->message_epoch);
            int edit=cui_search(ui,"message-search",state->message_search,sizeof state->message_search,
                                .placeholder="Search messages",.width=CUI_FILL,.autofocus=state->message_epoch>0);
            cui_pop_id(ui);
            if ((edit&CUI_CHANGED) || state->scroll_inbox_top) {
                cui_scroll_to(ui,"message-list",0);
                state->scroll_inbox_top=false;
            }
            if (state->messages == NULL || g_variant_n_children(state->messages) == 0) {
                cui_empty_state(ui, state->messages_error[0] != '\0' ? "Messages waiting for phone permission" :
                                "No messages yet",
                                .description = state->messages_error[0] != '\0' ? state->messages_error :
                                "EVlink refreshes automatically from the phone.");
            } else {
                cui_scroll(ui,.id="message-list",.width=CUI_FILL,.height=CUI_FILL,.gap=6) {
                    GVariantIter iterator;
                    const char *id = NULL, *folder = NULL, *subject = NULL, *timestamp = NULL;
                    const char *sender = NULL, *sender_address = NULL, *recipient = NULL, *recipient_address = NULL;
                    const char *type = NULL, *delivery = NULL, *body = NULL;
                    gboolean read = FALSE, sent = FALSE;
                    GVariant *snapshot = g_variant_ref(state->messages);
                    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
                    g_variant_iter_init(&iterator, snapshot);
                    int row = 0;
                    while (g_variant_iter_next(&iterator, "(&s&s&s&s&s&s&s&s&s&s&sbb)", &id, &folder,
                        &subject, &timestamp, &sender, &sender_address, &recipient, &recipient_address,
                        &type, &delivery, &body, &read, &sent)) {
                        const char *address=sms_peer(sent,sender,sender_address,recipient,recipient_address);
                        const char *contact = sent ? recipient : sender;
                        g_autofree char *key=peer_key(*address?address:id);
                        const char *known=g_hash_table_lookup(state->contact_names,key);
                        const char *title=known?known:(*contact?contact:(*address?address:"Unknown sender"));
                        const char *preview_source = *body ? body : (*subject ? subject : "Message");
                        const char *identity=key;
                        if (g_hash_table_contains(seen, identity)) continue;
                        g_autofree char *preview = g_utf8_substring(preview_source, 0,
                            MIN((glong)42, g_utf8_strlen(preview_source, -1)));
                        g_autofree char *folded_title = g_utf8_casefold(title, -1);
                        g_autofree char *folded_address = g_utf8_casefold(identity, -1);
                        g_autofree char *folded_preview = g_utf8_casefold(preview, -1);
                        g_autofree char *folded_search = g_utf8_casefold(state->message_search, -1);
                        if (*folded_search && !strstr(folded_title, folded_search) &&
                            !strstr(folded_address, folded_search) && !number_matches(identity,folded_search) && !strstr(folded_preview, folded_search)) continue;
                        g_hash_table_add(seen, g_strdup(identity));
                        row++;
                        cui_push_id(ui,identity);
                        bool selected=!strcmp(state->selected_message_address,identity);
                        const char *leaf=strrchr(id,'/');
                        const char *viewed=g_hash_table_lookup(state->viewed,leaf?leaf+1:id);
                        bool unread=!sent && !read && g_strcmp0(viewed,timestamp);
                        bool activated=cui_card_begin(ui,&(cui_card_opts){
                            .id="thread",.width=CUI_FILL,.pad_x=10,.pad_y=12,.gap=9,
                            .dir=CUI_ROW,.align=CUI_ALIGN_CENTER,.hoverable=true,
                            .muted=!selected,.selected=selected});
                        person_avatar(ui,title,40);
                        cui_column(ui,.width=CUI_FILL,.gap=4) {
                            cui_row(ui,.width=CUI_FILL,.gap=4,.align=CUI_ALIGN_CENTER) {
                                cui_row(ui,.width=CUI_FILL,.gap=6,.align=CUI_ALIGN_CENTER) {
                                    float label_width=cui_measure_text(ui,CUI_FONT_MEDIUM,15,title,-1).width+2;
                                    cui_box(ui,.width=CUI_FILL,.max_width=label_width) {
                                        cui_text(ui,title,.width=CUI_FILL,.nowrap=true,.font=CUI_FONT_MEDIUM,
                                                 .size=15,.direction=CUI_DIRECTION_AUTO);
                                    }
                                    if (unread) cui_box(ui,.width=CUI_PX(8),.height=CUI_PX(8),.radius=4,.bg=CUI_COLOR_ACCENT) {}
                                }
                                g_autofree char *when=message_time(timestamp);
                                cui_text(ui,when,.size=11,.color=CUI_COLOR_TEXT_SECONDARY);
                            }
                            g_strdelimit(preview,"\r\n\t",' ');
                            cui_text(ui,preview,.size=13,.color=CUI_COLOR_TEXT_SECONDARY,.width=CUI_FILL,
                                     .nowrap=true,.direction=CUI_DIRECTION_AUTO);
                        }
                        cui_card_end(ui);
                        cui_pop_id(ui);
                        if (activated && !selected)
                            open_sms(state,title,address,id);
                        (void)folder; (void)type; (void)delivery;
                    }
                    if (row == 0)
                        cui_empty_state(ui, "No matching messages",
                                        .description = "Try a different name, number, or message fragment.");
                    g_hash_table_unref(seen);
                    g_variant_unref(snapshot);
                }
            }
        }

        if (!phone) cui_box(ui,.width=CUI_PX(1),.height=CUI_FILL,.bg=CUI_COLOR_BORDER) {}
        if (!phone || detail)
        cui_column(ui,.width=CUI_FILL,.height=CUI_FILL,.gap=6) {
            if (!state->composing && !*state->selected_message_address && !*state->sms_text && !*state->message_recipient) {
                cui_column(ui,.width=CUI_FILL,.height=CUI_FILL,.align=CUI_ALIGN_CENTER,
                           .justify=CUI_JUSTIFY_CENTER,.gap=14) {
                    cui_icon(ui,CUI_ICON_MESSAGE_SQUARE,44,CUI_COLOR_TEXT_MUTED);
                    cui_text(ui,"Select a conversation",.size=18,.font=CUI_FONT_MEDIUM);
                    if (cui_button(ui,"New message",.variant=CUI_BUTTON_GHOST,.color=CUI_COLOR_ACCENT)) {
                        state->composing=true;
                        g_strlcpy(state->message_recipient,state->draft_to,sizeof state->message_recipient);
                        restore_draft(state);
                        state->compose_epoch++;
                    }
                }
            } else {
            if (*state->selected_message_address) {
            cui_row(ui,.width=CUI_FILL,.pad_x=10,.pad_y=4,.gap=10,.align=CUI_ALIGN_CENTER) {
                const char *name=*state->selected_message_name?state->selected_message_name:state->selected_message_address;
                person_avatar(ui,name,36);
                cui_text(ui,name,.width=CUI_FILL,.nowrap=true,.font=CUI_FONT_MEDIUM,.size=17,.direction=CUI_DIRECTION_AUTO);
                if (*state->message_recipient && cui_icon_button(ui,CUI_ICON_PHONE,.color=CUI_COLOR_ACCENT,.tooltip="Open keypad",.size=CUI_SIZE_LG)) {
                    g_autofree char *num=dial_text(state->message_recipient);
                    set_dial(state,num);
                    state->tab=0;
                }
            }
            } else {
                cui_row(ui,.width=CUI_FILL,.pad_x=14,.pad_y=6,.gap=10,.align=CUI_ALIGN_CENTER) {
                    cui_secondary(ui,"To");
                    cui_push_id_int(ui,state->compose_epoch);
                    if (cui_input(ui,"sms-recipient",state->message_recipient,sizeof state->message_recipient,
                        .placeholder="Phone number",.width=CUI_GROW(1),.autofocus=!*state->sms_text)) {
                        state->thread_pending=false;
                        state->selected_message_name[0]=state->selected_message_address[0]=0;
                        g_clear_pointer(&state->conversation,g_variant_unref);
                    }
                    cui_pop_id(ui);
                    if (cui_icon_button(ui,CUI_ICON_PLUS_CIRCLE,.size=CUI_SIZE_LG,.tooltip="Choose recipient",.color=CUI_COLOR_ACCENT,
                        .disabled=(*state->sms_text && *state->message_recipient))) open_people(state);
                }
            }
            cui_separator(ui);
            cui_scroll(ui, .id = "message-thread", .width = CUI_FILL, .height = CUI_FILL,
                       .pad = 16, .gap = 11, .fade_edges = TRUE) {
                g_autoptr(GPtrArray) pending=g_ptr_array_new();
                UiDataRequest *active=state->active_sms;
                if (active && active->generation==state->generation &&
                    !strcmp(active->peer_address,state->selected_message_address))
                    g_ptr_array_add(pending,active);
                for (GList *it=state->sms_queue.head;it;it=it->next) {
                    UiDataRequest *queued=it->data;
                    if (!strcmp(queued->peer_address,state->selected_message_address))
                        g_ptr_array_add(pending,queued);
                }
                bool local=pending->len>0;
                bool failed_here=false;
                for (guint i=0;i<state->failed_sends->len;i++) {
                    FailedSend *f=g_ptr_array_index(state->failed_sends,i);
                    if (!strcmp(f->peer,state->selected_message_address)) failed_here=true;
                }
                if ((local || failed_here) && !state->conversation) {
                    /* The outgoing bubble below is already the first row. */
                } else if (!*state->selected_message_address) {
                    /* Leave room for the first message. */
                } else if (state->conversation == NULL) {
                    cui_row(ui, .width = CUI_FILL, .gap = 8) {
                        cui_spinner(ui, 18, .color = CUI_COLOR_ACCENT);
                        cui_text(ui, "Loading recent messages…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                    }
                } else if (g_variant_n_children(state->conversation) == 0) {
                    cui_text(ui, "No messages yet",
                             .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                } else {
                    GVariantIter thread;
                    const char *thread_body = NULL, *thread_time = NULL, *thread_status = NULL;
                    gboolean thread_sent = FALSE;
                    g_autofree char *previous_time=NULL;
                    g_variant_iter_init(&thread, state->conversation);
                    while (g_variant_iter_next(&thread, "(&s&s&sb)", &thread_body, &thread_time,
                                               &thread_status, &thread_sent)) {
                        g_autofree char *when=message_time(thread_time);
                        if (*when && g_strcmp0(previous_time,when)) {
                            cui_row(ui,.width=CUI_FILL,.justify=CUI_JUSTIFY_CENTER) {
                                cui_text(ui,when,.size=11,.color=CUI_COLOR_TEXT_SECONDARY);
                            }
                            g_free(previous_time);
                            previous_time=g_steal_pointer(&when);
                        }
                        cui_row(ui, .width = CUI_FILL,
                                .justify = thread_sent ? CUI_JUSTIFY_END : CUI_JUSTIFY_START) {
                            float width=cui_measure_text(ui,CUI_FONT_BODY,16,thread_body,-1).width+30;
                            cui_box(ui, .width = CUI_PX(width),.max_width=MAX(160.f,MIN(620.f,(cui_viewport_size(ui).x-(phone?50.f:wide_layout(ui)?592.f:360.f))*0.72f)), .pad_x = 13, .pad_y = 10, .radius = 18,
                                    .bg = thread_sent ? CUI_RGBA(0x198c41ff) : CUI_COLOR_SURFACE_MUTED) {
                                cui_text(ui, thread_body, .size = 16,
                                         .color = thread_sent ? CUI_RGBA(0xffffffff) : CUI_COLOR_FOREGROUND,
                                         .direction = CUI_DIRECTION_AUTO);
                            }
                        }
                        if (thread_sent && !strcmp(thread_status,"unconfirmed")) {
                            cui_row(ui,.width=CUI_FILL,.justify=CUI_JUSTIFY_END) {
                                cui_text(ui,"Unconfirmed · Check phone",.size=12,.color=CUI_COLOR_TEXT_SECONDARY);
                            }
                        }
                        if (thread_sent && !g_ascii_strcasecmp(thread_status,"failed"))
                            cui_text(ui,"!  Not sent",.color=CUI_RGBA(0xff453aff),.size=13);
                    }
                }
                int edit_failed=-1;
                for (guint i=0;i<state->failed_sends->len+pending->len;i++) {
                    FailedSend *f=i<state->failed_sends->len?g_ptr_array_index(state->failed_sends,i):NULL;
                    if (f && strcmp(f->peer,state->selected_message_address)) continue;
                    UiDataRequest *item=f?NULL:g_ptr_array_index(pending,i-state->failed_sends->len);
                    const char *bubble=f?f->body:item->body;
                    cui_push_id_int(ui,(int)i);
                    cui_row(ui,.width=CUI_FILL,.justify=CUI_JUSTIFY_END,.align=CUI_ALIGN_CENTER,.gap=8) {
                        float width=cui_measure_text(ui,CUI_FONT_BODY,16,bubble,-1).width+30;
                        cui_box(ui,.width=CUI_PX(width),.max_width=MAX(160.f,MIN(620.f,(cui_viewport_size(ui).x-(phone?50.f:wide_layout(ui)?592.f:360.f))*0.72f)),.pad_x=13,.pad_y=10,.radius=18,
                                .bg=f?CUI_RGBA(0x198c41ff):CUI_RGBA(0x20753aff)) {
                            cui_text(ui,bubble,.size=16,.color=CUI_RGBA(0xffffffff),.direction=CUI_DIRECTION_AUTO);
                        }
                        if (f && !f->unknown && cui_icon_button(ui,CUI_ICON_CIRCLE_ALERT,.variant=CUI_BUTTON_GHOST,
                                .tooltip="Edit message",.disabled=*state->sms_text!=0,.color=CUI_RGBA(0xff453aff)))
                            edit_failed=(int)i;
                    }
                    if (item) {
                        cui_row(ui,.width=CUI_FILL,.justify=CUI_JUSTIFY_END) {
                            cui_text(ui,item==active?"Sending…":sms_online(state)?"Queued":"Waiting for phone…",.size=11,.color=CUI_COLOR_TEXT_SECONDARY);
                        }
                    } else {
                        cui_row(ui,.width=CUI_FILL,.justify=CUI_JUSTIFY_END) {
                            cui_text(ui,f->unknown?"Unconfirmed · Check phone":"Not sent · Click ! to edit",
                                .size=12,.color=f->unknown?CUI_COLOR_TEXT_SECONDARY:CUI_RGBA(0xff453aff));
                        }
                    }
                    cui_pop_id(ui);
                }
                if (edit_failed>=0) {
                    FailedSend *f=g_ptr_array_index(state->failed_sends,(guint)edit_failed);
                    g_strlcpy(state->sms_text,f->body,sizeof state->sms_text);
                    g_ptr_array_remove_index(state->failed_sends,(guint)edit_failed);
                    state->edit_failed_sms=true;
                    state->compose_epoch++;
                }
            }
            if (state->conversation_scroll_pending) {
                cui_scroll_to(ui, "message-thread", 1000000.0f);
                state->conversation_scroll_pending = FALSE;
            }
            cui_column(ui,.width=CUI_FILL,.pad_bottom=5) {
                cui_row(ui,.width=CUI_FILL,.align=CUI_ALIGN_END,.gap=6,.radius=22,
                        .bg=CUI_COLOR_SURFACE_MUTED,.pad_left=16,.pad_right=5,.pad_y=5) {
                    cui_push_id_int(ui,state->compose_epoch);
                    if (state->edit_failed_sms) {
                        cui_input_key(ui,CUI_KEY_END,true,CUI_MOD_CTRL);
                        cui_input_key(ui,CUI_KEY_END,false,0);
                        state->edit_failed_sms=false;
                    }
                    int input=evlink_composer(ui,state->sms_text,sizeof state->sms_text,&(cui_input_opts){
                                 .placeholder="Message",.width=CUI_FILL,
                                 .autofocus=*state->selected_message_address!=0 || *state->sms_text!=0});
                    cui_pop_id(ui);
                    g_autofree char *to=sms_number(state->message_recipient);
                    bool can_send=to && !state->picking &&
                        state->sms_text[strspn(state->sms_text," \r\n\t")]!=0;
                    bool clicked=cui_canvas_ex(ui,"send-sms",CUI_PX(34),CUI_PX(34),send_arrow,
                        &can_send,sizeof can_send,&(cui_canvas_opts){.focusable=can_send}).clicked;
                    if (cui_last_hovered(ui)) cui_tooltip(ui,"Send SMS · Enter");
                    if (can_send && (clicked || (input&CUI_SUBMITTED)) && queue_sms(state))
                        cui_request_wakeup(ui,0.01f);
                }
            }
        }
    }
    }
}

static const char *stored_source_label(const char *source) {
    if (source == NULL) return "Phone";
    if (g_str_equal(source, "ios")) return "iPhone";
    if (g_str_equal(source, "android")) return "Android";
    if (g_str_equal(source, "kde")) return "Android";
    return source;
}

static void refresh_active_notifications(DashboardState *state) {
    GError *error = NULL;
    GVariant *notifications = evlink_ipc_get_active_notifications(state->connection, &error);
    if (notifications == NULL) {
        g_clear_error(&error);
        return;
    }
    g_clear_pointer(&state->active_notifications, g_variant_unref);
    state->active_notifications = notifications;
}

static void run_notification_action(DashboardState *state, const char *id, const char *action) {
    GError *error = NULL;
    if (!evlink_ipc_notification_action(state->connection, id, action, &error)) {
        g_snprintf(state->status, sizeof state->status, "Notification action failed: %.160s",
                   error != NULL ? error->message : "daemon unavailable");
        g_clear_error(&error);
        return;
    }
    g_strlcpy(state->status, "Notification action sent to phone", sizeof state->status);
    state->next_notification_poll = 0;
}

static void dismiss_notification(DashboardState *state, const char *id) {
    GError *error = NULL;
    if (!evlink_ipc_dismiss_notification(state->connection, id, &error)) {
        g_snprintf(state->status, sizeof state->status, "Could not dismiss notification: %.155s",
                   error != NULL ? error->message : "daemon unavailable");
        g_clear_error(&error);
        return;
    }
    g_strlcpy(state->status, "Notification dismissed", sizeof state->status);
    state->next_notification_poll = 0;
}

static void clear_active_notifications(DashboardState *state) {
    GError *error = NULL;
    if (!evlink_ipc_clear_notifications(state->connection, &error)) {
        g_snprintf(state->status, sizeof state->status, "Could not clear notifications: %.160s",
                   error != NULL ? error->message : "daemon unavailable");
        g_clear_error(&error);
        return;
    }
    g_strlcpy(state->status, "Active notifications cleared", sizeof state->status);
    state->next_notification_poll = 0;
}

static void load_notification_status(DashboardState *state) {
    char *status = NULL;
    char *target = NULL;
    char *source = NULL;
    gboolean enabled = FALSE;
    GError *error = NULL;
    if (!evlink_ipc_get_notification_status(state->connection, &status, &target, &source, &enabled, &error)) {
        g_snprintf(state->notification_status, sizeof state->notification_status,
                   "Notification status unavailable: %.190s",
                   error != NULL ? error->message : "daemon unavailable");
        state->notification_target[0] = '\0';
        state->notification_source[0] = '\0';
        g_clear_error(&error);
    } else {
        g_strlcpy(state->notification_status, status != NULL ? status : "", sizeof state->notification_status);
        g_strlcpy(state->notification_target, target != NULL ? target : "", sizeof state->notification_target);
        g_strlcpy(state->notification_source, source != NULL ? source : "", sizeof state->notification_source);
        state->notification_enabled_ui = enabled;
    }
    g_free(status);
    g_free(target);
    g_free(source);
}

static void draw_notification_card(cui_ctx *ui, DashboardState *state, const char *id, const char *source,
                                   const char *device_id, const char *app_identifier, const char *app_name,
                                   const char *title, const char *subtitle, const char *body,
                                   const char *positive, const char *negative, const char *received_at,
                                   bool focused) {
    const char *display_app = *app_name && g_strcmp0(app_name,app_identifier) &&
        g_ascii_strcasecmp(app_name,"Developer App") ? app_name :
        stored_source_label(source);
    g_autofree char *prefix=ev_app_prefix(device_id,app_identifier);
    g_autofree char *namefile=g_strconcat(prefix,".name",NULL);
    g_autofree char *cached=NULL;
    if (g_file_get_contents(namefile,&cached,NULL,NULL) && *cached && g_utf8_validate(cached,-1,NULL))
        display_app=cached;
    cui_texture icon=(cui_texture)g_hash_table_lookup(state->app_icons,prefix);
    if (!icon) {
        g_autofree char *file=g_strconcat(prefix,".png",NULL);
        if (g_file_test(file,G_FILE_TEST_EXISTS)) icon=cui_image_load(ui,file,NULL,NULL);
        if (icon) g_hash_table_insert(state->app_icons,g_strdup(prefix),(gpointer)icon);
    }
    cui_push_id(ui, id);
    cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 8) {
        cui_row(ui, .width = CUI_FILL, .gap = 10) {
            if (icon) cui_image(ui,icon,.width=CUI_PX(36),.height=CUI_PX(36),.radius=8);
            else cui_avatar(ui,display_app,.size=36);
            cui_column(ui, .width = CUI_FILL, .gap = 3) {
                cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_text(ui,display_app,.font=CUI_FONT_MEDIUM,.size=13,.color=CUI_COLOR_TEXT_SECONDARY);
                    if (focused) cui_badge(ui,"Opened",.tone=CUI_TONE_ACCENT);
                }
                if (*title && g_strcmp0(title,app_identifier) && g_ascii_strcasecmp(title,"Developer App") &&
                    g_ascii_strcasecmp(title,display_app))
                    cui_text(ui,title,.font=CUI_FONT_MEDIUM,.size=focused?16:15,.direction=CUI_DIRECTION_AUTO);
                if (*body != '\0')
                    cui_text(ui, body, .size = focused ? 15 : 14,
                             .color = focused ? (cui_color){0} : CUI_COLOR_TEXT_SECONDARY,
                             .direction = CUI_DIRECTION_AUTO);
                if (*subtitle && !g_str_equal(subtitle, body) && g_strcmp0(subtitle,app_identifier) &&
                    g_ascii_strcasecmp(subtitle,"Developer App"))
                    cui_text(ui, subtitle, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY,
                             .direction = CUI_DIRECTION_AUTO);
                if (*received_at != '\0')
                    cui_text(ui, received_at, .size = 10, .color = CUI_COLOR_TEXT_SECONDARY);
            }
            if (focused && cui_button(ui, "Done", .size = CUI_SIZE_SM)) state->focused_notification_id[0] = '\0';
            if (!*negative && g_ascii_strcasecmp(positive,"Dismiss") && g_ascii_strcasecmp(positive,"Close") && cui_button(ui, "Dismiss", .size = CUI_SIZE_SM)) dismiss_notification(state, id);
        }
        if (*positive != '\0' || *negative != '\0') {
            cui_row(ui, .gap = 8) {
                if (*positive != '\0' && cui_button(ui, positive, .size = CUI_SIZE_SM)) {
                    run_notification_action(state, id, "positive");
                }
                if (*negative != '\0' && cui_button(ui, negative, .size = CUI_SIZE_SM)) {
                    run_notification_action(state, id, "negative");
                }
            }
        }
    }
    cui_pop_id(ui);
}

static void notifications_section(cui_ctx *ui, DashboardState *state) {
    if (!state->notifications_loaded) {
        load_notification_status(state);
        state->notifications_loaded = true;
    }
    if (state->active_notifications == NULL) refresh_active_notifications(state);
    cui_card(ui, .width = CUI_FILL, .pad = 20, .gap = 12) {
        cui_row(ui, .width = CUI_FILL) {
            cui_column(ui, .width = CUI_FILL, .gap = 4) {
                cui_text(ui,"Show notifications",.size=17,.font=CUI_FONT_MEDIUM);
            }
            bool enabled = state->notification_enabled_ui;
            if (cui_switch(ui, "##enabled", &enabled)) {
                GError *error = NULL;
                char *message = NULL;
                if (evlink_ipc_set_notifications_enabled(state->connection, enabled, &message, &error)) {
                    g_strlcpy(state->status, message != NULL ? message : "Notification setting updated", sizeof state->status);
                } else {
                    g_snprintf(state->status, sizeof state->status, "Notification setting failed: %.170s",
                               error != NULL ? error->message : "unknown error");
                    g_clear_error(&error);
                }
                g_free(message);
                state->notifications_loaded = false;
                state->next_notification_poll = 0;
            }
        }
        if (state->notification_status[0] != '\0') {
            cui_box(ui, .width = CUI_FILL, .pad_x = 14, .pad_y = 12, .radius = 12, .bg = CUI_COLOR_SURFACE_MUTED) {
                cui_text(ui, state->notification_status, .size = 13, .direction = CUI_DIRECTION_AUTO);
            }
        }
    }
    gsize count = state->active_notifications != NULL ? g_variant_n_children(state->active_notifications) : 0;
    cui_row(ui, .width = CUI_FILL) {
        cui_column(ui, .width = CUI_FILL, .gap = 3) {
            cui_heading(ui, "Active notifications", 3);
            if (count) cui_secondary(ui, "Newest first");
        }
        if (count > 0 && cui_button(ui, "Clear all", .size = CUI_SIZE_SM)) clear_active_notifications(state);
    }
    if (count == 0) {
        cui_column(ui,.width=CUI_FILL,.align=CUI_ALIGN_CENTER,.pad_y=54,.gap=12) {
            cui_icon(ui,CUI_ICON_BELL,38,CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui,"No active notifications",.size=17,.font=CUI_FONT_MEDIUM);
        }
        return;
    }

    for (int pass = 0; pass < (*state->focused_notification_id ? 2 : 1); pass++) {
        GVariantIter iterator;
        const char *id = NULL, *source = NULL, *device_id = NULL, *remote_id = NULL;
        const char *app_identifier = NULL, *app_name = NULL, *title = NULL, *subtitle = NULL;
        const char *body = NULL, *date = NULL, *positive = NULL, *negative = NULL, *received_at = NULL;
        g_variant_iter_init(&iterator, state->active_notifications);
        while (g_variant_iter_next(&iterator, "(&s&s&s&s&s&s&s&s&s&s&s&s&s)",
                &id, &source, &device_id, &remote_id, &app_identifier, &app_name, &title, &subtitle,
                &body, &date, &positive, &negative, &received_at)) {
            (void)remote_id; (void)date;
            bool match = *state->focused_notification_id && g_str_equal(state->focused_notification_id, id);
            if (*state->focused_notification_id && ((pass == 0) != match)) continue;
            draw_notification_card(ui, state, id, source, device_id, app_identifier, app_name,
                                   title, subtitle, body, positive, negative, received_at, match);
        }
    }
}

static void device_section(cui_ctx *ui, DashboardState *state) {
    if (*state->android_serial) {
        cui_card(ui,.width=CUI_FILL,.pad=16,.gap=8) {
            cui_row(ui,.gap=12,.width=CUI_FILL) {
                device_icon(ui);
                cui_text(ui,state->android_serial,.font=CUI_FONT_MEDIUM,.size=15);
                cui_spacer(ui);
                if (g_str_equal(state->power_serial,state->android_serial) && *state->android_power)
                    cui_text(ui,state->android_power,.size=14);
                cui_badge(ui,"Android · USB / Wi-Fi",.tone=CUI_TONE_SUCCESS);
            }
        }
        if (!state->device_count) return;
    }
    if (!state->loaded || state->device_count == 0) {
        cui_card(ui, .width = CUI_FILL, .pad = 24, .gap = 12) {
            cui_row(ui, .gap = 16) {
                cui_box(ui, .width = CUI_PX(52), .height = CUI_PX(52), .radius = 16,
                        .bg = CUI_COLOR_SURFACE_MUTED, .align = CUI_ALIGN_CENTER,
                        .justify = CUI_JUSTIFY_CENTER) {
                    device_icon(ui);
                }
                cui_column(ui, .gap = 5, .width = CUI_FILL) {
                    cui_text(ui, "No phone connected yet", .font = CUI_FONT_MEDIUM, .size = 16);
                    cui_text(ui, "Turn on Bluetooth and keep your phone nearby.",
                             .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
                }
            }
            if (cui_button(ui,"Pair a phone",.variant=CUI_BUTTON_PRIMARY)) state->page=PAGE_DEVICES;
        }
        return;
    }
    GVariantIter iterator;
    const char *id = NULL;
    const char *name = NULL;
    const char *platform = NULL;
    int battery = -1;
    gboolean connected = FALSE;
    g_autoptr(GVariant) saved = g_variant_ref(state->devices);
    g_variant_iter_init(&iterator, saved);
    while (g_variant_iter_next(&iterator, "(&s&s&sib)", &id, &name, &platform, &battery, &connected)) {
        cui_push_id(ui, id);
        const char *leaf=strrchr(id,'/');
        gboolean usb=leaf && *state->battery_id && !g_ascii_strcasecmp(leaf+1,state->battery_id);
        if (!connected || battery>100) battery=-1;
        if (usb && state->capacity>=0 && state->capacity<=100) battery=state->capacity;
        char battery_label[16] = {0};
        if (battery >= 0) g_snprintf(battery_label, sizeof battery_label, "%d%%", battery);
        bool ios=g_str_equal(platform,"iphone");
        bool current=g_str_equal(state->selected_device,id);
        bool phone=phone_layout(ui);
        cui_card(ui,.width=CUI_FILL,.pad=phone?14:22,.gap=phone?12:18) {
            cui_row(ui,.width=CUI_FILL,.gap=phone?12:24) {
                cui_canvas(ui,"preview",CUI_PX(70),CUI_PX(124),phone_art,&ios,sizeof ios);
                cui_column(ui,.width=CUI_FILL,.gap=8) {
                    cui_text(ui,ios?"iPhone":g_str_equal(platform,"android")?"Android":platform,
                        .font=CUI_FONT_MEDIUM,.size=13,.color=CUI_COLOR_TEXT_SECONDARY);
                    cui_text(ui,name,.font=CUI_FONT_MEDIUM,.size=phone?18:24,.width=CUI_FILL,.nowrap=true);
                    if (phone) cui_badge(ui,connected?"Connected":"Disconnected",
                        .tone=connected?CUI_TONE_SUCCESS:CUI_TONE_NEUTRAL);
                    cui_row(ui,.gap=8) {
                        cui_icon(ui,CUI_ICON_BATTERY,19,CUI_COLOR_TEXT_SECONDARY);
                        if (battery>=0) {
                            cui_text(ui,battery_label,.font=CUI_FONT_MEDIUM,.size=15);
                            if (!phone) cui_progress(ui,(float)battery/100.f,.width=CUI_PX(108),.height=7,
                                .tone=battery<=20?CUI_TONE_WARNING:CUI_TONE_SUCCESS);
                            if (usb && *state->charge) cui_secondary(ui,state->charge);
                        } else cui_secondary(ui,"Battery unavailable");
                    }
                }
                if (!phone) cui_badge(ui,connected?"Connected":"Disconnected",
                    .tone=connected?CUI_TONE_SUCCESS:CUI_TONE_NEUTRAL);
            }
            if (current) {
                cui_row(ui,.width=CUI_FILL,.gap=10,.wrap=true) {
                    const char *labels[]={"Call","Contacts","Messages"};
                    const char *icons[]={CUI_ICON_PHONE,CUI_ICON_CIRCLE_USER,CUI_ICON_MESSAGE_SQUARE};
                    for (int i=0;i<3;i++) {
                        if (cui_button(ui,labels[i],.icon=phone?NULL:icons[i],.size=phone?CUI_SIZE_SM:CUI_SIZE_MD)) {
                            state->page=PAGE_CALLS;
                            state->tab=i;
                            if (i==1) state->search_epoch++;
                        }
                    }
                }
            }
            cui_separator(ui);
            cui_row(ui, .width=CUI_FILL,.gap = 8, .wrap = true) {
                if (g_variant_is_object_path(id)) {
                    bool bt_busy = state->connecting_device[0] != '\0';
                    bool this_busy = bt_busy && g_str_equal(state->connecting_device, id);
                    const char *bt_label = this_busy ? (state->connecting_state ? "Connecting…" : "Disconnecting…")
                                                     : (connected ? "Disconnect" : "Connect");
                    if (cui_button(ui, bt_label,
                            .variant = connected ? CUI_BUTTON_GHOST : CUI_BUTTON_PRIMARY,
                            .size = CUI_SIZE_SM, .disabled = bt_busy)) {
                        connect_bluetooth_device(state, id, !connected);
                    }
                    if (g_str_equal(state->selected_device, id)) {
                        cui_icon(ui,CUI_ICON_CHECK,16,CUI_COLOR_ACCENT);
                        cui_secondary(ui,"Active phone");
                    } else if (cui_button(ui, "Use phone", .size = CUI_SIZE_SM)) {
                        state->phone_selected_manually = true;
                        select_phone(state, id);
                        g_strlcpy(state->status, "Selected this phone for contacts and messages", sizeof state->status);
                    }
                }
                cui_spacer(ui);
                if (g_str_equal(state->confirm_remove_device, id)) {
                    if (cui_button(ui, "Cancel", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM))
                        state->confirm_remove_device[0] = '\0';
                    if (cui_button(ui, "Erase phone data", .variant = CUI_BUTTON_DANGER, .size = CUI_SIZE_SM)) {
                        GError *error = NULL;
                        gboolean removed = FALSE;
                        if (evlink_ipc_remove_device(state->connection, id, &removed, &error)) {
                            g_strlcpy(state->status, removed ? "Phone and its saved data were removed" : "Phone was already removed", sizeof state->status);
                            if (g_str_equal(id, state->selected_device)) {
                                state->phone_selected_manually = false;
                                select_phone(state, "");
                            }
                            state->confirm_remove_device[0] = '\0';
                            state->refresh_saved = true;
                        } else {
                            g_snprintf(state->status, sizeof state->status, "Could not remove phone: %.150s", error->message);
                            g_error_free(error);
                        }
                    }
                } else if (cui_button(ui, "Remove…##device", .icon = CUI_ICON_TRASH_2,
                                      .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) {
                    g_strlcpy(state->confirm_remove_device, id, sizeof state->confirm_remove_device);
                }
            }
        }
        cui_pop_id(ui);
    }
}


typedef struct { char id[64], charge[32], android[100]; int level; } Power;

static void power_worker(GTask *task,gpointer obj,gpointer data,GCancellable *cancel) {
    (void)obj; (void)data; (void)cancel;
    Power *power=g_new0(Power,1);
    power->level=-1;
    if (data && *(char *)data) {
        g_autofree char *value=ev_android_power(data);
        if (value) g_strlcpy(power->android,value,sizeof power->android);
    }
    g_autofree char *ids=NULL;
    if (g_spawn_command_line_sync("timeout 2 idevice_id -l",&ids,NULL,NULL,NULL) && ids && *ids) {
        ids[strcspn(ids,"\r\n")]=0;
        char *addr=NULL,*info=NULL;
        char *args[]={"timeout","3","ideviceinfo","-u",ids,"-k","BluetoothAddress",NULL};
        if (g_spawn_sync(NULL,args,NULL,G_SPAWN_SEARCH_PATH|G_SPAWN_STDERR_TO_DEV_NULL,NULL,NULL,&addr,NULL,NULL,NULL) && addr) {
            g_strstrip(addr);
            g_strdelimit(addr,":",'_');
            g_snprintf(power->id,sizeof power->id,"dev_%s",addr);
            args[5]="-q"; args[6]="com.apple.mobile.battery";
            if (g_spawn_sync(NULL,args,NULL,G_SPAWN_SEARCH_PATH|G_SPAWN_STDERR_TO_DEV_NULL,NULL,NULL,&info,NULL,NULL,NULL) && info) {
                char *level=strstr(info,"BatteryCurrentCapacity: ");
                if (level) sscanf(level,"BatteryCurrentCapacity: %d",&power->level);
                g_strlcpy(power->charge,strstr(info,"FullyCharged: true")?"Full":
                    strstr(info,"BatteryIsCharging: true")?"Charging":
                    strstr(info,"BatteryIsCharging: false")?"Not charging":"",sizeof power->charge);
            }
        }
        g_free(addr); g_free(info);
    }
    g_task_return_pointer(task,power,g_free);
}

static void power_ready(GObject *obj,GAsyncResult *r,gpointer data) {
    (void)obj;
    DashboardState *state=data;
    Power *power=g_task_propagate_pointer(G_TASK(r),NULL);
    state->power_busy=false;
    state->capacity=power->level;
    if (*power->id) state->next_power=g_get_monotonic_time()+5*G_USEC_PER_SEC;
    g_strlcpy(state->power_serial,g_task_get_task_data(G_TASK(r)),sizeof state->power_serial);
    g_strlcpy(state->android_power,power->android,sizeof state->android_power);
    g_strlcpy(state->battery_id,power->id,sizeof state->battery_id);
    g_strlcpy(state->charge,power->charge,sizeof state->charge);
    g_free(power);
}

static void auto_sync_phone_data(DashboardState *state, gint64 now) {
    if (!state->loaded || state->selected_device[0] == '\0') return;
    gboolean found = FALSE;
    gboolean connected = device_connected(state, state->selected_device, &found);
    if (!found) return;
    if (!connected) {
        state->selected_was_connected = false;
        return;
    }
    if (!state->selected_was_connected) {
        state->selected_was_connected = true;
        state->next_inbox_refresh = 0;
        state->next_contacts_refresh = state->contacts ? now + 900 * G_USEC_PER_SEC : 0;
    }
    if (state->data_busy || state->picking || state->sms_queue.length) return;
    if (now >= state->next_contacts_refresh) {
        state->next_contacts_refresh = now + (state->contacts != NULL ? 900 : 90) * G_USEC_PER_SEC;
        start_phone_data_request(state,UI_DATA_CONTACTS,true);
    } else if (now >= state->next_inbox_refresh) {
        state->next_inbox_refresh = now + 15 * G_USEC_PER_SEC;
        start_phone_data_request(state,UI_DATA_MESSAGES,true);
    }
}

static void navigate_back(DashboardState *s) {
    s->back_requested=false;
    if (s->picking) { s->picking=false; return; }
    if (*s->confirm_remove_device) { s->confirm_remove_device[0]=0; return; }
    if (s->page==PAGE_SCREEN && s->show_mirror_settings) {
        s->show_mirror_settings=false;
        return;
    }
    if (s->page==PAGE_CALLS && s->tab==2 &&
        (s->composing || *s->selected_message_address || *s->message_recipient)) {
        stash_draft(s);
        g_cancellable_cancel(s->detail_reads);
        s->composing=false;
        s->thread_pending=false;
        g_clear_pointer(&s->pending_views,g_hash_table_unref);
        s->selected_message[0]=s->selected_message_address[0]=s->selected_message_name[0]=0;
        s->message_recipient[0]=0;
        g_clear_pointer(&s->conversation,g_variant_unref);
        s->compose_epoch++;
        bool back_to_contacts=s->from_contact && s->depth && s->history[s->depth-1].page==PAGE_CALLS &&
            s->history[s->depth-1].tab==1;
        s->from_contact=false;
        if (!back_to_contacts) return;
    }
    if (s->page==PAGE_DEVICES && s->pairing_job_id) return;
    if (!s->depth) return;
    Location previous=s->history[--s->depth];
    s->page=previous.page;
    s->tab=previous.tab;
    if (s->page==PAGE_CALLS && s->tab==1) s->search_epoch++;
    s->status[0]=0;
}

static void remember_location(DashboardState *s,Location before) {
    if (before.page==s->page && (s->page!=PAGE_CALLS || before.tab==s->tab)) return;
    if (before.page==PAGE_DEVICES && s->page==PAGE_OVERVIEW) {
        if (s->depth && s->history[s->depth-1].page==PAGE_OVERVIEW) s->depth--;
        return;
    }
    if (s->depth==G_N_ELEMENTS(s->history)) {
        s->depth--;
        memmove(s->history,s->history+1,s->depth*sizeof(Location));
    }
    s->history[s->depth++]=before;
}

#ifdef EVLINK_TITLEBAR
void evlink_raise_window(void);
static void window_dot(cui_ctx *ui,cui_rect r,void *data) {
    int i=*(int *)data;
    cui_color colors[]={CUI_RGBA(0xff5f57ff),CUI_RGBA(0xfebc2eff),CUI_RGBA(0x28c840ff)};
    cui_draw_circle(ui,(cui_vec2){r.x+14,r.y+14},8,colors[i]);
}

static void title_strip(cui_ctx *ui) {
    const char *labels[]={"Close","Minimize","Maximize or restore"};
    cui_row(ui,.width=CUI_FILL,.height=CUI_PX(38),.pad_x=10,.gap=0,.align=CUI_ALIGN_CENTER,
            .bg=CUI_COLOR_SURFACE) {
        for (int i=0;i<3;i++) {
            cui_canvas_result result=cui_canvas_ex(ui,labels[i],CUI_PX(28),CUI_PX(28),window_dot,
                &i,sizeof i,&(cui_canvas_opts){.focusable=true});
            if (result.hovered) cui_tooltip(ui,labels[i]);
            if (!result.clicked) continue;
            if (i==0) cui_app_quit(NULL);
            else if (i==1) cui_app_minimize(NULL);
            else if (cui_app_window_state(NULL)==CUI_WINDOW_MAXIMIZED) cui_app_restore(NULL);
            else cui_app_maximize(NULL);
        }
        cui_spacer(ui);
        cui_text(ui,"EVlink",.font=CUI_FONT_MEDIUM,.size=14);
        cui_spacer(ui);
        cui_box(ui,.width=CUI_PX(84)) {}
    }
}
#endif

static void frame(cui_ctx *ui, void *user_data) {
    DashboardState *state = user_data;
    state->ui = ui;
    for (int i = 0; i < 32 && g_main_context_iteration(NULL, FALSE); i++) {}
    cui_request_wakeup(ui, state->data_busy || state->adb_busy ? 0.2f : 0.5f);

    ensure_rtl_font(ui, state);
    if (state->raise_window_pending) {
        state->raise_window_pending = false;
#ifdef EVLINK_TITLEBAR
        evlink_raise_window();
#else
        if (cui_app_window_state(NULL) == CUI_WINDOW_MINIMIZED) cui_app_restore(NULL);
#endif
    }
    cui_set_input_hook(ui,dial_input,state);
    if (state->back_requested) navigate_back(state);
    Location before={state->page,state->tab};
    gint64 now = g_get_monotonic_time();
    if (!state->loaded) {
        refresh_devices(state, FALSE);
        refresh_bluetooth(state);
    } else {
        if (state->refresh_saved || now >= state->next_auto_refresh) {
            state->refresh_saved = false;
            state->next_auto_refresh = now + 3 * G_USEC_PER_SEC;
            refresh_devices(state, TRUE);
            if (state->page==PAGE_DEVICES) refresh_bluetooth(state);
        }
        if (!state->adb_busy && now >= state->next_adb) {
            state->adb_busy = true;
            g_dbus_connection_call(state->connection, EVLINK_BUS_NAME, EVLINK_OBJECT_PATH, EVLINK_INTERFACE,
                "ListAndroidDevices", NULL, G_VARIANT_TYPE("(a(ss))"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL,
                adb_ready, state);
        }
    }
    poll_pairing(state);
    auto_select_phone(state);
    if (now >= state->next_mirror_refresh) {
        state->next_mirror_refresh = now + (3 * G_USEC_PER_SEC) / 2;
        mirror_view_load(state, "iphone", &state->ios_mirror);
        mirror_view_load(state, "android", &state->android_mirror);
    }
    if (!state->power_busy && now>=state->next_power && (*state->selected_device || *state->android_serial)) {
        state->next_power=now+15*G_USEC_PER_SEC;
        state->power_busy=true;
        GTask *power=g_task_new(NULL,NULL,power_ready,state);
        g_task_set_task_data(power,g_strdup(state->android_serial),g_free);
        g_task_run_in_thread(power,power_worker);
        g_object_unref(power);
    }
    dispatch_sms(state);
    if (!state->data_busy && state->thread_pending) {
        state->thread_pending=false;
        if (state->messages) start_thread_request(state,state->selected_message_address,false);
        else if (!state->conversation) state->conversation=g_variant_ref_sink(g_variant_new_array(G_VARIANT_TYPE("(sssb)"),NULL,0));
    }
    auto_sync_phone_data(state, now);
    index_people(state);
    if (now >= state->next_notification_poll) {
        state->next_notification_poll = now + (15 * G_USEC_PER_SEC) / 10;
        if (state->page == PAGE_NOTIFICATIONS || !state->notifications_loaded) {
            load_notification_status(state);
            state->notifications_loaded = true;
        }
        refresh_active_notifications(state);
    }
    if (now >= state->next_calls_refresh) {
        state->next_calls_refresh = now + (15 * G_USEC_PER_SEC) / 10;
        refresh_calls(state);
    }
    cui_column(ui,.width=CUI_FILL,.height=CUI_FILL,.gap=0) {
#ifdef EVLINK_TITLEBAR
    title_strip(ui);
#endif
    cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 0) {
        bool phone=phone_layout(ui);
        if (wide_layout(ui)) dock(ui,state);
        const char *titles[]={"Keypad","Contacts","Messages"};
        const char *title=state->page==PAGE_CALLS ? titles[state->tab] : page_title(state->page);
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_x = phone?12:wide_layout(ui)?30:18, .pad_top = phone?10:24,
                   .pad_bottom = phone?6:14, .gap = phone?7:12) {
            cui_row(ui, .width = CUI_FILL) {
                if (phone && ((state->page==PAGE_CALLS && state->tab==2 && thread_open(state)) ||
                    state->page==PAGE_DEVICES) && cui_icon_button(ui,CUI_ICON_CHEVRON_LEFT,
                    .color=CUI_COLOR_ACCENT,.tooltip="Back")) state->back_requested=true;
                cui_column(ui, .gap = 3, .width = CUI_FILL) {
                    cui_text(ui,title,.font=phone?CUI_FONT_MEDIUM:CUI_FONT_DISPLAY,.size=phone?21:32);
                    if (*state->status) cui_text(ui, state->status, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                }
                if (state->page==PAGE_CALLS && state->tab==2 && *state->selected_device) message_actions(ui,state);
                if (state->page==PAGE_OVERVIEW && (state->device_count || *state->android_serial) &&
                    (phone?cui_icon_button(ui,CUI_ICON_PLUS,.tooltip="Add device",.color=CUI_COLOR_ACCENT):cui_button(ui,"Add device",.icon=CUI_ICON_PLUS,.variant=CUI_BUTTON_PRIMARY))) {
                    refresh_bluetooth(state);
                    state->page=PAGE_DEVICES;
                }
                char bt_path[128];
                gboolean bt_on = FALSE;
                if (first_bluetooth_adapter(state, bt_path, sizeof bt_path, &bt_on) &&
                    cui_icon_button(ui, CUI_ICON_RADIO,
                                    .color = bt_on ? CUI_COLOR_SUCCESS : CUI_COLOR_TEXT_SECONDARY,
                                    .tooltip = bt_on ? "Turn off Bluetooth" : "Turn on Bluetooth")) {
                    toggle_bluetooth_power(state, bt_path, !bt_on);
                }
                if (cui_icon_button(ui, state->dark ? CUI_ICON_SUN : CUI_ICON_MOON,
                                    .tooltip = state->dark ? "Use light theme" : "Use dark theme")) {
                    state->dark = !state->dark;
                    cui_set_theme(ui, state->dark ? CUI_THEME_DARK : CUI_THEME_LIGHT);
                }
            }
            const char *bar_call_path = NULL, *bar_call_number = NULL;
            const char *bar_call_name = NULL, *bar_call_state = NULL;
            if (state->calls != NULL) {
                GVariantIter call_bar_iterator;
                const char *candidate_path = NULL, *candidate_number = NULL;
                const char *candidate_name = NULL, *candidate_state = NULL;
                gint best_priority = 99;
                g_variant_iter_init(&call_bar_iterator, state->calls);
                while (g_variant_iter_next(&call_bar_iterator, "(&s&s&s&s)", &candidate_path,
                        &candidate_number, &candidate_name, &candidate_state)) {
                    gint priority = 50;
                    if (call_is_incoming(candidate_state)) priority = 0;
                    else if (g_str_equal(candidate_state, "active")) priority = 1;
                    else if (g_str_equal(candidate_state, "held")) priority = 2;
                    else if (g_str_equal(candidate_state, "dialing") ||
                             g_str_equal(candidate_state, "alerting")) priority = 3;
                    if (priority < best_priority) {
                        best_priority = priority;
                        bar_call_path = candidate_path;
                        bar_call_number = candidate_number;
                        bar_call_name = candidate_name;
                        bar_call_state = candidate_state;
                    }
                }
            }
            if (bar_call_path != NULL) {
                char caller[160];
                format_call_caller(caller, sizeof caller, bar_call_name, bar_call_number);
                gboolean incoming = call_is_incoming(bar_call_state);
                cui_card(ui, .width = CUI_FILL, .pad = 14, .gap = 8) {
                    cui_row(ui, .width = CUI_FILL, .gap = 10,.wrap=phone) {
                        cui_column(ui, .width = CUI_FILL, .gap = 2) {
                            cui_text(ui, incoming ? "Incoming call" : friendly_call_state(bar_call_state),
                                     .font = CUI_FONT_MEDIUM, .size = 14);
                            cui_text(ui, caller, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                        }
                        if (incoming && cui_button(ui, "Answer", .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM)) {
                            perform_call_action(state, "Answer", bar_call_path, "Call answered");
                        }
                        if (incoming && cui_button(ui, "Decline", .variant = CUI_BUTTON_DANGER, .size = CUI_SIZE_SM)) {
                            perform_call_action(state, "Hangup", bar_call_path, "Incoming call declined");
                        } else if (!incoming && call_has_hangup(bar_call_state) &&
                                   cui_button(ui, "Hang up", .variant = CUI_BUTTON_DANGER, .size = CUI_SIZE_SM)) {
                            perform_call_action(state, "Hangup", bar_call_path, "Call ended");
                        }
                    }
                }
            }
            if (state->page==PAGE_CALLS && state->tab==2) messages_section(ui,state);
            else if (state->page==PAGE_CALLS && state->tab==1) {
                cui_column(ui,.width=CUI_FILL,.height=CUI_FILL,.gap=8) {
                    contacts_section(ui,state);
                }
            }
            else cui_scroll(ui, .id = title, .gap = 10) {
                if (state->page == PAGE_OVERVIEW) {
                    char bt_path[128];
                    gboolean bt_on = FALSE;
                    if (first_bluetooth_adapter(state, bt_path, sizeof bt_path, &bt_on) && !bt_on) {
                        cui_card(ui, .width = CUI_FILL, .pad = 16, .gap = 10) {
                            cui_row(ui, .width = CUI_FILL, .gap = 10, .align = CUI_ALIGN_CENTER) {
                                cui_icon(ui, CUI_ICON_RADIO, 20, CUI_COLOR_TEXT_SECONDARY);
                                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                                    cui_text(ui, "Bluetooth is off", .font = CUI_FONT_MEDIUM, .size = 14);
                                    cui_text(ui, "Turn on Bluetooth to connect your phone.",
                                             .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                                }
                                if (cui_button(ui, "Turn on", .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM)) {
                                    toggle_bluetooth_power(state, bt_path, TRUE);
                                }
                            }
                        }
                    }
                    device_section(ui, state);
                } else if (state->page == PAGE_DEVICES) {
                    bluetooth_section(ui, state);
                } else if (state->page == PAGE_SCREEN) {
                    screen_section(ui, state);
                } else if (state->page == PAGE_CALLS) {
                    calls_section(ui,state);
                } else if (state->page == PAGE_NOTIFICATIONS) {
                    notifications_section(ui, state);
                } else {
                    cui_card(ui, .width = CUI_FILL, .pad = 24, .gap = 10) {
                        cui_text(ui, page_title(state->page), .font = CUI_FONT_MEDIUM, .size = 16);
                        cui_text(ui, "This section will become available as phone backends are implemented.",
                                 .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
                    }
                }
            }
            if (!wide_layout(ui) && !(phone && state->page==PAGE_CALLS && state->tab==2 && thread_open(state))) dock(ui,state);
        }
    }
    }
    people_picker(ui,state);
    remember_location(state,before);
}

static void app_method_call(GDBusConnection *bus, const char *sender, const char *path,
                            const char *iface, const char *method, GVariant *params,
                            GDBusMethodInvocation *invocation, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)iface; (void)params;
    DashboardState *state = data;
    if (g_str_equal(method, "Raise")) {
        state->raise_window_pending = true;
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                                          "Unknown method: %s", method);
}

static const char app_introspection_xml[] =
    "<node><interface name='org.evlink.App'><method name='Raise'/></interface></node>";
static const GDBusInterfaceVTable app_vtable = { .method_call = app_method_call };

int evlink_ui_run(GDBusConnection *connection) {
    DashboardState state = { .connection = connection, .dark = true,
        .android_max_size = 1280, .android_bitrate = 8, .android_fps = 60, .android_audio = true };
    state.drafts=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    state.failed_sends=g_ptr_array_new_with_free_func(g_free);
    state.viewed=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    state.contact_names=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    state.people=g_ptr_array_new_with_free_func(person_free);
    state.app_icons=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,NULL);
    state.connect_cancel = g_cancellable_new();
    g_autoptr(GDBusNodeInfo) app_node = g_dbus_node_info_new_for_xml(app_introspection_xml, NULL);
    guint app_object_id = app_node ? g_dbus_connection_register_object(
        connection, "/org/evlink/App", app_node->interfaces[0], &app_vtable, &state, NULL, NULL) : 0;
    guint subscription = g_dbus_connection_signal_subscribe(connection, EVLINK_BUS_NAME, EVLINK_INTERFACE,
        NULL, EVLINK_OBJECT_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE, changed, &state, NULL);
    /* Subscribe and export /org/evlink/App before claiming the name. Only the owner opens a window. */
    g_autoptr(GVariant) claim = g_dbus_connection_call_sync(connection, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", "org.evlink.App", 4U), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
    guint ownership = 0;
    if (claim) g_variant_get(claim, "(u)", &ownership);
    int result = 0;
    g_autoptr(GVariant) pending = NULL;
    if (ownership == 3) {
        g_autoptr(GVariant) raised = g_dbus_connection_call_sync(connection, "org.evlink.App",
            "/org/evlink/App", "org.evlink.App", "Raise", NULL, G_VARIANT_TYPE("()"),
            G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);
        (void)raised;
        goto cleanup;
    }
    pending = g_dbus_connection_call_sync(connection, EVLINK_BUS_NAME,
        EVLINK_OBJECT_PATH, EVLINK_INTERFACE, "GetPendingOpen", NULL, G_VARIANT_TYPE("(ssss)"),
        G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);
    if (pending != NULL) {
        const char *kind = NULL, *device_id = NULL, *target_id = NULL, *notification_id = NULL;
        g_variant_get(pending, "(&s&s&s&s)", &kind, &device_id, &target_id, &notification_id);
        if (*kind != '\0') apply_open_target(&state, kind, device_id, target_id, notification_id);
    }
    result = cui_app_run(&(cui_app_desc){
        .title = "EVlink",
        .app_id = "org.evlink.EVlink",
        .width = 1100,
        .height = 760,
        .min_width = 360,
        .min_height = 520,
        .theme = CUI_THEME_DARK,
        .accent = CUI_ACCENT_BLUE
    }, frame, &state);
cleanup:
    if (app_object_id != 0) g_dbus_connection_unregister_object(connection, app_object_id);
    g_dbus_connection_signal_unsubscribe(connection, subscription);
    g_cancellable_cancel(state.connect_cancel);
    while (state.adb_busy || state.power_busy || state.connecting_device[0])
        g_main_context_iteration(NULL, TRUE);
    g_clear_object(&state.connect_cancel);
    g_clear_pointer(&state.adb_devices, g_variant_unref);
    g_clear_error(&state.adb_error);
    g_clear_pointer(&state.devices, g_variant_unref);
    g_clear_pointer(&state.adapters, g_variant_unref);
    g_clear_pointer(&state.nearby, g_variant_unref);
    g_clear_pointer(&state.calls, g_variant_unref);
    g_cancellable_cancel(state.detail_reads);
    g_clear_object(&state.detail_reads);
    while (state.data_busy || state.preview_tasks || state.sms_queue.length) {
        dispatch_sms(&state);
        if (!state.data_busy && state.sms_queue.length)
            g_queue_clear_full(&state.sms_queue,ui_data_request_free);
        if (state.data_busy || state.preview_tasks) g_main_context_iteration(NULL,TRUE);
    }
    g_clear_pointer(&state.drafts,g_hash_table_unref);
    g_clear_pointer(&state.conversation,g_variant_unref);
    g_clear_pointer(&state.failed_sends,g_ptr_array_unref);
    g_clear_pointer(&state.contact_names,g_hash_table_unref);
    g_clear_pointer(&state.people,g_ptr_array_unref);
    g_clear_pointer(&state.indexed_contacts,g_variant_unref);
    g_clear_pointer(&state.contacts, g_variant_unref);
    g_clear_pointer(&state.viewed,g_hash_table_unref);
    g_clear_pointer(&state.pending_views,g_hash_table_unref);
    g_clear_pointer(&state.messages, g_variant_unref);
    g_clear_pointer(&state.active_notifications, g_variant_unref);
    g_hash_table_unref(state.app_icons);
    return result;
}
