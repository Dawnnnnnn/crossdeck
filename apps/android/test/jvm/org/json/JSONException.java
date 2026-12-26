package org.json;

/** Pure-JVM test implementation of org.json.JSONException (zero Android SDK dependency). */
public class JSONException extends Exception {
    public JSONException(String message) {
        super(message);
    }

    public JSONException(String message, Throwable cause) {
        super(message, cause);
    }
}
