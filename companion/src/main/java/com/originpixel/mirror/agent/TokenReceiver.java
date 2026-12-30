package com.originpixel.mirror.agent;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

/** Explicit, DUMP-protected fallback. A completed broadcast alone does not confirm delivery. */
public final class TokenReceiver extends BroadcastReceiver {
    private static final String ACTION_SET_TOKEN = "com.originpixel.mirror.agent.action.SET_TOKEN";

    @Override
    public void onReceive(Context context, Intent intent) {
        if (ACTION_SET_TOKEN.equals(intent.getAction())
                && NotificationBridgeService.acceptSession(context, intent.getStringExtra("token"))
                && isOrderedBroadcast()) {
            setResultCode(1);
        }
    }
}
