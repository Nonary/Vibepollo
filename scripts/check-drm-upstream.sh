#!/usr/bin/env bash
# Compile and relocatably link against the actual development headers.
# modules_prepare does not produce Module.symvers. Only released kernels
# are covered by the complete DKMS + signed module test.
set -Eeuo pipefail
tree=${1:?mainline or next}
driver=${2:?path to staged vibeshine-drm sources}
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
phase="upstream checkout and kernel preparation"
trap 'echo "::error::$tree $phase failed at line $LINENO" >&2' ERR
case "$tree" in
    mainline) remote=https://github.com/torvalds/linux.git ;;
    next) remote=https://git.kernel.org/pub/scm/linux/kernel/git/next/linux-next.git ;;
    *) exit 2 ;;
esac
kernel=${3:-}
if [[ -z $kernel ]]; then
    sha=$(git ls-remote --exit-code "$remote" HEAD | cut -f1)
    [[ $sha =~ ^[a-f0-9]{40}$ ]]
    echo "$tree $sha"
    kernel="$work/linux"
    if [[ $tree == next ]]; then
        # The kernel.org snapshot endpoint can return an empty HTTP 200.
        # Fetch the exact advertised object and verify it before compilation.
        git init -q "$kernel"
        git -C "$kernel" fetch --no-tags --depth=1 "$remote" "$sha"
        test "$(git -C "$kernel" rev-parse FETCH_HEAD)" = "$sha"
        git -C "$kernel" checkout --quiet --detach "$sha"
    else
        mkdir "$kernel"
        curl -fLsS --retry 3 --connect-timeout 30 \
            "https://codeload.github.com/torvalds/linux/tar.gz/$sha" -o "$work/source.tar.gz"
        tar -xzf "$work/source.tar.gz" --strip-components=1 -C "$kernel"
    fi
    cp /usr/lib/modules/*/build/.config "$kernel/.config"
    make -C "$kernel" olddefconfig
    make -C "$kernel" -j3 modules_prepare
fi
phase="driver compile"
mkdir "$work/driver"
cp "$driver"/*.[ch] "$driver/Makefile" "$work/driver/"
if [[ ! -f $work/driver/vibeshine_drm_version.h ]]; then
    echo '#define VIBESHINE_DRM_VERSION "ci"' >"$work/driver/vibeshine_drm_version.h"
fi
make -C "$kernel" -j3 M="$work/driver" vibeshine_drm.o
test -s "$work/driver/vibeshine_drm.o"
grep -oE 'DVIBESHINE_DRM_HAS_[A-Z_]+=[01]' "$work/driver/.vkms_plane.o.cmd" | sort -u
