#include "evlink/airdrop.h"

#include <string.h>
#include <unistd.h>

static GQuark airdrop_error_quark(void) {
    return g_quark_from_static_string("evlink-airdrop-error");
}

static char *find_opendrop_bin(void) {
    char *in_path = g_find_program_in_path("opendrop");
    if (in_path != NULL) return in_path;
    const char *home = g_get_home_dir();
    g_autofree char *local_bin = g_build_filename(home, ".local", "bin", "opendrop", NULL);
    if (g_file_test(local_bin, G_FILE_TEST_IS_EXECUTABLE)) return g_steal_pointer(&local_bin);
    g_autofree char *venv_bin = g_build_filename(g_get_user_data_dir(), "evlink", "airdrop-venv", "bin", "opendrop", NULL);
    if (g_file_test(venv_bin, G_FILE_TEST_IS_EXECUTABLE)) return g_steal_pointer(&venv_bin);
    return NULL;
}

static char *find_owl_bin(void) {
    g_autofree char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (exe != NULL) {
        g_autofree char *dir = g_path_get_dirname(exe);
        g_autofree char *bundled = g_build_filename(dir, "..", "libexec", "evlink", "owl", NULL);
        if (g_file_test(bundled, G_FILE_TEST_IS_EXECUTABLE)) return g_steal_pointer(&bundled);
        g_autofree char *build_owl = g_build_filename(dir, "_deps", "owl-build", "daemon", "owl", NULL);
        if (g_file_test(build_owl, G_FILE_TEST_IS_EXECUTABLE)) return g_steal_pointer(&build_owl);
    }
    char *in_path = g_find_program_in_path("owl");
    if (in_path != NULL) return in_path;
    static const char *const candidates[] = {
        "/usr/libexec/evlink/owl",
        "/usr/local/bin/owl",
        "/usr/bin/owl"
    };
    for (size_t i = 0; i < G_N_ELEMENTS(candidates); i++) {
        if (g_file_test(candidates[i], G_FILE_TEST_IS_EXECUTABLE)) return g_strdup(candidates[i]);
    }
    return NULL;
}

static gboolean is_awdl_up(void) {
    return g_file_test("/sys/class/net/awdl0", G_FILE_TEST_EXISTS);
}

static char *find_wifi_iface(void) {
    GDir *dir = g_dir_open("/sys/class/net", 0, NULL);
    if (dir == NULL) return NULL;
    const char *name = NULL;
    char *found = NULL;
    while ((name = g_dir_read_name(dir)) != NULL) {
        if (g_str_equal(name, "lo") || g_str_equal(name, "awdl0")) continue;
        g_autofree char *wireless = g_build_filename("/sys/class/net", name, "wireless", NULL);
        if (g_file_test(wireless, G_FILE_TEST_IS_DIR)) {
            found = g_strdup(name);
            break;
        }
    }
    g_dir_close(dir);
    return found;
}

static gboolean ensure_awdl_up(EvAirDropManager *mgr, GError **error) {
    if (is_awdl_up()) return TRUE;
    g_autofree char *owl = find_owl_bin();
    if (owl == NULL) {
        g_set_error_literal(error, airdrop_error_quark(), 5,
                            "AWDL (awdl0) is down and owl is not installed");
        return FALSE;
    }
    g_autofree char *iface = find_wifi_iface();
    if (iface == NULL) {
        g_set_error_literal(error, airdrop_error_quark(), 6, "No wireless interface found for AWDL");
        return FALSE;
    }
    GSubprocess *proc = mgr != NULL ? mgr->owl_proc : NULL;
    if (proc == NULL) {
        g_set_error(error, airdrop_error_quark(), 5,
                    "awdl0 is not active; %s is in use by Wi-Fi (concurrent monitor mode is not supported by this adapter)",
                    iface);
        return FALSE;
    }
    for (int i = 0; i < 250; i++) {
        if (is_awdl_up()) {
            if (mgr == NULL) g_object_unref(proc);
            return TRUE;
        }
        if (mgr != NULL && mgr->owl_proc == NULL) {
            g_set_error(error, airdrop_error_quark(), 7,
                        "owl exited before creating awdl0 on %s", iface);
            return FALSE;
        }
        g_usleep(100000);
    }
    if (mgr == NULL) g_object_unref(proc);
    g_set_error_literal(error, airdrop_error_quark(), 7, "Timed out waiting for awdl0 interface");
    return FALSE;
}

void ev_airdrop_init(EvAirDropManager *mgr) {
    if (mgr == NULL) return;
    memset(mgr, 0, sizeof *mgr);
}

static void stop_owl(EvAirDropManager *mgr) {
    if (mgr == NULL || mgr->owl_proc == NULL) return;
    g_subprocess_force_exit(mgr->owl_proc);
    g_clear_object(&mgr->owl_proc);
    g_autofree char *iface = find_wifi_iface();
    if (iface != NULL) {
        const char *argv[] = { "nmcli", "device", "set", iface, "managed", "yes", NULL };
        g_autoptr(GSubprocess) p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, NULL);
        (void)p;
    }
}

void ev_airdrop_stop_receive(EvAirDropManager *mgr) {
    if (mgr == NULL) return;
    if (mgr->receive_proc != NULL) {
        g_subprocess_force_exit(mgr->receive_proc);
        g_clear_object(&mgr->receive_proc);
    }
    mgr->receiving = FALSE;
    stop_owl(mgr);
}

void ev_airdrop_clear(EvAirDropManager *mgr) {
    if (mgr == NULL) return;
    ev_airdrop_stop_receive(mgr);
    stop_owl(mgr);
    g_clear_pointer(&mgr->last_error, g_free);
    g_clear_pointer(&mgr->last_received, g_free);
    g_clear_pointer(&mgr->download_dir, g_free);
}

void ev_airdrop_status(EvAirDropManager *mgr, gboolean *available, gboolean *receiving,
                       gboolean *awdl_up, char **detail, char **last_received) {
    g_autofree char *opendrop = find_opendrop_bin();
    g_autofree char *owl = find_owl_bin();
    gboolean awdl = is_awdl_up();
    gboolean avail = (opendrop != NULL && owl != NULL);
    if (available != NULL) *available = avail;
    if (receiving != NULL) *receiving = mgr != NULL && mgr->receiving;
    if (awdl_up != NULL) *awdl_up = awdl;
    if (last_received != NULL) *last_received = g_strdup(mgr && mgr->last_received ? mgr->last_received : "");
    if (detail != NULL) {
        if (opendrop == NULL && owl == NULL) {
            *detail = g_strdup("Install opendrop and owl (AWDL) to use AirDrop on Linux.");
        } else if (opendrop == NULL) {
            *detail = g_strdup("opendrop is missing. Install opendrop (pipx install opendrop).");
        } else if (!awdl && owl == NULL) {
            *detail = g_strdup("AWDL interface (awdl0) is not active and owl is not installed.");
        } else if (!awdl) {
            *detail = g_strdup("AWDL interface (awdl0) is down. Start owl (e.g. sudo owl -i wlo1 -N).");
        } else if (mgr != NULL && mgr->last_error != NULL && *mgr->last_error != '\0') {
            *detail = g_strdup(mgr->last_error);
        } else if (mgr != NULL && mgr->receiving) {
            *detail = g_strdup("Listening for incoming AirDrop files…");
        } else {
            *detail = g_strdup("AirDrop ready (awdl0 active).");
        }
    }
}

static gboolean run_opendrop(const char *const *args, char **stdout_out, GError **error) {
    g_autofree char *opendrop = find_opendrop_bin();
    if (opendrop == NULL) {
        g_set_error_literal(error, airdrop_error_quark(), 1, "opendrop is not installed");
        return FALSE;
    }
    GPtrArray *argv = g_ptr_array_new();
    g_ptr_array_add(argv, opendrop);
    for (size_t i = 0; args[i] != NULL; i++) g_ptr_array_add(argv, (gpointer)args[i]);
    g_ptr_array_add(argv, NULL);
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_autoptr(GSubprocess) proc = g_subprocess_launcher_spawnv(launcher, (const char *const *)argv->pdata, error);
    g_ptr_array_unref(argv);
    if (proc == NULL) return FALSE;
    g_autofree char *out = NULL;
    g_autofree char *err = NULL;
    if (!g_subprocess_communicate_utf8(proc, NULL, NULL, &out, &err, error)) return FALSE;
    if (!g_subprocess_get_successful(proc)) {
        const char *msg = (err && *err) ? g_strstrip(err) : (out && *out) ? g_strstrip(out) : "opendrop failed";
        g_set_error_literal(error, airdrop_error_quark(), 2, msg);
        return FALSE;
    }
    if (stdout_out != NULL) *stdout_out = g_steal_pointer(&out);
    return TRUE;
}

GVariant *ev_airdrop_find(GError **error) {
    if (!ensure_awdl_up(NULL, error)) return NULL;
    const char *args[] = { "find", NULL };
    g_autofree char *output = NULL;
    if (!run_opendrop(args, &output, error)) return NULL;
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(sss)"));
    if (output != NULL) {
        g_auto(GStrv) lines = g_strsplit(output, "\n", -1);
        for (guint i = 0; lines[i] != NULL; i++) {
            g_strstrip(lines[i]);
            if (*lines[i] == '\0') continue;
            /* Typical opendrop find line: "Found  index 0  ID <id>  name <name>" or similar. */
            const char *id = lines[i];
            const char *name = lines[i];
            const char *model = "Apple device";
            const char *id_kw = strstr(lines[i], "ID ");
            const char *name_kw = strstr(lines[i], "name ");
            g_autofree char *id_buf = NULL;
            g_autofree char *name_buf = NULL;
            if (id_kw != NULL) {
                id_kw += 3;
                const char *end = strpbrk(id_kw, " \t");
                id_buf = end ? g_strndup(id_kw, (gsize)(end - id_kw)) : g_strdup(id_kw);
                id = id_buf;
            }
            if (name_kw != NULL) {
                name_buf = g_strdup(name_kw + 5);
                g_strstrip(name_buf);
                if (*name_buf != '\0') name = name_buf;
            }
            g_variant_builder_add(&builder, "(sss)", id, name, model);
        }
    }
    return g_variant_ref_sink(g_variant_builder_end(&builder));
}

gboolean ev_airdrop_send(const char *receiver, const char *file_path, GError **error) {
    if (receiver == NULL || *receiver == '\0' || file_path == NULL || *file_path == '\0') {
        g_set_error_literal(error, airdrop_error_quark(), 3, "Receiver and file path are required");
        return FALSE;
    }
    if (!g_file_test(file_path, G_FILE_TEST_IS_REGULAR)) {
        g_set_error_literal(error, airdrop_error_quark(), 4, "Selected file does not exist");
        return FALSE;
    }
    if (!ensure_awdl_up(NULL, error)) return FALSE;
    const char *args[] = { "send", "-r", receiver, "-f", file_path, NULL };
    return run_opendrop(args, NULL, error);
}

static void receive_exited(GObject *source, GAsyncResult *result, gpointer user_data) {
    EvAirDropManager *mgr = user_data;
    GSubprocess *proc = G_SUBPROCESS(source);
    g_autoptr(GError) error = NULL;
    g_subprocess_wait_finish(proc, result, &error);
    if (mgr->receive_proc == proc) {
        g_clear_object(&mgr->receive_proc);
        mgr->receiving = FALSE;
        if (error != NULL) {
            g_free(mgr->last_error);
            mgr->last_error = g_strdup(error->message);
        }
    }
}

gboolean ev_airdrop_start_receive(EvAirDropManager *mgr, const char *download_dir, GError **error) {
    g_return_val_if_fail(mgr != NULL, FALSE);
    if (mgr->receiving) return TRUE;
    g_autofree char *opendrop = find_opendrop_bin();
    if (opendrop == NULL) {
        g_set_error_literal(error, airdrop_error_quark(), 1, "opendrop is not installed");
        return FALSE;
    }
    if (!ensure_awdl_up(mgr, error)) return FALSE;
    const char *dir = (download_dir && *download_dir) ? download_dir : g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
    if (dir == NULL) dir = g_get_home_dir();
    g_free(mgr->download_dir);
    mgr->download_dir = g_strdup(dir);
    g_clear_pointer(&mgr->last_error, g_free);
    g_autoptr(GSubprocessLauncher) launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_subprocess_launcher_set_cwd(launcher, dir);
    const char *argv[] = { opendrop, "receive", NULL };
    GSubprocess *proc = g_subprocess_launcher_spawnv(launcher, argv, error);
    if (proc == NULL) return FALSE;
    mgr->receive_proc = proc;
    mgr->receiving = TRUE;
    g_subprocess_wait_async(proc, NULL, receive_exited, mgr);
    return TRUE;
}

gboolean ev_airdrop_setup(GError **error) {
    g_autofree char *opendrop = find_opendrop_bin();
    if (opendrop == NULL) {
        g_autofree char *venv_dir = g_build_filename(g_get_user_data_dir(), "evlink", "airdrop-venv", NULL);
        g_autofree char *pip = g_build_filename(venv_dir, "bin", "pip", NULL);
        if (!g_file_test(pip, G_FILE_TEST_IS_EXECUTABLE)) {
            const char *venv_argv[] = { "python3", "-m", "venv", venv_dir, NULL };
            g_autoptr(GSubprocess) p = g_subprocess_newv(venv_argv, G_SUBPROCESS_FLAGS_NONE, error);
            if (p == NULL || !g_subprocess_wait_check(p, NULL, error)) return FALSE;
        }
        const char *pip_argv[] = { pip, "install", "--quiet", "opendrop", "setuptools<81", NULL };
        g_autoptr(GSubprocess) p2 = g_subprocess_newv(pip_argv, G_SUBPROCESS_FLAGS_NONE, error);
        if (p2 == NULL || !g_subprocess_wait_check(p2, NULL, error)) return FALSE;
    }
    g_autofree char *owl = find_owl_bin();
    if (owl == NULL) {
        g_autofree char *pkexec = g_find_program_in_path("pkexec");
        if (pkexec == NULL) {
            g_set_error_literal(error, airdrop_error_quark(), 8, "pkexec is required to install owl");
            return FALSE;
        }
        const char *script =
            "set -e; "
            "apt-get update -qq && "
            "DEBIAN_FRONTEND=noninteractive apt-get install -y -qq "
            "libpcap-dev libnl-3-dev libnl-genl-3-dev libnl-route-3-dev libev-dev git cmake build-essential && "
            "rm -rf /tmp/evlink-owl && "
            "git clone --depth 1 https://github.com/seemoo-lab/owl.git /tmp/evlink-owl && "
            "git -C /tmp/evlink-owl submodule update --init radiotap && "
            "cmake -S /tmp/evlink-owl -B /tmp/evlink-owl/build -DBUILD_TESTING=OFF && "
            "cmake --build /tmp/evlink-owl/build -j && "
            "cmake --install /tmp/evlink-owl/build && "
            "rm -rf /tmp/evlink-owl && "
            "setcap cap_net_raw,cap_net_admin+ep /usr/local/bin/owl || true";
        const char *argv[] = { pkexec, "sh", "-c", script, NULL };
        g_autoptr(GSubprocess) p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_NONE, error);
        if (p == NULL || !g_subprocess_wait_check(p, NULL, error)) return FALSE;
    }
    return TRUE;
}
