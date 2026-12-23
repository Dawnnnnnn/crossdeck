#!/bin/bash
# Only run the installed binary on the live system volume. Use each user's
# identity to read their settings and update their own LaunchAgent.
[[ "${3:-}" == / ]] || exit 0
app_bundle="${2%/}/CrossDeck.app"
executable="${app_bundle}/Contents/MacOS/CrossDeck"
[[ -x "$executable" ]] || exit 0

# Grant admin-group write access on the installed bundle so subsequent
# in-app updates by administrator accounts can atomically swap CrossDeck.app
# without requesting elevation. Preserve execute bits and code signatures,
# and stay fault-tolerant for non-standard install locations.
if [[ -d "$app_bundle" && ! -L "$app_bundle" ]]; then
    if { [[ "$EUID" -eq 0 ]] && /usr/sbin/chown -Rh root:admin "$app_bundle" 2>/dev/null; } ||
       /usr/bin/chgrp -Rh admin "$app_bundle" 2>/dev/null; then
        /bin/chmod -R g+w "$app_bundle" 2>/dev/null ||
            echo "CrossDeck could not update group write permissions for $app_bundle." >&2
    else
        echo "CrossDeck could not assign admin group ownership for $app_bundle." >&2
    fi
fi

while read -r account uid; do
    [[ "$uid" =~ ^[0-9]+$ && "$uid" -ge 500 && "$account" != nobody ]] || continue
    /usr/bin/sudo -n -H -u "#$uid" -- /bin/sh -c '
        if [ -f "$HOME/.cache/CrossDeck/config.ini" ] ||
           [ -f "$HOME/Library/LaunchAgents/CrossDeck.plist" ]; then
            exec "$1" --autostart-migrate
        fi' sh "$executable" ||
        echo "CrossDeck will retry startup migration on the next launch for $account." >&2
done < <(/usr/bin/dscl . -list /Users UniqueID)
exit 0
