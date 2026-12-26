/* SPDX-License-Identifier: GPL-2.0-only */
/* Wired-only procd service. Discovery and client notifications from ZWRT. */
#include "pzl8.h"
#include "zmesh_agent_net.h"

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile sig_atomic_t stopping, pairing;
static struct zmesh_agent_ctx agent;
static struct zmesh_agent_net netdev;
static uint8_t g_rx_cmdu[1536], g_tx_cmdu[1536];
static char status_json[4096];

static void on_signal(int sig)
{
	if (sig == SIGUSR1)
		pairing = 1;
	else
		stopping = 1;
}

struct agent_prev_sta {
	uint8_t mac[6];
	uint8_t bssid[6];
};
static struct agent_prev_sta g_prev_stas[ZMESH_MAX_AGENT_STAS];
static size_t g_prev_sta_count = 0U;
static bool   g_prev_sta_seeded = false;

static void broadcast_onboarding_burst(struct zmesh_agent_ctx *ag,
				       struct zmesh_agent_net *net,
				       bool include_search)
{
	size_t clen = 0;

	/* Lead with Search so the HX5 Response can pin its MAC before the
	 * initial FT update. One M1 advertises both bands to the controller. */
	if (include_search &&
	    zmesh_agent_build_autocfg_search(ag, ZMESH_1905_BAND_5G, g_tx_cmdu,
					     sizeof(g_tx_cmdu), &clen) == ZMESH_OK)
		zmesh_agent_net_send_cmdu(net, ag->al_mac, ZMESH_1905_MCAST_MAC,
					  g_tx_cmdu, clen, false);
	if (zmesh_agent_build_discovery(ag, g_tx_cmdu, sizeof(g_tx_cmdu), &clen) == ZMESH_OK)
		zmesh_agent_net_send_cmdu(net, ag->al_mac, ZMESH_1905_MCAST_MAC,
					  g_tx_cmdu, clen, false);
}

static void sync_and_notify_sta_assoc(struct zmesh_agent_ctx *ag,
				      struct zmesh_agent_net *net,
				      bool emit_notifs)
{
	size_t i, j, clen = 0U;

	if (emit_notifs && g_prev_sta_seeded && (net->l2_active || net->udp_active)) {
		for (i = 0U; i < ag->sta_count && i < ZMESH_MAX_AGENT_STAS; ++i) {
			bool found_same = false;
			uint8_t bss[6];

			memcpy(bss, ag->stas[i].bssid, 6U);
			if (zmesh_mac_is_zero(bss) && ag->radio_count > 0U)
				memcpy(bss, ag->radios[0].bssid, 6U);

			for (j = 0U; j < g_prev_sta_count; ++j) {
				if (memcmp(g_prev_stas[j].mac, ag->stas[i].mac, 6U) == 0 &&
				    memcmp(g_prev_stas[j].bssid, bss, 6U) == 0) {
					found_same = true;
					break;
				}
			}
			if (!found_same) {
				ag->mid_seq++;
				if (zmesh_1905_build_topo_notif_assoc(g_tx_cmdu, sizeof(g_tx_cmdu),
								      &clen, ag->mid_seq,
								      ag->al_mac, ag->stas[i].mac,
								      bss, true) == ZMESH_OK) {
					(void)zmesh_agent_net_send_cmdu(net, ag->al_mac,
									ZMESH_1905_MCAST_MAC,
									g_tx_cmdu, clen, true);
				}
			}
		}
		for (j = 0U; j < g_prev_sta_count; ++j) {
			bool still_here = false;
			for (i = 0U; i < ag->sta_count && i < ZMESH_MAX_AGENT_STAS; ++i) {
				uint8_t bss[6];
				memcpy(bss, ag->stas[i].bssid, 6U);
				if (zmesh_mac_is_zero(bss) && ag->radio_count > 0U)
					memcpy(bss, ag->radios[0].bssid, 6U);
				if (memcmp(g_prev_stas[j].mac, ag->stas[i].mac, 6U) == 0 &&
				    memcmp(g_prev_stas[j].bssid, bss, 6U) == 0) {
					still_here = true;
					break;
				}
			}
			if (!still_here) {
				ag->mid_seq++;
				if (zmesh_1905_build_topo_notif_assoc(g_tx_cmdu, sizeof(g_tx_cmdu),
								      &clen, ag->mid_seq,
								      ag->al_mac, g_prev_stas[j].mac,
								      g_prev_stas[j].bssid,
								      false) == ZMESH_OK) {
					(void)zmesh_agent_net_send_cmdu(net, ag->al_mac,
									ZMESH_1905_MCAST_MAC,
									g_tx_cmdu, clen, true);
				}
			}
		}
	}

	g_prev_sta_count = 0U;
	for (i = 0U; i < ag->sta_count && i < ZMESH_MAX_AGENT_STAS; ++i) {
		memcpy(g_prev_stas[i].mac, ag->stas[i].mac, 6U);
		memcpy(g_prev_stas[i].bssid, ag->stas[i].bssid, 6U);
		if (zmesh_mac_is_zero(g_prev_stas[i].bssid) && ag->radio_count > 0U)
			memcpy(g_prev_stas[i].bssid, ag->radios[0].bssid, 6U);
		g_prev_sta_count++;
	}
	g_prev_sta_seeded = true;
}

/* A saved binding survives loss of carrier, agent restarts and sysupgrade.
 * Ignore other controllers even if the upstream liveness timer expires. */
static bool bound;
static uint64_t candidate_until;

static bool accept_peer(const uint8_t src[6], const uint8_t *cmdu, size_t len)
{
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index *tlvs = &agent.rx_tlvs;
	struct zmesh_ext_caps_msg caps;
	const uint8_t *p;
	size_t plen;

	if (zmesh_mac_is_zero(src) || (src[0] & 1))
		return false;
	if (bound)
		return !memcmp(src, agent.controller_mac, 6);
	if (zmesh_cmdu_parse(cmdu, len, &hdr, tlvs) != ZMESH_OK)
		return false;
	if (agent.controller_pinned) {
		if (memcmp(src, agent.controller_mac, 6))
			return false;
		if (hdr.msg_type == ZMESH_CMDU_VENDOR_SPECIFIC)
			return tlvs->count == 1 &&
			       (zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_FT_CONFIG, NULL, NULL) ||
				zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_NEIGHBOR_LIST, NULL, NULL));
		return hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_RESP ||
		       hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC ||
		       hdr.msg_type == ZMESH_CMDU_TOPO_QUERY;
	}
	if (hdr.msg_type != ZMESH_CMDU_AP_AUTOCFG_RESP)
		return false;
	p = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_CAPS, NULL, &plen);
	return p && zmesh_ext_parse_caps(p, plen, &caps) == ZMESH_OK &&
	       (caps.caps_bitmap & ZMESH_EXT_CAP_CONTROLLER_READY);
}

static void receive_frames(void)
{
	for (unsigned i = 0; i < 32; i++) {
		uint8_t src[6];
		size_t out = 0;
		ssize_t n = zmesh_agent_net_recv_l2(&netdev, src, g_rx_cmdu, sizeof(g_rx_cmdu));
		if (n < 0)
			break;
		if (!n || !accept_peer(src, g_rx_cmdu, n))
			continue;
		zmesh_err_t rc = zmesh_agent_handle_cmdu(&agent, src, g_rx_cmdu, n,
							  g_tx_cmdu, sizeof(g_tx_cmdu), &out);
		if (!bound && agent.controller_pinned && !candidate_until)
			candidate_until = zmesh_mono_ms() + 120000;
		if (!bound && agent.binding_saved) {
			/* A validated controller is durable even if wireless needs a retry. */
			bound = true;
			candidate_until = 0;
			fprintf(stderr, "zmesh-agent: controller saved, %s\n",
				agent.configured ? "wireless configured" : "wireless sync pending");
		}
		if (rc != ZMESH_OK) {
			fprintf(stderr, "zmesh-agent: rejected controller message (%d)\n", rc);
			continue;
		}
		if (out)
			zmesh_agent_net_send_cmdu(&netdev, agent.al_mac, src, g_tx_cmdu, out, false);
	}
}

static void init_agent(void)
{
	zmesh_agent_init(&agent, "br-lan", "/tmp/zmesh-agent");
	zmesh_agent_register_backend(&agent, &pzl8_backend);
	pzl8_resume_reload();
}

static bool mesh_ready(uint64_t now)
{
	return netdev.l2_active && bound && agent.configured && agent.wsc_completed &&
	       !agent.controller_pin_stale && !pzl8_backend.reload_pending() &&
	       now - agent.last_profile_ms < ZMESH_AGENT_REFRESH_MS + 30000ULL;
}

int main(int argc, char **argv)
{
	uint64_t next_discovery = 0, next_search = 0, next_stats = 0, next_status = 0;
	int saved;

	umask(0077);
	init_agent();
	if (argc == 2 && !strcmp(argv[1], "--probe")) {
		zmesh_agent_refresh_telemetry(&agent);
		/* A probe is a separate process and has no live pairing state. */
		for (size_t i = 0; i < agent.radio_count; i++) {
			const struct zmesh_radio_ir *r = &agent.radios[i];
			char bssid[18];
			zmesh_format_mac(r->bssid, bssid);
			printf("%s  %s  %s  ch %u  %u MHz  %s\n",
			       r->ifname, r->phy_name, bssid, r->channel, r->bw_mhz, r->ssid);
		}
		return agent.radio_count == PZL8_BANDS ? 0 : 1;
	}
	if (argc != 1) {
		fprintf(stderr, "usage: zmesh-agent [--probe]\n");
		return 2;
	}
	saved = pzl8_controller(agent.controller_mac, false);
	if (saved < 0) {
		fprintf(stderr, "zmesh-agent: invalid /etc/config/zmesh-agent\n");
		return 1;
	}
	bound = agent.binding_saved = saved == 1;
	if (bound) {
		agent.controller_pinned = true;
		pzl8_restore_ft(&agent);
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGUSR1, on_signal);
	signal(SIGPIPE, SIG_IGN);
	/* All four external ports share eth0. Never enroll via a WLAN station. */
	zmesh_agent_net_init(&netdev, "eth0", 0, NULL);
	zmesh_agent_net_open(&netdev, &agent);
	fprintf(stderr, "zmesh-agent: eth0, %s\n", bound ? "reconnecting" : "automatic wired discovery");
	while (!stopping) {
		struct pollfd fd = { .fd = netdev.l2_fd, .events = POLLIN };
		uint64_t now = zmesh_mono_ms();
		/* A controller that never completes enrollment must not block discovery. */
		if (pairing || (!bound && candidate_until && now >= candidate_until)) {
			pairing = 0;
			if (!bound) {
				init_agent();
				memcpy(agent.al_mac, netdev.local_mac, 6);
				candidate_until = 0;
			} else {
				agent.config_due = true;
				agent.config_due_ms = now;
			}
			next_discovery = next_search = next_stats = next_status = 0;
			fprintf(stderr, "zmesh-agent: %s\n", bound ? "resync requested" : "restarting discovery");
		}
		if (zmesh_agent_net_check_reopen_l2(&netdev, &agent)) {
			fd.fd = netdev.l2_fd;
			if (bound)
				agent.config_due = true;
			next_discovery = next_search = 0;
		}
		zmesh_agent_tick(&agent, now);
		pzl8_maintenance(&agent, now);
		if (now >= next_stats) {
			zmesh_agent_refresh_telemetry(&agent);
			if (bound)
				sync_and_notify_sta_assoc(&agent, &netdev, true);
			next_stats = now + (bound || agent.controller_pinned ? 1000 : 10000);
		}
		if (netdev.l2_active) {
			bool search = now >= next_search && zmesh_agent_search_due(&agent, now);
			if (now >= next_discovery || search) {
				broadcast_onboarding_burst(&agent, &netdev, search);
				next_discovery = now + (bound ? 20000 : 5000);
				if (search)
					next_search = now + 8000;
			}
		}
		if (now >= next_status) {
			pzl8_status_led(mesh_ready(now));
			zmesh_agent_write_status_file(&agent, status_json, sizeof(status_json));
			next_status = now + 5000;
		}
		if (poll(&fd, 1, 250) <= 0)
			continue;
		if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
			zmesh_agent_net_close(&netdev);
			sleep(1);
		} else if (fd.revents & POLLIN) {
			receive_frames();
		}
	}
	zmesh_agent_net_close(&netdev);
	pzl8_status_led(false);
	unlink("/tmp/zmesh-agent/status.json");
	return 0;
}
