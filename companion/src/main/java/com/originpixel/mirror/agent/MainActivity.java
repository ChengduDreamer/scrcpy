package com.originpixel.mirror.agent;

import android.app.Activity;
import android.app.NotificationManager;
import android.content.ActivityNotFoundException;
import android.content.ComponentName;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Insets;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.RelativeLayout;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

/** Notification access is managed by Android. The switch is an independent local veto. */
public class MainActivity extends Activity {
    private final Runnable onStateChanged = this::render;
    private Switch allow;
    private Switch hideContent;
    private TextView privacy;
    private View grant;
    private TextView title;
    private TextView hint;
    private TextView permission;
    private TextView computer;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_main);
        configureSystemBars();
        findViewById(R.id.settings).setClipToOutline(true);
        Configuration config = getResources().getConfiguration();
        if (config.screenWidthDp / config.fontScale < 325) {
            stackDetails(findViewById(R.id.permission_details));
            stackDetails(findViewById(R.id.computer_details));
        }
        ((TextView) findViewById(R.id.version)).setText(getString(R.string.version, BuildConfig.VERSION_NAME));
        title = findViewById(R.id.state);
        hint = findViewById(R.id.hint);
        permission = findViewById(R.id.permission);
        computer = findViewById(R.id.computer);
        grant = findViewById(R.id.grant);
        grant.setOnClickListener(v -> openSettings());
        findViewById(R.id.access).setOnClickListener(v -> openSettings());
        privacy = findViewById(R.id.privacy);
        hideContent = findViewById(R.id.hide_content);
        hideContent.setSaveEnabled(false);
        hideContent.setOnClickListener(v -> {
            NotificationBridgeService.setHideContent(this, hideContent.isChecked());
            render();
        });
        allow = findViewById(R.id.allow);
        allow.setSaveEnabled(false); // the persisted preference is authoritative across recreation
        allow.setOnClickListener(v -> {
            NotificationBridgeService.setPaused(this, !allow.isChecked());
            render();
        });
    }

    private void stackDetails(RelativeLayout row) {
        TextView label = (TextView) row.getChildAt(0);
        TextView status = (TextView) row.getChildAt(1);
        status.setMaxWidth(Integer.MAX_VALUE);
        label.setLayoutParams(new RelativeLayout.LayoutParams(
                RelativeLayout.LayoutParams.MATCH_PARENT, RelativeLayout.LayoutParams.WRAP_CONTENT));
        RelativeLayout.LayoutParams params = new RelativeLayout.LayoutParams(
                RelativeLayout.LayoutParams.MATCH_PARENT, RelativeLayout.LayoutParams.WRAP_CONTENT);
        params.addRule(RelativeLayout.BELOW, label.getId());
        status.setLayoutParams(params);
    }

    @SuppressWarnings("deprecation") // Android 8–10 use the original window inset flags.
    private void configureSystemBars() {
        boolean night = (getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK)
                == Configuration.UI_MODE_NIGHT_YES;
        if (Build.VERSION.SDK_INT >= 30) {
            if (Build.VERSION.SDK_INT < 35) getWindow().setDecorFitsSystemWindows(false);
            int light = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            getWindow().getDecorView().post(() -> {
                if (!isDestroyed()) getWindow().getInsetsController().setSystemBarsAppearance(night ? 0 : light, light);
            });
        } else {
            int flags = View.SYSTEM_UI_FLAG_LAYOUT_STABLE | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN;
            if (!night) flags |= View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
            getWindow().getDecorView().setSystemUiVisibility(flags);
        }
        View screen = findViewById(R.id.screen);
        screen.setOnApplyWindowInsetsListener((view, insets) -> {
            int left, top, right, bottom;
            if (Build.VERSION.SDK_INT >= 30) {
                Insets safe = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
                left = safe.left;
                top = safe.top;
                right = safe.right;
                bottom = safe.bottom;
            } else {
                left = insets.getSystemWindowInsetLeft();
                top = insets.getSystemWindowInsetTop();
                right = insets.getSystemWindowInsetRight();
                bottom = insets.getSystemWindowInsetBottom();
            }
            int maxWidth = Math.round(560 * getResources().getDisplayMetrics().density);
            int gutter = Math.max(0, (getWindow().getDecorView().getWidth() - left - right - maxWidth) / 2);
            view.setPadding(left + gutter, top, right + gutter, bottom);
            return insets;
        });
    }

    @Override
    protected void onStart() {
        super.onStart();
        NotificationBridgeService.addObserver(onStateChanged);
    }

    @Override
    protected void onResume() {
        super.onResume();
        render();
    }

    @Override
    protected void onStop() {
        NotificationBridgeService.removeObserver(onStateChanged);
        super.onStop();
    }

    private boolean hasAccess() {
        ComponentName listener = new ComponentName(this, NotificationBridgeService.class);
        try {
            if (Build.VERSION.SDK_INT >= 27) {
                return getSystemService(NotificationManager.class).isNotificationListenerAccessGranted(listener);
            }
            String enabled = Settings.Secure.getString(getContentResolver(), "enabled_notification_listeners");
            if (enabled != null) {
                for (String key : enabled.split(":")) {
                    if (listener.equals(ComponentName.unflattenFromString(key))) return true;
                }
            }
        } catch (SecurityException ignored) {
            NotificationBridgeService service = NotificationBridgeService.peekInstance();
            return service != null && service.isListenerBound();
        }
        return false;
    }

    private void openSettings() {
        try {
            startActivity(new Intent(Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS));
        } catch (ActivityNotFoundException | SecurityException e) {
            Toast.makeText(this, R.string.settings_unavailable, Toast.LENGTH_LONG).show();
            try {
                startActivity(new Intent(Settings.ACTION_SETTINGS));
            } catch (ActivityNotFoundException | SecurityException ignored) {
                // Some managed devices also restrict the top-level Settings activity.
            }
        }
    }

    private void render() {
        NotificationBridgeService service = NotificationBridgeService.peekInstance();
        boolean access = hasAccess();
        boolean bound = access && service != null && service.isListenerBound();
        boolean paired = bound && service.isPaired();
        boolean paused = NotificationBridgeService.isPaused(this);
        boolean hide = NotificationBridgeService.hideContent(this);
        hideContent.setChecked(hide);
        privacy.setText(hide ? R.string.privacy_hidden : R.string.privacy);
        int heading;
        int message;
        int color = R.color.ink;
        if (!access) {
            heading = R.string.permission_title;
            message = hide ? R.string.permission_hidden_hint : R.string.permission_hint;
        } else if (paused) {
            heading = R.string.paused_title;
            message = R.string.paused_hint;
            color = R.color.paused;
        } else if (!bound) {
            heading = R.string.binding_title;
            message = R.string.binding_hint;
        } else if (paired && service.isReporting()) {
            heading = R.string.active_title;
            message = hide ? R.string.active_hidden_hint : R.string.active_hint;
            color = R.color.active;
        } else {
            heading = R.string.waiting_title;
            message = R.string.waiting_hint;
        }
        grant.setVisibility(!access || (!bound && !paused) ? View.VISIBLE : View.GONE);
        title.setText(heading);
        title.setTextColor(getColor(color));
        hint.setText(message);
        permission.setText(access ? R.string.granted : R.string.denied);
        permission.setTextColor(getColor(access ? R.color.active : R.color.blue));
        computer.setText(paired ? R.string.connected : R.string.offline);
        computer.setTextColor(getColor(paired ? R.color.active : R.color.body));
        allow.setEnabled(access);
        allow.setChecked(access && !paused);
        allow.setAlpha(access ? 1f : 0.6f);
    }
}
