package cn.crossdesk.mobile;

import java.util.function.Consumer;

/** Pure-JVM test stub exposing RemoteVersionCheck's Fetcher/Cancellation contracts. */
final class RemoteVersionCheck {
    interface Cancellation {
        void cancel();
    }

    interface Fetcher {
        Cancellation fetch(Consumer<byte[]> completion);
    }

    static final class ReleaseRequest {
        static Cancellation start(Consumer<byte[]> completion) {
            return () -> {};
        }

        private ReleaseRequest() {}
    }

    private RemoteVersionCheck() {}
}
