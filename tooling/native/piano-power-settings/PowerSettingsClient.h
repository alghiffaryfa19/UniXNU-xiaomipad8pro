// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The Mach-service client of piano-power-settings (docs/policy.md section 13), shared by the settings pane, the fallback app and the host
// tests. The UI never writes the plist or a sysctl: every change is a "set" request to the root daemon.
#ifndef PIANO_POWER_SETTINGS_CLIENT_H
#define PIANO_POWER_SETTINGS_CLIENT_H

#include "PowerSettingsModel.h"
#include <stdio.h>
#include <string.h>
#include <xpc/xpc.h>

// XPC objects are Objective-C objects under ARC (xpc_release is unavailable there) and need the explicit release otherwise.
#if defined(__OBJC__) && __has_feature(objc_arc)
#define PS_XPC_RELEASE(x) ((void)0)
#else
#define PS_XPC_RELEASE(x) xpc_release(x)
#endif

struct ps_client_result {
  int ok;                             // the daemon answered ok
  char error[200];                    // when not ok: why (the daemon's text, or the transport's)
  char value[PS_NKEYS][16];           // the four settings as the daemon holds them ("sleep", "displayOff"; "on", "off")
  int64_t backlight;                  // PianoBacklight's piano-backlight-auto-requested (1/0), -1: no automatic mode
  int kernel;                         // the kernel had every sysctl at the last apply
  uint64_t requests;                  // display-off requests PianoPolicy made
  int64_t served;                     // and the daemon's served count (-1: no sysctl)
  char policy[1536];                  // machdep.piano_policy
};

static inline int ps_client_call(const char *service, const char *op, const char *key, const char *value, struct ps_client_result *r)
{
  memset(r, 0, sizeof *r);
  snprintf(r->error, sizeof r->error, "no answer");
  xpc_connection_t c = xpc_connection_create_mach_service(service ? service : PS_SERVICE, NULL, 0);
  xpc_connection_set_event_handler(c, ^(xpc_object_t e) { (void)e; });
  xpc_connection_resume(c);
  xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_string(m, "op", op);
  if (key) xpc_dictionary_set_string(m, "key", key);
  if (value) xpc_dictionary_set_string(m, "value", value);
  xpc_object_t a = xpc_connection_send_message_with_reply_sync(c, m);
  if (xpc_get_type(a) == XPC_TYPE_ERROR) {
    snprintf(r->error, sizeof r->error, "%s",
             a == XPC_ERROR_CONNECTION_INVALID ? "the piano-power-settings daemon is not running" : "the piano-power-settings daemon did not answer");
  } else if (xpc_get_type(a) == XPC_TYPE_DICTIONARY) {
    r->ok = xpc_dictionary_get_bool(a, "ok");
    const char *e = xpc_dictionary_get_string(a, "error");
    snprintf(r->error, sizeof r->error, "%s", e ? e : "");
    for (int k = 0; k < PS_NKEYS; ++k) {
      const char *v = xpc_dictionary_get_string(a, ps_key_names[k]);
      snprintf(r->value[k], sizeof r->value[k], "%s", v ? v : "");
    }
    r->kernel = xpc_dictionary_get_bool(a, "kernel");
    r->backlight = xpc_dictionary_get_value(a, "backlight") ? xpc_dictionary_get_int64(a, "backlight") : -1;
    r->requests = xpc_dictionary_get_uint64(a, "requests");
    r->served = xpc_dictionary_get_int64(a, "served");
    const char *p = xpc_dictionary_get_string(a, "policy");
    snprintf(r->policy, sizeof r->policy, "%s", p ? p : "");
  }
  PS_XPC_RELEASE(a);
  PS_XPC_RELEASE(m);
  xpc_connection_cancel(c);
  PS_XPC_RELEASE(c);
  return r->ok ? 0 : -1;
}

#endif
