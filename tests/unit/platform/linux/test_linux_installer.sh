#!/usr/bin/env bash
set -euo pipefail
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd -P)
source "$repo/scripts/linux_install.sh"
workdir=$(mktemp -d /tmp/vibepollo-installer-test.XXXXXXXX)
local_package="$workdir/vibepollo.pkg.tar.zst"
printf 'vibepollo_quiesce_or_abort() { return 1; }\n' > "$workdir/.INSTALL"
bsdtar -cf "$local_package" -C "$workdir" .INSTALL
stage_upgrade_guard "$local_package"
grep -Fxq 'AbortOnFail' "$workdir/hooks/00-vibepollo-incoming-quiesce.hook"
grep -Fxq "Exec = $workdir/preflight" "$workdir/hooks/00-vibepollo-incoming-quiesce.hook"
if "$workdir/preflight"; then exit 1; fi
calls="$workdir/calls"
source_root="$workdir/usr/src"
backup_root="$workdir/backups"
install_root="$workdir/root"
mkdir -p "$source_root" "$backup_root" "$install_root"
# Route only the fixture through alternate roots; never inspect real driver files.
eval "$(declare -f prepare_driver_replacement | sed '1s/prepare_driver_replacement/prepare_driver_replacement_fixture/')"
prepare_driver_replacement() { prepare_driver_replacement_fixture "$source_root" "$backup_root" "$install_root"; }
stat() {
  # The production /usr/src ancestry is root-owned and not world-writable.
  # Our fixture's /tmp ancestor is intentionally the only mocked metadata.
  if [[ "${!#}" == /tmp ]]; then printf '%s 755\n' "$EUID"; else command stat "$@"; fi
}
package_name=vibepollo
directory_owner=vibepollo
ownership_error=0
repository_metadata_available=1
admin_hooks="$workdir/admin-hooks"
mkdir "$admin_hooks"
pacman-conf() { [[ "$*" = HookDir ]] && printf '%s\n' "$admin_hooks"; }
pacman() {
  printf '%s\n' "$*" >> "$calls"
  if [[ "$1" == -Si ]]; then ((repository_metadata_available)); return; fi
  if [[ "$1" == -Sw ]]; then
    mkdir -p "$workdir/cache"
    command cp "$local_package" "$workdir/cache/vibepollo-1.0-1-x86_64.pkg.tar.zst"
    return
  fi
  if [[ "$1" == -Qp ]]; then printf '%s 1.0-1\n' "$package_name"; fi
  if [[ "$1" == -Qoq ]]; then
    local path=${!#}
    if [[ -d "$path" ]]; then
      if [[ $directory_owner == unowned ]]; then
        printf 'error: No package owns %s\n' "$path" >&2
        return 1
      fi
      printf '%s\n' "$directory_owner"
    elif [[ ${path##*/} == owned.h ]]; then
      printf 'unrelated-driver\n'
    else
      if ((ownership_error)); then printf 'error: database unavailable\n' >&2; return 1; fi
      printf 'error: No package owns %s\n' "$path" >&2
      return 1
    fi
  fi
}
parse_args --yes
install_from_package
! grep -Eq -- '^-S' "$calls"
grep -Fx -- "-U --noconfirm --ask=4 --hookdir $admin_hooks --hookdir $workdir/hooks -- $local_package" "$calls"
[[ $(wc -l < "$calls") == 2 ]]
: > "$calls"
package_name=unrelated
if (install_from_package); then exit 1; fi
[[ $(wc -l < "$calls") == 1 ]]
! grep -Eq -- '^-R|^-U|^-S' "$calls"
: > "$calls"
package_name=vibepollo
pacman_confirm=(); replacement_confirm=()
install_from_package
grep -Fx -- "-U --hookdir $admin_hooks --hookdir $workdir/hooks -- $local_package" "$calls"
printf 'Native installer validates package identity and confines conflict answers to replacement.\n'

directory="$source_root/vibeshine-drm-1.19.0"
mkdir "$directory"
printf 'old driver header\n' > "$directory/vibeshine_drm_vrr.h"
printf 'owned\n' > "$directory/owned.h"
printf 'unrelated\n' > "$workdir/other.h"
ln -s "$workdir/other.h" "$directory/linked.h"
printf 'literal wildcard\n' > "$directory/unsafe*.h"
: > "$calls"
install_from_package
expected='--overwrite usr/src/vibeshine-drm-1.19.0/vibeshine_drm_vrr.h'
! grep -Eq -- '^-S' "$calls"
grep -Fx -- "-U $expected --hookdir $admin_hooks --hookdir $workdir/hooks -- $local_package" "$calls"
[[ ${#driver_overwrite[@]} == 2 ]]
backups=("$backup_root"/vibeshine-driver-backup.*/vibeshine-drm-1.19.0/vibeshine_drm_vrr.h)
[[ ${#backups[@]} == 1 ]]
cmp "$directory/vibeshine_drm_vrr.h" "${backups[0]}"
[[ $(command stat -c %a "${backups[0]%/vibeshine-drm-1.19.0/*}") == 700 ]]
! grep -- '^-U.*owned.h\|^-U.*linked.h\|^-U.*unsafe' "$calls"

# No adoption from source directories owned by unknown packages.
directory_owner=unrelated
prepare_driver_replacement
[[ ${#driver_overwrite[@]} == 0 ]]
directory_owner=vibepollo

# Ownership-query failures are not evidence of an unowned file.
ownership_error=1
: > "$calls"
if (install_from_package); then exit 1; fi
! grep -Eq -- '^-S|^-U' "$calls"
ownership_error=0

# Do not follow source-directory symlinks or trust writable parents.
mkdir "$source_root/vibeshine-drm-2.0.0"
chmod 777 "$source_root/vibeshine-drm-2.0.0"
if (prepare_driver_replacement); then exit 1; fi
chmod 700 "$source_root/vibeshine-drm-2.0.0"
ln -s "$directory" "$source_root/vibeshine-drm-3.0.0"
prepare_driver_replacement
[[ ${#driver_overwrite[@]} == 2 ]]

# Repository installs use the same exact-path preflight, including --yes.
configure_pacman_repo() { :; }
parse_args --yes
: > "$calls"
install_from_repo
grep -Fx -- "-S --noconfirm --ask=4 $expected --cachedir $workdir/cache --hookdir $admin_hooks --hookdir $workdir/hooks vibepollo" "$calls"
! grep -Eq -- '^-S[^ ]*[yu]' "$calls"
download_release_package() { printf 'download-release\n' >> "$calls"; }
repository_metadata_available=0
: > "$calls"
install_from_repo
grep -Fx -- 'download-release' "$calls"
grep -Fx -- "-U --noconfirm --ask=4 $expected --hookdir $admin_hooks --hookdir $workdir/hooks -- $local_package" "$calls"
! grep -Eq -- '^-S[^ ]*[yu]' "$calls"
repository_metadata_available=1

# A failed package transaction leaves both the originals and private backups.
eval "$(declare -f pacman | sed '1s/pacman/pacman_fixture/')"
pacman() { if [[ "$1" == -U ]]; then return 1; fi; pacman_fixture "$@"; }
if (install_from_package); then exit 1; fi
cmp "$directory/vibeshine_drm_vrr.h" "${backups[0]}"

# A backup failure must stop before either pacman transaction starts.
cp() { return 1; }
: > "$calls"
if (install_from_package); then exit 1; fi
! grep -Eq -- '^-S|^-U' "$calls"
unset -f cp
printf 'Legacy driver leftovers are backed up and narrowly adopted without changing owned files.\n'

# Exact unowned DS5 package files from a manual development install are adopted.
mkdir -p "$install_root/usr/lib/modules-load.d" "$install_root/usr/libexec/vibeshine"
printf 'vibeshine_ds5\n' > "$install_root/usr/lib/modules-load.d/70-vibeshine-ds5.conf"
printf '#!/usr/bin/env bash\n' > "$install_root/usr/libexec/vibeshine/vibeshine-ds5-install"
prepare_driver_replacement
for relative in usr/lib/modules-load.d/70-vibeshine-ds5.conf \
  usr/libexec/vibeshine/vibeshine-ds5-install; do
  [[ " ${driver_overwrite[*]} " == *" $relative "* ]]
  package_backups=("$backup_root"/vibeshine-driver-backup.*/"$relative")
  [[ ${#package_backups[@]} == 1 ]]
  cmp "$install_root/$relative" "${package_backups[0]}"
done

# A manually installed DS5 tree must be adoptable by its first native package.
(
  directory="$source_root/vibeshine-ds5-2.0.0"
  mkdir "$directory"
  printf 'manual DS5 source\n' > "$directory/vibeshine_ds5_main.c"
  directory_owner=unowned
  prepare_driver_replacement
  [[ " ${driver_overwrite[*]} " == *" usr/src/vibeshine-ds5-2.0.0/vibeshine_ds5_main.c "* ]]
  ds5_backups=("$backup_root"/vibeshine-driver-backup.*/vibeshine-ds5-2.0.0/vibeshine_ds5_main.c)
  [[ ${#ds5_backups[@]} == 1 ]]
  cmp "$directory/vibeshine_ds5_main.c" "${ds5_backups[0]}"
)

# Check the installed driver's status and build it if the package hook failed.
driver_calls="$workdir/driver-calls"
driver_helper="$workdir/driver-helper"
printf '%s\n' '#!/usr/bin/env bash' 'printf "%s\n" "$*" >> "$driver_calls"' \
  'if [[ "$1" == status ]]; then exit "$driver_status"; fi' \
  '[[ "$1" == install-package ]] || exit 99' 'exit "$driver_install_status"' > "$driver_helper"
chmod 700 "$driver_helper"
export driver_calls driver_status=3 driver_install_status=0
kernel_release=7.2.2-1-cachyos
modinfo() {
  [[ "$*" == "-k $kernel_release -F version vibeshine_drm" ]] || return 1
  ((module_present)) || return 1
  printf '1.19.0\n'
}
module_present=1
eval "$(declare -f install_kernel_headers | sed '1s/install_kernel_headers/install_kernel_headers_fixture/')"
install_kernel_headers() { printf 'headers\n' >> "$driver_calls"; }
install_virtual_driver "$driver_helper"
[[ $(<"$driver_calls") == $'status\nheaders\ninstall-package' ]]
for driver_install_status in 4 5; do
  reboot_required=0
  install_virtual_driver "$driver_helper"
  [[ $reboot_required == 1 ]]
done
driver_install_status=1
if (install_virtual_driver "$driver_helper"); then exit 1; fi
driver_install_status=0; module_present=0
if (install_virtual_driver "$driver_helper"); then exit 1; fi
module_present=1
for driver_status in 0 4; do
  : > "$driver_calls"
  install_virtual_driver "$driver_helper"
  [[ $(<"$driver_calls") == status ]]
done
if (install_virtual_driver "$workdir/missing-helper"); then exit 1; fi
headers_package=''
if (install_kernel_headers_fixture); then exit 1; fi
headers_package=missing-fixture-headers
if (install_kernel_headers_fixture); then exit 1; fi
driver_status=3
install_kernel_headers() { die 'fixture: matching headers unavailable'; }
: > "$driver_calls"
if (install_virtual_driver "$driver_helper"); then exit 1; fi
[[ $(<"$driver_calls") == status ]]
printf 'Driver installation is required; genuine build failures cannot report installer success.\n'

# DualSense package-hook failures must not be silently accepted either.
(
  printf '%s\n' '#!/usr/bin/env bash' 'printf "%s\n" "$*" >> "$driver_calls"' \
    'if [[ "$1" == status ]]; then exit "$driver_status"; fi' \
    '[[ "$1" == install ]] || exit 99' 'exit "$driver_install_status"' > "$driver_helper"
  install_kernel_headers() { printf 'headers\n' >> "$driver_calls"; }
  driver_status=1; driver_install_status=0
  : > "$driver_calls"
  install_dualsense_driver "$driver_helper"
  [[ $(<"$driver_calls") == $'status\nheaders\ninstall' ]]
  driver_install_status=1
  if (install_dualsense_driver "$driver_helper"); then exit 1; fi
  driver_install_status=4; reboot_required=0
  install_dualsense_driver "$driver_helper"
  [[ $reboot_required == 1 ]]
  for driver_status in 0 4; do
    : > "$driver_calls"
    install_dualsense_driver "$driver_helper"
    [[ $(<"$driver_calls") == status ]]
  done
  if (install_dualsense_driver "$workdir/missing-ds5-helper"); then exit 1; fi
)
printf 'DualSense installation failures cannot report installer success.\n'

# Reproduce an upgraded kernel package while the removed old kernel still runs.
(
  modules_root="$workdir/modules"
  mkdir -p "$modules_root/7.2.3-1-cachyos/build"
  touch "$modules_root/7.2.3-1-cachyos/pkgbase" "$modules_root/7.2.3-1-cachyos/build/Makefile"
  uname() { printf '7.2.2-1-cachyos\n'; }
  pacman() {
    printf '%s\n' "$*" >> "$calls"
    [[ "$1" == -Qqo && "${!#}" == "$modules_root/7.2.3-1-cachyos/pkgbase" ]] || return 1
    printf 'linux-cachyos\n'
  }
  : > "$calls"
  if (check_kernel "$modules_root") > "$workdir/kernel-error" 2>&1; then exit 1; fi
  grep -F 'Reboot required: running kernel 7.2.2-1-cachyos' "$workdir/kernel-error"
  grep -F '7.2.3-1-cachyos (linux-cachyos)' "$workdir/kernel-error"
  ! grep -Eq -- '^-S|^-U' "$calls"

  # A relocated image still maps through package-owned pkgbase metadata.
  uname() { printf '7.2.3-1-cachyos\n'; }
  check_kernel "$modules_root"
  [[ "$kernel_package" == linux-cachyos && "$headers_package" == linux-cachyos-headers ]]

  # Unknown/orphan directories are not evidence of an installed boot target.
  pacman() { return 1; }
  kernel_release=7.2.2-1-cachyos
  check_retired_kernel "$modules_root"
  if kernel_package_for 7.2.3-1-cachyos "$modules_root"; then exit 1; fi
  # Reject ambiguous ownership instead of constructing an invalid package name.
  pacman() { printf 'linux-cachyos\nother-package\n'; }
  if kernel_package_for 7.2.3-1-cachyos "$modules_root"; then exit 1; fi
)
printf 'Retired running kernels require a reboot, not mismatched header installation.\n'

# An existing Hyprland KMS policy requires its UWSM session, not Plasma/KWin.
(
  machine_config="$workdir/machine.conf"
  installed=''
  fixture_owner='0:0'
  getent() { [[ "$*" == 'passwd fixture' ]] && printf 'fixture:x:1000:1000::%s:/bin/bash\n' "$workdir"; }
  # Simulate the system file owner while checking the fixture's actual mode.
  stat() { printf '%s:%s\n' "$fixture_owner" "$(command stat -c '%a' -- "${!#}")"; }
  pacman() { [[ "$1" == -Qq && " $installed " == *" $2 "* ]]; }
  printf 'desktop_user=fixture\ndesktop_backend=hyprland-kms\n' > "$machine_config"
  chmod 600 "$machine_config"
  installed='hyprland uwsm sddm' check_failures=0
  check_desktop "$machine_config" > "$workdir/desktop" 2>&1
  ((check_failures == 0))
  grep -F 'Hyprland and UWSM are installed' "$workdir/desktop"
  if grep -F 'KDE Plasma' "$workdir/desktop"; then exit 1; fi
  reboot_required=1
  print_summary "$machine_config" > "$workdir/summary"
  grep -F '1. Reboot' "$workdir/summary"
  grep -F "2. In SDDM, select 'Hyprland (uwsm-managed)' and log in" "$workdir/summary"
  grep -F '3. Open https://localhost:47990' "$workdir/summary"
  if grep -Eq 'KDE Plasma|greeter|login screen' "$workdir/summary"; then exit 1; fi
  for installed in 'sddm' 'hyprland sddm' 'uwsm sddm'; do
    check_failures=0
    check_desktop "$machine_config" > "$workdir/desktop" 2>&1
    ((check_failures == 1))
    grep -F 'desktop_backend=hyprland-kms requires Hyprland and UWSM' "$workdir/desktop"
  done
  installed='hyprland uwsm' check_failures=0
  check_desktop "$machine_config" > "$workdir/desktop" 2>&1
  ((check_failures == 0))
  grep -F 'sddm is not installed' "$workdir/desktop"
  ln -s "$machine_config" "$workdir/policy-link"
  if configured_desktop_backend "$workdir/policy-link"; then exit 1; fi
  # An omitted backend and an explicit KWin selection use the same checks.
  for policy in 'desktop_user=fixture\n' 'desktop_user=fixture\ndesktop_backend=kwin\n'; do
    printf "$policy" > "$machine_config"
    installed='hyprland uwsm sddm' check_failures=0
    check_desktop "$machine_config" > "$workdir/desktop" 2>&1 || true
    grep -F 'KDE Plasma is not installed' "$workdir/desktop"
    reboot_required=0
    print_summary "$machine_config" > "$workdir/summary"
    grep -F '1. Log in to the configured KDE Plasma (Wayland) desktop' "$workdir/summary"
    grep -F '2. Open https://localhost:47990' "$workdir/summary"
  done
  for invalid in 'desktop_backend=kwin' 'desktop_backend=hyprland-kms' 'desktop_user=extra' 'unknown=1'; do
    printf 'desktop_user=fixture\ndesktop_backend=hyprland-kms\n%s\n' "$invalid" > "$machine_config"
    check_failures=0
    check_desktop "$machine_config" > "$workdir/desktop" 2>&1
    ((check_failures == 1))
    grep -F 'Invalid machine policy' "$workdir/desktop"
  done
  printf 'desktop_user=fixture\ndesktop_backend=hyprland-kms\n' > "$machine_config"
  printf 'desktop_user=missing\ndesktop_backend=hyprland-kms\n' > "$workdir/missing-user.conf"
  chmod 600 "$workdir/missing-user.conf"
  if configured_desktop_backend "$workdir/missing-user.conf"; then exit 1; fi
  chmod 644 "$machine_config"
  if configured_desktop_backend "$machine_config"; then exit 1; fi
  chmod 600 "$machine_config"
  fixture_owner=1000:1000
  if configured_desktop_backend "$machine_config"; then exit 1; fi
  installed='hyprland uwsm sddm' check_failures=0
  check_desktop "$workdir/absent.conf" > "$workdir/desktop" 2>&1 || true
  grep -F 'KDE Plasma is not installed' "$workdir/desktop"
)
printf 'An existing Hyprland KMS policy checks Hyprland/UWSM instead of Plasma.\n'

# Pacman prints the package hook's instructions before the installer summary.
(
  source "$repo/packaging/linux/Arch/vibepollo.install"
  do_print_next_steps > "$workdir/package-steps"
  grep -F '2. Log in as the configured desktop user' "$workdir/package-steps"
  grep -F "'Hyprland (uwsm-managed)' in SDDM" "$workdir/package-steps"
  grep -F '3. Open https://localhost:47990' "$workdir/package-steps"
  if grep -F 'Pairing works at the login screen' "$workdir/package-steps"; then exit 1; fi
)

# First install must request a reboot even if driver status later reports loaded.
(
  pacman() { [[ "$*" == '-Q vibepollo' ]] && return "$package_status"; }
  package_status=1; reboot_required=0
  check_session_restart
  [[ $reboot_required == 1 ]]
  package_status=0
  check_session_restart
  [[ $reboot_required == 1 ]]
  reboot_required=0
  check_session_restart
  [[ $reboot_required == 0 ]]
)
printf 'Fresh installs require a compositor restart even when the driver loads immediately.\n'

# Upgrades must match the running supervisor's signal-forwarding contract.
# Evaluate only this pure selector from each package hook; never execute a
# package hook's top-level host mutations in the test environment.
for package_hook in \
  "$repo/packaging/linux/Arch/vibepollo.install" \
  "$repo/packaging/linux/vibeshine-preinst.in" \
  "$repo/packaging/linux/copr/Sunshine.spec"; do
  (
    eval "$(sed -n '/^vibepollo_select_upgrade_kill_mode() {$/,/^}$/p' "$package_hook")"
    declare -F vibepollo_select_upgrade_kill_mode >/dev/null
    vibepollo_legacy_host="$workdir/supervisor-fixture"
    helper_safe=1
    host_quiescent=0
    vibepollo_privileged_helper_is_safe() { [[ -f "$1" && ! -L "$1" ]] && ((helper_safe)); }
    vibepollo_unit_is_quiescent() { [[ "$1" == vibepollo.service ]] && ((host_quiescent)); }

    printf '%s\n' '  trap request_host_shutdown TERM INT HUP' > "$vibepollo_legacy_host"
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == mixed ]]
    # Prefer the new contract if a transitional helper retains the old marker.
    printf '%s\n' '  trap mark_host_shutdown TERM INT HUP' >> "$vibepollo_legacy_host"
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == mixed ]]
    helper_safe=0
    if vibepollo_select_upgrade_kill_mode; then exit 1; fi
    helper_safe=1

    printf '%s\n' '  trap mark_host_shutdown TERM INT HUP' > "$vibepollo_legacy_host"
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == control-group ]]
    printf '%s\n' \
      "  trap 'forward_host_signal TERM' TERM" \
      "  trap 'forward_host_signal INT' INT" \
      "  trap 'forward_host_signal HUP' HUP" > "$vibepollo_legacy_host"
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == process ]]

    printf '%s\n' "  trap 'forward_host_signal TERM' TERM" > "$vibepollo_legacy_host"
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == mixed ]]
    printf '%s\n' 'unrecognized supervisor' > "$vibepollo_legacy_host"
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == mixed ]]
    host_quiescent=1
    helper_safe=0
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == control-group ]]
    helper_safe=1

    vibepollo_legacy_host="$workdir/absent-supervisor"
    host_quiescent=0
    if vibepollo_select_upgrade_kill_mode; then exit 1; fi
    host_quiescent=1
    vibepollo_select_upgrade_kill_mode
    [[ "$vibepollo_upgrade_kill_mode" == control-group ]]
  )
done
printf 'Package upgrades preserve new and legacy supervisor shutdown contracts.\n'

# Removal and post-install recovery must leave broker/app workers untouched
# when the GPU host has not drained, even if the admission socket has stopped.
for hook_case in \
  'packaging/linux/vibepollo-prerm.in:vibepollo_quiesce_for_removal' \
  'packaging/linux/vibepollo-postinst.in:vibepollo_quiesce_machine_host' \
  'packaging/linux/copr/Sunshine.spec:vibepollo_quiesce_machine_host' \
  'packaging/linux/copr/Sunshine.spec:vibepollo_preun_quiesce'; do
  (
    package_hook="$repo/${hook_case%%:*}"
    quiesce_function=${hook_case#*:}
    # The RPM post-install definition intentionally supersedes its pre-install
    # namesake. Redirect runtime-presence checks and paths into this fixture.
    eval "$(sed -n "/^${quiesce_function}() {$/,/^}$/p" "$package_hook" |
      sed -e "s|/run/systemd/system|$workdir|g" \
          -e "s|/run/vibepollo/|$workdir/absent-runtime/|g")"
    declare -F "$quiesce_function" >/dev/null
    vibepollo_controller="$workdir/absent-controller"
    vibepollo_legacy_handoff="$workdir/absent-runtime/legacy-handoff"
    vibepollo_legacy_handoff_directory="$workdir/absent-runtime/handoff"
    vibepollo_legacy_restore_directory="$workdir/absent-runtime/restore"
    vibepollo_legacy_transition_lock="$workdir/absent-runtime/transition"
    vibepollo_legacy_prelogin_marker="$workdir/absent-runtime/prelogin"
    vq() { "$@"; }
    vibepollo_package_preserved_preflight_is_safe() { return 1; }
    vibepollo_package_open_owned_host_for_stop() { return 0; }
    vibepollo_host_is_stable_or_quiescent() { return 0; }
    vibepollo_restore_template_is_masked() { return 0; }
    vibepollo_disable_legacy_handoff() { return 0; }
    vibepollo_control_socket_is_masked() { return 0; }
    vibepollo_broker_socket_is_masked() { return 0; }
    vibepollo_control_socket="$workdir/absent-runtime/vkms-control.sock"
    vibepollo_broker_socket="$workdir/absent-runtime/session-broker.sock"
    vibepollo_session_record="$workdir/absent-runtime/session.env"
    vibepollo_legacy_acl="$workdir/absent-runtime/session.acl"
    hook_calls="$workdir/hook-calls"
    host_verified=0
    host_quiescent=0
    systemctl() { return 0; }
    timeout() { return 0; }
    vibepollo_stop_exact_unit() { printf 'stop %s\n' "$1" >> "$hook_calls"; }
    vibepollo_unit_is_quiescent() {
      if [[ "$1" == vibepollo.service ]]; then
        ((host_quiescent)) || return 1
        host_verified=1
        printf 'host drained\n' >> "$hook_calls"
      fi
    }
    vibepollo_stop_brokers() {
      ((host_verified)) || return 1
      printf 'stop brokers\n' >> "$hook_calls"
    }
    vibepollo_stop_restore_instances() {
      ((host_verified)) || return 1
      printf 'stop restore instances\n' >> "$hook_calls"
    }
    vibepollo_brokers_are_quiescent() { return 0; }
    vibepollo_restore_instances_are_quiescent() { return 0; }
    vibepollo_unit_is_masked() { return 0; }
    vibepollo_host_unit_is_masked() { return 0; }
    vibepollo_select_upgrade_kill_mode() { return 0; }
    vibepollo_preun_select_upgrade_kill_mode() { return 0; }
    vibepollo_prepare_host_upgrade_fence() { return 0; }
    vibepollo_activate_host_upgrade_fence() { return 0; }
    vibepollo_freeze_controller() { return 0; }
    vibepollo_controller_remains_frozen() { return 0; }
    vibepollo_thaw_controller() { return 0; }
    vibepollo_package_mask() { return 0; }
    vibepollo_package_mark_late() { return 0; }
    vibepollo_package_no_jobs() { return 0; }
    vibepollo_control_instances_are_quiescent() { return 0; }
    vibepollo_unit_is_disabled() { return 0; }
    vibepollo_remove_pam_hook() { return 0; }
    vibepollo_cleanup_legacy_transition_state() { return 0; }
    vibepollo_run_optional_legacy_command() { return 0; }
    vibepollo_runtime_root_is_safe_or_absent() { return 0; }
    vibepollo_remove_legacy_prelogin_marker() { return 0; }
    vibepollo_legacy_acl_is_safe() { return 0; }
    vibepollo_remove_empty_legacy_directory() { return 0; }
    vibepollo_preun_stop_exact_unit() { vibepollo_stop_exact_unit "$@"; }
    vibepollo_preun_unit_is_quiescent() { vibepollo_unit_is_quiescent "$@"; }
    vibepollo_preun_stop_brokers() { vibepollo_stop_brokers; }
    vibepollo_preun_stop_restore_instances() { vibepollo_stop_restore_instances; }
    vibepollo_preun_brokers_are_quiescent() { return 0; }
    vibepollo_preun_restore_instances_are_quiescent() { return 0; }
    vibepollo_preun_control_instances_are_quiescent() { return 0; }
    vibepollo_preun_unit_is_masked() { return 0; }
    vibepollo_preun_unit_is_disabled() { return 0; }
    vibepollo_preun_remove_pam() { return 0; }

    : > "$hook_calls"
    if "$quiesce_function"; then exit 1; fi
    grep -Fxq 'stop vibepollo.service' "$hook_calls"
    ! grep -Fxq 'stop brokers' "$hook_calls"
    ! grep -Fxq 'stop restore instances' "$hook_calls"

    host_quiescent=1
    "$quiesce_function"
    grep -Fxq 'host drained' "$hook_calls"
    grep -Fxq 'stop brokers' "$hook_calls"
  )
done
printf 'Removal and repair refuse broker teardown until the GPU host has drained.\n'

# A pre-replacement failure must not stop the GPU host before broker admission
# was touched. Late failure must prove host drain before thawing/stopping its
# controller; the dedicated recovery fixtures verify actual mask ownership.
for hook in packaging/linux/vibeshine-preinst.in packaging/linux/Arch/vibepollo.install packaging/linux/copr/Sunshine.spec; do
  (
    eval "$(sed -n '/^vibepollo_abort_quiesce() {$/,/^}$/p' "$repo/$hook")"
    actions=''
    vibepollo_package_restore_early() { actions="$actions RESTORE:owned"; }
    vibepollo_package_recover_failed_transaction() { actions="$actions RELEASE:verified"; }
    vibepollo_thaw_controller() { actions="$actions THAW:verified"; }
    vibepollo_stop_exact_unit() { actions="$actions STOP:$1"; }
    vibepollo_unit_is_quiescent() { [[ "$1" != vibepollo.service || "$host_quiescent" == 1 ]]; }
    vibepollo_controller_was_frozen=1
    vibepollo_shutdown_started=0
    vibepollo_package_prior_phase=early
    vibepollo_quiesce_step='early fixture failure'
    host_quiescent=0
    vibepollo_abort_quiesce 2>/dev/null
    [[ "$actions" == ' RESTORE:owned' ]]
    actions=''
    vibepollo_shutdown_started=1
    if vibepollo_abort_quiesce 2>/dev/null; then exit 1; fi
    [[ -z "$actions" ]]
    actions=''
    host_quiescent=1
    vibepollo_broker_socket="$workdir/absent-broker-socket"
    vibepollo_control_socket="$workdir/absent-control-socket"
    vibepollo_abort_quiesce 2>/dev/null
    [[ "$actions" == ' THAW:verified STOP:vibepollo-session-controller.service RELEASE:verified' ]]
    [[ "$actions" != *'enable '* && "$actions" != *'disable '* && "$actions" != *'unmask'* ]]
  )
done
printf 'Failed quiesce restores only owned barriers; late recovery preserves host-before-controller drain order.\n'
# Socket units have no MainPID property. All package formats must accept a
# stopped four-property socket while still rejecting a malformed service.
for package_hook in packaging/linux/vibeshine-preinst.in \
  packaging/linux/vibepollo-postinst.in \
  packaging/linux/vibepollo-prerm.in \
  packaging/linux/copr/Sunshine.spec; do
  (
    unit_function=$(sed -n '/^vibepollo_unit_is_quiescent() {$/,/^}$/p' "$repo/$package_hook")
    if [[ "$package_hook" == *.spec ]]; then unit_function=${unit_function//%%/%}; fi
    eval "$unit_function"
    timeout() { printf '%s\n' "$property_fixture"; }
    vibepollo_cgroup_is_quiescent() { [[ -z "$1" ]]; }
    property_fixture=$'LoadState=loaded\nActiveState=inactive\nSubState=dead\nControlGroup='
    vibepollo_unit_is_quiescent vibepollo-session-exec.socket
    if vibepollo_unit_is_quiescent vibepollo.service; then exit 1; fi
    property_fixture+=$'\nMainPID=1'
    if vibepollo_unit_is_quiescent vibepollo-session-exec.socket; then exit 1; fi
    property_fixture=${property_fixture%$'\nMainPID=1'}$'\nMainPID=0'
    vibepollo_unit_is_quiescent vibepollo-session-exec.socket
  )
done
printf 'Debian and RPM package guards accept stopped sockets without MainPID.\n'
(
  preun_function=$(sed -n '/^vibepollo_preun_unit_is_quiescent() {$/,/^}$/p' \
    "$repo/packaging/linux/copr/Sunshine.spec")
  preun_function=${preun_function//%%/%}
  eval "$preun_function"
  timeout() { printf '%s\n' "$property_fixture"; }
  vibepollo_preun_cgroup_is_quiescent() { [[ -z "$1" ]]; }
  property_fixture=$'LoadState=loaded\nActiveState=inactive\nSubState=dead\nControlGroup='
  vibepollo_preun_unit_is_quiescent vibepollo-session-exec.socket
  if vibepollo_preun_unit_is_quiescent vibepollo.service; then exit 1; fi
)
printf 'RPM removal accepts stopped sockets without MainPID.\n'

(
  source "$repo/packaging/linux/Arch/vibepollo.install"
  fixture=$(mktemp -d /tmp/vibepollo-masked-links.XXXXXXXX)
  trap 'rm -rf -- "$fixture"' EXIT
  mkdir -p "$fixture/usr/lib/systemd/system" \
    "$fixture/etc/systemd/system/graphical.target.wants" \
    "$fixture/etc/systemd/system/sockets.target.wants" \
    "$fixture/run/systemd/system"
  for unit in vibepollo.service vibepollo-session-exec.socket; do
    printf '[Unit]\nDescription=Fixture\n' > "$fixture/usr/lib/systemd/system/$unit"
    ln -s /dev/null "$fixture/run/systemd/system/$unit"
  done
  ln -s "$fixture/usr/lib/systemd/system/vibepollo.service" \
    "$fixture/etc/systemd/system/graphical.target.wants/vibepollo.service"
  ln -s "$fixture/usr/lib/systemd/system/vibepollo-session-exec.socket" \
    "$fixture/etc/systemd/system/sockets.target.wants/vibepollo-session-exec.socket"
  [[ $(systemctl --root="$fixture" is-enabled vibepollo.service) == masked-runtime ]]
  vibepollo_retire_obsolete_boot_links "$fixture"
  [[ ! -e "$fixture/etc/systemd/system/graphical.target.wants/vibepollo.service" ]]
  [[ ! -e "$fixture/etc/systemd/system/sockets.target.wants/vibepollo-session-exec.socket" ]]
  [[ $(systemctl --root="$fixture" is-enabled vibepollo.service) == masked-runtime ]]
  ln -s /dev/null "$fixture/etc/systemd/system/graphical.target.wants/vibepollo.service"
  if vibepollo_retire_obsolete_boot_links "$fixture"; then exit 1; fi
  [[ -L "$fixture/etc/systemd/system/graphical.target.wants/vibepollo.service" ]]
)
printf 'Arch upgrade retires only matching boot links while runtime masks remain.\n'
# Recover an already-installed pre-fix package without changing packaged files
# or making its administrator run a separate locale/configure workaround.
(
  recovery_root="$workdir/recovery"
  mkdir -p "$recovery_root/systemd"
  recovery_helper="$recovery_root/machine-host"
  recovery_controller="$recovery_root/controller"
  recovery_trace="$recovery_root/trace"
  export recovery_trace recovery_prepare_result=0 recovery_cleanup_result=0
  printf '%s\n' '#!/usr/bin/env bash' \
    '[[ "$PWD" == / && "$LC_ALL" == C && "$1" == configure-auto ]] || exit 90' \
    'printf "prepare\n" >> "$recovery_trace"' \
    'exit "$recovery_prepare_result"' > "$recovery_helper"
  printf '%s\n' '#!/usr/bin/env bash' \
    '[[ "$PWD" == / && "$LC_ALL" == C && "$1" == cleanup ]] || exit 91' \
    'printf "cleanup\n" >> "$recovery_trace"' \
    'exit "$recovery_cleanup_result"' > "$recovery_controller"
  chmod 755 "$recovery_helper" "$recovery_controller"
  recovery_unsafe_owner=0
  stat() {
    local format=$2 path=${!#} metadata
    case "$format" in
      '%u:%g:%a:%h')
        metadata=$(command stat -c '%a:%h' -- "$path") || return 1
        printf '%s:0:%s\n' "$recovery_unsafe_owner" "$metadata"
        ;;
      '%u:%g:%a')
        # The real system ancestry is root-owned; the fixture lives in /tmp.
        if [[ "$path" == /tmp ]]; then metadata=755
        else metadata=$(command stat -c '%a' -- "$path") || return 1; fi
        printf '0:0:%s\n' "$metadata"
        ;;
      *) return 1 ;;
    esac
  }
  timeout() { [[ "$1:$2" == '--signal=KILL:40' ]] || return 1; shift 2; "$@"; }
  recovery_start_result=0
  systemctl() {
    printf 'systemctl %s\n' "$*" >> "$recovery_trace"
    [[ "$1" != start ]] || return "$recovery_start_result"
  }
  printf 'original-pairings\n' > "$recovery_root/pairings"
  original_cwd=$PWD
  for attempt in 1 2; do
    : > "$recovery_trace"
    repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"
    [[ "$PWD" == "$original_cwd" ]]
    [[ $(< "$recovery_root/pairings") == original-pairings ]]
    [[ $(< "$recovery_trace") == $'systemctl daemon-reload\nsystemctl stop vibepollo-session-controller.service\ncleanup\nprepare\nsystemctl enable vibepollo-session-controller.service\nsystemctl start vibepollo-session-controller.service' ]]
    dropin="$recovery_root/systemd/vibepollo-session-controller.service.d/99-vibepollo-machine-locale.conf"
    [[ $(< "$dropin") == $'[Service]\nEnvironment=LC_ALL=C' ]]
    [[ $(command stat -c %a -- "$dropin") == 644 ]]
    if [[ "$attempt" == 1 ]]; then chmod 700 "${dropin%/*}"; fi
    [[ $(command stat -c %a -- "${dropin%/*}") == 700 ]]
  done

  # A cleanup or setup failure cannot continue to activation or success.
  recovery_cleanup_result=1; : > "$recovery_trace"
  if (repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"); then exit 1; fi
  ! grep -qE '^prepare|^systemctl (enable|start)' "$recovery_trace"
  recovery_cleanup_result=0; recovery_prepare_result=1; : > "$recovery_trace"
  if (repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"); then exit 1; fi
  ! grep -qE '^systemctl (enable|start)' "$recovery_trace"
  recovery_prepare_result=0; recovery_start_result=1
  if (repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"); then exit 1; fi
  recovery_start_result=0

  # Existing service policy is never followed through links or writable dirs.
  rm "$dropin"; ln -s "$recovery_root/pairings" "$dropin"
  if (repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"); then exit 1; fi
  [[ $(< "$recovery_root/pairings") == original-pairings ]]
  rm "$dropin"
  chmod 777 "$recovery_root/systemd"
  if (repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"); then exit 1; fi
  chmod 755 "$recovery_root/systemd"
  mv "$recovery_root/systemd" "$recovery_root/systemd.real"
  ln -s "$recovery_root/systemd.real" "$recovery_root/systemd"
  if (repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"); then exit 1; fi
  rm "$recovery_root/systemd"
  mv "$recovery_root/systemd.real" "$recovery_root/systemd"
  recovery_unsafe_owner=1000
  if (repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"); then exit 1; fi
  recovery_unsafe_owner=0

  # Fixed packages need no service override, but still retry profile setup.
  printf '\nexport LC_ALL=C\n' >> "$recovery_controller"
  repair_machine_setup "$recovery_helper" "$recovery_controller" "$recovery_root/systemd"
  [[ ! -e "$dropin" ]]
)
printf 'Installer automatically recovers old locale/cwd setup and refuses unsafe or failed recovery.\n'

# Package hooks inherit a safe cwd even with relative --package arguments.
(
  package_directory="$workdir/relative-package"
  mkdir "$package_directory"
  touch "$package_directory/vibepollo.pkg.tar.zst"
  cd "$package_directory"
  local_package=vibepollo.pkg.tar.zst
  prepare_driver_replacement() { :; }
  stage_upgrade_guard() { :; }
  pacman() {
    case "$1" in
      -Qp) printf 'vibepollo 1.0-1\n' ;;
      -U) [[ "$PWD" == / && "${!#}" == "$package_directory/vibepollo.pkg.tar.zst" && "$LC_ALL" == C ]] ;;
      *) return 1 ;;
    esac
  }
  install_from_package
  [[ "$PWD" == "$package_directory" ]]
)
printf 'Relative packages resolve before old package hooks run from a safe working directory.\n'

# The normal CLI must run recovery before it reports a successful install.
(
  main_trace="$workdir/main-trace"
  for step in parse_args require_root require_pacman run_checks install_kernel_headers \
    check_session_restart install_vibepollo check_private_host_security install_virtual_driver install_dualsense_driver \
    open_firewall check_driver_state check_services; do
    eval "$step() { :; }"
  done
  repair_machine_setup() { printf 'repair\n' >> "$main_trace"; return "$main_repair_result"; }
  print_summary() { printf 'summary\n' >> "$main_trace"; }
  main_repair_result=0; : > "$main_trace"
  main
  [[ $(< "$main_trace") == $'repair\nsummary' ]]
  main_repair_result=1; : > "$main_trace"
  if (set -e; main); then exit 1; fi
  [[ $(< "$main_trace") == repair ]]
)
printf 'Normal install cannot report success before automatic recovery completes.\n'
