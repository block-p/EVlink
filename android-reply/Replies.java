package org.evlink.reply;

import android.app.*;
import android.content.*;
import android.os.Bundle;
import android.service.notification.*;
import android.util.Base64;
import java.nio.charset.StandardCharsets;

public final class Replies extends NotificationListenerService {
    private static Replies current;
    public void onListenerConnected() { current = this; }
    public void onListenerDisconnected() { current = null; }
    public void onDestroy() { if (current == this) current = null; super.onDestroy(); }

    public static final class Bridge extends BroadcastReceiver {
        private String decode(Intent intent, String field) {
            return new String(Base64.decode(intent.getStringExtra(field), Base64.DEFAULT), StandardCharsets.UTF_8);
        }
        public void onReceive(Context context, Intent intent) {
            if (current == null || !isOrderedBroadcast()) return;
            try {
                String key = decode(intent, "key");
                for (StatusBarNotification item : current.getActiveNotifications(new String[]{key})) {
                    if (!key.equals(item.getKey()) || item.getNotification().actions == null) continue;
                    for (Notification.Action a : item.getNotification().actions) {
                        if (a.actionIntent == null || a.getRemoteInputs() == null ||
                            a.getSemanticAction() != Notification.Action.SEMANTIC_ACTION_REPLY) continue;
                        for (RemoteInput input : a.getRemoteInputs()) {
                            if (!input.getAllowFreeFormInput()) continue;
                            String token = Long.toString(item.getPostTime());
                            if (!intent.hasExtra("body")) {
                                setResult(201,token,null);
                                return;
                            }
                            if (!token.equals(intent.getStringExtra("stamp"))) return;
                            Bundle results = new Bundle();
                            results.putCharSequence(input.getResultKey(),decode(intent,"body"));
                            Intent response = new Intent();
                            RemoteInput.addResultsToIntent(a.getRemoteInputs(),response,results);
                            a.actionIntent.send(context,0,response);
                            setResultCode(202);
                            return;
                        }
                    }
                }
            } catch (RuntimeException | PendingIntent.CanceledException ignored) {
                setResultCode(400);
            }
        }
    }
}
