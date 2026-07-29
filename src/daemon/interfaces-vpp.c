/* -*- mode: c; c-file-style: "openbsd" -*- */
/*
 * Copyright (c) 2024
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* VPP interface support for lldpd.
 *
 * When VPP's Linux Control Plane (LCP) plugin creates tap interfaces on the
 * host, lldpd discovers them normally via netlink.  However the LLDP frames
 * should advertise the VPP dataplane interface identity (name, MAC, speed,
 * MTU) instead of the host-side tap pair.
 *
 * This module connects to VPP via VAPI and:
 *   1. Queries LCP interface pairs  (tap ↔ VPP phy mapping)
 *   2. Retrieves VPP dataplane interface details
 *   3. Overrides port metadata on matching lldpd_hardware entries
 *
 * Packet I/O still flows through the tap interfaces – only the metadata
 * advertised in LLDP TLVs is changed.
 *
 * Build with:  ./configure --with-vpp
 * Requires:    VPP development headers (vpp-dev) and linux-cp plugin headers.
 */

#include "lldpd.h"

#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>

#include <vapi/vapi.h>
#include <vapi/interface.api.vapi.h>
#include <vapi/lcp.api.vapi.h>

/* Register VAPI message IDs – must appear exactly once per compilation unit.
 * Older VPP uses DEFINE_VAPI_MSG_IDS_xxx_API, newer builds (with JSON API
 * definitions) use DEFINE_VAPI_MSG_IDS_xxx_API_JSON.  Support both. */
#ifdef DEFINE_VAPI_MSG_IDS_INTERFACE_API_JSON
DEFINE_VAPI_MSG_IDS_INTERFACE_API_JSON;
#else
DEFINE_VAPI_MSG_IDS_INTERFACE_API;
#endif
#ifdef DEFINE_VAPI_MSG_IDS_LCP_API_JSON
DEFINE_VAPI_MSG_IDS_LCP_API_JSON;
#else
DEFINE_VAPI_MSG_IDS_LCP_API;
#endif

/* ------------------------------------------------------------------ */
/*  Data structures                                                    */
/* ------------------------------------------------------------------ */

/* Cached information about a single VPP dataplane interface. */
struct vpp_iface {
	uint32_t sw_if_index;
	char name[64];
	char tag[128];  /* user-set interface tag ("set interface tag ...") */
	uint8_t mac[ETHER_ADDR_LEN];
	uint32_t link_speed;  /* kbps */
	uint8_t link_duplex;  /* 0 = unknown, 1 = half, 2 = full */
	uint16_t link_mtu;
	uint32_t flags;       /* IF_STATUS_API_FLAG_* */
};

/* One LCP interface-pair entry (tap ↔ VPP phy). */
struct vpp_lcp_pair {
	uint32_t phy_sw_if_index;
	char host_if_name[64]; /* host-side tap name */
};

/* Callback context used while collecting VAPI results.  Arrays grow
 * dynamically – there is no hard upper bound on VPP interfaces. */
struct vpp_collect_ctx {
	struct vpp_iface *ifaces;
	int n_ifaces;
	int alloc_ifaces;
	struct vpp_lcp_pair *pairs;
	int n_pairs;
	int alloc_pairs;
	volatile int done; /* set by callback on final (is_last) message */
};

/* ------------------------------------------------------------------ */
/*  Module-level VAPI context                                          */
/* ------------------------------------------------------------------ */

#ifndef VPP_API_SOCK
#define VPP_API_SOCK "/run/vpp/api.sock"
#endif

#define VPP_VAPI_REQUEST_TIMEOUT_S 5 /* overall deadline per request */
#define VPP_VAPI_DISPATCH_SLICE_S  1 /* wait per dispatch_one_timedwait */

static vapi_ctx_t vpp_ctx;

/* ------------------------------------------------------------------ */
/*  Connection management                                              */
/*                                                                     */
/*  VPP prunes idle API clients that fail to answer keepalive pings.   */
/*  In VAPI_MODE_NONBLOCKING keepalives are only answered inside       */
/*  vapi_dispatch_*(), which we only call during interfaces_update().   */
/*  If lldpd is idle for longer than VPP's dead-client-scan interval   */
/*  (~60 s default) the connection is reaped.                          */
/*                                                                     */
/*  We detect this as a transport error from the dispatch loop and     */
/*  tear down the stale context.  vpp_ensure_connected() lazily        */
/*  re-establishes it before the next VAPI operation.                  */
/* ------------------------------------------------------------------ */

static void
vpp_drop_connection(void)
{
	if (!vpp_ctx) return;
	vapi_disconnect(vpp_ctx);
	vapi_ctx_free(vpp_ctx);
	vpp_ctx = NULL;
	log_debug("interfaces", "VPP: dropped API connection");
}

/* (Re-)connect to VPP.  Idempotent if already connected. */
static int
vpp_ensure_connected(void)
{
	vapi_error_e rv;

	if (vpp_ctx) return 0;

	if (vapi_ctx_alloc(&vpp_ctx) != VAPI_OK) {
		log_debug("interfaces", "VPP: cannot allocate VAPI context");
		vpp_ctx = NULL;
		return -1;
	}

	rv = vapi_connect_ex(vpp_ctx, "lldpd",
	    VPP_API_SOCK,
	    32,  /* max outstanding requests */
	    64,  /* response queue size */
	    VAPI_MODE_NONBLOCKING,
	    true,  /* handle keepalives */
	    true); /* use_uds */
	if (rv != VAPI_OK) {
		log_debug("interfaces",
		    "VPP: vapi_connect_ex(%s) failed: %d", VPP_API_SOCK, rv);
		vapi_ctx_free(vpp_ctx);
		vpp_ctx = NULL;
		return -1;
	}

	log_info("interfaces", "VPP: connected to VPP at %s", VPP_API_SOCK);
	return 0;
}

/* ------------------------------------------------------------------ */
/*  Bounded dispatch loop (non-blocking mode)                          */
/*                                                                     */
/*  In VAPI_MODE_NONBLOCKING the typed wrappers send the request and   */
/*  return immediately.  The caller must pump                          */
/*  vapi_dispatch_one_timedwait() until the reply callback sets *done  */
/*  or the overall deadline expires.                                   */
/*  Returns 0 on success, -1 on timeout or transport error.            */
/*  On transport error, tears down the connection so                   */
/*  vpp_ensure_connected() will re-establish it on the next call.      */
/* ------------------------------------------------------------------ */

static int
vpp_dispatch_loop(volatile int *done)
{
	time_t deadline = time(NULL) + VPP_VAPI_REQUEST_TIMEOUT_S;

	while (!*done) {
		vapi_error_e rv =
		    vapi_dispatch_one_timedwait(vpp_ctx,
			VPP_VAPI_DISPATCH_SLICE_S);

		if (rv == VAPI_OK)
			continue;

		if (rv == VAPI_EAGAIN) {
			if (time(NULL) >= deadline) {
				log_warnx("interfaces",
				    "VPP: dispatch timed out after %ds "
				    "(VPP unresponsive)",
				    VPP_VAPI_REQUEST_TIMEOUT_S);
				vpp_drop_connection();
				return -1;
			}
			continue;
		}

		log_warnx("interfaces",
		    "VPP: dispatch error %d (connection lost?)", rv);
		vpp_drop_connection();
		return -1;
	}

	return 0;
}

/* ------------------------------------------------------------------ */
/*  Dynamic array helpers                                              */
/* ------------------------------------------------------------------ */

#define VPP_GROW_STEP 64

static int
vpp_grow_ifaces(struct vpp_collect_ctx *c)
{
	int newalloc = c->alloc_ifaces + VPP_GROW_STEP;
	struct vpp_iface *p =
	    realloc(c->ifaces, newalloc * sizeof(*p));
	if (!p) {
		log_warnx("interfaces", "VPP: out of memory growing iface list");
		return -1;
	}
	c->ifaces = p;
	c->alloc_ifaces = newalloc;
	return 0;
}

static int
vpp_grow_pairs(struct vpp_collect_ctx *c)
{
	int newalloc = c->alloc_pairs + VPP_GROW_STEP;
	struct vpp_lcp_pair *p =
	    realloc(c->pairs, newalloc * sizeof(*p));
	if (!p) {
		log_warnx("interfaces", "VPP: out of memory growing LCP pair list");
		return -1;
	}
	c->pairs = p;
	c->alloc_pairs = newalloc;
	return 0;
}

static void
vpp_collect_ctx_free(struct vpp_collect_ctx *c)
{
	free(c->ifaces);
	free(c->pairs);
	memset(c, 0, sizeof(*c));
}

/* ------------------------------------------------------------------ */
/*  VAPI callbacks                                                     */
/* ------------------------------------------------------------------ */

static vapi_error_e
vpp_sw_interface_cb(struct vapi_ctx_s *ctx, void *cb_ctx, vapi_error_e rv,
    bool is_last, vapi_payload_sw_interface_details *details)
{
	struct vpp_collect_ctx *c = cb_ctx;

	if (is_last) {
		c->done = 1;
		return rv;
	}
	if (rv != VAPI_OK || details == NULL) return rv;
	if (c->n_ifaces >= c->alloc_ifaces && vpp_grow_ifaces(c) != 0)
		return VAPI_OK;

	struct vpp_iface *vi = &c->ifaces[c->n_ifaces++];
	vi->sw_if_index = details->sw_if_index;
	strlcpy(vi->name, (const char *)details->interface_name, sizeof(vi->name));
	strlcpy(vi->tag, (const char *)details->tag, sizeof(vi->tag));
	memcpy(vi->mac, details->l2_address, ETHER_ADDR_LEN);
	vi->link_speed = details->link_speed;
	vi->link_duplex = details->link_duplex;
	vi->link_mtu = details->link_mtu;
	vi->flags = details->flags;

	return VAPI_OK;
}

static vapi_error_e
vpp_lcp_pair_cb(struct vapi_ctx_s *ctx, void *cb_ctx, vapi_error_e rv,
    bool is_last, vapi_payload_lcp_itf_pair_details *details)
{
	struct vpp_collect_ctx *c = cb_ctx;

	if (is_last) {
		c->done = 1;
		return rv;
	}
	if (rv != VAPI_OK || details == NULL) return rv;
	if (c->n_pairs >= c->alloc_pairs && vpp_grow_pairs(c) != 0)
		return VAPI_OK;

	struct vpp_lcp_pair *lp = &c->pairs[c->n_pairs++];
	lp->phy_sw_if_index = details->phy_sw_if_index;
	strlcpy(lp->host_if_name, (const char *)details->host_if_name,
	    sizeof(lp->host_if_name));

	return VAPI_OK;
}

/* Reply callback for lcp_itf_pair_get (cursor-based API).
 * The reply carries only a cursor and retval; we use it to signal done
 * when the stream is exhausted. */
static vapi_error_e
vpp_lcp_pair_reply_cb(struct vapi_ctx_s *ctx, void *cb_ctx, vapi_error_e rv,
    bool is_last, vapi_payload_lcp_itf_pair_get_reply *reply)
{
	struct vpp_collect_ctx *c = cb_ctx;
	(void)ctx;
	(void)reply;

	if (is_last)
		c->done = 1;
	return rv;
}

/* ------------------------------------------------------------------ */
/*  VAPI queries                                                       */
/* ------------------------------------------------------------------ */

static int
vpp_query_interfaces(struct vpp_collect_ctx *c)
{
	vapi_msg_sw_interface_dump *req;

	req = vapi_alloc_sw_interface_dump(vpp_ctx, 0 /* no name filter */);
	if (!req) return -1;
	memset(&req->payload, 0, sizeof(req->payload));

	c->done = 0;
	vapi_error_e rv =
	    vapi_sw_interface_dump(vpp_ctx, req, vpp_sw_interface_cb, c);
	if (rv != VAPI_OK) {
		log_warnx("interfaces", "VPP: sw_interface_dump send failed (%d)", rv);
		return -1;
	}

	if (vpp_dispatch_loop(&c->done) != 0) {
		log_warnx("interfaces", "VPP: sw_interface_dump did not complete");
		return -1;
	}

	log_debug("interfaces", "VPP: collected %d interfaces", c->n_ifaces);
	return 0;
}

static int
vpp_query_lcp_pairs(struct vpp_collect_ctx *c)
{
	vapi_msg_lcp_itf_pair_get *req;

	req = vapi_alloc_lcp_itf_pair_get(vpp_ctx);
	if (!req) return -1;
	memset(&req->payload, 0, sizeof(req->payload));

	c->done = 0;
	vapi_error_e rv =
	    vapi_lcp_itf_pair_get(vpp_ctx, req,
		vpp_lcp_pair_reply_cb, c,
		vpp_lcp_pair_cb, c);
	if (rv != VAPI_OK) {
		log_warnx("interfaces",
		    "VPP: lcp_itf_pair_get send failed (%d) – LCP plugin loaded?", rv);
		return -1;
	}

	if (vpp_dispatch_loop(&c->done) != 0) {
		log_warnx("interfaces", "VPP: lcp_itf_pair_get did not complete");
		return -1;
	}

	log_debug("interfaces", "VPP: collected %d LCP pairs", c->n_pairs);
	return 0;
}

/* ------------------------------------------------------------------ */
/*  Helpers                                                            */
/* ------------------------------------------------------------------ */

static struct vpp_iface *
vpp_find_iface(struct vpp_collect_ctx *c, uint32_t sw_if_index)
{
	int i;
	for (i = 0; i < c->n_ifaces; i++) {
		if (c->ifaces[i].sw_if_index == sw_if_index) return &c->ifaces[i];
	}
	return NULL;
}

#ifdef ENABLE_DOT3
/* Map VPP link_speed (kbps) + duplex to an IEEE 802.3 MAU type. */
static void
vpp_fill_macphy(struct lldpd_port *port, struct vpp_iface *vi)
{
	int full = (vi->link_duplex == 2);

	/* VPP does not expose autoneg state via standard API. */
	port->p_macphy.autoneg_support = 0;
	port->p_macphy.autoneg_enabled = 0;
	port->p_macphy.autoneg_advertised = 0;

	switch (vi->link_speed) {
	case 10000: /* 10 Mbps */
		port->p_macphy.mau_type =
		    full ? LLDP_DOT3_MAU_10BASETFD : LLDP_DOT3_MAU_10BASETHD;
		break;
	case 100000: /* 100 Mbps */
		port->p_macphy.mau_type =
		    full ? LLDP_DOT3_MAU_100BASETXFD : LLDP_DOT3_MAU_100BASETXHD;
		break;
	case 1000000: /* 1 Gbps */
		port->p_macphy.mau_type =
		    full ? LLDP_DOT3_MAU_1000BASETFD : LLDP_DOT3_MAU_1000BASETHD;
		break;
	case 2500000: /* 2.5 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_2P5GIGT;
		break;
	case 5000000: /* 5 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_5GIGT;
		break;
	case 10000000: /* 10 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_10GBASET;
		break;
	case 25000000: /* 25 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_25GBASECR;
		break;
	case 40000000: /* 40 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_40GBASECR4;
		break;
	case 50000000: /* 50 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_50GBASECR;
		break;
	case 100000000: /* 100 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_100GBASECR4;
		break;
	case 200000000: /* 200 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_200GBASER;
		break;
	case 400000000: /* 400 Gbps */
		port->p_macphy.mau_type = LLDP_DOT3_MAU_400GBASER;
		break;
	default:
		port->p_macphy.mau_type = 0;
		break;
	}
}
#endif /* ENABLE_DOT3 */

/* Override a single hardware entry's port metadata with VPP info. */
static void
vpp_override_port(struct lldpd *cfg, struct lldpd_hardware *hw,
    struct vpp_iface *vi)
{
	struct lldpd_port *port = &hw->h_lport;

	log_debug("interfaces", "VPP: mapping %s -> %s (speed %u kbps)",
	    hw->h_ifname, vi->name, vi->link_speed);

	/* Override port ID with VPP interface name, respecting user overrides. */
	if (port->p_id_subtype != LLDP_PORTID_SUBTYPE_LOCAL) {
		port->p_id_subtype = LLDP_PORTID_SUBTYPE_IFNAME;
		free(port->p_id);
		port->p_id_len = strlen(vi->name);
		port->p_id = calloc(1, port->p_id_len);
		if (port->p_id)
			memcpy(port->p_id, vi->name, port->p_id_len);
	}

	/* Override port description with VPP interface tag if set.
	 * If no tag is configured, leave the description from the Linux
	 * backend (tap name / alias) untouched. */
	if (!port->p_descr_force && vi->tag[0] != '\0') {
		free(port->p_descr);
		port->p_descr = strdup(vi->tag);
	}

	/* Use the VPP interface MAC address. */
	memcpy(hw->h_lladdr, vi->mac, ETHER_ADDR_LEN);

	/* Store VPP sw_if_index for SNMP agent (agent.c uses this + 1 as
	 * the SNMP ifIndex to match the VPP-backed net-snmp IF-MIB).
	 * We store raw sw_if_index here; agent.c adds 1.  Index 0 (local0)
	 * is never an LCP pair so this is always > 0 for real ports. */
	hw->h_vpp_ifindex = vi->sw_if_index;

	/* Use VPP MTU. */
	if (vi->link_mtu > 0) hw->h_mtu = vi->link_mtu;

#ifdef ENABLE_DOT3
	vpp_fill_macphy(port, vi);
#endif
}

/* ------------------------------------------------------------------ */
/*  Public API  (called from interfaces-linux.c)                       */
/* ------------------------------------------------------------------ */

void
vpp_interfaces_update(struct lldpd *cfg)
{
	struct vpp_collect_ctx ctx;
	struct lldpd_hardware *hw;
	int i;

	memset(&ctx, 0, sizeof(ctx));

	if (vpp_ensure_connected() != 0) return;

	if (vpp_query_interfaces(&ctx) != 0 || vpp_query_lcp_pairs(&ctx) != 0) {
		/* Connection lost or LCP plugin unavailable.  vpp_dispatch_loop
		 * already dropped the connection on transport error; for send
		 * failures drop explicitly so we reconnect next cycle. */
		vpp_collect_ctx_free(&ctx);
		vpp_drop_connection();
		return;
	}

	for (i = 0; i < ctx.n_pairs; i++) {
		struct vpp_lcp_pair *lp = &ctx.pairs[i];
		struct vpp_iface *vi = vpp_find_iface(&ctx, lp->phy_sw_if_index);
		if (!vi) {
			log_debug("interfaces",
			    "VPP: phy sw_if_index %u not found for host %s",
			    lp->phy_sw_if_index, lp->host_if_name);
			continue;
		}

		TAILQ_FOREACH (hw, &cfg->g_hardware, h_entries) {
			if (strcmp(hw->h_ifname, lp->host_if_name) == 0) {
				vpp_override_port(cfg, hw, vi);
				break;
			}
		}
	}

	vpp_collect_ctx_free(&ctx);
}

void
vpp_interfaces_cleanup(struct lldpd *cfg)
{
	vpp_drop_connection();
}
