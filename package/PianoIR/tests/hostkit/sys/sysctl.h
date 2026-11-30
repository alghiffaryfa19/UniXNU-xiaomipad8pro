// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of sys/sysctl.h: the XNU-shaped runtime OID the kext registers (registerOid's fields) and the
// SYSCTL_OUT the handler uses. sysctl_register_oid is a no-op on the host.
#pragma once
#include <stddef.h>
#include <stdint.h>

struct sysctl_req;
struct sysctl_oid {
  struct sysctl_oid *oid_parent;
  int oid_number;
  int oid_kind;
  void *oid_arg1;
  void *oid_arg2;
  const char *oid_name;
  int (*oid_handler)(struct sysctl_oid *, void *, int, struct sysctl_req *);
  const char *oid_fmt;
  const char *oid_descr;
  long oid_version;
  int oid_refcnt;
};

#define OID_AUTO (-1)
#define CTLTYPE_STRING 2
#define CTLFLAG_RD 0x40
#define CTLFLAG_LOCKED 0x100
#define CTLFLAG_OID2 0x4000
#define SYSCTL_OID_VERSION 1
#define SYSCTL_OUT(req, buffer, length) sysctl_out_mock((req), (buffer), (length))

void sysctl_register_oid(struct sysctl_oid *);
int sysctl_out_mock(struct sysctl_req *, const void *, size_t);
