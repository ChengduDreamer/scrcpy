package com.originpixel.mirror.agent;

import android.app.Notification;
import android.app.PendingIntent;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.service.notification.NotificationListenerService;
import android.service.notification.StatusBarNotification;
import android.text.TextUtils;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.LinkedHashMap;
import java.util.HashSet;
import java.util.Set;
import java.util.Map;

import tc.MirrorMessage.Message;
import tc.MirrorMessage.MessageType;
import tc.MirrorMessage.NotificationAction;
import tc.MirrorMessage.NotificationEvent;

/** No notification content is read until both local permission and the current desktop session allow it. */
public class NotificationBridgeService extends NotificationListenerService {

    private static final String PREFS_NAME = "originpixel_agent";
    private static final String PREF_TOKEN = "token";
    private static final String TOKEN_FILE_PATH = "/data/local/tmp/originpixel_agent_token";
    // Legacy file name. Only a public 32-character session ID goes here.
    private static final int TOKEN_FILE_MAX_BYTES = 33;

    private static final String FGS_CHANNEL_ID = "keep_alive";
    private static final int FGS_NOTIFICATION_ID = 1;

    private static final long COALESCE_WINDOW_MS = 200;
    private static final int TITLE_MAX_CHARS = 256;
    private static final int TEXT_MAX_CHARS = 2000;
    private static final int PACKAGE_RATE_LIMIT_PER_SEC = 10;

    private static volatile NotificationBridgeService instance;
    // Both activity lifecycle and listener callbacks run on the main looper.
    private static final Set<Runnable> observers = new HashSet<>();
    private int foregroundStatus;

    static void addObserver(Runnable observer) {
        observers.add(observer);
    }

    static void removeObserver(Runnable observer) {
        observers.remove(observer);
    }

    private void stateChanged() {
        if (listenerBound) {
            int status = isPaused(this) ? R.string.paused_title
                    : isReporting() ? R.string.active_title : R.string.waiting_title;
            if (status != foregroundStatus) startForegroundKeepAlive(status);
        } else if (foregroundStatus != 0) {
            stopForeground(STOP_FOREGROUND_REMOVE);
            foregroundStatus = 0;
        }
        for (Runnable observer : observers) observer.run();
    }


    private static final int MAX_PENDING = 128;
    // The desktop retains at most 200 items. Track only identifiers for removals.
    private static final int MAX_FORWARDED = 256;
    private final Map<String, PendingEvent> pendingEvents = new LinkedHashMap<>();
    // Android keys may include a tag chosen by the source app. Keep that
    // key local and send a short handle for updates/removals in this session.
    private final Map<String, String> forwarded = boundedMap();
    private long nextHandle;
    private final Map<String, String> appLabelCache = boundedMap();
    private final Map<String, PackageRateLimiter> rateLimiters = boundedMap();

    private static <T> Map<String, T> boundedMap() {
        return new LinkedHashMap<String, T>(32, 0.75f, true) {
            @Override
            protected boolean removeEldestEntry(Map.Entry<String, T> eldest) {
                return size() > MAX_FORWARDED;
            }
        };
    }

    private Handler handler;
    private IpcClient ipcClient;
    private boolean reportingEnabled;
    private boolean desktopRequested;
    private long revision;
    private long epoch;
    private static final String PREF_TOKEN_AT = "token_at";
    private static final String PREF_PAUSED = "paused";
    private static final String PREF_HIDE_CONTENT = "hide_content";
    private volatile boolean listenerBound;

    static NotificationBridgeService peekInstance() {
        return instance;
    }

    // A session has three independent parts. Only the first (public ID)
    // appears on shared storage. Both proofs stay in app-private storage.
    static synchronized boolean acceptSession(Context context, String value) {
        if (value == null || !value.matches("[0-9a-f]{96}")) return false;
        SharedPreferences prefs = context.getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
        prefs.edit().putString(PREF_TOKEN, value).putLong(PREF_TOKEN_AT, System.currentTimeMillis()).apply();
        NotificationBridgeService active = instance;
        if (active != null) active.handler.post(() -> {
            if (instance == active && value.equals(prefs.getString(PREF_TOKEN, null))) active.reconnect();
        });
        return true;
    }

    static boolean isPaused(Context context) {
        return context.getSharedPreferences(PREFS_NAME, MODE_PRIVATE).getBoolean(PREF_PAUSED, false);
    }

    static void setPaused(Context context, boolean paused) {
        context.getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit().putBoolean(PREF_PAUSED, paused).apply();
        NotificationBridgeService service = instance;
        if (service != null) service.applyControl();
    }

    static boolean hideContent(Context context) {
        return context.getSharedPreferences(PREFS_NAME, MODE_PRIVATE).getBoolean(PREF_HIDE_CONTENT, false);
    }

    static void setHideContent(Context context, boolean hide) {
        context.getSharedPreferences(PREFS_NAME, MODE_PRIVATE).edit().putBoolean(PREF_HIDE_CONTENT, hide).apply();
        NotificationBridgeService service = instance;
        // An acknowledgement invalidates queued events and clears the PC
        // history before any posts under the new policy become visible.
        if (service != null) service.applyControl();
    }

    boolean isReporting() {
        return reportingEnabled && listenerBound && ipcClient.isCurrent(epoch, revision) && ipcClient.isConnected();
    }

    boolean isListenerBound() {
        return listenerBound;
    }

    boolean isPaired() {
        return listenerBound && revision != 0 && ipcClient.isCurrent(epoch, revision) && ipcClient.isConnected();
    }

    private String refreshSession() {
        String marker = null;
        byte[] buf = new byte[TOKEN_FILE_MAX_BYTES];
        try (FileInputStream in = new FileInputStream(new File(TOKEN_FILE_PATH))) {
            int n = in.read(buf);
            if (n > 0) marker = new String(buf, 0, n, StandardCharsets.US_ASCII);
        } catch (IOException | RuntimeException ignored) {}
        synchronized (NotificationBridgeService.class) {
            SharedPreferences prefs = getSharedPreferences(PREFS_NAME, MODE_PRIVATE);
            String value = prefs.getString(PREF_TOKEN, null);
            if (value == null) return null;
            long age = System.currentTimeMillis() - prefs.getLong(PREF_TOKEN_AT, 0);
            if (value.length() == 96 && age >= 0) {
                if (marker != null && marker.length() == 32 && value.startsWith(marker)) return value;
                // Some ROMs prevent the assistant from reading the public
                // marker. Permit a short reconnect after verified delivery.
                if (age < 60000) return marker == null ? value : null;
            }
            prefs.edit().remove(PREF_TOKEN).remove(PREF_TOKEN_AT).apply();
            return null;
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        AgentLog.init(this);
        handler = new Handler(Looper.getMainLooper());
        ipcClient = new IpcClient(this::onNotificationControl, this::refreshSession);
        instance = this;
        AgentLog.i("service created, version " + BuildConfig.VERSION_NAME);
    }

    /**
     * 前台服务保活：ColorOS 实证会冻结 BFGS 状态的进程导致系统通知回调丢失。
     * FGS 进程状态高于 cached，不会被缓存冻结器冻结。代价是状态栏一条
     * IMPORTANCE_MIN 常驻通知（无声音无震动）。
     */
    private void startForegroundKeepAlive(int status) {
        try {
            NotificationManager nm = getSystemService(NotificationManager.class);
            if (nm.getNotificationChannel(FGS_CHANNEL_ID) == null) {
                nm.createNotificationChannel(new NotificationChannel(
                        FGS_CHANNEL_ID, getString(R.string.status_channel),
                        NotificationManager.IMPORTANCE_MIN));
            }
            PendingIntent manage = PendingIntent.getActivity(this, 0,
                    new Intent(this, MainActivity.class).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
                    PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
            Notification notification = new Notification.Builder(this, FGS_CHANNEL_ID)
                    .setContentTitle(getString(status))
                    .setContentText(getString(R.string.manage))
                    .setContentIntent(manage)
                    .setSmallIcon(R.drawable.ic_stat)
                    .setOnlyAlertOnce(true)
                    .setShowWhen(false)
                    .setOngoing(true)
                    .build();
            if (foregroundStatus == 0) startForeground(FGS_NOTIFICATION_ID, notification);
            else nm.notify(FGS_NOTIFICATION_ID, notification);
            foregroundStatus = status;
        } catch (RuntimeException e) {
            // Background restrictions may disallow an ongoing status notification.
            AgentLog.w("Foreground status unavailable: " + e.getClass().getSimpleName());
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        return START_STICKY;
    }

    @Override
    public void onListenerConnected() {
        listenerBound = true;
        ipcClient.start();
        stateChanged();
    }

    @Override
    public void onListenerDisconnected() {
        listenerBound = false;
        reportingEnabled = desktopRequested = false;
        cancelPendingEvents();
        ipcClient.stop();
        stateChanged();
        super.onListenerDisconnected();
    }

    @Override
    public void onDestroy() {
        instance = null;
        listenerBound = reportingEnabled = desktopRequested = false;
        ipcClient.release();
        handler.removeCallbacksAndMessages(null);
        cancelPendingEvents();
        stateChanged();
        super.onDestroy();
    }

    @Override
    public void onNotificationPosted(StatusBarNotification sbn) {
        forwardNotification(sbn, NotificationAction.kNotifPosted);
    }

    @Override
    public void onNotificationRemoved(StatusBarNotification sbn) {
        forwardNotification(sbn, NotificationAction.kNotifRemoved);
    }

    private void reconnect() {
        if (listenerBound) {
            reportingEnabled = desktopRequested = false;
            cancelPendingEvents();
            ipcClient.reconnect();
            stateChanged();
        }
    }

    private void onNotificationControl(boolean enable, long index, long connectionEpoch) {
        handler.post(() -> {
            if (instance != this || !ipcClient.isCurrent(connectionEpoch, index)) return;
            epoch = connectionEpoch;
            revision = index;
            desktopRequested = enable;
            applyControl();
        });
    }

    private void applyControl() {
        cancelPendingEvents();
        reportingEnabled = false;
        if (!isPaired()) {
            stateChanged();
            return;
        }
        boolean allow = desktopRequested && !isPaused(this);
        Message response = Message.newBuilder()
                .setType(MessageType.kNotificationControl)
                .setExtra(hideContent(this) ? "app-only" : "")
                .setSendIndex(revision)
                .setNotificationControl(tc.MirrorMessage.NotificationControl.newBuilder().setEnable(allow))
                .build();
        reportingEnabled = ipcClient.send(response, epoch) && allow;
        stateChanged();
    }

    private void forwardNotification(StatusBarNotification sbn, NotificationAction action) {
        if (!isReporting() || sbn == null) return;
        String packageName = sbn.getPackageName();
        String key = sbn.getKey();
        if (TextUtils.isEmpty(key) || getPackageName().equals(packageName)) return;
        Notification notification = sbn.getNotification();
        if (action == NotificationAction.kNotifRemoved || notification == null || sbn.isOngoing()
                || (notification.flags & Notification.FLAG_GROUP_SUMMARY) != 0) {
            // A removal must cancel a delayed post and bypass the rate limiter.
            // Never re-send the old title/body during removal.
            PendingEvent pending = pendingEvents.remove(key);
            if (pending != null) handler.removeCallbacks(pending.sendTask);
            String handle = forwarded.remove(key);
            if (handle != null) {
                sendEvent(NotificationEvent.newBuilder().setKey(handle)
                        .setAction(NotificationAction.kNotifRemoved).build());
            }
            return;
        }
        PackageRateLimiter limiter = rateLimiters.get(packageName);
        if (limiter == null) {
            limiter = new PackageRateLimiter(PACKAGE_RATE_LIMIT_PER_SEC);
            rateLimiters.put(packageName, limiter);
        }
        if (!limiter.tryAcquire()) {
            return;
        }
        NotificationEvent event = buildEvent(sbn, notification, action);
        coalesceAndSend(key, event);
    }

    private NotificationEvent buildEvent(StatusBarNotification sbn, Notification notification,
            NotificationAction action) {
        NotificationEvent.Builder builder = NotificationEvent.newBuilder()
                .setPackageName(sbn.getPackageName())
                .setAppName(truncate(appLabelFor(sbn.getPackageName()), TITLE_MAX_CHARS))
                .setPostTime(sbn.getPostTime())
                .setAction(action);
        // In app-only mode, never fetch or serialize the title or text.
        if (!hideContent(this)) {
            try {
                Bundle extras = notification.extras;
                if (extras != null) {
                    builder.setTitle(truncate(extras.getCharSequence(Notification.EXTRA_TITLE), TITLE_MAX_CHARS));
                    builder.setText(truncate(extras.getCharSequence(Notification.EXTRA_TEXT), TEXT_MAX_CHARS));
                }
            } catch (RuntimeException ignored) {
                // Malformed extras from another app must not take down the listener.
                builder.clearTitle().clearText();
            }
        }
        return builder.build();
    }

    private String appLabelFor(String packageName) {
        String cached = appLabelCache.get(packageName);
        if (cached != null) {
            return cached;
        }
        String label;
        try {
            PackageManager pm = getPackageManager();
            label = pm.getApplicationLabel(pm.getApplicationInfo(packageName, 0)).toString();
        } catch (PackageManager.NameNotFoundException | RuntimeException e) {
            label = packageName;
        }
        appLabelCache.put(packageName, label);
        return label;
    }

    private static String truncate(CharSequence value, int maxChars) {
        if (value == null) {
            return "";
        }
        String str = value.toString();
        if (str.length() <= maxChars) return str;
        int end = Character.isHighSurrogate(str.charAt(maxChars - 1)) ? maxChars - 1 : maxChars;
        return str.substring(0, end);
    }

    /** Same-key updates within COALESCE_WINDOW_MS collapse into the latest one. */
    private void coalesceAndSend(String key, NotificationEvent event) {
        PendingEvent previous = pendingEvents.remove(key);
        if (previous != null) {
            handler.removeCallbacks(previous.sendTask);
        }
        if (pendingEvents.size() >= MAX_PENDING) {
            String oldest = pendingEvents.keySet().iterator().next();
            PendingEvent dropped = pendingEvents.remove(oldest);
            handler.removeCallbacks(dropped.sendTask);
        }
        PendingEvent pending = new PendingEvent();
        pending.event = event;
        pending.sendTask = () -> {
            pendingEvents.remove(key);
            String existing = forwarded.get(key);
            String handle = existing == null ? Long.toString(++nextHandle) : existing;
            if (sendEvent(pending.event.toBuilder().setKey(handle).build())) forwarded.put(key, handle);
        };
        pendingEvents.put(key, pending);
        handler.postDelayed(pending.sendTask, COALESCE_WINDOW_MS);
    }

    private boolean sendEvent(NotificationEvent event) {
        if (!isReporting()) return false;
        Message message = Message.newBuilder()
                .setType(MessageType.kNotificationEvent)
                .setSendIndex(revision)
                .setSendTime(System.currentTimeMillis())
                .setNotificationEvent(event)
                .build();
        return ipcClient.send(message, epoch);
    }

    private void cancelPendingEvents() {
        for (PendingEvent pending : pendingEvents.values()) {
            handler.removeCallbacks(pending.sendTask);
        }
        pendingEvents.clear();
        forwarded.clear();
    }

    /** Trailing-edge coalescing state for one notification key. */
    private static final class PendingEvent {
        NotificationEvent event;
        Runnable sendTask;
    }

    /** Token bucket: capacity tokens refilled per second; drops are counted. */
    private static final class PackageRateLimiter {
        private final int capacity;
        private double tokens;
        private long lastRefillMs;
        private long dropped;

        PackageRateLimiter(int capacityPerSec) {
            capacity = capacityPerSec;
            tokens = capacityPerSec;
            lastRefillMs = SystemClock.elapsedRealtime();
        }

        boolean tryAcquire() {
            long now = SystemClock.elapsedRealtime();
            long elapsedMs = now - lastRefillMs;
            if (elapsedMs > 0) {
                tokens = Math.min(capacity, tokens + elapsedMs * capacity / 1000.0);
                lastRefillMs = now;
            }
            if (tokens >= 1.0) {
                tokens -= 1.0;
                return true;
            }
            dropped++;
            return false;
        }

        long droppedCount() {
            return dropped;
        }
    }
}
