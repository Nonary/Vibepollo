#!/usr/bin/env bash
# Disposable Arch container only. Keep the snapshot database separate so
# the upgrade transaction uses exactly today's kernel and matching headers.
set -Eeuo pipefail
[[ ${DRM_DISPOSABLE_ROOT:-} == 1 && $EUID == 0 ]] || exit 2
trap 'echo "::error::Arch kernel fixture unavailable at line $LINENO" >&2' ERR
pacman -Sy --needed --noconfirm archlinux-keyring
pacman -Syu --needed --noconfirm dkms kmod openssl linux-lts linux-lts-headers clang llvm lld
mkdir -p /etc/dkms/framework.conf.d
echo try_sign_modules=true >/etc/dkms/framework.conf.d/ci.conf
mkdir kernels kernels/old kernels/new kernels/db
snapshot=$(date -u -d '28 days ago' +%Y/%m/%d)
echo "Arch archive snapshot $snapshot"
cat >kernels/archive.conf <<CONFIG
[options]
Architecture = auto
SigLevel = Required DatabaseOptional
[core]
Server = https://archive.archlinux.org/repos/$snapshot/core/os/\$arch
CONFIG
pacman --config "$PWD/kernels/archive.conf" --dbpath "$PWD/kernels/db" \
    --cachedir "$PWD/kernels/old" -Sywdd --noconfirm linux linux-headers
pacman -Udd --noconfirm --noscriptlet kernels/old/*.pkg.tar.zst
pacman --cachedir "$PWD/kernels/new" -Swdd --noconfirm linux linux-headers
