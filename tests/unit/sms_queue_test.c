/* Exercise the dashboard's actual async dispatcher with no phone or session bus. */
#define evlink_ipc_send_message mock_sms
#include "../../src/ui/dashboard.c"
#undef evlink_ipc_send_message

static GPtrArray *log_entries;
static gint active;

gboolean mock_sms(GDBusConnection *connection,const char *device,const char *to,
                  const char *body,GError **error) {
    g_assert_null(connection);
    g_assert_cmpint(g_atomic_int_add(&active,1),==,0);
    g_usleep(15000);
    g_ptr_array_add(log_entries,g_strdup_printf("%s|%s|%s",device,to,body));
    g_atomic_int_add(&active,-1);
    if (!strcmp(body,"timeout") || !strcmp(body,"failed")) {
        g_set_error_literal(error,G_IO_ERROR,!strcmp(body,"timeout")?G_IO_ERROR_TIMED_OUT:G_IO_ERROR_FAILED,body);
        return FALSE;
    }
    return TRUE;
}

static void submit(DashboardState *s,const char *to,const char *body) {
    open_sms(s,"Example",to,"");
    g_strlcpy(s->sms_text,body,sizeof s->sms_text);
    g_assert_true(queue_sms(s));
    /* A duplicate click/Enter without a new draft must do nothing. */
    g_assert_false(queue_sms(s));
    for (int i=0;i<4;i++) dispatch_sms(s);
}

static void phone_status(DashboardState *s,gboolean online) {
    g_clear_pointer(&s->devices,g_variant_unref);
    s->devices=g_variant_ref_sink(g_variant_new_parsed(
        "[('/first','First','iphone',80,%b),('/second','Second','iphone',90,true)]",online));
    s->sms_connection_stale=false;
    auto_select_phone(s);
}

static void drain(DashboardState *s) {
    while (s->data_busy || s->sms_queue.length) {
        if (s->sms_connection_stale) phone_status(s,TRUE);
        dispatch_sms(s);
        if (s->data_busy) g_main_context_iteration(NULL,TRUE);
    }
    g_assert_null(s->active_sms);
}

static void test_reconcile(void) {
    GVariantBuilder b;
    g_variant_builder_init(&b,G_VARIANT_TYPE("a(sssssssssssbb)"));
    const char *peers[]={"09121234567","222","09121234567","+989121234567","09121234567"};
    for (int i=0;i<5;i++)
        g_variant_builder_add(&b,"(sssssssssssbb)","id",i==3?"sent":"outbox","",
            i==4?"20261222T024000":"20261222T024200","","","",peers[i],"",
            i==3?"sent":"unconfirmed","سلام",TRUE,TRUE);
    g_autoptr(GVariant) rows=g_variant_ref_sink(g_variant_builder_end(&b));
    g_autoptr(GVariant) merged=merge_sent_copies(rows);
    /* One phone copy can resolve only one matching submission. */
    g_assert_cmpuint(g_variant_n_children(merged),==,4);
    g_autoptr(GVariant) other=g_variant_get_child_value(merged,1);
    const char *peer;
    g_variant_get_child(other,7,"&s",&peer);
    g_assert_cmpstr(peer,==,"222");
}

int main(void) {
    test_reconcile();
    g_autofree char *tmp=g_dir_make_tmp("evlink-sms-test-XXXXXX",NULL);
    g_assert_nonnull(tmp);
    g_setenv("XDG_DATA_HOME",tmp,TRUE);
    DashboardState s={0};
    s.failed_sends=g_ptr_array_new_with_free_func(g_free);
    s.drafts=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    s.viewed=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    s.contact_names=g_hash_table_new_full(g_str_hash,g_str_equal,g_free,g_free);
    log_entries=g_ptr_array_new_with_free_func(g_free);
    select_phone(&s,"/first");
    phone_status(&s,TRUE);
    s.data_busy=true; /* an existing sync owns the connection */
    submit(&s,"۰۹۱۲۱۲۳۴۵۶۷","سلام");
    submit(&s,"222","second");
    submit(&s,"111","timeout");
    submit(&s,"222","failed");
    submit(&s,"333","same");
    submit(&s,"333","same"); /* two deliberate submissions */
    g_assert_cmpuint(s.sms_queue.length,==,6);
    g_assert_cmpuint(log_entries->len,==,0);
    s.data_busy=false;
    dispatch_sms(&s);
    submit(&s,"444","during transfer");
    open_sms(&s,"Other","999","");
    strcpy(s.sms_text,"untouched");
    strcpy(s.message_recipient,"555");
    g_assert_false(queue_sms(&s));
    drain(&s);
    const char *expected[]={"/first|09121234567|سلام","/first|222|second",
        "/first|111|timeout","/first|222|failed","/first|333|same",
        "/first|333|same","/first|444|during transfer"};
    g_assert_cmpuint(log_entries->len,==,G_N_ELEMENTS(expected));
    for (guint i=0;i<log_entries->len;i++)
        g_assert_cmpstr(g_ptr_array_index(log_entries,i),==,expected[i]);
    g_assert_cmpuint(s.failed_sends->len,==,2);
    FailedSend *timeout=g_ptr_array_index(s.failed_sends,0);
    g_assert_true(timeout->unknown);
    g_assert_cmpstr(timeout->peer,==,"111");
    g_assert_cmpstr(s.sms_text,==,"untouched");
    g_assert_null(s.conversation);
    submit(&s,"111","started");
    submit(&s,"222","cancelled");
    select_phone(&s,"/second");
    submit(&s,"333","new device");
    drain(&s);
    g_assert_cmpuint(log_entries->len,==,9);
    g_assert_cmpstr(g_ptr_array_index(log_entries,7),==,"/first|111|started");
    g_assert_cmpstr(g_ptr_array_index(log_entries,8),==,"/second|333|new device");
    g_assert_cmpuint(g_variant_n_children(s.conversation),==,1);
    select_phone(&s,"/first");
    submit(&s,"555","timeout");
    submit(&s,"666","waiting");
    phone_status(&s,FALSE);
    while (s.data_busy) g_main_context_iteration(NULL,TRUE);
    g_assert_true(s.sms_connection_stale);
    phone_status(&s,FALSE);
    submit(&s,"777","offline");
    for (int i=0;i<5;i++) dispatch_sms(&s);
    g_assert_null(s.active_sms);
    g_assert_cmpuint(s.sms_queue.length,==,2);
    g_assert_cmpstr(s.selected_device,==,"/first");
    phone_status(&s,TRUE);
    drain(&s);
    phone_status(&s,FALSE);
    phone_status(&s,TRUE);
    drain(&s);
    g_assert_cmpuint(log_entries->len,==,12);
    g_assert_cmpstr(g_ptr_array_index(log_entries,9),==,"/first|555|timeout");
    g_assert_cmpstr(g_ptr_array_index(log_entries,10),==,"/first|666|waiting");
    g_assert_cmpstr(g_ptr_array_index(log_entries,11),==,"/first|777|offline");
    g_variant_unref(s.devices);
    g_clear_pointer(&s.conversation,g_variant_unref);
    g_ptr_array_unref(s.failed_sends);
    g_ptr_array_unref(log_entries);
    g_hash_table_unref(s.contact_names);
    g_hash_table_unref(s.viewed);
    g_hash_table_unref(s.drafts);
    remove(tmp);
    return 0;
}
