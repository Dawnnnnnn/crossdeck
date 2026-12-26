package cn.crossdesk.mobile;

import android.content.SharedPreferences;
import java.util.HashMap;
import java.util.Map;
import org.json.JSONObject;

/** Per-session requests, scenario presets and acknowledgements for remote video settings. */
final class RemoteVideoSettings {
    private static final int UNSET_QUALITY = -1;
    static final int MIN_QUALITY = 0;
    static final int LEGACY_MAX_QUALITY = 2;
    static final int MAX_QUALITY = 4;
    static final int DEFAULT_FALLBACK_QUALITY = 2;
    static final int DEFAULT_FRAME_RATE_VALUE = 60;
    static final String DEFAULT_QUALITY = "defaultVideoQuality";
    static final String DEFAULT_FRAME_RATE = "defaultVideoFrameRate";
    static final String VIDEO_PREFERENCE = "videoPreference";
    static final String DATA_SAVER_MIGRATED_KEY = "videoSettingsDataSaverMigratedV1";
    static final int SAVE_QUALITY = 1, SAVE_FRAME_RATE = 2, SAVE_PREFERENCE = 4;
    static final int PREFERENCE_SMOOTHNESS = 0, PREFERENCE_CLARITY = 1, PREFERENCE_BALANCED = 2;

    enum Preset {
        BALANCED("智能均衡", "日常办公与多任务，兼顾清晰与流畅"),
        OFFICE_TEXT("办公文字", "写代码、文档与表格，优先原生清晰度"),
        CINEMA_ORIGINAL("影视原画", "影音娱乐与细节审看，高码率原画质"),
        ESPORTS("极速电竞", "游戏与高刷操控，优先帧率与低延迟");

        final String titleKey;
        final String subtitleKey;

        Preset(String titleKey, String subtitleKey) {
            this.titleKey = titleKey;
            this.subtitleKey = subtitleKey;
        }

        String title() { return L10n.tr(titleKey); }
        String subtitle() { return L10n.tr(subtitleKey); }
    }

    static Values valuesForPreset(Preset preset, int recommendedQuality,
                                  boolean highFrameRate, boolean extendedQuality) {
        int rec = Math.max(MIN_QUALITY, Math.min(LEGACY_MAX_QUALITY, recommendedQuality));
        return switch (preset) {
            case BALANCED -> new Values(Math.max(rec, 1), 60, PREFERENCE_CLARITY);
            case OFFICE_TEXT -> new Values(extendedQuality ? 3 : LEGACY_MAX_QUALITY, 60, PREFERENCE_CLARITY);
            case CINEMA_ORIGINAL -> new Values(extendedQuality ? 4 : LEGACY_MAX_QUALITY, 60, PREFERENCE_CLARITY);
            case ESPORTS -> new Values(extendedQuality ? 3 : LEGACY_MAX_QUALITY, highFrameRate ? 120 : 60, PREFERENCE_SMOOTHNESS);
        };
    }

    static boolean isLegacyDataSaverValues(int quality, int frameRate, int preference) {
        return preference == PREFERENCE_SMOOTHNESS && quality == MIN_QUALITY && frameRate == 30;
    }

    static boolean migrateLegacyDefaults(SharedPreferences defaults) {
        if (defaults == null || defaults.getBoolean(DATA_SAVER_MIGRATED_KEY, false)) {
            return false;
        }
        int preference = defaults.getInt(VIDEO_PREFERENCE, PREFERENCE_CLARITY);
        int quality = defaults.getInt(DEFAULT_QUALITY, UNSET_QUALITY);
        int frameRate = defaults.getInt(DEFAULT_FRAME_RATE, DEFAULT_FRAME_RATE_VALUE);
        SharedPreferences.Editor editor = defaults.edit().putBoolean(DATA_SAVER_MIGRATED_KEY, true);
        boolean migrated = isLegacyDataSaverValues(quality, frameRate, preference);
        if (migrated) {
            editor.remove(DEFAULT_QUALITY)
                    .putInt(DEFAULT_FRAME_RATE, DEFAULT_FRAME_RATE_VALUE)
                    .putInt(VIDEO_PREFERENCE, PREFERENCE_CLARITY);
        }
        editor.apply();
        return migrated;
    }

    private static SharedPreferences ensureMigrated(SharedPreferences defaults) {
        migrateLegacyDefaults(defaults);
        return defaults;
    }

    Values presetValues(Preset preset) {
        return valuesForPreset(preset, recommendedQuality, highFrameRate, extendedQuality);
    }

    static Values valuesForPreset(Preset preset) {
        return valuesForPreset(preset, DEFAULT_FALLBACK_QUALITY, true, true);
    }

    static Preset matchingPreset(Values values, int recommendedQuality,
                                 boolean highFrameRate, boolean extendedQuality) {
        if (values == null) return null;
        for (Preset preset : Preset.values()) {
            Values target = valuesForPreset(preset, recommendedQuality, highFrameRate, extendedQuality);
            if (target.quality == values.quality && target.frameRate == values.frameRate
                    && target.preference == values.preference) {
                return preset;
            }
        }
        return null;
    }

    static Preset matchingPreset(Values values) {
        return matchingPreset(values, DEFAULT_FALLBACK_QUALITY, true, true);
    }

    private static String bi(String zh, String en) {
        return L10n.isChinese() ? zh : en;
    }

    static String qualityLabel(int quality) {
        return switch (quality) {
            case 0 -> L10n.tr("低") + " (4M)";
            case 1 -> L10n.tr("中") + " (10M)";
            case 2 -> L10n.tr("高") + " (20M)";
            case 3 -> bi("超清 (35M)", "Ultra (35M)");
            case 4 -> bi("原画 (50M)", "Original (50M)");
            default -> L10n.tr("高") + " (20M)";
        };
    }

    static String[] qualityLabels() {
        return new String[]{
                qualityLabel(0),
                qualityLabel(1),
                qualityLabel(2),
                qualityLabel(3),
                qualityLabel(4)
        };
    }

    static int clampQualityForHost(int quality, boolean hostSupportsExtendedQuality) {
        int max = hostSupportsExtendedQuality ? MAX_QUALITY : LEGACY_MAX_QUALITY;
        return Math.max(MIN_QUALITY, Math.min(max, quality));
    }

    static String legacyQualityNotice() {
        return bi("当前被控端不支持超清/原画，选择更高档位将自动按 高 (20M) 协商。",
                "Current host does not support Ultra/Original; higher tiers automatically negotiate as High (20M).");
    }

    static String legacyQualityNegotiatedToast() {
        return bi("当前被控端不支持超清/原画，已自动按 高 (20M) 协商。",
                "Current host does not support Ultra/Original; negotiated as High (20M).");
    }

    static String settingsQualityHint() {
        return bi("默认按屏幕尺寸推荐画质。连接旧版被控端时，超清/原画将自动按 高 (20M) 协商。",
                "Defaults to a screen-appropriate quality. On legacy hosts, Ultra/Original automatically negotiate as High (20M).");
    }

    static String[] preferences(){return new String[]{L10n.tr("帧率优先"),L10n.tr("画质优先"),L10n.tr("平衡")};}
    static String[] details(){return new String[]{
        L10n.tr("优先保持画面流畅，带宽或编码压力较大时会更积极地降低分辨率。"),
        L10n.tr("始终保持较高分辨率，带宽不足时通过降低帧率来保证画面清晰度。"),
        L10n.tr("兼顾清晰度和流畅度，只在持续压力下逐步降低分辨率。")};}
    static boolean validFrameRate(long rate) {
        return rate == 30 || rate == 60 || rate == 120 || rate == 144;
    }
    static final class Values {
        final int quality,frameRate,preference;
        Values(int quality,int frameRate,int preference){this.quality=quality;this.frameRate=frameRate;this.preference=preference;}
        boolean valid(){return quality>=MIN_QUALITY&&quality<=MAX_QUALITY&&validFrameRate(frameRate)&&preference>=0&&preference<=2;}
        JSONObject status(long requestId,boolean accepted){
            try{return new JSONObject().put("type",12).put("video_settings",new JSONObject().put("quality",quality).put("frame_rate",frameRate).put("preference",preference).put("request_id",requestId).put("accepted",accepted));}
            catch(org.json.JSONException impossible){throw new IllegalStateException(impossible);}
        }
    }
    boolean supported,highFrameRate,extendedQuality,pending,failed;
    Values selection,applied;
    // Until the first acknowledgement, applied holds only the mobile fallback.
    long requestId, appliedRequestId = -1;
    private final Values initial;
    final int recommendedQuality;
    Values lastRequested;
    int lastSaveFields;
    private final Map<Long, Integer> outstanding = new HashMap<>();
    private SharedPreferences defaults;

    RemoteVideoSettings(SharedPreferences defaults, int displayLongEdge) {
        this(defaults == null ? PREFERENCE_CLARITY
                        : ensureMigrated(defaults).getInt(VIDEO_PREFERENCE, PREFERENCE_CLARITY),
                displayLongEdge,
                defaults == null ? UNSET_QUALITY : defaults.getInt(DEFAULT_QUALITY, UNSET_QUALITY),
                defaults == null ? DEFAULT_FRAME_RATE_VALUE
                        : defaults.getInt(DEFAULT_FRAME_RATE, DEFAULT_FRAME_RATE_VALUE));
        this.defaults = defaults;
    }
    RemoteVideoSettings(int preference){this(preference,1920);}
    RemoteVideoSettings(int preference,int displayLongEdge){
        this(preference, displayLongEdge, UNSET_QUALITY, DEFAULT_FRAME_RATE_VALUE);
    }
    RemoteVideoSettings(int preference, int displayLongEdge, int quality, int frameRate) {
        // Start within common mobile decoder limits. Hardware availability and
        // maximum resolution vary, and AV1 may still need software fallback.
        // Small screens need no more than 720p; larger screens start at 1080p.
        recommendedQuality = displayLongEdge > 0 && displayLongEdge <= 1280 ? 0 : 1;
        int policy = preference >= 0 && preference <= 2 ? preference : 1;
        applied = new Values(recommendedQuality, DEFAULT_FRAME_RATE_VALUE, policy);
        initial = new Values(quality >= MIN_QUALITY && quality <= MAX_QUALITY ? quality : recommendedQuality,
                validFrameRate(frameRate) ? frameRate : DEFAULT_FRAME_RATE_VALUE, policy);
        selection = initial;
    }
    Preset activePreset() {
        return matchingPreset(selection, recommendedQuality, highFrameRate, extendedQuality);
    }
    boolean isLegacyQualityHost() { return supported && !extendedQuality; }
    void setSupported(boolean value){setSupported(value,false,false);}
    void setSupported(boolean value, boolean high) { setSupported(value, high, false); }
    void setSupported(boolean value, boolean high, boolean extended) {
        boolean lostHighRate = highFrameRate && !high;
        boolean lostExtendedQuality = extendedQuality && !extended;
        supported = value;
        highFrameRate = value && high;
        extendedQuality = value && extended;
        if (!value || lostHighRate || lostExtendedQuality) {
            outstanding.clear();
            pending = failed = false;
        }
        if (!pending) selection = confirmedOrDefault();
    }
    Values normalizeForHost(Values value) {
        if (value == null) return null;
        int quality = supported ? clampQualityForHost(value.quality, extendedQuality) : value.quality;
        int rate = supported && !highFrameRate && value.frameRate > 60 ? 60 : value.frameRate;
        return quality != value.quality || rate != value.frameRate
                ? new Values(quality, rate, value.preference) : value;
    }
    private Values confirmedOrDefault() {
        Values value = appliedRequestId < 0 ? initial : applied;
        return normalizeForHost(value);
    }
    long begin(Values value) { return begin(value, 0); }
    long begin(Values value, int saveFields) {
        if (!supported || value == null || !value.valid() || (!highFrameRate && value.frameRate > 60)) return -1;
        Values effective = normalizeForHost(value);
        int effectiveSave = effective.quality != value.quality ? (saveFields & ~SAVE_QUALITY) : saveFields;
        // Every request sends the whole selection, including edits still awaiting a reply.
        lastSaveFields = (pending ? lastSaveFields : 0) | effectiveSave;
        requestId = (requestId + 1) & 0xffffffffL;
        outstanding.put(requestId, lastSaveFields);
        lastRequested = selection = effective;
        pending = true;
        failed = false;
        return requestId;
    }
    void receive(Values value, long responseId, boolean accepted) {
        if (!supported || value == null || !value.valid() || (!highFrameRate && value.frameRate > 60)
                || (!extendedQuality && value.quality > LEGACY_MAX_QUALITY)) return;
        Integer saveFields = outstanding.remove(responseId);
        if (saveFields == null) return;
        if (accepted) {
            applied = value;
            appliedRequestId = responseId;
            outstanding.keySet().removeIf(id -> (int)(responseId - id) >= 0);
            if (defaults != null && saveFields != 0) {
                SharedPreferences.Editor edit = defaults.edit();
                if ((saveFields & SAVE_QUALITY) != 0) edit.putInt(DEFAULT_QUALITY, value.quality);
                if ((saveFields & SAVE_FRAME_RATE) != 0)
                    edit.putInt(DEFAULT_FRAME_RATE, value.frameRate);
                if ((saveFields & SAVE_PREFERENCE) != 0) edit.putInt(VIDEO_PREFERENCE, value.preference);
                edit.apply();
            }
        }
        if (responseId == requestId) {
            pending = false;
            failed = !accepted;
        }
        if (!pending) selection = confirmedOrDefault();
    }
    void receive(JSONObject message){
        try{
            if(message.getInt("type")!=12)return;
            JSONObject settings=message.getJSONObject("video_settings");
            for(String key:new String[]{"quality","frame_rate","preference","request_id"}){
                Object value=settings.get(key);if(!(value instanceof Integer)&&!(value instanceof Long))return;
            }
            long quality=settings.getLong("quality"),rate=settings.getLong("frame_rate"),preference=settings.getLong("preference");
            if(quality<MIN_QUALITY||quality>MAX_QUALITY||!validFrameRate(rate)||preference<0||preference>2)return;
            Object accepted=settings.opt("accepted");if(accepted!=null&&!(accepted instanceof Boolean))return;
            receive(new Values((int)quality,(int)rate,(int)preference),settings.getLong("request_id"),Boolean.TRUE.equals(accepted));
        }catch(org.json.JSONException ignored){ }
    }
    void expire(long expiredId) {
        if (!pending || expiredId != requestId) return;
        // Still accept a late acknowledgement of the timed-out request.
        outstanding.keySet().removeIf(id -> id != expiredId);
        selection = confirmedOrDefault();
        pending = false;
        failed = true;
    }
    String feedback(){return !supported?L10n.tr("连接建立后可调整，需被控端支持。"):failed?L10n.tr("调整失败，请重试。"):"";}
}
