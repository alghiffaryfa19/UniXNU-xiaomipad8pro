// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test client of piano-power-settings' Mach service: xpc_client_host SERVICE OP [KEY VALUE]; prints the reply as lines.
#include "../PowerSettingsClient.h"

int main(int argc, char **argv)
{
  if (argc < 3) return 2;
  struct ps_client_result r;
  const int rc = ps_client_call(argv[1], argv[2], argc > 3 ? argv[3] : NULL, argc > 4 ? argv[4] : NULL, &r);
  printf("ok=%d\nerror=%s\n", r.ok, r.error);
  for (int k = 0; k < PS_NKEYS; ++k) printf("%s=%s\n", ps_key_names[k], r.value[k]);
  printf("kernel=%d\nrequests=%llu\nserved=%lld\n", r.kernel, (unsigned long long)r.requests, (long long)r.served);
  return rc ? 1 : 0;
}
