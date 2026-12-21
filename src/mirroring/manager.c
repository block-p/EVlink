#include "evlink/mirroring.h"
#include <sys/random.h>
#include <errno.h>
#include <string.h>

typedef struct {
    EvMirror *mirror;
    EvMirrorSlot *slot;
    GSubprocess *process;
    char *log_path;
} MonitorData;

static char *read_log_tail(const char *path) {
    if (path == NULL) return NULL;
    char *contents = NULL;
    gsize length = 0;
    if (!g_file_get_contents(path, &contents, &length, NULL)) return NULL;
    gsize start = length > 360 ? length - 360 : 0;
    char *tail = g_strdup(contents + start);
    g_free(contents);
    for (char *cursor = tail; *cursor != '\0'; cursor++)
        if (*cursor == '\n' || *cursor == '\r' || *cursor == '\t') *cursor = ' ';
    g_strstrip(tail);
    return tail;
}

static EvMirrorSlot *mirror_slot(EvMirror *mirror, const char *platform) {
    if (platform == NULL) return NULL;
    if (g_str_equal(platform, "iphone")) return &mirror->ios;
    if (g_str_equal(platform, "android")) return &mirror->android;
    return NULL;
}

static gpointer monitor_process(gpointer data) {
    MonitorData *monitor = data;
    GError *error = NULL;
    gboolean successful = g_subprocess_wait_check(monitor->process, NULL, &error);
    g_mutex_lock(&monitor->mirror->lock);
    if (monitor->slot->process == monitor->process) {
        monitor->slot->running = FALSE;
        g_clear_pointer(&monitor->slot->pin, g_free);
        g_free(monitor->slot->message);
        if (successful) {
            monitor->slot->message = g_strdup("");
        } else {
            char *tail = read_log_tail(monitor->log_path);
            const char *reason = error != NULL ? error->message : "Mirroring process ended";
            monitor->slot->message = tail != NULL && *tail != '\0'
                ? g_strdup_printf("%s: %.320s", reason, tail) : g_strdup(reason);
            g_free(tail);
        }
    }
    g_mutex_unlock(&monitor->mirror->lock);
    g_clear_error(&error);
    g_object_unref(monitor->process);
    g_free(monitor->log_path);
    g_free(monitor);
    return NULL;
}

void ev_mirror_init(EvMirror *mirror) {
    g_return_if_fail(mirror != NULL);
    g_mutex_init(&mirror->lock);
    mirror->lock_initialized = TRUE;
    mirror->ios.message = g_strdup("");
    mirror->android.message = g_strdup("");
}

static void reap_finished_thread(EvMirror *mirror, EvMirrorSlot *slot) {
    GThread *thread = NULL;
    g_mutex_lock(&mirror->lock);
    if (!slot->running && slot->monitor_thread != NULL) {
        thread = slot->monitor_thread;
        slot->monitor_thread = NULL;
        g_clear_object(&slot->process);
    }
    g_mutex_unlock(&mirror->lock);
    if (thread != NULL) g_thread_join(thread);
}

static char *find_mirror_binary(const char *name) {
    char *found = g_find_program_in_path(name);
    if (found != NULL) return found;
    const char *const directories[] = {"/usr/local/bin", "/usr/bin", "/bin"};
    for (size_t index = 0; index < G_N_ELEMENTS(directories); index++) {
        char *candidate = g_build_filename(directories[index], name, NULL);
        if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE)) return candidate;
        g_free(candidate);
    }
    char *local = g_build_filename(g_get_home_dir(), ".local", "bin", name, NULL);
    if (g_file_test(local, G_FILE_TEST_IS_EXECUTABLE)) return local;
    g_free(local);
    return NULL;
}

static void append_path_directory(GString *path, const char *directory) {
    if (directory == NULL || *directory == '\0') return;
    if (path->len > 0) g_string_append_c(path, ':');
    g_string_append(path, directory);
}

static char *mirror_child_path(void) {
    GString *path = g_string_new(g_getenv("PATH") != NULL ? g_getenv("PATH") : "");
    char *local_bin = g_build_filename(g_get_home_dir(), ".local", "bin", NULL);
    append_path_directory(path, local_bin);
    g_free(local_bin);
    const char *const environment_roots[] = { "ANDROID_HOME", "ANDROID_SDK_ROOT" };
    for (size_t index = 0; index < G_N_ELEMENTS(environment_roots); index++) {
        const char *root = g_getenv(environment_roots[index]);
        if (root == NULL || *root == '\0') continue;
        char *tools = g_build_filename(root, "platform-tools", NULL);
        append_path_directory(path, tools);
        g_free(tools);
    }
    char *sdk_tools = g_build_filename(g_get_home_dir(), "Android", "Sdk", "platform-tools", NULL);
    append_path_directory(path, sdk_tools);
    g_free(sdk_tools);
    return g_string_free(path, FALSE);
}

static char *find_scrcpy_server(void) {
    const char *configured = g_getenv("SCRCPY_SERVER_PATH");
    if (configured != NULL && *configured != '\0' && g_file_test(configured, G_FILE_TEST_IS_REGULAR))
        return g_strdup(configured);
    const char *const roots[] = {NULL, "/usr/local", "/usr"};
    for (size_t index = 0; index < G_N_ELEMENTS(roots); index++) {
        char *candidate = NULL;
        if (roots[index] == NULL)
            candidate = g_build_filename(g_get_user_data_dir(), "scrcpy", "scrcpy-server", NULL);
        else
            candidate = g_build_filename(roots[index], "share", "scrcpy", "scrcpy-server", NULL);
        if (g_file_test(candidate, G_FILE_TEST_IS_REGULAR)) return candidate;
        g_free(candidate);
    }
    return NULL;
}

static gboolean mirror_start(EvMirror *mirror, const char *platform, const char *device_id,
                             gboolean hls, const EvAndroidMirrorOptions *android_options, GError **error) {
    g_return_val_if_fail(mirror != NULL && mirror->lock_initialized, FALSE);
    if (platform == NULL || (!g_str_equal(platform, "iphone") && !g_str_equal(platform, "android"))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Platform must be iphone or android");
        return FALSE;
    }
    if (g_str_equal(platform, "android") && (!device_id || !*device_id)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Select a device first");
        return FALSE;
    }
    EvMirrorSlot *slot = mirror_slot(mirror, platform);
    reap_finished_thread(mirror, slot);
    g_mutex_lock(&mirror->lock);
    gboolean already_running = slot->running;
    g_mutex_unlock(&mirror->lock);
    if (already_running) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "A mirroring session is already running");
        return FALSE;
    }
    char *binary = find_mirror_binary(g_str_equal(platform, "iphone") ? "uxplay" : "scrcpy");
    if (binary == NULL) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                    "%s is not installed or is not in PATH", g_str_equal(platform, "iphone") ? "UxPlay" : "scrcpy");
        return FALSE;
    }
    GPtrArray *arguments = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(arguments, binary);
    char *pin = NULL;
    if (g_str_equal(platform, "iphone")) {
        g_ptr_array_add(arguments, g_strdup("-n"));
        g_ptr_array_add(arguments, g_strdup("EVlink"));
        g_ptr_array_add(arguments, g_strdup("-nh"));
        if (hls) g_ptr_array_add(arguments, g_strdup("-hls"));
        guint16 sample;
        do {
            ssize_t n;
            do {
                n = getrandom(&sample, sizeof sample, 0);
            } while (n < 0 && errno == EINTR);
            if (n != (ssize_t)sizeof sample) {
                g_ptr_array_unref(arguments);
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Unable to generate AirPlay PIN");
                return FALSE;
            }
        } while (sample >= 63000);
        pin = g_strdup_printf("%04u", 1000u + sample % 9000u);
        g_ptr_array_add(arguments, g_strdup("-pin"));
        g_ptr_array_add(arguments, g_strdup(pin));
    } else {
        if (device_id != NULL && *device_id != '\0') {
            g_ptr_array_add(arguments, g_strdup("-s"));
            g_ptr_array_add(arguments, g_strdup(device_id));
        }
        if (android_options != NULL) {
            if (android_options->max_size > 0) {
                g_ptr_array_add(arguments, g_strdup_printf("--max-size=%u", android_options->max_size));
            }
            if (android_options->bitrate_mbps > 0) {
                g_ptr_array_add(arguments, g_strdup_printf("--video-bit-rate=%uM", android_options->bitrate_mbps));
            }
            if (android_options->max_fps > 0) {
                g_ptr_array_add(arguments, g_strdup_printf("--max-fps=%u", android_options->max_fps));
            }
            if (!android_options->control) g_ptr_array_add(arguments, g_strdup("--no-control"));
            if (!android_options->clipboard || !android_options->control)
                g_ptr_array_add(arguments, g_strdup("--no-clipboard-autosync"));
            if (android_options->fullscreen) g_ptr_array_add(arguments, g_strdup("--fullscreen"));
            if (!android_options->audio) g_ptr_array_add(arguments, g_strdup("--no-audio"));
        }
    }
    g_ptr_array_add(arguments, NULL);
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    char *log_directory = g_build_filename(g_get_user_cache_dir(), "evlink", NULL);
    char *log_name = g_strdup_printf("mirror-%s.log", platform);
    char *log_path = g_build_filename(log_directory, log_name, NULL);
    g_free(log_name);
    g_free(log_directory);
    char *log_dir = g_path_get_dirname(log_path);
    gboolean log_ready = g_mkdir_with_parents(log_dir, 0700) == 0;
    g_free(log_dir);
    if (log_ready) {
        g_file_set_contents(log_path, "", 0, NULL);
        g_subprocess_launcher_set_stdout_file_path(launcher, log_path);
        g_subprocess_launcher_set_stderr_file_path(launcher, log_path);
    }
    if (g_str_equal(platform, "android")) {
        char *child_path = mirror_child_path();
        g_subprocess_launcher_setenv(launcher, "PATH", child_path, TRUE);
        g_free(child_path);
        char *server = find_scrcpy_server();
        if (server != NULL) {
            g_subprocess_launcher_setenv(launcher, "SCRCPY_SERVER_PATH", server, TRUE);
            g_free(server);
        }
    }
    GSubprocess *process = g_subprocess_launcher_spawnv(launcher,
        (const char *const *)arguments->pdata, error);
    g_object_unref(launcher);
    g_ptr_array_unref(arguments);
    if (process == NULL) {
        g_free(pin);
        g_clear_pointer(&log_path, g_free);
        return FALSE;
    }
    g_mutex_lock(&mirror->lock);
    slot->process = process;
    slot->running = TRUE;
    g_free(slot->pin);
    g_free(slot->message);
    slot->pin = pin;
    slot->message = g_strdup("");
    MonitorData *monitor = g_new0(MonitorData, 1);
    monitor->mirror = mirror;
    monitor->slot = slot;
    monitor->process = g_object_ref(process);
    monitor->log_path = log_path;
    slot->monitor_thread = g_thread_new("evlink-mirror", monitor_process, monitor);
    g_mutex_unlock(&mirror->lock);
    return TRUE;
}

gboolean ev_mirror_start(EvMirror *mirror, const char *platform, const char *device_id,
                         gboolean hls, GError **error) {
    static const EvAndroidMirrorOptions defaults = {
        .max_size = 1280, .bitrate_mbps = 8, .max_fps = 60, .fullscreen = FALSE, .audio = TRUE
    };
    return mirror_start(mirror, platform, device_id, hls,
                        platform != NULL && g_str_equal(platform, "android") ? &defaults : NULL, error);
}

gboolean ev_mirror_start_android(EvMirror *mirror, const char *device_id,
                                 const EvAndroidMirrorOptions *options, GError **error) {
    static const EvAndroidMirrorOptions defaults = {
        .max_size = 1280, .bitrate_mbps = 8, .max_fps = 60, .fullscreen = FALSE, .audio = TRUE
    };
    if (device_id == NULL || *device_id == '\0') {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Choose an authorized Android ADB device before starting scrcpy");
        return FALSE;
    }
    if (options != NULL && (options->max_size > 8192 || options->bitrate_mbps > 200 || options->max_fps > 240)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Android mirror settings exceed supported limits");
        return FALSE;
    }
    return mirror_start(mirror, "android", device_id, FALSE,
                        options != NULL ? options : &defaults, error);
}

static void stop_slot(EvMirror *mirror, EvMirrorSlot *slot) {
    g_mutex_lock(&mirror->lock);
    GSubprocess *process = slot->process != NULL ? g_object_ref(slot->process) : NULL;
    GThread *thread = slot->monitor_thread;
    g_mutex_unlock(&mirror->lock);
    if (process != NULL) {
        g_subprocess_force_exit(process);
        g_object_unref(process);
    }
    if (thread != NULL) {
        g_thread_join(thread);
        g_mutex_lock(&mirror->lock);
        slot->monitor_thread = NULL;
        g_clear_object(&slot->process);
        slot->running = FALSE;
        g_clear_pointer(&slot->message, g_free);
        slot->message = g_strdup("");
        g_mutex_unlock(&mirror->lock);
    }
}

void ev_mirror_stop_platform(EvMirror *mirror, const char *platform) {
    if (mirror == NULL || !mirror->lock_initialized) return;
    EvMirrorSlot *slot = mirror_slot(mirror, platform);
    if (slot != NULL) stop_slot(mirror, slot);
}

void ev_mirror_stop(EvMirror *mirror) {
    if (mirror == NULL || !mirror->lock_initialized) return;
    stop_slot(mirror, &mirror->ios);
    stop_slot(mirror, &mirror->android);
}

gboolean ev_mirror_get_platform_state(EvMirror *mirror, const char *platform, char **state,
                                      char **pin, char **message) {
    g_return_val_if_fail(mirror != NULL && mirror->lock_initialized, FALSE);
    EvMirrorSlot *slot = mirror_slot(mirror, platform);
    if (slot == NULL) return FALSE;
    reap_finished_thread(mirror, slot);
    g_mutex_lock(&mirror->lock);
    *state = g_strdup(slot->running ? "running" : "stopped");
    *pin = g_strdup(slot->running && slot->pin != NULL ? slot->pin : "");
    *message = g_strdup(slot->message != NULL ? slot->message : "");
    g_mutex_unlock(&mirror->lock);
    return TRUE;
}

void ev_mirror_get_state(EvMirror *mirror, char **state, char **platform, char **pin, char **message) {
    g_return_if_fail(mirror != NULL && mirror->lock_initialized);
    reap_finished_thread(mirror, &mirror->ios);
    reap_finished_thread(mirror, &mirror->android);
    g_mutex_lock(&mirror->lock);
    EvMirrorSlot *active = mirror->ios.running ? &mirror->ios : (mirror->android.running ? &mirror->android : NULL);
    const char *active_name = mirror->ios.running ? "iphone" : (mirror->android.running ? "android" : "");
    *state = g_strdup(active != NULL ? "running" : "stopped");
    *platform = g_strdup(active_name);
    *pin = g_strdup(active != NULL && active->pin != NULL ? active->pin : "");
    const char *first_message = "";
    if (active != NULL && active->message != NULL && *active->message != '\0') first_message = active->message;
    else if (mirror->ios.message != NULL && *mirror->ios.message != '\0') first_message = mirror->ios.message;
    else if (mirror->android.message != NULL && *mirror->android.message != '\0') first_message = mirror->android.message;
    *message = g_strdup(first_message);
    g_mutex_unlock(&mirror->lock);
}

void ev_mirror_clear(EvMirror *mirror) {
    if (mirror == NULL || !mirror->lock_initialized) return;
    ev_mirror_stop(mirror);
    g_mutex_lock(&mirror->lock);
    g_clear_pointer(&mirror->ios.pin, g_free);
    g_clear_pointer(&mirror->ios.message, g_free);
    g_clear_pointer(&mirror->android.pin, g_free);
    g_clear_pointer(&mirror->android.message, g_free);
    g_mutex_unlock(&mirror->lock);
    g_mutex_clear(&mirror->lock);
    mirror->lock_initialized = FALSE;
}
