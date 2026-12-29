#include <stdio.h>
#include "evlink/android.h"

#include <string.h>

static char *find_adb(void) {
    char *program = g_find_program_in_path("adb");
    if (program != NULL) return program;
    const char *roots[] = { g_getenv("ANDROID_HOME"), g_getenv("ANDROID_SDK_ROOT"), NULL };
    for (size_t index = 0; index < G_N_ELEMENTS(roots); index++) {
        if (roots[index] == NULL || roots[index][0] == '\0') continue;
        char *candidate = g_build_filename(roots[index], "platform-tools", "adb", NULL);
        if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE)) return candidate;
        g_free(candidate);
    }
    char *candidate = g_build_filename(g_get_home_dir(), "Android", "Sdk", "platform-tools", "adb", NULL);
    if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE)) return candidate;
    g_free(candidate);
    return NULL;
}

static void add_line_device(GVariantBuilder *builder, const char *line) {
    char **tokens = g_strsplit_set(line, " \t", -1);
    const char *serial = NULL;
    const char *state = NULL;
    for (size_t index = 0; tokens[index] != NULL; index++) {
        if (tokens[index][0] == '\0') continue;
        if (serial == NULL) serial = tokens[index];
        else {
            state = tokens[index];
            break;
        }
    }
    if (serial != NULL && state != NULL && !g_str_equal(serial, "List"))
        g_variant_builder_add(builder, "(ss)", serial, state);
    g_strfreev(tokens);
}

GVariant *ev_android_parse_adb_devices(const char *output) {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ss)"));
    char **lines = g_strsplit(output != NULL ? output : "", "\n", -1);
    for (size_t index = 0; lines[index] != NULL; index++) {
        if (lines[index][0] != '\0') add_line_device(&builder, lines[index]);
    }
    g_strfreev(lines);
    return g_variant_builder_end(&builder);
}

typedef struct {
    GMainLoop *loop;
    GSubprocess *process;
    GCancellable *cancel;
    char *output;
    GError *error;
} AdbRead;

static gboolean adb_expired(gpointer data) {
    AdbRead *read = data;
    g_cancellable_cancel(read->cancel);
    g_subprocess_force_exit(read->process);
    return G_SOURCE_REMOVE;
}

static void adb_done(GObject *source, GAsyncResult *result, gpointer data) {
    AdbRead *read = data;
    g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &read->output, NULL, &read->error);
    g_main_loop_quit(read->loop);
}

/* Runs adb with a timeout. Returns stdout, or NULL with error set. */
static char *adb_run(const char *const *arguments, guint timeout_ms, const char *failure_message,
                     GError **error) {
    char *adb = find_adb();
    if (adb == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                            "ADB was not found. Install Android platform-tools or set ANDROID_HOME.");
        return NULL;
    }
    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, adb);
    for (size_t index = 0; arguments[index] != NULL; index++)
        g_ptr_array_add(argv, (gpointer)arguments[index]);
    g_ptr_array_add(argv, NULL);
    GSubprocess *process = g_subprocess_newv((const char *const *)argv->pdata,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, error);
    g_ptr_array_free(argv, TRUE);
    g_free(adb);
    if (process == NULL) return NULL;
    g_autoptr(GMainContext) context = g_main_context_new();
    g_autoptr(GMainLoop) loop = g_main_loop_new(context, FALSE);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    AdbRead read = { .loop = loop, .process = process, .cancel = cancel };
    g_main_context_push_thread_default(context);
    GSource *timer = g_timeout_source_new(timeout_ms);
    g_source_set_callback(timer, adb_expired, &read, NULL);
    g_source_attach(timer, context);
    g_subprocess_communicate_utf8_async(process, NULL, cancel, adb_done, &read);
    g_main_loop_run(loop);
    g_source_destroy(timer);
    g_source_unref(timer);
    g_main_context_pop_thread_default(context);
    char *output = NULL;
    if (g_cancellable_is_cancelled(cancel)) {
        g_clear_error(&read.error);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "ADB timed out");
    } else if (read.error != NULL) {
        g_propagate_error(error, read.error);
    } else if (!g_subprocess_get_successful(process)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, failure_message);
    } else {
        output = g_steal_pointer(&read.output);
    }
    g_free(read.output);
    g_object_unref(process);
    return output;
}

GVariant *ev_android_list_adb_devices(GError **error) {
    static const char *const arguments[] = { "devices", "-l", NULL };
    char *output = adb_run(arguments, 5000, "ADB listing failed", error);
    if (output == NULL) return NULL;
    GVariant *devices = ev_android_parse_adb_devices(output);
    g_free(output);
    return devices;
}

static void free_notification(gpointer data) {
    ev_android_notification_free(data);
}

void ev_android_notification_free(EvAndroidNotification *notification) {
    if (notification == NULL) return;
    g_free(notification->key);
    g_free(notification->package);
    g_free(notification->app_name);
    g_free(notification->title);
    g_free(notification->subtitle);
    g_free(notification->text);
    g_free(notification->positive_label);
    g_free(notification->negative_label);
    g_free(notification);
}

static const char *friendly_app_name(const char *package) {
    static const struct {
        const char *package;
        const char *name;
    } names[] = {
        { "com.android.shell", "Android" },
        { "com.android.systemui", "System" },
        { "com.android.settings", "Settings" },
        { "com.android.messaging", "Messages" },
        { "com.android.dialer", "Phone" },
        { "com.google.android.apps.messaging", "Messages" },
        { "com.google.android.dialer", "Phone" },
        { "com.google.android.gm", "Gmail" },
        { "com.google.android.googlequicksearchbox", "Google" },
        { "com.google.android.youtube", "YouTube" },
        { "com.google.android.apps.youtube.music", "YouTube Music" },
        { "com.google.android.apps.maps", "Maps" },
        { "com.google.android.apps.photos", "Photos" },
        { "com.google.android.apps.docs", "Drive" },
        { "com.google.android.apps.tachyon", "Google Meet" },
        { "com.google.android.calendar", "Calendar" },
        { "com.google.android.apps.walletnfcrel", "Wallet" },
        { "com.android.chrome", "Chrome" },
        { "com.whatsapp", "WhatsApp" },
        { "com.whatsapp.w4b", "WhatsApp Business" },
        { "org.telegram.messenger", "Telegram" },
        { "org.thoughtcrime.securesms", "Signal" },
        { "com.instagram.android", "Instagram" },
        { "com.facebook.katana", "Facebook" },
        { "com.facebook.orca", "Messenger" },
        { "com.spotify.music", "Spotify" },
        { "com.discord", "Discord" },
        { "com.Slack", "Slack" },
        { "com.microsoft.teams", "Microsoft Teams" },
        { "com.netflix.mediaclient", "Netflix" },
        { "com.google.android.apps.nexuslauncher", "Pixel" }
    };
    for (size_t index = 0; index < G_N_ELEMENTS(names); index++) {
        if (g_str_equal(package, names[index].package)) return names[index].name;
    }
    return "Android";
}

static char *unescape_dump_text(const char *start, gsize length) {
    GString *result = g_string_sized_new(length);
    for (gsize index = 0; index < length; index++) {
        char character = start[index];
        if (character != '\\' || index + 1 >= length) {
            g_string_append_c(result, character);
            continue;
        }
        char next = start[index + 1];
        switch (next) {
            case 'n': g_string_append_c(result, '\n'); index++; break;
            case 'r': g_string_append_c(result, '\r'); index++; break;
            case 't': g_string_append_c(result, '\t'); index++; break;
            case '\\': g_string_append_c(result, '\\'); index++; break;
            case '"': g_string_append_c(result, '"'); index++; break;
            default: g_string_append_c(result, character); break;
        }
    }
    return g_string_free(result, FALSE);
}

/* Parses the value part of lines such as `android.title=String (Hello)`. */
static char *parse_dump_string(const char *value) {
    while (*value == ' ' || *value == '\t') value++;
    if (*value == '\0' || g_str_has_prefix(value, "null")) return NULL;
    const char *open = strchr(value, '(');
    if (open == NULL) return unescape_dump_text(value, strlen(value));
    const char *end = value + strlen(value);
    while (end > open && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
    if (end <= open || end[-1] != ')') {
        /* Multi-line or truncated dump value: take what remains inside the parenthesis. */
        end = open + strlen(open);
        while (end > open && end[-1] != ')') end--;
        if (end <= open) {
            const char *rest = open + 1;
            return unescape_dump_text(rest, strlen(rest));
        }
    }
    return unescape_dump_text(open + 1, (gsize)((end - 1) - (open + 1)));
}

static const char *line_value(const char *line, const char *prefix) {
    gsize length = strlen(prefix);
    if (!g_str_has_prefix(line, prefix)) return NULL;
    return line + length;
}

static void set_owned_string(char **target, char *value) {
    if (value == NULL || *value == '\0') {
        g_free(value);
        return;
    }
    g_free(*target);
    *target = value;
}

static char *parse_action_label(const char *line) {
    const char *quote = strchr(line, '"');
    if (quote == NULL) return NULL;
    const char *end = strchr(quote + 1, '"');
    if (end == NULL) return NULL;
    return unescape_dump_text(quote + 1, (gsize)(end - quote - 1));
}

static void finish_record(GPtrArray *result, GHashTable *seen, EvAndroidNotification *record,
                          gboolean skip) {
    if (record == NULL) return;
    if (skip || record->key == NULL || *record->key == '\0' ||
        ((record->title == NULL || *record->title == '\0') &&
         (record->text == NULL || *record->text == '\0'))) {
        ev_android_notification_free(record);
        return;
    }
    if (record->package != NULL) record->app_name = g_strdup(friendly_app_name(record->package));
    gpointer existing = g_hash_table_lookup(seen, record->key);
    if (existing != NULL) {
        guint index = GPOINTER_TO_UINT(existing) - 1U;
        ev_android_notification_free(g_ptr_array_index(result, index));
        g_ptr_array_index(result, index) = record;
        return;
    }
    guint index = result->len;
    g_ptr_array_add(result, record);
    g_hash_table_insert(seen, g_strdup(record->key), GUINT_TO_POINTER(index + 1U));
}

GPtrArray *ev_android_parse_notifications(const char *output) {
    GPtrArray *result = g_ptr_array_new_with_free_func(free_notification);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    char **lines = g_strsplit(output != NULL ? output : "", "\n", -1);
    EvAndroidNotification *record = NULL;
    gboolean skip = FALSE;
    gboolean in_actions = FALSE;
    guint action_count = 0;
    for (size_t index = 0; lines[index] != NULL; index++) {
        char *line = g_strstrip(lines[index]);
        if (g_str_has_prefix(line, "NotificationRecord(")) {
            finish_record(result, seen, record, skip);
            record = g_new0(EvAndroidNotification, 1);
            skip = FALSE;
            in_actions = FALSE;
            action_count = 0;
            const char *package = strstr(line, "pkg=");
            if (package != NULL) {
                package += strlen("pkg=");
                const char *end = package + strcspn(package, " \t");
                if (end > package) record->package = g_strndup(package, (gsize)(end - package));
                if (g_str_equal(record->package, "android") ||
                    g_str_equal(record->package, "com.android.systemui"))
                    skip = TRUE;
            }
            const char *key = strstr(line, " key=");
            if (key != NULL) {
                key += strlen(" key=");
                const char *end = strstr(key, ": Notification(");
                if (end != NULL && end > key)
                    record->key = g_strndup(key, (gsize)(end - key));
            }
            continue;
        }
        if (record == NULL) continue;
        if (in_actions) {
            char *label = parse_action_label(line);
            if (label != NULL) {
                if (action_count == 0) set_owned_string(&record->positive_label, label);
                else if (action_count == 1) set_owned_string(&record->negative_label, label);
                else g_free(label);
                action_count++;
            }
            if (strchr(line, '}') != NULL) in_actions = FALSE;
            continue;
        }
        const char *value = NULL;
        if ((value = line_value(line, "key=")) != NULL) {
            char *key = g_strdup(value);
            g_strstrip(key);
            if (*key != '\0') {
                set_owned_string(&record->key, key);
            } else {
                g_free(key);
            }
        } else if ((value = line_value(line, "flags=")) != NULL) {
            char *end = NULL;
            guint64 flags = g_ascii_strtoull(value, &end, 0);
            if (end != value && (flags & 0x2U) != 0) record->ongoing = TRUE;
            if (strstr(value, "GROUP_SUMMARY") != NULL) skip = TRUE;
        } else if (g_str_equal(line, "actions={") || g_str_has_prefix(line, "actions={")) {
            in_actions = TRUE;
            if (strchr(line + strlen("actions={"), '}') != NULL) in_actions = FALSE;
        } else if ((value = line_value(line, "android.title=")) != NULL) {
            set_owned_string(&record->title, parse_dump_string(value));
        } else if ((value = line_value(line, "android.title.big=")) != NULL) {
            char *title = parse_dump_string(value);
            if (title != NULL && *title != '\0') set_owned_string(&record->title, title);
            else g_free(title);
        } else if ((value = line_value(line, "android.text=")) != NULL) {
            set_owned_string(&record->text, parse_dump_string(value));
        } else if ((value = line_value(line, "android.bigText=")) != NULL) {
            char *text = parse_dump_string(value);
            if (text != NULL && *text != '\0') set_owned_string(&record->text, text);
            else g_free(text);
        } else if ((value = line_value(line, "android.subText=")) != NULL) {
            set_owned_string(&record->subtitle, parse_dump_string(value));
        } else if ((value = line_value(line, "android.summaryText=")) != NULL) {
            char *subtitle = parse_dump_string(value);
            if (subtitle != NULL && *subtitle != '\0') set_owned_string(&record->subtitle, subtitle);
            else g_free(subtitle);
        }
    }
    finish_record(result, seen, record, skip);
    g_hash_table_unref(seen);
    g_strfreev(lines);
    return result;
}

GPtrArray *ev_android_list_notifications(const char *serial, GError **error) {
    if (serial == NULL || *serial == '\0') {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "An Android ADB serial is required");
        return NULL;
    }
    for (const char *cursor = serial; *cursor != '\0'; cursor++) {
        if (*cursor <= 0x20 || *cursor == 0x7f) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                                "The Android ADB serial contains invalid characters");
            return NULL;
        }
    }
    const char *arguments[] = { "-s", serial, "shell", "dumpsys", "notification", "--noredact", NULL };
    char *output = adb_run(arguments, 6000, "ADB notification query failed", error);
    if (output == NULL) return NULL;
    GPtrArray *notifications = ev_android_parse_notifications(output);
    g_free(output);
    return notifications;
}

char *ev_android_reply(const char *serial,const char *key,const char *stamp,const char *body,GError **error) {
    g_autofree char *encoded=g_base64_encode((const guchar *)key,strlen(key));
    g_autofree char *message=body?g_base64_encode((const guchar *)body,strlen(body)):NULL;
    const char *args[]={"-s",serial,"shell","am","broadcast","--user","current","--include-stopped-packages",
        "-n","org.evlink.reply/.Replies\\$Bridge","--es","key",encoded,
        body?"--es":NULL,"stamp",stamp,"--es","body",message,NULL};
    g_autofree char *out=adb_run(args,5000,"Reply bridge unavailable",error);
    if (!out) return NULL;
    if (body && strstr(out,"Broadcast completed: result=202")) return g_strdup("sent");
    const char *prefix="Broadcast completed: result=201, data=\"";
    char *start=strstr(out,prefix);
    if (!body && start) {
        start+=strlen(prefix);
        gsize n=strspn(start,"0123456789");
        if (n && n<=20 && start[n]=='"') return g_strndup(start,n);
    }
    g_set_error_literal(error,G_IO_ERROR,G_IO_ERROR_FAILED,"Reply unavailable or notification changed");
    return NULL;
}

char *ev_android_power(const char *serial) {
    const char *args[]={"-s",serial,"shell","dumpsys","battery",NULL};
    g_autofree char *data=adb_run(args,3500,"Battery unavailable",NULL);
    if (!data) return NULL;
    int level=-1,scale=0,status=0;
    g_auto(GStrv) lines=g_strsplit(data,"\n",-1);
    for (int i=0;lines[i];i++) {
        char *line=g_strstrip(lines[i]);
        sscanf(line,"level: %d",&level);
        sscanf(line,"scale: %d",&scale);
        sscanf(line,"status: %d",&status);
    }
    if (level<0 || scale<=0 || level>scale) return NULL;
    return g_strdup_printf("%.0f%%%s",100.0*level/scale,status==2?"  ·  Charging":
        status==5?"  ·  Full":status==3 || status==4?"  ·  Not charging":"");
}
