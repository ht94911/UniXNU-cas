/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdio.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "qcom/PeachNet.h"
#include "qcom/PeachDhcp.h"
typedef void *ifnet_t;
typedef struct sockaddr_in *ifaddr_t;
static int net_lock;
#define lck_mtx_lock(p) ((void)(p))
#define lck_mtx_unlock(p) ((void)(p))
static unsigned net_online = 1, net_data_blocked;
static ifnet_t net_interface = (void *)1;
static PeachNetNetwork net_observed;
static unsigned char net_mac[6] = {2,0,0,0,0,1}, net_dhcp_xid[4];
static unsigned net_dhcp_xid_valid;
static struct sockaddr_in addresses[3];
static ifaddr_t address_list[] = {addresses, addresses + 1, addresses + 2, NULL};
static unsigned allocations, frees;
static int list_error;
static int ifnet_get_address_list_family(ifnet_t p, ifaddr_t **list, int family)
{ assert(p && family == AF_INET); if (list_error) return list_error; *list = address_list; allocations++; return 0; }
static int ifaddr_address(ifaddr_t addr, struct sockaddr *out, unsigned bytes)
{ assert(bytes == sizeof(*addr)); memcpy(out, addr, bytes); return 0; }
static void ifnet_free_address_list(ifaddr_t *list)
{ assert(list == address_list); frees++; }
