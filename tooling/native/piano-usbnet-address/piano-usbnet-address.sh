#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-usbnet-address (configs/userland.toml; docs/drivers/usb-device-debug.md section 14.9): the USB network's debug address
# on PianoUsbNet's interface kept through configd's own configuration of that interface. The legacy address (169.254.80.2/16,
# MAC 02:50:49:41:4e:02, the address tooling/native/desk-ssh.sh dials) is set by desk-dev.sh with `ipconfig set IF MANUAL`, which
# is IPConfiguration's setting, not a SystemConfiguration service: when configd configures the interface itself (the registry's
# quiet, or the login wave on a fast boot) it applies its service for it, DHCP with a self-assigned link-local address, and the
# fixed address is gone; ssh then times out (ufs4a, ufs4b, the v6 RAM test of 2026-11-14: private host-checks
# SSH-AFTER-LOGIN.md, H1, inferred).
# Per unit (docs/drivers/usb-device-debug.md multi-unit section): a tablet whose kernel derives its identity from its hardware
# serial (ADT /chosen piano-hw-serial) has a per-unit NCM MAC 02:50:49:41:<b2>:<b3&fe>, and this sets and keeps that link's own
# /30 from the USB debug address pool instead (network 10.80.<b2>.<b3&fc>, the Mac .1, the tablet .2): two tablets then share no address, no
# MAC and no route. The interface is found by the 02:50:49:41: prefix; the legacy MAC keeps the legacy behavior byte for byte
# (desk-dev.sh sets the address, this keeps it).
# ONE shared derivation contract with package/PianoDwc3/UsbDescriptors.h's deriveUnitIdentity (the kernel: serial -> identity,
# with the escape that reserves every fixed MAC) and tooling/native/desk-ssh.sh (the Mac: serial -> host MAC, same escape, then
# MAC -> address): the address table 10.80.<b2>.<(b3&fc)+2> and the reserved/fixed MAC set 4e:01 (PianoNullEthernet's en0),
# 4e:02/4e:03 (the legacy USB pair) and 4e:04 (the Wi-Fi station) are byte-identical across the three; a per-unit MAC never
# equals a fixed one because the kernel's derivation escapes it.
#   1. waits (300 s) for the interface. Legacy MAC: also for desk-dev's fixed address on it; a DHCP lease (Internet Sharing on
#      the Mac) or no address by then: nothing to keep, it exits. Per-unit MAC: the /30 is set here at once (ipconfig MANUAL).
#   2. in the background: the interface's SystemConfiguration service (the one configd made for it, else a new "Piano USB" on its
#      hardware port) set to IPv4 Manual <address>/<mask> with networksetup, so configd applies the address itself whenever it
#      configures the interface; on a persistent Data store (the installed system) the setting stays. networksetup waits until
#      configd's interface list is ready (the registry's quiet or the login wave): its line says after how long.
#   3. for 600 s, every 10 s: the address on the interface, else one console line with what is there instead (its inet addresses and
#      scutil --nwi's IPv4 part: the check of H1) and the address set again (ipconfig MANUAL).
# PIANO_USBNET_COMPAT_ALIAS=1 (single tablet only!): additionally alias the legacy 169.254.80.2/16 on a per-unit interface, for a
# Mac-side script not yet updated to the /30.
# Without a nonzero piano-usb-net=N boot argument, exits at once. Lines "piano-usbnet-address: ..." on the console.
# A test runs it with PIANO_USBNET_PATH (stub commands first), PIANO_USBNET_OUT (a file), PIANO_USBNET_WAIT/_GUARD/_PERIOD.
set -u
PATH=${PIANO_USBNET_PATH:-/usr/sbin:/usr/bin:/sbin:/bin}
out=${PIANO_USBNET_OUT:-/dev/console}
legacy_fixed=169.254.80.2 legacy_mask=255.255.0.0
legacy_mac=02:50:49:41:4e:02 prefix=02:50:49:41: svc="Piano USB"
fixed=169.254.80.2 mask=255.255.0.0 per_unit=
wait_s=${PIANO_USBNET_WAIT:-300} guard_s=${PIANO_USBNET_GUARD:-600} period=${PIANO_USBNET_PERIOD:-10}
say() { printf 'piano-usbnet-address: %.230s\n' "$1" >> "$out" 2> /dev/null; }

. "$(dirname "$0")/piano-bootargs.sh"
value=$(piano_bootarg piano-usb-net) || exit 0
case "$value" in
  [0-9]*) ;;
  *) exit 0 ;;
esac
number=$(printf '%u' "$value" 2>/dev/null) || exit 0
[ "${#number}" -le 10 ] && [ "$number" -gt 0 ] && [ "$number" -le 4294967295 ] || exit 0

mac_of() { ifconfig "$1" 2> /dev/null | sed -n 's/^[[:space:]]*ether \([0-9a-f:]*\).*/\1/p'; }
ifname= w=0 per_unit=
has() { [ -n "$ifname" ] && ifconfig "$ifname" 2> /dev/null | grep -q "inet $fixed "; }
first_inet() { ifconfig "$ifname" 2> /dev/null | awk '$1 == "inet" {print $2; exit}'; }
# The gadget's interface: first a per-unit MAC (02:50:49:41:<b2>:<b3&fe>; never 4e:01 PianoNullEthernet's en0 or 4e:04 the
# Wi-Fi station, which share the OUI), else the exact legacy one. Sets ifname and, per unit, fixed/mask from the MAC.
detect() {
  ifname= per_unit=
  for i in $(ifconfig -l 2> /dev/null); do
    m=$(mac_of "$i")
    case $m in
      "${prefix}4e:01" | "${prefix}4e:02" | "${prefix}4e:03" | "${prefix}4e:04") ;;   # the OUI's fixed set (kFixedMacs in
                                                                                      # package/PianoDwc3/UsbDescriptors.h, the
                                                                                      # shared contract above): PianoNullEthernet's
                                                                                      # en0 (01), the legacy pair (02/03), the
                                                                                      # Wi-Fi station (04): never a per-unit link
      "$prefix"*)
        ifname=$i per_unit=1   # the kernel's per-unit identity (PianoDwc3's piano-hw-serial): this link's own /30 from the USB debug address pool
        tail=${m#"$prefix"} b2=${tail%%:*} pair=${tail#*:} b3=${pair%%:*}
        b2=$(printf '%u' "0x$b2") b3=$(printf '%u' "0x$b3")
        fixed=$(printf '10.80.%u.%u' "$b2" "$(( (b3 & 252) + 2 ))") mask=255.255.255.252
        break ;;
    esac
  done
  if [ -z "$ifname" ]; then
    for i in $(ifconfig -l 2> /dev/null); do
      [ "$(mac_of "$i")" = "$legacy_mac" ] && { ifname=$i; break; }
    done
  fi
}

while [ "$w" -lt "$wait_s" ]; do
  [ -n "$ifname" ] || detect
  if [ -n "$ifname" ]; then
    if [ -n "$per_unit" ]; then
      if ! has; then ipconfig set "$ifname" MANUAL "$fixed" "$mask" 2> /dev/null; sleep 1; fi
      has && break
    else
      has && break
      a=$(first_inet)
      [ -n "$a" ] && [ "${a#169.254.}" = "$a" ] && break   # a DHCP lease: configd's own configuration is what serves
    fi
  fi
  sleep 2
  w=$((w + 2))
done
[ -n "$ifname" ] || { say "no interface with MAC $prefix... after ${w} s: nothing to keep"; exit 0; }
if [ -n "$per_unit" ]; then
  has || { say "$ifname (MAC $(mac_of "$ifname")) took no $fixed/$mask: nothing to keep"; exit 0; }
  say "$ifname (MAC $(mac_of "$ifname")) set to $fixed/$mask (after ${w} s, per unit): its SystemConfiguration service next, the address guarded for ${guard_s} s"
  if [ "${PIANO_USBNET_COMPAT_ALIAS:-0}" = 1 ]; then
    ifconfig "$ifname" inet "$legacy_fixed" netmask 255.255.0.0 alias 2> /dev/null &&
      say "$ifname: legacy $legacy_fixed/16 aliased too (PIANO_USBNET_COMPAT_ALIAS=1; single tablet only: two tablets collide on it)"
  fi
elif ! has; then
  a=$(first_inet)
  say "$ifname has ${a:-no IPv4 address}, not $fixed, after ${w} s (a DHCP lease, or desk-dev did not set it): nothing to keep"
  exit 0
else
  say "$ifname has $fixed (after ${w} s): its SystemConfiguration service next, the address guarded for ${guard_s} s"
fi

(
  t0=$(date +%s)
  cur=$(networksetup -listnetworkserviceorder 2> /dev/null | awk -v d="$ifname" '
    /^\([0-9*]+\) / { s = $0; sub(/^\([0-9*]+\) /, "", s) }
    index($0, "Device: " d ")") { print s; exit }')
  made=
  if [ -z "$cur" ]; then
    port=$(networksetup -listallhardwareports 2> /dev/null | awk -v d="$ifname" '
      /^Hardware Port: / { p = $0; sub(/^Hardware Port: /, "", p) }
      $1 == "Device:" && $2 == d { print p; exit }')
    if [ -n "$port" ] && networksetup -createnetworkservice "$svc" "$port" > /dev/null 2>&1; then cur=$svc made=" (made, on port $port)"; fi
  fi
  if [ -n "$cur" ] && networksetup -setmanual "$cur" "$fixed" "$mask" > /dev/null 2>&1; then
    short=$([ "$mask" = 255.255.255.252 ] && echo 30 || echo 16)
    say "$ifname: service \"$cur\"$made set to IPv4 Manual $fixed/$short after $(( $(date +%s) - t0 )) s: configd applies it from now on"
  else
    say "$ifname: no service set after $(( $(date +%s) - t0 )) s (service ${cur:-none}, port ${port:-not listed}): the guard alone keeps it"
  fi
) &

end=$(( $(date +%s) + guard_s )) lost=0
while [ "$(date +%s)" -lt "$end" ]; do
  sleep "$period"
  has && continue
  lost=$((lost + 1))
  if [ "$lost" -le 3 ]; then
    now=$(ifconfig "$ifname" 2> /dev/null | awk '$1 == "inet" { printf "%s ", $2 }')
    nwi=$(scutil --nwi 2> /dev/null | awk '/^IPv4/ { f = 1 } /^IPv6/ { f = 0 } f && NF { printf "%s; ", $0 }')
    say "$ifname lost $fixed (inet now: ${now:-none}; scutil --nwi: ${nwi:-nothing}): set again (loss $lost)"
  fi
  ipconfig set "$ifname" MANUAL "$fixed" "$mask" 2> /dev/null
done
wait
say "$ifname: guard over after ${guard_s} s, $lost losses, $fixed $(has && echo present || echo ABSENT)"
exit 0
