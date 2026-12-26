package cn.crossdesk.mobile;

/** Pure-JVM test stub for RemoteShortcuts.platformName (matches production mapping). */
final class RemoteShortcuts {
    static String platformName(String value) {
        return switch (value) {
            case "windows" -> "Windows";
            case "macos" -> "macOS";
            case "linux" -> "Linux";
            case "ios" -> "iOS";
            case "android" -> "Android";
            case "harmonyos" -> "HarmonyOS";
            default -> L10n.tr("未知");
        };
    }

    private RemoteShortcuts() {}
}
