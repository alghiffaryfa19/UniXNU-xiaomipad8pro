#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-lw-quiet (LT-D10, owner 2026-11-25 09:28: keep the password login, fix the login-window CPU loop).
# At the login window (nobody owns /dev/console) Apple's audiomxd spins in a BTAudioRoutingRequest retry loop (UpdateAudioState ->
# "No user logged in" -> "audioaccessoryd died" -> again), ~1.3 cores on piano with configd answering its console-user queries; the
# same loop is seen on a Mac mini's login window (its audiomxd log quarantined for volume). This daemon keeps audiomxd stopped
# (SIGSTOP) while no user is logged in and continues it (SIGCONT) the moment one is; a launchd restart of audiomxd (new pid) is
# handled the same way. Tablet A/B 2026-11-25 09:5x: audiomxd 73 % + configd 45 % -> 0; the login completes, audiomxd resumes,
# sound plays. Off with boot-arg piano-lw-quiet=0.
args=$(sysctl -n kern.piano_bootargs 2>/dev/null || sysctl -n kern.bootargs 2>/dev/null)
case " $args " in *" piano-lw-quiet=0 "*) exit 0;; esac
stopped=''
audio_check_in=0

audio_pid() { pgrep -ox audiomxd; }

resume() {
  [ -n "$stopped" ] || return 0
  if [ "$(audio_pid)" = "$stopped" ]; then
    kill -CONT "$stopped" 2>/dev/null || return 1
    logger -t piano-lw-quiet "audiomxd $stopped continued"
  fi
  stopped=''
}

trap 'resume || :' EXIT
trap 'exit 0' TERM INT HUP
while :; do
  interval=5
  u=$(stat -f %Su /dev/console 2>/dev/null) || u=''
  case "$u" in
    '') interval=1 ;;
    root|loginwindow)
      # Keep console checks responsive to login, and probe for a replacement
      # audiomxd less often once the current process is stopped.
      interval=2
      if [ "$audio_check_in" -le 0 ]; then
        p=$(audio_pid)
        if [ "$p" != "$stopped" ]; then
          stopped=''
          if [ -n "$p" ] && kill -STOP "$p" 2>/dev/null; then
            stopped=$p
            logger -t piano-lw-quiet "audiomxd $p stopped (no console user)"
          fi
        fi
        audio_check_in=5
      fi
      if [ -z "$stopped" ]; then interval=1; audio_check_in=0
      else
        [ "$interval" -le "$audio_check_in" ] || interval=$audio_check_in
        audio_check_in=$((audio_check_in - interval))
      fi
      ;;
    *) audio_check_in=0; resume || interval=1 ;; # /dev/console alone detects a subsequent logout.
  esac
  sleep "$interval" & wait "$!"
done
