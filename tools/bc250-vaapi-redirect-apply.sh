#!/usr/bin/env bash
# bc250-vaapi-redirect-apply.sh - finds the currently installed
# bc250_drv_video.so, wherever THIS system's installer put it, and symlinks
# the system's default (radeonsi) VA-API driver slot to it.
#
# WHY THIS SEARCHES rather than assumes one path: this project ships three
# different installers, each using a different location -
# setup_bazzite.sh -> /usr/local/lib64/dri, setup_steamos.sh ->
# /var/lib/bc250/dri, build_and_install.sh -> whichever writable candidate it
# finds first - plus /opt/bc250-driver, an older manual convention from this
# project's own development board that no installer here actually creates.
# A real user bug report (CachyOS, driver installed via build_and_install.sh
# at /usr/local/lib64/dri) traced back to this redirect having hardcoded
# /opt/bc250-driver as its ONLY source: that path did not exist on their
# system at all, so the symlink pointed at nothing, and Sunshine's va display
# init failed with a generic "unknown libva error" instead of clearly
# reporting a missing driver. See docs/DEVLOG.md for the full writeup.
#
# Deliberately the SAME candidate list and order tools/bc250_diagnose.sh
# already searches, so "does the diagnostic find the driver" and "does this
# redirect find the driver" can never disagree.
#
# BOOT SAFETY: this script runs from a systemd unit at boot. Every command
# in it either completes in milliseconds (stat/symlink) or is wrapped in an
# explicit `timeout`. Nothing here may block indefinitely - see the long
# comment in bc250-vaapi-boot-redirect.service for what that cost once.
set -uo pipefail

# Keep the backup on the same filesystem as the slot. On ostree both
# disappear with the /usr overlay, so a new deployment starts clean.
bc250_is_redirect() {
    [[ -L $1 && $(readlink -- "$1") == */bc250_drv_video.so ]]
}

bc250_has_original() {
    [[ -d $1 && ! -L $1 ]] || return 1
    if [[ -L $1/original || -f $1/original ]]; then
        [[ ! -e $1/absent ]]
    else
        [[ -f $1/absent && ! -L $1/absent ]]
    fi
}

bc250_missing_original() {
    echo "Cannot identify the original $1. Leaving the redirect in place." >&2
    echo "Disable the boot redirect and reinstall your distro's Mesa VA-API package" >&2
    echo "(or reboot on ostree), then retry removal." >&2
    return 1
}

bc250_apply_redirect() (
    local target=$1 driver=$2 state="$1.bc250-backup" tmp
    if bc250_is_redirect "$target"; then
        bc250_has_original "$state" || { bc250_missing_original "$target"; return 1; }
        [[ $(readlink -- "$target") != "$driver" ]] || return 0
    elif [[ -e $state || -L $state ]]; then
        echo "Driver slot changed since installation. Leaving $target alone." >&2
        return 1
    fi

    tmp=$(mktemp -d "$target.bc250.XXXXXXXX") || return 1
    trap 'rm -rf -- "$tmp"' EXIT
    ln -s -- "$driver" "$tmp/link" || return 1
    if ! bc250_is_redirect "$target"; then
        mkdir -m 700 "$tmp/state" || return 1
        if [[ -L $target || -f $target ]]; then
            cp -a -- "$target" "$tmp/state/original" || return 1
        elif [[ ! -e $target ]]; then
            touch "$tmp/state/absent" || return 1
        else
            echo "Unexpected file type at $target" >&2
            return 1
        fi
        mv -T -- "$tmp/state" "$state" || return 1
    fi
    mv -Tf -- "$tmp/link" "$target"
)

bc250_restore_redirect() {
    local target=$1 state="$1.bc250-backup" dry=${2:-0}
    if ! bc250_is_redirect "$target"; then
        # Mesa may have installed a new file since the redirect was applied.
        # Retire only our saved state. Never replace the new driver.
        [[ -e $state || -L $state ]] || return 0
        [[ -e $target || -L $target ]] || {
            echo "Missing $target. Check the saved original in $state." >&2
            return 1
        }
        echo "Leaving replacement at $target intact."
        [[ $dry == 0 ]] || return 0
        bc250_has_original "$state" || return 1
        rm -f -- "$state/original" "$state/absent" && rmdir -- "$state"
        return $?
    fi

    bc250_has_original "$state" || { bc250_missing_original "$target"; return 1; }
    if [[ $dry == 1 ]]; then
        echo "[dry-run] would restore $target from $state"
        return 0
    fi
    if [[ ! -w $(dirname "$target") ]] && command -v rpm-ostree >/dev/null 2>&1; then
        timeout 30 rpm-ostree usroverlay || return 1
    fi
    if [[ -f $state/absent ]]; then
        rm -- "$target" "$state/absent" || return 1
    else
        mv -Tf -- "$state/original" "$target" || return 1
    fi
    rmdir -- "$state" || return 1
    echo "Restored the original state of $target"
}

# The two uninstallers source just the functions above.
if [[ ${BASH_SOURCE[0]} != "$0" ]]; then return 0; fi

TARGET=/usr/lib64/dri/radeonsi_drv_video.so

CANDIDATES=(
    "/opt/bc250-driver"
    "/var/lib/bc250/dri"
    "/usr/local/lib64/dri"
    "/usr/local/lib/dri"
    "/usr/lib/x86_64-linux-gnu/dri"
    "/usr/lib64/dri"
    "/usr/lib/dri"
)

# On an ostree system /usr is read-only, and needs an overlay before the
# symlink can be written. `timeout` is load-bearing, not defensive padding:
# rpm-ostree is a D-Bus client, and if rpm-ostreed can't be activated this
# call blocks forever. Unbounded blocking in a boot-time unit is the exact
# failure that made this board need a live USB to recover once.
if [ ! -w "$(dirname "$TARGET")" ] && command -v rpm-ostree >/dev/null 2>&1; then
    if ! timeout 30 rpm-ostree usroverlay; then
        echo "bc250-vaapi-redirect: rpm-ostree usroverlay failed or timed out;" >&2
        echo "continuing anyway - the symlink below may fail, which is survivable." >&2
    fi
fi

for dir in "${CANDIDATES[@]}"; do
    if [ -f "$dir/bc250_drv_video.so" ]; then
        if bc250_apply_redirect "$TARGET" "$dir/bc250_drv_video.so"; then
            echo "bc250-vaapi-redirect: $TARGET -> $dir/bc250_drv_video.so"
            exit 0
        fi
        echo "Could not apply the BC-250 redirect at $TARGET." >&2
        exit 1
    fi
done

echo "bc250-vaapi-redirect: no installed bc250_drv_video.so found in any" >&2
echo "known location (checked: ${CANDIDATES[*]})." >&2
echo "Run one of the install scripts (build_and_install.sh, setup_bazzite.sh," >&2
echo "setup_steamos.sh) first, then re-run this." >&2
exit 1
