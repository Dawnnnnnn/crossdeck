#!/bin/bash
# Only operate on the live system volume. Keep the installed app bundle owned by
# root:wheel with non-group-writable permissions and migrate each user's
# LaunchAgent plist directly without executing application binaries as other users.
[[ "${3:-}" == / ]] || exit 0
app_bundle="${2%/}/CrossDeck.app"
executable="${app_bundle}/Contents/MacOS/CrossDeck"
[[ -x "$executable" ]] || exit 0

# Enforce root:wheel ownership and remove group/other write bits on the bundle
# (0755 for directories/executables, 0644 for data files) so non-privileged
# processes in the admin group cannot tamper with installed binaries.
if [[ "$EUID" -eq 0 && -d "$app_bundle" && ! -L "$app_bundle" ]]; then
    /usr/sbin/chown -Rh root:wheel "$app_bundle" 2>/dev/null ||
        echo "CrossDeck could not enforce root:wheel ownership for $app_bundle." >&2
    /bin/chmod -R go-w "$app_bundle" 2>/dev/null ||
        echo "CrossDeck could not remove group/other write permissions for $app_bundle." >&2
fi

while read -r account uid; do
    [[ "$uid" =~ ^[0-9]+$ && "$uid" -ge 500 && "$account" != nobody ]] || continue
    /usr/bin/sudo -n -H -u "#$uid" -- /bin/sh -c '
        executable="$1"
        dir="$HOME/Library/LaunchAgents"
        plist="$dir/CrossDeck.plist"
        [ -d "$dir" ] && [ ! -L "$dir" ] || exit 0
        [ -f "$plist" ] && [ ! -L "$plist" ] || exit 0
        /usr/bin/plutil -lint -s "$plist" >/dev/null 2>&1 || exit 0

        label="$(/usr/libexec/PlistBuddy -c "Print :Label" "$plist" 2>/dev/null || true)"
        arg0="$(/usr/libexec/PlistBuddy -c "Print :ProgramArguments:0" "$plist" 2>/dev/null || true)"
        [ "$label" = "CrossDeck" ] && [ "$arg0" = "$executable" ] || exit 0

        need_autostart=0
        if ! /usr/libexec/PlistBuddy -c "Print :ProgramArguments:1" "$plist" >/dev/null 2>&1; then
            need_autostart=1
        fi
        need_process_type=0
        if ! /usr/libexec/PlistBuddy -c "Print :ProcessType" "$plist" >/dev/null 2>&1; then
            need_process_type=1
        fi
        [ "$need_autostart" -eq 1 ] || [ "$need_process_type" -eq 1 ] || exit 0

        tmp="$(/usr/bin/mktemp "$dir/.CrossDeck.plist.XXXXXX")" || exit 1
        trap "/bin/rm -f \"\$tmp\"" EXIT
        /bin/cp -p "$plist" "$tmp" || exit 1
        if [ "$need_autostart" -eq 1 ]; then
            /usr/libexec/PlistBuddy -c "Add :ProgramArguments: string --autostart" "$tmp" || exit 1
        fi
        if [ "$need_process_type" -eq 1 ]; then
            /usr/libexec/PlistBuddy -c "Add :ProcessType string Interactive" "$tmp" || exit 1
        fi
        /usr/bin/plutil -convert xml1 "$tmp" || exit 1
        /bin/chmod 644 "$tmp" || exit 1
        /bin/mv -f "$tmp" "$plist" || exit 1
        trap - EXIT
    ' sh "$executable" ||
        echo "CrossDeck will retry startup migration on the next launch for $account." >&2
done < <(/usr/bin/dscl . -list /Users UniqueID)
exit 0
