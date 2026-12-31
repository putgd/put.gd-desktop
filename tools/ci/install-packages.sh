#!/usr/bin/env bash
# Install distro packages with dnf or apt-get, surviving mirror trouble (#368).
#
#   install-packages.sh [--no-install-recommends] [PACKAGE...]
#
# Without packages it only refreshes the package metadata. Each failed online
# attempt is retried with freshly downloaded metadata after a doubling back-off,
# so a later attempt sees a settled mirror sync or other mirrors:
#   PUTGD_PKG_ATTEMPTS  online attempts (default 4)
#   PUTGD_PKG_BACKOFF   seconds before the first retry (default 30)
#   PUTGD_PKG_TIMEOUT   seconds one attempt may take (default 900)
#   PUTGD_PKG_STALL     seconds an attempt may print nothing (default 600)
# A stalled mirror connection can hang apt or dnf for good (#467): an attempt
# over either limit is stopped and counts as failed. On apt that covers the update and
# the download (`apt-get install --download-only`) only; the install of what was downloaded
# (`--no-download`) and the offline install have no limit, so dpkg is never stopped halfway.
# Downloaded packages stay in the cache, so the next attempt resumes. apt and dnf drop a connection that
# moves nothing (apt) or under 1 kB/s (dnf) for 60 s and retry it themselves.
# On apt, a failed attempt moves the first mirror of $PUTGD_APT_ROOT/putgd-mirrors.txt (the
# tools/ci/ubuntu-mirrors.sh probe's ranked list) behind the other usable ones, so the next attempt
# starts on another mirror.
#   PUTGD_APT_LAST_RESORT_MIRRORS  (apt) a checked-in file of HTTPS mirrors, one URI a line, such as
#                       tools/ci/apt-last-resort-mirrors.txt. Once the online attempts have failed,
#                       the fastest 8 that answer replace putgd-mirrors.txt (#1668). The snapshot
#                       install then downloads the packages its indexes name but it lacks through
#                       them, and with no snapshot, or one that can't serve the list, one more
#                       online attempt runs through them with fresh metadata:
#   PUTGD_PKG_LAST_RESORT_TIMEOUT  seconds that attempt may take (default 1800)
# Every install is one apt transaction against one set of indexes: entirely online, or the
# snapshot's own indexes with its packages and the ones it lacks, never a mix. apt checks every
# file against the signed indexes, whichever mirror served it.
# Every failed or stopped attempt and fallback is a warning annotation and a row in
# $GITHUB_STEP_SUMMARY. The script fails when the snapshot cannot satisfy the
# install either, and at once when a package name does not exist.
set -euo pipefail

attempts=${PUTGD_PKG_ATTEMPTS:-4}
delay=${PUTGD_PKG_BACKOFF:-30}
limit=${PUTGD_PKG_TIMEOUT:-900}
stall=${PUTGD_PKG_STALL:-600}
options=() packages=()
for arg in "$@"; do
  case "$arg" in -*) options+=("$arg") ;; *) packages+=("$arg") ;; esac
done
if command -v dnf >/dev/null; then manager=dnf
elif command -v apt-get >/dev/null; then manager=apt-get
else echo 'install-packages.sh: neither dnf nor apt-get is available' >&2; exit 1
fi
. /etc/os-release
label="${PUTGD_PKG_LABEL:-$ID $VERSION_ID}, $manager"
log=$(mktemp)
trap 'rm -f "$log" "$log.stopped" "$log.lacking"' EXIT
apt_root=${PUTGD_APT_ROOT:-/etc/apt}
mirror_list=$apt_root/putgd-mirrors.txt
apt_network=(-o Acquire::Retries=3 -o Acquire::http::Timeout=60 -o Acquire::https::Timeout=60)
dnf_network=(--setopt=retries=10 --setopt=timeout=60 --setopt=minrate=1000)

# bounded COMMAND...: run COMMAND until the attempt's deadline, or until it has
# printed nothing for $stall seconds. Why it was stopped goes to $log.stopped.
bounded() {
  local left=$((deadline - SECONDS)) out pid line status
  [ "$left" -gt 0 ] || left=1
  exec {out}< <(exec timeout --kill-after=30s "$left" "$@" 2>&1)
  pid=$!
  while :; do
    IFS= read -r -t "$stall" -u "$out" line && { printf '%s\n' "$line"; continue; }
    status=$?
    break
  done
  [ -z "$line" ] || printf '%s\n' "$line"
  if [ "$status" -gt 128 ]; then
    echo "printed nothing for $stall s" > "$log.stopped"
    kill -TERM "$pid" 2>/dev/null || true
  fi
  exec {out}<&-
  status=0
  wait "$pid" || status=$?
  # timeout(1) exits 124, or 137 when the command needed the KILL.
  if [ ! -e "$log.stopped" ] && { [ "$status" -eq 124 ] || [ "$status" -eq 137 ]; }; then
    echo "ran over the $limit s attempt limit" > "$log.stopped"
  fi
  return "$status"
}

# One online attempt; $1 is the attempt number.
online() {
  local extra=()
  if [ "$manager" = dnf ]; then
    [ "$1" -eq 1 ] || extra+=(--refresh)
    if [ ${#packages[@]} -eq 0 ]; then
      bounded dnf makecache "${dnf_network[@]}" "${extra[@]}"
    else
      bounded dnf install -y "${dnf_network[@]}" "${extra[@]}" "${options[@]}" "${packages[@]}"
    fi
  else
    # A stopped attempt can leave dpkg half done; apt-get refuses to install until it is finished.
    [ -z "$interrupted" ] || bounded dpkg --configure -a || return
    bounded apt-get update --error-on=any "${apt_network[@]}" "${extra[@]}" || return
    [ ${#packages[@]} -gt 0 ] || return 0
    # Two phases, so the time limit can never stop dpkg halfway: a stopped download leaves the system
    # untouched and the snapshot fallback starts from the state it was in, while a started install runs to the end.
    DEBIAN_FRONTEND=noninteractive bounded apt-get install -y --download-only "${apt_network[@]}" \
      "${extra[@]}" "${options[@]}" "${packages[@]}" || return
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-download "${extra[@]}" "${options[@]}" "${packages[@]}"
  fi
}

# Move the first mirror behind the other usable ones (the rule of putgd_demote_mirror in the workflows).
demote_mirror() {
  local usable first
  [ "$manager" = apt-get ] && [ -s "$mirror_list" ] || return 0
  usable=$(cat "$mirror_list.usable" 2>/dev/null || true)
  [ "${usable:-0}" -gt 0 ] || usable=$(wc -l < "$mirror_list")
  [ "$usable" -gt 1 ] || return 0
  first=$(head -n 1 "$mirror_list" | cut -f1)
  cut -f1 "$mirror_list" | awk -v n="$usable" 'NR == 1 { first = $0; next } { print } NR == n { print first }' |
    awk '{ printf "%s\tpriority:%d\n", $0, NR }' > "$mirror_list.new"
  mv "$mirror_list.new" "$mirror_list"
  echo "Ubuntu mirror moved behind the other usable mirrors: $first"
}

# Replace putgd-mirrors.txt with the fastest 8 mirrors of the local file $PUTGD_APT_LAST_RESORT_MIRRORS,
# once. Each is timed on 256 KB of this release's package index for this architecture, so a mirror without
# it is left out. Only HTTPS URIs with a host name are used. Fails when no mirror answers.
use_last_resort_mirrors() {
  local arch probe ranked
  arch=$(dpkg --print-architecture 2>/dev/null || true)
  probe=dists/$VERSION_CODENAME/main/binary-${arch:-amd64}/Packages.gz
  [ "$manager" = apt-get ] && [ -n "${PUTGD_APT_LAST_RESORT_MIRRORS:-}" ] || return 1
  [ ! -e "$mirror_list.last-resort" ] || return 0
  # HTTPS with a host name only: no IP literal, no port, no other scheme.
  ranked=$(grep -E '^https://[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)*\.[A-Za-z]+/[A-Za-z0-9._~/-]*/$' "$PUTGD_APT_LAST_RESORT_MIRRORS" |
    xargs -r -P 16 -n 1 bash -c 'speed=$(curl -fsS --proto =https -o /dev/null --max-time 5 -r 0-262143 -w "%{speed_download}" "$2$1") && echo "${speed%.*} $2"' _ "$probe" |
    sort -rn | head -n 8 | cut -d' ' -f2) || true
  if [ -z "$ranked" ]; then
    echo "E: no mirror of $PUTGD_APT_LAST_RESORT_MIRRORS answered"
    return 1
  fi
  mkdir -p "$apt_root"
  awk '{ printf "%s\tpriority:%d\n", $0, NR }' <<< "$ranked" > "$mirror_list"
  rm -f "$mirror_list.usable"
  echo "$PUTGD_APT_LAST_RESORT_MIRRORS" > "$mirror_list.last-resort"
  echo "Last-resort mirrors from $PUTGD_APT_LAST_RESORT_MIRRORS, fastest first: $(tr '\n' ' ' <<< "$ranked")"
}

reported=
# report LEVEL ATTEMPT OUTCOME [DETAIL]
report() {
  local detail=${4:-}
  echo "::$1::Package install ($label): attempt $2: $3${detail:+: $detail}"
  [ -n "${GITHUB_STEP_SUMMARY:-}" ] || return 0
  if [ -z "$reported" ]; then
    printf '### Package install retries (%s)\n\n| Attempt | Outcome | Detail |\n| --- | --- | --- |\n' \
      "$label" >> "$GITHUB_STEP_SUMMARY"
    reported=1
  fi
  detail=${detail//|/\\|}
  printf '| %s | %s | %s |\n' "$2" "$3" "${detail:+\`${detail//\`/\'}\`}" >> "$GITHUB_STEP_SUMMARY"
}

# The most specific error line; apt's closing "Some index files failed" names no cause.
last_error() {
  grep -aE 'Error|error:|^E: |Failed|Cannot download|Cache-only|Curl error|All mirrors' "$log" | grep -av 'Some index files failed' |
    tail -n 1 | cut -c1-300 || true
}

# Why the attempt failed: the reason it was stopped and its last output line, or its last error.
failure() {
  if [ -e "$log.stopped" ]; then
    local last
    last=$(grep -av '^[[:space:]]*$' "$log" | tail -n 1 | tr -d '\r' | cut -c1-200 || true)
    printf '%s%s' "$(cat "$log.stopped")" "${last:+ after: $last}"
  else
    last_error
  fi
}

interrupted=
for ((attempt = 1; attempt <= attempts; attempt++)); do
  rm -f "$log.stopped"
  deadline=$((SECONDS + limit))
  if online "$attempt" 2>&1 | tee "$log"; then
    [ "$attempt" -eq 1 ] || report notice "$attempt of $attempts" '**passed on retry**'
    exit 0
  fi
  error=$(failure)
  outcome=failed
  interrupted=
  if [ -e "$log.stopped" ]; then outcome='**stopped**'; interrupted=1; fi
  if missing=$(grep -aE 'No match for argument|Unable to locate package' "$log"); then
    report error "$attempt of $attempts" '**failed**, not retried: a package does not exist' "${missing%%$'\n'*}"
    exit 1
  fi
  demote_mirror
  if [ "$attempt" -lt "$attempts" ]; then
    report warning "$attempt of $attempts" "$outcome, retrying in $delay s with refreshed metadata" "$error"
    sleep "$delay"
    delay=$((delay * 2))
  else
    report warning "$attempt of $attempts" "$outcome" "$error"
  fi
done

if [ ${#packages[@]} -eq 0 ]; then
  report error '-' '**failed**: package metadata could not be refreshed'
  exit 1
fi
if [ "$manager" = apt-get ] && [ -n "${PUTGD_APT_LAST_RESORT_MIRRORS:-}" ]; then
  rm -f "$log.stopped"
  limit=${PUTGD_PKG_LAST_RESORT_TIMEOUT:-1800}
  deadline=$((SECONDS + limit))
  { use_last_resort_mirrors && online last-resort; } 2>&1 | tee "$log" && {
    report warning last-resort "**installed online through the last-resort mirrors** from $PUTGD_APT_LAST_RESORT_MIRRORS"
    exit 0
  }
  report error last-resort '**failed**' "$(failure)"
fi
exit 1
