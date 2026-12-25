package cn.crossdesk.mobile;

/**
 * 双指平移转鼠标滚轮的状态机（支持轻量平滑惯性滚轮，触屏即停）。
 *
 * <p>方向为自然滚动（内容跟手）：手指左移 → 横向 +1，手指下移 → 纵向 +1，
 * 与 Windows 滚轮正方向一致。累计距离达到整格才发送，同一时刻只使用一个轴；
 * 连续而明确的转向可换轴。快甩抬手时提供短距平滑惯性衰减，触屏立即中止。
 */
final class TwoFingerScroll {
    private enum Axis { UNKNOWN, HORIZONTAL, VERTICAL }
    private static final float AXIS_LOCK_FRACTION = .25f;
    private static final float TURN_DOMINANCE_RATIO = 1.5f;
    private static final float MIN_FLING_VELOCITY_PX_PER_MS = 0.45f;
    private static final float MAX_FLING_VELOCITY_PX_PER_MS = 3.2f;
    private static final float STOP_FLING_VELOCITY_PX_PER_MS = 0.06f;
    private static final double FLING_DECAY_TAU_MS = 115.0;
    private static final long MAX_FLING_DURATION_MS = 360L;
    private static final long MAX_VELOCITY_STALE_MS = 75L;

    private final float notch;
    private Axis axis = Axis.UNKNOWN;
    private float initialX, initialY;
    private float activeDistance, turnDistance;

    // Velocity & inertial fling tracking along the locked axis.
    private float velocityPxPerMs;
    private long lastSampleTimeMs = -1;
    private int timedSampleCount;
    private boolean flinging;
    private long flingStartTimeMs, flingLastStepMs;

    TwoFingerScroll(float notch) { this.notch = Math.max(1, notch); }

    void reset() {
        initialX = initialY = activeDistance = turnDistance = 0;
        axis = Axis.UNKNOWN;
        velocityPxPerMs = 0;
        lastSampleTimeMs = -1;
        timedSampleCount = 0;
        flinging = false;
    }

    void stopFling() {
        flinging = false;
        velocityPxPerMs = 0;
    }

    boolean isFlinging() {
        return flinging;
    }

    /** dx 以手指左移为正，dy 以手指下移为正。 */
    void add(float dx, float dy) {
        if (axis == Axis.UNKNOWN) {
            initialX += dx;
            initialY += dy;
            if (Math.max(Math.abs(initialX), Math.abs(initialY)) >= notch * AXIS_LOCK_FRACTION) {
                axis = Math.abs(initialX) >= Math.abs(initialY) ? Axis.HORIZONTAL : Axis.VERTICAL;
                activeDistance = axis == Axis.HORIZONTAL ? initialX : initialY;
            }
            return;
        }
        if (dx == 0 && dy == 0) return;

        float along = axis == Axis.HORIZONTAL ? dx : dy;
        float across = axis == Axis.HORIZONTAL ? dy : dx;
        if (Math.abs(across) > TURN_DOMINANCE_RATIO * Math.abs(along)) {
            // 只保留连续且同号的强旁轴位移；反向抖动不参与累计。
            if ((turnDistance < 0) != (across < 0)) turnDistance = 0;
            turnDistance += across;
            if (Math.abs(turnDistance) >= notch) {
                axis = axis == Axis.HORIZONTAL ? Axis.VERTICAL : Axis.HORIZONTAL;
                activeDistance = turnDistance; // 丢弃原轴余量，不把早先的旁轴噪声带过来。
                turnDistance = 0;
                velocityPxPerMs = 0;
                timedSampleCount = 0;
            }
        } else {
            turnDistance = 0;
            activeDistance += along;
        }
    }

    /** 带时间戳的增量输入，用于记录抬手瞬间的平滑惯性速度。 */
    void add(float dx, float dy, long timeMs) {
        flinging = false;
        Axis prevAxis = axis;
        add(dx, dy);
        if (axis == Axis.UNKNOWN) {
            lastSampleTimeMs = timeMs;
            return;
        }
        if (prevAxis != axis) {
            velocityPxPerMs = 0;
            timedSampleCount = 0;
            lastSampleTimeMs = timeMs;
            return;
        }
        if (lastSampleTimeMs >= 0 && timeMs > lastSampleTimeMs) {
            long dt = Math.min(64L, timeMs - lastSampleTimeMs);
            float along = axis == Axis.HORIZONTAL ? dx : dy;
            if (dt >= 4L && along != 0) {
                float instant = along / dt;
                velocityPxPerMs = timedSampleCount == 0
                        ? instant : velocityPxPerMs * 0.65f + instant * 0.35f;
                timedSampleCount++;
            }
        }
        lastSampleTimeMs = timeMs;
    }

    /** 手指离开屏幕时按末速度尝试进入短距惯性衰减。 */
    boolean beginFling(long nowMs) {
        if (axis == Axis.UNKNOWN || timedSampleCount < 2 || lastSampleTimeMs < 0
                || nowMs - lastSampleTimeMs > MAX_VELOCITY_STALE_MS) {
            stopFling();
            return false;
        }
        float speed = Math.abs(velocityPxPerMs);
        if (!Float.isFinite(speed) || speed < MIN_FLING_VELOCITY_PX_PER_MS) {
            stopFling();
            return false;
        }
        velocityPxPerMs = Math.copySign(Math.min(speed, MAX_FLING_VELOCITY_PX_PER_MS), velocityPxPerMs);
        flinging = true;
        flingStartTimeMs = flingLastStepMs = nowMs;
        return true;
    }

    /** 推进一帧惯性滚动，返回是否仍需继续动画。 */
    boolean stepFling(long nowMs) {
        if (!flinging || axis == Axis.UNKNOWN) return false;
        if (nowMs - flingStartTimeMs >= MAX_FLING_DURATION_MS) {
            stopFling();
            return false;
        }
        long dt = Math.max(1L, Math.min(50L, nowMs - flingLastStepMs));
        flingLastStepMs = nowMs;
        float decay = (float) Math.exp(-dt / FLING_DECAY_TAU_MS);
        float avgVelocity = velocityPxPerMs * (1f + decay) * 0.5f;
        activeDistance += avgVelocity * dt;
        velocityPxPerMs *= decay;
        if (Math.abs(velocityPxPerMs) < STOP_FLING_VELOCITY_PX_PER_MS) {
            stopFling();
            return false;
        }
        return true;
    }

    /** 取走已攒够的横向整格；未锁定横向时返回 0。 */
    int takeHorizontal() { return take(Axis.HORIZONTAL); }

    /** 取走已攒够的纵向整格；未锁定纵向时返回 0。 */
    int takeVertical() { return take(Axis.VERTICAL); }

    private int take(Axis requested) {
        if (axis != requested) return 0;
        int steps = (int) (activeDistance / notch);
        activeDistance -= steps * notch;
        return steps;
    }
}
