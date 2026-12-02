#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# ssh into the tablet over the USB network (piano-usb-net=1: the desk-dev image, tooling/k27/desk-dev.sh; docs/drivers/usb-device-debug.md
# section 14.8), on the Mac. No root needed.
#
#   tooling/native/desk-ssh.sh [-a ADDRESS] [-s SERIAL] [-u ACCOUNT] [-n] [COMMAND ...]
#
# ADDRESS  the tablet's: default derived from the cable interface's MAC (per unit: 10.80.<b2>.<(b3&fc)+2>, this link's own /30 of
#          the USB debug address pool — two tablets share no address, no MAC and no route; legacy MAC 02:50:49:41:4e:03: 169.254.80.2,
#          desk-dev.sh's fixed link-local; its console line "desk-dev: usb net: en1 inet ..." says which it took; fe80::...: the
#          interface is added as its scope)
# SERIAL   which tablet, when two are plugged in at once: the 8-hex hardware serial whose per-unit identity PianoDwc3 derives
#          (ADT /chosen piano-hw-serial); the Mac's end of that cable is 02:50:49:41:<b2>:<b3|1>. One tablet attached: not needed.
#          DESK_SSH_MAC pins the interface's MAC instead (or in tests, any interface's MAC: the target derives from it).
# ACCOUNT  the tablet's account: DESK_SSH_USER, else this Mac's user name
# -n       print the ssh command instead of running it (DESK_SSH_MAC=<another interface's MAC> with it: a test without the tablet)
# The key is out/desk-dev/id_ed25519 (made once by tooling/k27/build-desktop-images.sh desk-dev, the public half in the image). The
# Mac's end of the link is the interface with the derived (or legacy) MAC (usb-console.py --list names it); for a 169.254 address ssh
# is bound to it (-B): macOS routes 169.254/16 to its primary interface (Wi-Fi), not to the cable, and a socket bound to the cable's
# address takes the route scoped to it — a /30 target needs no bind, its route is the interface's own. The tablet's host keys are
# new each boot (its Data is volatile), so none is kept or checked: the link is the cable to a development image, never a network.
set -eu
D=$(cd "$(dirname "$0")/../.." && pwd)
addr= user=${DESK_SSH_USER:-$(id -un)} dry= serial= want=
while getopts a:s:u:n o; do
  case $o in a) addr=$OPTARG ;; s) serial=$OPTARG ;; u) user=$OPTARG ;; n) dry=1 ;; *) sed -n '6,11p' "$0" >&2; exit 2 ;; esac
done
shift $((OPTIND - 1))
key=$D/out/desk-dev/id_ed25519
[ -f "$key" ] || { echo "desk-ssh: no $key (tooling/k27/build-desktop-images.sh desk-dev makes it)" >&2; exit 1; }
# Which cable: DESK_SSH_MAC wins, then the serial's derived host MAC (PianoDwc3's per-unit identity), then the legacy one.
if [ -n "${DESK_SSH_MAC:-}" ]; then
  ether=$DESK_SSH_MAC
elif [ -n "$serial" ]; then
  hex=$(printf '%s' "$serial" | tr 'A-Z' 'a-z')
  case $hex in
    piano*) hex=${hex#piano} ;;   # "PIANO0A0B00C3" pasted whole
  esac
  case $hex in
    [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;;
    *) echo "desk-ssh: -s $serial: the hardware serial is 8 hex characters (usb-console.py --list names them)" >&2; exit 2 ;;
  esac
  b2=$(( 16#$(printf '%s' "$hex" | cut -c 5-6) )) b3=$(( 16#$(printf '%s' "$hex" | cut -c 7-8) ))   # the serial's b2 b3
  ether=$(printf '02:50:49:41:%02x:%02x' "$b2" "$(( b3 | 1 ))")
else
  ether=02:50:49:41:4e:03
fi
found= nfound=0
for i in $(ifconfig -l); do
  if ifconfig "$i" 2> /dev/null | grep -q "ether $ether"; then found="$found$i "; nfound=$((nfound + 1)); fi
done
if [ "$nfound" -eq 0 ]; then
  # Nothing with that MAC: one attached cable is chosen (as with one tablet, always), several need their names (-s or DESK_SSH_MAC).
  family= nfamily=0 one= onemac=
  for i in $(ifconfig -l); do
    m=$(ifconfig "$i" 2> /dev/null | sed -n 's/^[[:space:]]*ether \(02:50:49:41:[0-9a-f:]*\).*/\1/p')
    case $m in
      02:50:49:41:4e:01 | 02:50:49:41:4e:04) ;;   # not USB cables: PianoNullEthernet's en0, the Wi-Fi station
      02:50:49:41:*) family="$family$i $m; " nfamily=$((nfamily + 1)) one=$i onemac=$m ;;
    esac
  done
  if [ "$nfamily" -gt 1 ]; then
    echo "desk-ssh: ${nfamily} piano cables attached (${family%  }): name one with -s <serial> (usb-console.py --list)" >&2
    exit 2
  fi
  if [ "$nfamily" -eq 1 ] && [ -z "$serial" ] && [ -z "${DESK_SSH_MAC:-}" ]; then
    mac=$one ether=$onemac
    found=$one nfound=1
  else
    echo "desk-ssh: no interface with MAC $ether: the tablet's USB network is not up (piano-usb-net=1? usb-console.py --list${serial:+, -s $serial})" >&2
    exit 1
  fi
fi
if [ "$nfound" -gt 1 ]; then
  echo "desk-ssh: more than one interface with MAC $ether (${found% }): unplug one" >&2
  exit 2
fi
mac=${found% }
# The tablet's address from the cable interface's MAC (the same table as piano-usbnet-address.sh and the kernel).
if [ -z "$addr" ]; then
  case $ether in
    02:50:49:41:4e:03) addr=169.254.80.2 ;;   # legacy: desk-dev's fixed link-local, as always
    02:50:49:41:??*)
      pair=${ether#02:50:49:41:}
      b2=$(( 16#${pair%%:*} )) b3=$(( 16#${pair#*:} ))
      addr=$(printf '10.80.%d.%d' "$b2" "$(( (b3 & 252) + 2 ))") ;;
    *) addr=169.254.80.2 ;;
  esac
fi
bind=
case $addr in
  169.254.*)
    ifconfig "$mac" | grep -q 'inet 169\.254\.' ||
      { echo "desk-ssh: $mac has no 169.254 address (leave it at \"Using DHCP\": without a server it self-assigns one in seconds)" >&2; exit 1; }
    bind=$mac ;;
  fe80:*%*) ;;
  fe80:*) addr=$addr%$mac ;;
esac
# ssh [options] destination [command]: "$@" is the command; the destination, then the options, go in front of it.
set -- "$user@$addr" "$@"
set -- -i "$key" -o IdentitiesOnly=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
  -o ConnectTimeout=10 "$@"
[ -z "$bind" ] || set -- -B "$bind" "$@"
if [ -n "$dry" ]; then echo ssh "$@"; exit 0; fi
exec ssh "$@"
