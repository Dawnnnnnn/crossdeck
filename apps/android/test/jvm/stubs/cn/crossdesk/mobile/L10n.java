package cn.crossdesk.mobile;

import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Pure-JVM test stub for L10n (zero android.content.Context dependency). */
final class L10n {
    private static final Pattern PLACEHOLDER = Pattern.compile("\\{(\\d+)\\}");

    static String tr(String key) {
        return key;
    }

    static String format(String key, Object... args) {
        Matcher matcher = PLACEHOLDER.matcher(tr(key));
        StringBuilder result = new StringBuilder();
        while (matcher.find()) {
            int index = Integer.parseInt(matcher.group(1));
            String value = index < args.length ? String.valueOf(args[index]) : matcher.group();
            matcher.appendReplacement(result, Matcher.quoteReplacement(value));
        }
        matcher.appendTail(result);
        return result.toString();
    }

    static boolean isChinese() {
        return true;
    }

    private L10n() {}
}
