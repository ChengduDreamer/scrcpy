package com.genymobile.scrcpy.video;

import android.media.MediaCodec;
import android.os.Bundle;

import java.util.concurrent.atomic.AtomicBoolean;

public class CaptureReset implements SurfaceCapture.CaptureListener {

    private final AtomicBoolean reset = new AtomicBoolean();

    // Current instance of MediaCodec to "interrupt" on reset
    private MediaCodec runningMediaCodec;

    public boolean consumeReset() {
        return reset.getAndSet(false);
    }

    public synchronized void reset() {
        reset.set(true);
        if (runningMediaCodec != null) {
            try {
                runningMediaCodec.signalEndOfInputStream();
            } catch (IllegalStateException e) {
                // ignore
            }
        }
    }

    @Override
    public synchronized void onKeyFrameRequested() {
        // A newly created encoder emits a key frame already. Do not race its stop/reset.
        if (runningMediaCodec == null || reset.get()) {
            return;
        }
        Bundle options = new Bundle();
        options.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
        try {
            runningMediaCodec.setParameters(options);
        } catch (RuntimeException e) {
            // Vendor codecs may ignore or reject dynamic parameters. The PC
            // falls back to a capture reset if no key frame arrives.
        }
    }

    public synchronized void setRunningMediaCodec(MediaCodec runningMediaCodec) {
        this.runningMediaCodec = runningMediaCodec;
    }

    @Override
    public void onInvalidated() {
        reset();
    }
}
