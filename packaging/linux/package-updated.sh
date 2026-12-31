#!/bin/sh
# Run by the package manager as root once the new files are in place. A put.gd
# that is still running keeps its old version, and its screenshots and
# recordings fail from now on (#4571). It can't know that, so the new version
# shows its user a notice, as that user and in their own session. That one
# checks whether put.gd really was replaced; here a process of that name is
# enough. Nothing is stopped or restarted, and no home folder is touched. The
# caller allows two seconds for all of it and ignores the result.
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH
[ -d /run/systemd/system ] && command -v systemd-run >/dev/null 2>&1 || exit 0
told=" "
# Only the shell's own commands in this loop: one that starts a program for every
# process could run out of time.
for process in /proc/[0-9]*; do
    { read -r name < "$process/comm"; } 2>/dev/null || continue
    [ "$name" = putgd ] || continue
    # Only this number goes into the command below, nothing else the process says.
    uid=
    { while read -r key value rest; do
        [ "$key" = Uid: ] && uid=$value && break
    done < "$process/status"; } 2>/dev/null
    case "$uid" in "" | 0 | *[!0-9]*) continue ;; esac
    case "$told" in *" $uid "*) continue ;; esac
    told="$told$uid "
    [ -d "/run/user/$uid" ] || continue
    # At the same time for everybody signed in. The put.gd that the notice may
    # start stays in this unit, as it does in the one a login starts.
    systemd-run --user --machine="$uid@.host" --quiet --collect --no-block \
        --unit="app-putgd@updated$$.service" --property=ExitType=cgroup \
        /usr/bin/putgd-launcher --package-updated >/dev/null 2>&1 </dev/null &
done
wait
exit 0
