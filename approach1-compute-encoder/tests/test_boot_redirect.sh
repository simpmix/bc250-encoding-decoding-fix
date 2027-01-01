#!/usr/bin/env bash
# Exercise the same functions as the boot service and both uninstallers,
# without touching the real DRI directory, rpm-ostree or systemd.
set -euo pipefail
source "$(dirname "$0")/../../tools/bc250-vaapi-redirect-apply.sh"
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
mkdir "$root/dri"
target="$root/dri/radeonsi_drv_video.so"
driver="$root/dri/bc250_drv_video.so"
touch "$driver"

roundtrip() {
    bc250_apply_redirect "$target" "$driver"
    bc250_apply_redirect "$target" "$driver"
    bc250_restore_redirect "$target" 1
    [[ $(readlink "$target") == "$driver" ]]
    bc250_restore_redirect "$target"
    bc250_restore_redirect "$target"
    [[ ! -e $target.bc250-backup ]]
}

roundtrip
[[ ! -e $target && ! -L $target ]]
echo mesa > "$target"
chmod 640 "$target"
roundtrip
[[ ! -L $target && $(cat "$target") == mesa && $(stat -c %a "$target") == 640 ]]

touch "$root/libgallium-a.so" "$root/libgallium-z.so"
ln -sfn ../libgallium-z.so "$target"
roundtrip
[[ $(readlink "$target") == ../libgallium-z.so ]]
ln -sfn ../missing.so "$target"
roundtrip
[[ $(readlink "$target") == ../missing.so ]]

# A Mesa update replaces the redirect. Neither boot nor removal may undo it.
bc250_apply_redirect "$target" "$driver"
ln -sfn ../libgallium-a.so "$target"
if bc250_apply_redirect "$target" "$driver"; then exit 1; fi
bc250_restore_redirect "$target"
[[ $(readlink "$target") == ../libgallium-a.so ]]

# Legacy installs have no saved state. Do not guess a replacement.
ln -sfn "$driver" "$target"
if bc250_restore_redirect "$target"; then exit 1; fi
if bc250_apply_redirect "$target" "$driver"; then exit 1; fi
[[ $(readlink "$target") == "$driver" ]]
