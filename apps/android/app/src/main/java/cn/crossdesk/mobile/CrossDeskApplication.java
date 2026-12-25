package cn.crossdesk.mobile;

import android.app.Application;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.Network;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;

/** Initialize localization and process-wide network monitoring before any activity or service. */
public final class CrossDeskApplication extends Application {
    interface NetworkListener {
        void onNetworkChanged(boolean hasActiveNetwork);
    }

    private static final long NETWORK_CHANGE_DEBOUNCE_MS = 150L;
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final CopyOnWriteArrayList<NetworkListener> NETWORK_LISTENERS = new CopyOnWriteArrayList<>();

    private ConnectivityManager connectivityManager;
    private Network activeNetwork;
    private String activeLinkSignature = "";
    private boolean initializedNetworkState;
    private boolean pendingHasActiveNetwork;

    private final Runnable dispatchNetworkChange = () -> {
        boolean hasActive = pendingHasActiveNetwork;
        if (!hasActive && connectivityManager != null) {
            try {
                hasActive = connectivityManager.getActiveNetwork() != null;
            } catch (RuntimeException ignored) {
            }
        }
        for (NetworkListener listener : NETWORK_LISTENERS) {
            listener.onNetworkChanged(hasActive);
        }
    };

    private final ConnectivityManager.NetworkCallback defaultNetworkCallback =
            new ConnectivityManager.NetworkCallback() {
                @Override public void onAvailable(Network network) {
                    String initialSignature = currentLinkSignature(network);
                    MAIN.post(() -> {
                        if (!initializedNetworkState) {
                            initializedNetworkState = true;
                            activeNetwork = network;
                            activeLinkSignature = initialSignature;
                            return;
                        }
                        boolean changed = !network.equals(activeNetwork)
                                || (!initialSignature.isEmpty() && !initialSignature.equals(activeLinkSignature));
                        activeNetwork = network;
                        activeLinkSignature = initialSignature;
                        if (changed) {
                            scheduleNetworkDispatch(true);
                        }
                    });
                }

                @Override public void onLinkPropertiesChanged(Network network, LinkProperties linkProperties) {
                    String signature = linkSignature(linkProperties);
                    MAIN.post(() -> {
                        if (!initializedNetworkState) {
                            initializedNetworkState = true;
                            activeNetwork = network;
                            activeLinkSignature = signature;
                            return;
                        }
                        boolean networkChanged = !network.equals(activeNetwork);
                        boolean signatureChanged = !signature.equals(activeLinkSignature);
                        activeNetwork = network;
                        if (networkChanged || signatureChanged) {
                            activeLinkSignature = signature;
                            scheduleNetworkDispatch(true);
                        }
                    });
                }

                @Override public void onLost(Network network) {
                    MAIN.post(() -> {
                        if (!initializedNetworkState) {
                            initializedNetworkState = true;
                            return;
                        }
                        if (activeNetwork == null || network.equals(activeNetwork)) {
                            activeNetwork = null;
                            activeLinkSignature = "";
                            boolean hasFallback = false;
                            if (connectivityManager != null) {
                                try {
                                    Network current = connectivityManager.getActiveNetwork();
                                    if (current != null && !current.equals(network)) {
                                        activeNetwork = current;
                                        activeLinkSignature = currentLinkSignature(current);
                                        hasFallback = true;
                                    }
                                } catch (RuntimeException ignored) {
                                }
                            }
                            scheduleNetworkDispatch(hasFallback);
                        }
                    });
                }
            };

    private String currentLinkSignature(Network network) {
        if (connectivityManager == null || network == null) return "";
        try {
            return linkSignature(connectivityManager.getLinkProperties(network));
        } catch (RuntimeException ignored) {
            return "";
        }
    }

    private static String linkSignature(LinkProperties properties) {
        if (properties == null) return "";
        String iface = properties.getInterfaceName();
        List<String> addresses = new ArrayList<>();
        for (LinkAddress addr : properties.getLinkAddresses()) {
            if (addr != null && addr.getAddress() != null) {
                addresses.add(addr.getAddress().getHostAddress());
            }
        }
        Collections.sort(addresses);
        return (iface == null ? "" : iface) + "|" + String.join(",", addresses);
    }

    private void scheduleNetworkDispatch(boolean hasActiveNetwork) {
        pendingHasActiveNetwork = hasActiveNetwork;
        MAIN.removeCallbacks(dispatchNetworkChange);
        MAIN.postDelayed(dispatchNetworkChange, NETWORK_CHANGE_DEBOUNCE_MS);
    }

    static void addNetworkListener(NetworkListener listener) {
        if (listener != null) NETWORK_LISTENERS.addIfAbsent(listener);
    }

    static void removeNetworkListener(NetworkListener listener) {
        if (listener != null) NETWORK_LISTENERS.remove(listener);
    }

    @Override public void onCreate() {
        super.onCreate();
        L10n.initialize(this);
        connectivityManager = getSystemService(ConnectivityManager.class);
        if (connectivityManager != null) {
            try {
                connectivityManager.registerDefaultNetworkCallback(defaultNetworkCallback);
            } catch (RuntimeException error) {
                Log.w("CrossDeck", "Unable to register default network callback", error);
            }
        }
    }
}
