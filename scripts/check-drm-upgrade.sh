#!/usr/bin/env bash
# Run ONLY in a disposable Arch container. Never load modules or run host
# setup scriptlets. Pacman's real DKMS hooks must succeed unaided.
set -Eeuo pipefail
[[ ${DRM_DISPOSABLE_ROOT:-} == 1 && $EUID == 0 ]] || exit 2
trap 'echo "::error::DRM integration failed at line $LINENO" >&2; dkms status >&2' ERR
shopt -s nullglob
# This disposable root has no system manager. Do not try to load modules
# into the runner's kernel. Leave all DKMS and depmod hooks in place.
hookdir=$(mktemp -d)
ln -s /dev/null "$hookdir/36-systemd-modules-load.hook"
rolling() {
    local path
    for path in /usr/lib/modules/*/pkgbase; do
        if [[ $(<"$path") != *-lts ]]; then
            basename "$(dirname "$path")"
        fi
    done
}
verify() {
    local k=$1 ver=$2 key serial magic
    test -f "/usr/lib/modules/$k/build/Makefile"
    dkms status -m vibeshine-drm -v "$ver" -k "$k" |
        grep -Fx "vibeshine-drm/$ver, $k, $(uname -m): installed"
    magic=$(modinfo -k "$k" -F vermagic vibeshine_drm)
    test "${magic%% *}" = "$k"
    test "$(modinfo -k "$k" -F version vibeshine_drm)" = "$ver"
    test "$(modinfo -k "$k" -F sig_id vibeshine_drm)" = 'PKCS#7'
    test -n "$(modinfo -k "$k" -F signer vibeshine_drm)"
    key=$(modinfo -k "$k" -F sig_key vibeshine_drm | tr -d :)
    serial=$(openssl x509 -inform DER -in /var/lib/dkms/mok.pub -noout -serial)
    test -n "$key"
    test "${serial#serial=}" = "$key"
    echo "Verified $ver, signing key $key, vermagic $magic"
}
transaction() {
    local log
    log=$(mktemp)
    pacman -Udd --hookdir "$hookdir" --noconfirm --noscriptlet "$@" 2>&1 | tee "$log"
    # Arch's DKMS hook can return zero even if a module failed to build.
    # mkinitcpio can warn about the disposable runner's overlay root.
    # Fail on hook errors and failed commands, including DKMS and depmod.
    if grep -Ei '==> ERROR:|==> WARNING:.*(dkms|depmod|exited [1-9])|error!|failed to run transaction hooks|command failed to execute correctly' "$log"; then
        return 1
    fi
    grep -F 'dkms install ' "$log" | grep -F 'vibeshine-drm/'
}
old=$(rolling)
lts=(/usr/lib/modules/*-lts/pkgbase)
test "${#lts[@]}" = 1
lts=$(basename "$(dirname "${lts[0]}")")
test -f "/usr/lib/modules/$old/build/Makefile"
test -f "/usr/lib/modules/$lts/build/Makefile"
package=$1
shift
test "$#" = 2
status=$(dkms status -m vibeshine-drm)
test -z "$status"
app=$(pacman -Qqp "$package")
transaction "$package"
identity=$(pacman -Q "$app")
sources=(/usr/src/vibeshine-drm-*/dkms.conf)
test "${#sources[@]}" = 1
version=$(basename "$(dirname "${sources[0]}")")
version=${version#vibeshine-drm-}
helper=/usr/libexec/vibeshine/vibeshine-drm-install
test -x "$helper"
grep -Fx "MODULE_VERSION=\"$version\"" "$helper"
grep -Eq '^MODULE_SOURCE_ID="[0-9a-f]{64}"$' "$helper"
verify "$lts" "$version"
verify "$old" "$version"
transaction "$@"
new=$(rolling)
test "$new" != "$old"
test "$(pacman -Q "$app")" = "$identity"
status=$(dkms status -m vibeshine-drm)
[[ $status != *", $old, "* ]]
verify "$new" "$version"
verify "$lts" "$version"
echo "$identity unchanged during $old -> $new"
