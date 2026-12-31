#!/bin/sh
# Run by the package manager as root once the new files are in place. A put.gd
# that is still running keeps its old version, and its screenshots and
# recordings fail from now on (#4571). It can't know that, so the new version
# shows its user a notice, as that user and in their own session.
# Nothing is stopped or restarted here, and no home folder is touched. The
# caller allows two seconds for all of it and ignores the result.
[ -d /run/systemd/system ] && command -v systemd-run >/dev/null 2>&1 || exit 0
told=" "
for exe in /proc/[0-9]*/exe; do
    [ "$(readlink "$exe" 2>/dev/null)" = "/usr/bin/putgd (deleted)" ] || continue
    # Only this number goes into the command below, nothing else the process says.
    uid=$(stat -c %u "${exe%/exe}" 2>/dev/null) || continue
    [ "$uid" -gt 0 ] 2>/dev/null || continue
    [ -S "/run/user/$uid/bus" ] || continue
    case "$told" in *" $uid "*) continue ;; esac
    told="$told$uid "
    # At the same time for everybody signed in. The put.gd that the notice may
    # start stays in this unit, as it does in the one a login starts.
    systemd-run --user --machine="$uid@.host" --quiet --collect --no-block \
        --unit="app-putgd@updated$$.service" --property=ExitType=cgroup \
        /usr/bin/putgd-launcher --package-updated >/dev/null 2>&1 </dev/null &
done
wait
exit 0
