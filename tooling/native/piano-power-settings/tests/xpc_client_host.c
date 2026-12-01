// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test client of piano-power-settings' Mach service: xpc_client_host SERVICE OP [KEY VALUE]; prints the reply as lines.
#include "../PowerSettingsClient.h"
#include <stdlib.h>

int main(int argc, char **argv)
{
  if (argc < 3) return 2;
  struct ps_client_result r;
  int rc;
  if (!strcmp(argv[2], "bootflag"))
    rc = ps_client_call(argv[1], "bootflag", NULL, NULL, &r);   // read the raw byte
  else if (!strcmp(argv[2], "bootflag-set"))
    rc = ps_client_call(argv[1], "bootflag-set", NULL, argc > 3 ? argv[3] : NULL, &r);   // write a request (the raw string, so the daemon parses it)
  else
    rc = ps_client_call(argv[1], argv[2], argc > 3 ? argv[3] : NULL, argc > 4 ? argv[4] : NULL, &r);
  printf("ok=%d\nerror=%s\n", r.ok, r.error);
  for (int k = 0; k < PS_NKEYS; ++k) printf("%s=%s\n", ps_key_names[k], r.value[k]);
  printf("kernel=%d\nrequests=%llu\nserved=%lld\nbootflag=%lld\nbfstatus=%lld\n", r.kernel, (unsigned long long)r.requests,
         (long long)r.served, (long long)r.bootflag, (long long)r.bfstatus);
  return rc ? 1 : 0;
}
