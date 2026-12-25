package cn.crossdesk.mobile;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.os.Build;
import android.os.Process;

import java.util.ArrayDeque;
import java.util.concurrent.TimeUnit;

final class AudioPlayer implements AutoCloseable {
    interface NativeAudioBridge {
        boolean start();
        void stop();
        void setEnabled(boolean enabled);
        void setVolume(float volume);
        void setFocusState(boolean paused, float duckGain);
    }

    private static final int SAMPLE_RATE = 48_000;
    private static final int CHANNEL_COUNT = 2;
    private static final int CHANNEL_MASK = AudioFormat.CHANNEL_OUT_STEREO;
    private static final int BYTES_PER_FRAME = CHANNEL_COUNT * 2;
    private static final int START_FRAMES = SAMPLE_RATE * 12 / 1000;
    private static final int MAX_QUEUED_BYTES = SAMPLE_RATE * BYTES_PER_FRAME * 80 / 1000;
    private static final float NORMAL_DUCK = 1.0f;
    private static final float DUCKED_GAIN = 0.2f;

    private final Context appContext;
    private final AudioManager audioManager;
    private final AudioFocusRequest focusRequest;
    private final Runnable onBecomingNoisy;
    private final NativeAudioBridge nativeBridge;
    private final boolean nativeActive;
    private final Object focusLock = new Object();
    private boolean receiverRegistered;
    private boolean hasFocus;

    private final ArrayDeque<byte[]> queue = new ArrayDeque<>();
    private int queuedBytes;
    private boolean enabled = true;
    private boolean focusPaused;
    private volatile float userVolume = 1.0f;
    private volatile float focusDuck = NORMAL_DUCK;
    private volatile boolean closed;
    private volatile long generation;
    private final Thread thread;

    private final BroadcastReceiver noisyReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            if (intent == null || !AudioManager.ACTION_AUDIO_BECOMING_NOISY.equals(intent.getAction())) return;
            synchronized (AudioPlayer.this) {
                if (closed || !enabled) return;
                focusPaused = true;
                invalidate();
                syncNativeFocusLocked();
            }
            abandonFocus();
            if (onBecomingNoisy != null) onBecomingNoisy.run();
        }
    };

    AudioPlayer() {
        this(null, null, null, 1.0f);
    }

    AudioPlayer(Context context, Runnable onBecomingNoisy) {
        this(context, onBecomingNoisy, null, 1.0f);
    }

    AudioPlayer(Context context, Runnable onBecomingNoisy, NativeAudioBridge nativeBridge, float initialVolume) {
        this.appContext = context == null ? null : context.getApplicationContext();
        this.onBecomingNoisy = onBecomingNoisy;
        this.nativeBridge = nativeBridge;
        this.userVolume = clampVolume(initialVolume);
        this.audioManager = appContext == null ? null : appContext.getSystemService(AudioManager.class);
        this.focusRequest = audioManager == null ? null : new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                .setAudioAttributes(audioAttributes())
                .setAcceptsDelayedFocusGain(true)
                .setWillPauseWhenDucked(false)
                .setOnAudioFocusChangeListener(this::onAudioFocusChange)
                .build();
        boolean startedNative = false;
        if (nativeBridge != null) {
            nativeBridge.setVolume(this.userVolume);
            nativeBridge.setEnabled(true);
            nativeBridge.setFocusState(false, NORMAL_DUCK);
            startedNative = nativeBridge.start();
        }
        this.nativeActive = startedNative;
        this.thread = nativeActive ? null : new Thread(this::play, "CrossDeck audio");
        registerNoisyReceiver();
        requestFocus();
        if (this.thread != null) this.thread.start();
    }

    private static float clampVolume(float value) {
        if (!Float.isFinite(value)) return 1.0f;
        return Math.max(0.0f, Math.min(1.0f, value));
    }

    boolean isNativeActive() {
        return nativeActive;
    }

    private void syncNativeFocusLocked() {
        if (nativeActive && nativeBridge != null) {
            nativeBridge.setFocusState(focusPaused, focusDuck);
        }
    }

    private void registerNoisyReceiver() {
        if (appContext == null) return;
        synchronized (focusLock) {
            if (closed || receiverRegistered) return;
            IntentFilter filter = new IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY);
            try {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    appContext.registerReceiver(noisyReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
                } else {
                    appContext.registerReceiver(noisyReceiver, filter);
                }
                receiverRegistered = true;
            } catch (RuntimeException ignored) {
            }
        }
    }

    private void unregisterNoisyReceiver() {
        if (appContext == null) return;
        synchronized (focusLock) {
            if (!receiverRegistered) return;
            receiverRegistered = false;
            try {
                appContext.unregisterReceiver(noisyReceiver);
            } catch (IllegalArgumentException ignored) {
            }
        }
    }

    private void requestFocus() {
        if (audioManager == null || focusRequest == null) return;
        synchronized (focusLock) {
            if (closed) return;
            int result;
            try {
                result = audioManager.requestAudioFocus(focusRequest);
            } catch (RuntimeException ignored) {
                return;
            }
            if (closed) {
                try {
                    audioManager.abandonAudioFocusRequest(focusRequest);
                } catch (RuntimeException ignored) {
                }
                hasFocus = false;
                return;
            }
            if (result == AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
                hasFocus = true;
                synchronized (this) {
                    if (!closed && enabled) {
                        focusPaused = false;
                        focusDuck = NORMAL_DUCK;
                        syncNativeFocusLocked();
                        notifyAll();
                    }
                }
            } else {
                hasFocus = false;
                synchronized (this) {
                    if (!closed) {
                        focusPaused = true;
                        invalidate();
                        syncNativeFocusLocked();
                    }
                }
            }
        }
    }

    private void abandonFocus() {
        if (audioManager == null || focusRequest == null) return;
        synchronized (focusLock) {
            if (!hasFocus && !closed) return;
            hasFocus = false;
            try {
                audioManager.abandonAudioFocusRequest(focusRequest);
            } catch (RuntimeException ignored) {
            }
        }
    }

    private void onAudioFocusChange(int focusChange) {
        synchronized (this) {
            if (closed) return;
            switch (focusChange) {
                case AudioManager.AUDIOFOCUS_GAIN -> {
                    focusDuck = NORMAL_DUCK;
                    focusPaused = false;
                    syncNativeFocusLocked();
                    notifyAll();
                }
                case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                    focusDuck = DUCKED_GAIN;
                    syncNativeFocusLocked();
                    notifyAll();
                }
                case AudioManager.AUDIOFOCUS_LOSS_TRANSIENT,
                     AudioManager.AUDIOFOCUS_LOSS -> {
                    focusPaused = true;
                    invalidate();
                    syncNativeFocusLocked();
                }
                default -> {
                }
            }
        }
        if (focusChange == AudioManager.AUDIOFOCUS_LOSS) {
            synchronized (focusLock) {
                hasFocus = false;
            }
        } else if (focusChange == AudioManager.AUDIOFOCUS_GAIN) {
            synchronized (focusLock) {
                if (!closed) hasFocus = true;
            }
        }
    }

    synchronized void offer(byte[] pcm) {
        if (nativeActive || !enabled || focusPaused || closed || pcm == null || pcm.length == 0 ||
                pcm.length % BYTES_PER_FRAME != 0 || pcm.length > MAX_QUEUED_BYTES) return;
        while (queuedBytes + pcm.length > MAX_QUEUED_BYTES) queuedBytes -= queue.removeFirst().length;
        queue.addLast(pcm);
        queuedBytes += pcm.length;
        notifyAll();
    }

    synchronized boolean isEnabled() { return enabled; }

    float getVolume() { return userVolume; }

    void setVolume(float value) {
        float clamped = clampVolume(value);
        synchronized (this) {
            if (closed) return;
            userVolume = clamped;
            if (nativeActive && nativeBridge != null) {
                nativeBridge.setVolume(clamped);
            }
            notifyAll();
        }
    }

    void setEnabled(boolean value) {
        boolean needsFocus = false;
        synchronized (this) {
            if (closed) return;
            boolean changed = enabled != value;
            enabled = value;
            if (nativeActive && nativeBridge != null) {
                nativeBridge.setEnabled(value);
            }
            if (!value) {
                focusPaused = false;
                invalidate();
                syncNativeFocusLocked();
            } else if (changed || focusPaused) {
                focusPaused = false;
                focusDuck = NORMAL_DUCK;
                syncNativeFocusLocked();
                needsFocus = true;
            }
        }
        if (!value) {
            abandonFocus();
        } else if (needsFocus) {
            requestFocus();
        }
    }

    private float effectiveVolume() {
        return userVolume * focusDuck;
    }

    // Called under this player's monitor. Wake the writer even when no more PCM arrives.
    private void invalidate() {
        generation++;
        queue.clear();
        queuedBytes = 0;
        notifyAll();
    }

    private static AudioAttributes audioAttributes() {
        return new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE)
                .build();
    }

    private static AudioTrack createTrack(int performanceMode) {
        int minimum = AudioTrack.getMinBufferSize(SAMPLE_RATE, CHANNEL_MASK,
                AudioFormat.ENCODING_PCM_16BIT);
        int bufferBytes = Math.max(minimum, START_FRAMES * BYTES_PER_FRAME);
        AudioTrack track = new AudioTrack.Builder()
                .setAudioAttributes(audioAttributes())
                .setAudioFormat(new AudioFormat.Builder()
                        .setSampleRate(SAMPLE_RATE)
                        .setChannelMask(CHANNEL_MASK)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .build())
                .setBufferSizeInBytes(bufferBytes)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setPerformanceMode(performanceMode)
                .build();
        if (track.getState() != AudioTrack.STATE_INITIALIZED) {
            track.release();
            throw new IllegalStateException("AudioTrack failed to initialize");
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            int capacity = track.getBufferCapacityInFrames();
            track.setStartThresholdInFrames(capacity > 0 ? Math.min(START_FRAMES, capacity) : START_FRAMES);
        }
        return track;
    }

    private static AudioTrack openTrackSafely() {
        try {
            return createTrack(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
        } catch (IllegalArgumentException | IllegalStateException | UnsupportedOperationException ignored) {
            try {
                return createTrack(AudioTrack.PERFORMANCE_MODE_NONE);
            } catch (IllegalArgumentException | IllegalStateException | UnsupportedOperationException ignoredFallback) {
                return null;
            }
        }
    }

    private static void releaseTrack(AudioTrack track) {
        if (track == null) return;
        try {
            track.release();
        } catch (RuntimeException ignored) {
        }
    }

    private synchronized byte[] take(long current, boolean playing) throws InterruptedException {
        // After a quiet gap, stop() drains even a short clip below the track's start threshold.
        long deadline = System.nanoTime() + TimeUnit.MILLISECONDS.toNanos(60);
        while (!closed && current == generation && queue.isEmpty()) {
            if (playing) {
                long remaining = deadline - System.nanoTime();
                if (remaining <= 0) return null;
                TimeUnit.NANOSECONDS.timedWait(this, remaining);
            } else {
                wait();
            }
        }
        if (closed || current != generation) return null;
        byte[] data = queue.removeFirst();
        queuedBytes -= data.length;
        return data;
    }

    private void play() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_AUDIO);
        AudioTrack track = null;
        float appliedVolume = -1f;
        try {
            long current = 0;
            boolean playing = false;
            while (true) {
                byte[] data = take(current, playing);
                if (closed || current != generation) {
                    if (track != null) {
                        try {
                            track.pause();
                            track.flush();
                        } catch (IllegalStateException ignored) {
                            releaseTrack(track);
                            track = null;
                            appliedVolume = -1f;
                        }
                    }
                    if (closed) break;
                    playing = false;
                    current = generation;
                    continue;
                }
                if (data == null) {
                    if (track != null) {
                        try {
                            track.stop();
                        } catch (IllegalStateException ignored) {
                            releaseTrack(track);
                            track = null;
                            appliedVolume = -1f;
                        }
                    }
                    playing = false;
                    continue;
                }
                if (track == null) {
                    track = openTrackSafely();
                    appliedVolume = -1f;
                    if (track == null) {
                        synchronized (this) {
                            queue.clear();
                            queuedBytes = 0;
                            if (!closed && current == generation) wait(250);
                        }
                        continue;
                    }
                }
                float targetVolume = effectiveVolume();
                if (targetVolume != appliedVolume) {
                    try {
                        track.setVolume(targetVolume);
                        appliedVolume = targetVolume;
                    } catch (IllegalStateException ignored) {
                        releaseTrack(track);
                        track = null;
                        playing = false;
                        appliedVolume = -1f;
                        continue;
                    }
                }
                if (!playing) {
                    try {
                        track.play();
                        playing = true;
                    } catch (IllegalStateException ignored) {
                        releaseTrack(track);
                        track = null;
                        playing = false;
                        appliedVolume = -1f;
                        synchronized (this) {
                            queue.clear();
                            queuedBytes = 0;
                            if (!closed && current == generation) wait(100);
                        }
                        continue;
                    }
                }
                int offset = 0;
                boolean deadTrack = false;
                while (offset < data.length && current == generation && !closed) {
                    float latestVolume = effectiveVolume();
                    if (latestVolume != appliedVolume) {
                        try {
                            track.setVolume(latestVolume);
                            appliedVolume = latestVolume;
                        } catch (IllegalStateException ignored) {
                            deadTrack = true;
                            break;
                        }
                    }
                    int written = track.write(data, offset, data.length - offset, AudioTrack.WRITE_NON_BLOCKING);
                    if (written == AudioTrack.ERROR_DEAD_OBJECT) {
                        deadTrack = true;
                        break;
                    }
                    if (written < 0) break;
                    if (written == 0) {
                        synchronized (this) {
                            if (!closed && current == generation) wait(2);
                        }
                    }
                    offset += written;
                }
                if (deadTrack) {
                    releaseTrack(track);
                    track = null;
                    playing = false;
                    appliedVolume = -1f;
                    synchronized (this) {
                        queue.clear();
                        queuedBytes = 0;
                        if (!closed && current == generation) wait(80);
                    }
                }
            }
        } catch (InterruptedException ignored) {
            Thread.currentThread().interrupt();
        } finally {
            releaseTrack(track);
        }
    }

    @Override public void close() {
        synchronized (this) {
            if (closed) return;
            closed = true;
            invalidate();
        }
        if (nativeActive && nativeBridge != null) {
            nativeBridge.stop();
        }
        unregisterNoisyReceiver();
        abandonFocus();
    }
}
