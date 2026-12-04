/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <net/kpi_interface.h>
/* Older k27 build compilers lack the warning referenced by socketvar.h. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-warning-option"
#include <net/route_private.h>
#pragma clang diagnostic pop
#include <netinet/in.h>
#include <sys/systm.h>

/* Read the default IPv4 route scoped to the Wi-Fi ifnet. The radio worker
 * submits the ARP itself so a failed RX path cannot satisfy the probe. */
int piano_wifi_probe_route(uint32_t ifindex, uint8_t source[4], uint8_t gateway[4])
{
  if (!ifindex) return 0;
  struct sockaddr_in dest = {.sin_len = sizeof dest, .sin_family = AF_INET};
  struct rtentry *route = rtalloc1_scoped((struct sockaddr *)&dest, 0, RTF_CLONING | RTF_PRCLONING, ifindex);
  if (!route) return 0;

  struct sockaddr_in local = {}, next = {};
  RT_LOCK(route);
  if ((route->rt_flags & (RTF_UP | RTF_GATEWAY | RTF_REJECT | RTF_BLACKHOLE)) == (RTF_UP | RTF_GATEWAY) &&
      route->rt_ifp && ifnet_index(route->rt_ifp) == ifindex &&
      route->rt_gateway && route->rt_gateway->sa_family == AF_INET && route->rt_gateway->sa_len >= sizeof next &&
      route->rt_ifa && ifaddr_address(route->rt_ifa, (struct sockaddr *)&local, sizeof local) == 0)
    memcpy(&next, route->rt_gateway, sizeof next);
  RT_UNLOCK(route);
  rtfree(route);
  if (local.sin_family != AF_INET || !local.sin_addr.s_addr || !next.sin_addr.s_addr) return 0;
  memcpy(source, &local.sin_addr, 4);
  memcpy(gateway, &next.sin_addr, 4);
  return 1;
}
