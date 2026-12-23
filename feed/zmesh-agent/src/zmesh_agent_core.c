/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmesh_agent_core.c — Controlled Router Micro-Agent Base & Dual-Mode
 *                      EasyMesh R2 + ZMesh-Ext v1 Protocol Engine
 *
 * Strictly zero dlopen, zero heap allocation, stack-frame safe (<= 1536 B).
 */
#include "zmesh_agent.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void read_first_line(const char *path, char *out, size_t out_sz)
{
	int fd;
	ssize_t n;
	size_t i;

	if (!out || out_sz == 0U)
		return;
	out[0] = '\0';
	if (!path)
		return;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	n = read(fd, out, out_sz - 1U);
	(void)close(fd);
	if (n <= 0) {
		out[0] = '\0';
		return;
	}
	out[n] = '\0';
	for (i = 0U; out[i] != '\0'; ++i) {
		if (out[i] == '\r' || out[i] == '\n') {
			out[i] = '\0';
			break;
		}
	}
}

void zmesh_agent_init(struct zmesh_agent_ctx *ag,
		      const char *bridge, const char *work_dir)
{
	char sys_mac_path[96];
	char mac_str[32];
	uint8_t parsed_mac[6];

	if (!ag)
		return;
	memset(ag, 0, sizeof(*ag));
	ag->proto_mode = ZMESH_PROTO_MODE_EASYMESH_STD;
	ag->boot_ms = zmesh_mono_ms();
	(void)snprintf(ag->lan_bridge, sizeof(ag->lan_bridge), "%s",
		       (bridge && bridge[0]) ? bridge : "br-lan");
	(void)snprintf(ag->work_dir, sizeof(ag->work_dir), "%s",
		       (work_dir && work_dir[0]) ? work_dir : "/tmp/zmesh-agent");

	/* FG-QWRT-013: Read real bridge MAC on Linux routers to avoid multi-node AL-MAC collision */
	(void)snprintf(sys_mac_path, sizeof(sys_mac_path),
		       "/sys/class/net/%s/address", ag->lan_bridge);
	read_first_line(sys_mac_path, mac_str, sizeof(mac_str));
	if (zmesh_parse_mac(mac_str, parsed_mac) && !zmesh_mac_is_zero(parsed_mac))
		memcpy(ag->al_mac, parsed_mac, 6U);

	read_first_line("/proc/sys/kernel/hostname", ag->dev_name, sizeof(ag->dev_name));
}

void zmesh_agent_set_psk(struct zmesh_agent_ctx *ag,
			 const uint8_t *psk, size_t psk_len)
{
	if (!ag)
		return;
	zmesh_wipe_secret(ag->ext_psk, sizeof(ag->ext_psk));
	ag->ext_psk_len = 0U;
	if (psk && psk_len > 0U) {
		if (psk_len > sizeof(ag->ext_psk))
			psk_len = sizeof(ag->ext_psk);
		memcpy(ag->ext_psk, psk, psk_len);
		ag->ext_psk_len = psk_len;
	}
}

zmesh_err_t zmesh_agent_register_backend(struct zmesh_agent_ctx *ag,
					 const struct zmesh_agent_backend_ops *ops)
{
	size_t i;

	if (!ag || !ops || !ops->id || !ops->id[0] || !ops->name)
		return ZMESH_ERR_INVAL;
	if (ag->backend_count >= ZMESH_AGENT_MAX_BACKENDS)
		return ZMESH_ERR_NOSPC;
	for (i = 0U; i < ag->backend_count; ++i) {
		if (strcmp(ag->backends[i]->id, ops->id) == 0)
			return ZMESH_ERR_EXIST;
	}
	ag->backends[ag->backend_count++] = ops;
	if (!ag->active_backend[0])
		(void)snprintf(ag->active_backend, sizeof(ag->active_backend), "%s", ops->id);
	return ZMESH_OK;
}

const struct zmesh_agent_backend_ops *
zmesh_agent_find_backend(const struct zmesh_agent_ctx *ag, const char *id)
{
	size_t i;

	if (!ag || !id || !id[0])
		return NULL;
	for (i = 0U; i < ag->backend_count; ++i) {
		if (strcmp(ag->backends[i]->id, id) == 0)
			return ag->backends[i];
	}
	return NULL;
}

zmesh_err_t zmesh_agent_select_backend(struct zmesh_agent_ctx *ag, const char *id)
{
	const struct zmesh_agent_backend_ops *ops;

	if (!ag || !id || !id[0])
		return ZMESH_ERR_INVAL;
	ops = zmesh_agent_find_backend(ag, id);
	if (!ops)
		return ZMESH_ERR_NOENT;
	(void)snprintf(ag->active_backend, sizeof(ag->active_backend), "%s", ops->id);
	return ZMESH_OK;
}

static const struct zmesh_agent_backend_ops *active_ops(const struct zmesh_agent_ctx *ag)
{
	if (!ag || !ag->active_backend[0])
		return NULL;
	return zmesh_agent_find_backend(ag, ag->active_backend);
}

zmesh_err_t zmesh_agent_refresh_telemetry(struct zmesh_agent_ctx *ag)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	zmesh_err_t rc = ZMESH_ERR_UNSUPPORTED;

	if (!ag)
		return ZMESH_ERR_INVAL;
	if (!ops)
		return ZMESH_ERR_UNSUPPORTED;

	if (ops->probe_radios) {
		size_t rcnt = 0U;
		rc = ops->probe_radios(ag->radios, ZMESH_MAX_RADIOS, &rcnt,
				       ag->vendor, sizeof(ag->vendor),
				       ag->model, sizeof(ag->model));
		if (rc == ZMESH_OK)
			ag->radio_count = rcnt;
	} else if (ops->probe_radio) {
		memset(&ag->radios[0], 0, sizeof(ag->radios[0]));
		rc = ops->probe_radio(&ag->radios[0]);
		if (rc == ZMESH_OK) {
			if (zmesh_mac_is_zero(ag->radios[0].ruid)) {
				memcpy(ag->radios[0].ruid, ag->al_mac, 6U);
				ag->radios[0].ruid[5] ^= 0x10U;
			}
			if (zmesh_mac_is_zero(ag->radios[0].bssid))
				memcpy(ag->radios[0].bssid, ag->radios[0].ruid, 6U);
			ag->radio_count = 1U;
		}
	}

	if (ops->collect_stas) {
		size_t scnt = 0U;
		if (ops->collect_stas(ag->stas, ZMESH_MAX_AGENT_STAS, &scnt) == ZMESH_OK)
			ag->sta_count = scnt;
	}
	if (ops->probe_ports) {
		size_t pcnt = 0U;
		if (ops->probe_ports(ag->ports, ZMESH_MAX_PORTS, &pcnt) == ZMESH_OK)
			ag->port_count = pcnt;
	}
	return rc;
}

zmesh_err_t zmesh_agent_probe_radio(struct zmesh_agent_ctx *ag,
				    struct zmesh_radio_ir *out)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	zmesh_err_t rc;

	if (!ag || !out)
		return ZMESH_ERR_INVAL;
	if (!ops || (!ops->probe_radio && !ops->probe_radios))
		return ZMESH_ERR_UNSUPPORTED;
	rc = zmesh_agent_refresh_telemetry(ag);
	if (rc == ZMESH_OK && ag->radio_count > 0U) {
		*out = ag->radios[0];
		return ZMESH_OK;
	}
	if (ops->probe_radio)
		return ops->probe_radio(out);
	return rc;
}

zmesh_err_t zmesh_agent_preempt(struct zmesh_agent_ctx *ag, bool restore,
				char *log_buf, size_t log_sz)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);

	if (!ag)
		return ZMESH_ERR_INVAL;
	if (!ops || !ops->preempt) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "preempt no-op");
		return ZMESH_OK;
	}
	return ops->preempt(restore, log_buf, log_sz);
}

/* HX5 first sends a single-profile PREPARE, even in split mode. Only
 * COMMIT or a complete WSC M2 may publish credentials. */
static void discard_pending(struct zmesh_agent_ctx *ag)
{
	ag->pending_2pc_armed = false;
	zmesh_wipe_secret(&ag->staged_intent, sizeof(ag->staged_intent));
}

static zmesh_err_t configure(struct zmesh_agent_ctx *ag,
			     const struct zmesh_intent_ir *profiles, size_t count, bool commit)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	zmesh_err_t rc;

	if (!ops || !ops->configure || !count || count > 2U)
		return ZMESH_ERR_INVAL;
	rc = ops->configure(profiles, count, commit, ag->last_log, sizeof(ag->last_log));
	if (rc == ZMESH_OK && commit) {
		zmesh_wipe_secret(ag->profiles, sizeof(ag->profiles));
		memcpy(ag->profiles, profiles, count * sizeof(*profiles));
		ag->profile_count = count;
		ag->ft_enabled = profiles->roam_11r;
		ag->mdid = profiles->mdid;
		ag->configured = true;
		ag->controller_new = false;
		ag->commits_run++;
		ag->intents_applied += count;
	}
	return rc;
}

static void resolve_roam_ifname(struct zmesh_agent_ctx *ag,
				struct zmesh_roam_req_ir *req)
{
	size_t i;

	if (!ag || !req || req->ifname[0] != '\0')
		return;
	if (!zmesh_mac_is_zero(req->src_bssid)) {
		for (i = 0U; i < ag->radio_count; ++i) {
			if ((memcmp(ag->radios[i].bssid, req->src_bssid, 6U) == 0 ||
			     memcmp(ag->radios[i].ruid, req->src_bssid, 6U) == 0) &&
			    ag->radios[i].ifname[0] != '\0') {
				(void)snprintf(req->ifname, sizeof(req->ifname), "%s",
					       ag->radios[i].ifname);
				return;
			}
		}
	}
	for (i = 0U; i < ag->sta_count; ++i) {
		if (memcmp(ag->stas[i].mac, req->sta_mac, 6U) == 0 &&
		    ag->stas[i].ifname[0] != '\0') {
			(void)snprintf(req->ifname, sizeof(req->ifname), "%s",
				       ag->stas[i].ifname);
			return;
		}
	}
}

zmesh_err_t zmesh_agent_dispatch_btm(struct zmesh_agent_ctx *ag,
				     const struct zmesh_roam_req_ir *req,
				     char *log_buf, size_t log_sz)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	struct zmesh_roam_req_ir resolved;
	zmesh_err_t rc;

	if (!ag || !req)
		return ZMESH_ERR_INVAL;
	if (!ops || !ops->send_btm) {
		if (log_buf && log_sz > 0U)
			(void)snprintf(log_buf, log_sz, "no backend module registered");
		return ZMESH_ERR_UNSUPPORTED;
	}
	if (ag->radio_count == 0U)
		(void)zmesh_agent_refresh_telemetry(ag);
	resolved = *req;
	resolve_roam_ifname(ag, &resolved);
	rc = ops->send_btm(&resolved, log_buf, log_sz);
	if (log_buf && log_sz > 0U && log_buf[0])
		(void)snprintf(ag->last_log, sizeof(ag->last_log), "%s", log_buf);
	if (rc == ZMESH_OK)
		ag->btms_dispatched++;
	return rc;
}

zmesh_err_t zmesh_agent_flush_sta(struct zmesh_agent_ctx *ag,
				  const uint8_t sta_mac[6], const char *old_ifname,
				  char *log_buf, size_t log_sz)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);

	if (!ag || !sta_mac)
		return ZMESH_ERR_INVAL;
	if (!ops || !ops->flush_sta)
		return ZMESH_ERR_UNSUPPORTED;
	return ops->flush_sta(sta_mac, old_ifname, log_buf, log_sz);
}

zmesh_err_t zmesh_agent_sync_neighbors(struct zmesh_agent_ctx *ag,
				       const struct zmesh_nr_entry_ir *entries,
				       size_t count, char *log_buf, size_t log_sz)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	zmesh_err_t rc;

	if (!ag || (count > 0U && !entries))
		return ZMESH_ERR_INVAL;
	if (!ops || !ops->sync_neighbors)
		return ZMESH_ERR_UNSUPPORTED;
	rc = ops->sync_neighbors(entries, count, log_buf, log_sz);
	if (rc == ZMESH_OK) {
		ag->nr_syncs_applied++;
		if (log_buf && log_sz > 0U && log_buf[0])
			(void)snprintf(ag->last_log, sizeof(ag->last_log), "%s", log_buf);
	}
	return rc;
}

/*
 * Controller pin. The first AP-Autoconfig Response/Renew pins controller_mac
 * and the same messages from any other MAC are rejected while the pin is live.
 * Once the pinned controller has been silent for ZMESH_AGENT_CTRL_PIN_TIMEOUT_MS
 * the pin is stale: another controller may take it over with a Response/Renew,
 * and nothing else changes. controller_mac is kept, so the same controller
 * coming back can steer at once: any frame from it makes the pin live again.
 *
 * While the pin is stale the agent searches again (zmesh_agent_needs_search):
 * a controller sends its Renew only at start and on a sync, so the one of a
 * replacement that started before the timeout was rejected and is not
 * repeated. After a takeover it goes on until the new controller has sent a
 * config, since its WSC gate may refuse the M1 until a pairing window opens.
 *
 * The same controller coming back may have changed its config meanwhile, and
 * the M1 or M2 that follows a Renew may get lost. Keep searching
 * until the controller responds with a complete wireless profile.
 */
static bool pin_blocks(const struct zmesh_agent_ctx *ag, const uint8_t src_mac[6])
{
	return ag->controller_pinned && !ag->controller_pin_stale &&
	       memcmp(ag->controller_mac, src_mac, 6U) != 0;
}

static void pin_controller(struct zmesh_agent_ctx *ag, const uint8_t src_mac[6],
			   uint64_t now_ms)
{
	if (ag->controller_pinned && memcmp(ag->controller_mac, src_mac, 6U) != 0)
		ag->controller_new = true;
	memcpy(ag->controller_mac, src_mac, 6U);
	ag->controller_pinned    = true;
	ag->controller_pin_stale = false;
	ag->controller_seen_ms   = now_ms;
}

static void set_config_due(struct zmesh_agent_ctx *ag, uint64_t now_ms)
{
	ag->config_due    = true;
	ag->config_due_ms = now_ms;
}

static void note_controller_alive(struct zmesh_agent_ctx *ag,
				  const uint8_t src_mac[6], uint64_t now_ms)
{
	if (ag->controller_pinned && memcmp(ag->controller_mac, src_mac, 6U) == 0) {
		if (ag->controller_pin_stale)
			set_config_due(ag, now_ms);
		ag->controller_pin_stale = false;
		ag->controller_seen_ms   = now_ms;
	}
}

void zmesh_agent_expire_controller_pin(struct zmesh_agent_ctx *ag)
{
	if (ag && ag->controller_pinned)
		ag->controller_pin_stale = true;
}

void zmesh_agent_release_controller(struct zmesh_agent_ctx *ag)
{
	if (!ag)
		return;
	zmesh_agent_expire_controller_pin(ag);
	/*
	 * The unit's own Wi-Fi comes back (an FTTR unbind also resets the names)
	 * while this process stays: a later rejoin has to ask for the config again.
	 */
	ag->configured = false;
}

bool zmesh_agent_needs_search(const struct zmesh_agent_ctx *ag)
{
	return ag && (!ag->configured || ag->controller_new || ag->config_due ||
		      (ag->controller_pinned && ag->controller_pin_stale));
}

/*
 * A Renew is answered with an M1 and sets config_due. A Search sent before the
 * M2 is here would bring a Response after it, and with that a second WSC run
 * for the same config.
 */
bool zmesh_agent_search_due(const struct zmesh_agent_ctx *ag, uint64_t now_ms)
{
	return zmesh_agent_needs_search(ag) && now_ms >= ag->wsc_inflight_until_ms;
}

void zmesh_agent_tick(struct zmesh_agent_ctx *ag, uint64_t now_ms)
{
	size_t i;

	if (!ag)
		return;
	if (ag->controller_pinned && !ag->controller_pin_stale) {
		if (ag->controller_seen_ms == 0ULL)
			ag->controller_seen_ms = now_ms;
		else if (now_ms > ag->controller_seen_ms &&
			 now_ms - ag->controller_seen_ms >= ZMESH_AGENT_CTRL_PIN_TIMEOUT_MS)
			zmesh_agent_expire_controller_pin(ag);
	}
	/* A short outage can hide both PREPARE and RENEW without expiring
	 * the controller pin. Periodically reconcile even on a healthy LAN. */
	if (ag->configured && !ag->config_due &&
	    now_ms >= ag->last_profile_ms + (ag->ft_known ? ZMESH_AGENT_REFRESH_MS : 15000ULL))
		set_config_due(ag, now_ms);
	if (ag->pending_2pc_armed && now_ms >= ag->pending_armed_ms +
	    (uint64_t)ag->pending_deadline_sec * 1000U) {
		discard_pending(ag);
		ag->rollbacks_run++;
	}
	/* hostapd expires its own timer, even across an Agent restart. */
	for (i = 0; i < ZMESH_AGENT_MAX_ACL_BLOCKS; ++i)
		if (ag->acl_blocks[i].active && now_ms >= ag->acl_blocks[i].expire_ms)
			ag->acl_blocks[i].active = false;
}

/* ---------------- Dual-Mode Protocol Engine ---------------- */

uint32_t zmesh_agent_local_ext_caps(const struct zmesh_agent_ctx *ag)
{
	uint32_t caps = ZMESH_EXT_CAP_EASYMESH_R2 |
			ZMESH_EXT_CAP_IR_DELTA |
			ZMESH_EXT_CAP_2PC_ROLLBACK |
			ZMESH_EXT_CAP_ROAM_STEER;

	(void)ag;
#ifndef ZMESH_NO_WSC
	/* Each WSC TLV of an M2 is applied to the radios of its RF Bands */
	caps |= ZMESH_EXT_CAP_WSC_M1M2 | ZMESH_EXT_CAP_WSC_PER_BAND;
#endif
	return caps;
}

static void fill_local_ext_caps(const struct zmesh_agent_ctx *ag,
				struct zmesh_ext_caps_msg *out)
{
	memset(out, 0, sizeof(*out));
	out->caps_bitmap = zmesh_agent_local_ext_caps(ag);
	out->role        = (uint8_t)ZMESH_ROLE_AGENT;
	out->proto_mode  = (uint8_t)ag->proto_mode;
	(void)snprintf(out->backend_id, sizeof(out->backend_id), "%s",
		       ag->active_backend[0] ? ag->active_backend : "none");
}

static void fill_local_telemetry(const struct zmesh_agent_ctx *ag,
				 struct zmesh_ext_telemetry_msg *tel)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	size_t i;
	uint8_t min_rcpi = 255U;
	uint64_t now = zmesh_mono_ms();

	memset(tel, 0, sizeof(*tel));
	tel->radio_count = (uint8_t)ag->radio_count;
	tel->sta_count   = (uint8_t)ag->sta_count;
	/* The extension reports the busiest measured AP as a percentage. */
	for (i = 0; ops && ops->survey && i < ag->radio_count; i++) {
		struct zmesh_radio_ir r = ag->radios[i];
		ops->survey(&r);
		if (r.have_util && r.utilization * 100U / 255U > tel->chan_util)
			tel->chan_util = r.utilization * 100U / 255U;
	}
	for (i = 0U; i < ag->sta_count; ++i) {
		if (ag->stas[i].rcpi > 0U && ag->stas[i].rcpi < min_rcpi)
			min_rcpi = ag->stas[i].rcpi;
	}
	tel->min_rcpi  = (int8_t)((min_rcpi <= 220U) ? (min_rcpi / 2U) : 0U);
	if (ops && ops->detect_backhaul) {
		tel->link_tier = (uint8_t)ops->detect_backhaul(
			ag->controller_pinned ? ag->controller_mac : NULL,
			NULL, 0U);
	} else {
		tel->link_tier = (uint8_t)ZMESH_LINK_WIRED;
	}
	tel->uptime_s  = (uint32_t)((now >= ag->boot_ms) ? ((now - ag->boot_ms) / 1000ULL) : 0ULL);
}

zmesh_err_t zmesh_agent_build_discovery(struct zmesh_agent_ctx *ag,
					uint8_t *out, size_t out_cap, size_t *out_len)
{
	struct zmesh_ext_caps_msg ext;
	zmesh_err_t rc;

	if (!ag || !out)
		return ZMESH_ERR_INVAL;
	fill_local_ext_caps(ag, &ext);
	rc = zmesh_1905_build_discovery(out, out_cap, out_len, ++ag->mid_seq,
					ag->al_mac, ag->al_mac, &ext);
	if (rc == ZMESH_OK)
		ag->tx_frames++;
	return rc;
}

zmesh_err_t zmesh_agent_build_autocfg_search(struct zmesh_agent_ctx *ag, uint8_t band,
					     uint8_t *out, size_t out_cap, size_t *out_len)
{
	struct zmesh_ext_caps_msg ext;
	zmesh_err_t rc;

	if (!ag || !out)
		return ZMESH_ERR_INVAL;
	fill_local_ext_caps(ag, &ext);
	rc = zmesh_1905_build_autocfg_search(out, out_cap, out_len, ++ag->mid_seq,
					     ag->al_mac, band, &ext);
	if (rc == ZMESH_OK)
		ag->tx_frames++;
	return rc;
}

static void check_peer_ext_upgrade(struct zmesh_agent_ctx *ag,
				   const struct zmesh_tlv_index *tlvs)
{
	const uint8_t *p;
	size_t plen = 0U;
	struct zmesh_ext_caps_msg peer_caps;

	p = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_CAPS, NULL, &plen);
	if (!p || zmesh_ext_parse_caps(p, plen, &peer_caps) != ZMESH_OK)
		return;
	ag->controller_ext_caps = peer_caps.caps_bitmap;
	if ((peer_caps.caps_bitmap & ZMESH_EXT_CAP_CONTROLLER_READY) != 0U) {
		if (ag->proto_mode != ZMESH_PROTO_MODE_ZMESH_EXT) {
			ag->proto_mode = ZMESH_PROTO_MODE_ZMESH_EXT;
			ag->ext_upgrades++;
		}
	}
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static zmesh_err_t handle_ext_vendor_cmd(struct zmesh_agent_ctx *ag,
					 const uint8_t src_mac[6],
					 const uint8_t *cmdu, size_t cmdu_len,
					 const struct zmesh_cmdu_hdr *hdr,
					 const struct zmesh_tlv_index *tlvs,
					 uint8_t *reply_buf, size_t reply_cap,
					 size_t *reply_len)
{
	const uint8_t *p_int, *p_2pc, *p_roam;
	size_t int_len = 0U, tpc_len = 0U, roam_len = 0U;
	struct zmesh_intent_ir intent;
	struct zmesh_ext_2pc_msg tpc;
	struct zmesh_roam_req_ir roam;
	bool has_2pc = false;
	char log_buf[128] = "";

	if (ag->ext_psk_len > 0U) {
		uint32_t new_seq = 0U;
		zmesh_err_t vrc = zmesh_ext_verify_cmdu(cmdu, cmdu_len, tlvs,
							ag->ext_psk, ag->ext_psk_len,
							ag->last_ext_seq, &new_seq);
		if (vrc != ZMESH_OK)
			return vrc;
		ag->last_ext_seq = new_seq;
		note_controller_alive(ag, src_mac, zmesh_mono_ms());
	} else if (ag->controller_pinned &&
		   memcmp(src_mac, ag->controller_mac, 6U) != 0) {
		return ZMESH_ERR_AUTH;
	}

	/* QWRT-037: Parse optional co-bundled EXT_2PC_CTRL before EXT_INTENT_DELTA */
	p_2pc = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_2PC_CTRL, NULL, &tpc_len);
	if (p_2pc) {
		if (zmesh_ext_parse_2pc(p_2pc, tpc_len, &tpc) != ZMESH_OK)
			return ZMESH_ERR_PARSE;
		has_2pc = true;
	}

	p_int = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_INTENT_DELTA, NULL, &int_len);
	if (p_int && zmesh_ext_parse_intent(p_int, int_len, &intent) != ZMESH_OK)
		return ZMESH_ERR_PARSE;
	if (p_int) {
		zmesh_err_t arc;
		struct zmesh_cmdu_writer w;
		struct zmesh_ext_2pc_msg ack;
		const uint8_t *p_ft;
		size_t ft_len = 0U;
		struct zmesh_ext_ft_config_msg ftc;

		p_ft = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_FT_CONFIG, NULL, &ft_len);
		if (p_ft && zmesh_ext_parse_ft_config(p_ft, ft_len, &ftc) == ZMESH_OK) {
			intent.roam_11r = ftc.enable;
			intent.mdid     = ftc.mdid;
		} else if (intent.mdid == 0U) {
			intent.mdid = 0x5A4DU;
		}

		if (has_2pc && (tpc.phase != ZMESH_2PC_PREPARE || tpc.tx_id != intent.tx_id))
			return ZMESH_ERR_INVAL;
		arc = configure(ag, &intent, 1, !has_2pc);
		if (arc == ZMESH_OK) {
			discard_pending(ag);
			ag->wsc_superseded = true;
			if (!has_2pc)
				ag->ft_known = true;
		}
		if (has_2pc) {
			/* A missed multicast Renew must not strand an online AP. */
			set_config_due(ag, zmesh_mono_ms());
			if (arc == ZMESH_OK) {
				ag->staged_intent = intent;
				ag->pending_2pc_armed = true;
				ag->pending_tx_id = intent.tx_id;
				ag->pending_deadline_sec = tpc.deadline_sec ? tpc.deadline_sec : 45U;
				ag->pending_armed_ms = ag->config_due_ms;
			}
		}

		memset(&ack, 0, sizeof(ack));
		ack.tx_id        = intent.tx_id;
		ack.phase        = (arc == ZMESH_OK) ? ZMESH_2PC_ACK : ZMESH_2PC_NACK;
		ack.err_code     = (arc == ZMESH_OK) ? 0U : 1U;
		ack.deadline_sec = ag->pending_deadline_sec;
		if (reply_buf && reply_cap >= 64U) {
			zmesh_cmdu_init(&w, reply_buf, reply_cap, ZMESH_CMDU_VENDOR_SPECIFIC,
					hdr->mid, ZMESH_1905_FLAG_LAST_FRAG);
			(void)zmesh_ext_put_2pc(&w, &ack, 0U);
			if (zmesh_cmdu_finish(&w, reply_len) == ZMESH_OK)
				ag->tx_frames++;
		}
		return ZMESH_OK;
	}

	if (has_2pc) {
		if (!ag->pending_2pc_armed || ag->pending_tx_id != tpc.tx_id)
			return ZMESH_ERR_NOENT;
		if (tpc.phase == ZMESH_2PC_ROLLBACK) {
			ag->wsc_superseded = true;
			discard_pending(ag);
			ag->rollbacks_run++;
		} else if (tpc.phase == ZMESH_2PC_COMMIT) {
			zmesh_err_t rc = configure(ag, &ag->staged_intent, 1, true);
			discard_pending(ag);
			return rc;
		}
		return ZMESH_OK;
	}

	p_roam = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_ROAM_STEER, NULL, &roam_len);
	if (p_roam && zmesh_ext_parse_roam(p_roam, roam_len, &roam) == ZMESH_OK) {
		log_buf[0] = '\0';
		(void)zmesh_agent_dispatch_btm(ag, &roam, log_buf, sizeof(log_buf));
		return ZMESH_OK;
	}

	{
		const uint8_t *p_fl;
		size_t fl_len = 0U;
		struct zmesh_ext_roam_flush_msg fl;

		p_fl = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_ROAM_FLUSH, NULL, &fl_len);
		if (p_fl && zmesh_ext_parse_roam_flush(p_fl, fl_len, &fl) == ZMESH_OK) {
			bool self_is_new_owner = (!zmesh_mac_is_zero(fl.new_owner_al) &&
						  memcmp(fl.new_owner_al, ag->al_mac, 6U) == 0);
			size_t ri, si = 0U;

			if (ag->radio_count == 0U)
				(void)zmesh_agent_refresh_telemetry(ag);

			if (ag->radio_count > 0U) {
				for (ri = 0U; ri < ag->radio_count && ri < ZMESH_MAX_RADIOS; ++ri) {
					const struct zmesh_radio_ir *rd = &ag->radios[ri];
					if (!rd->ifname[0])
						continue;
					if (!zmesh_mac_is_zero(fl.new_bssid) &&
					    !zmesh_mac_is_zero(rd->bssid) &&
					    memcmp(rd->bssid, fl.new_bssid, 6U) == 0)
						continue;
					if (self_is_new_owner && zmesh_mac_is_zero(fl.new_bssid))
						continue;
					log_buf[0] = '\0';
					(void)zmesh_agent_flush_sta(ag, fl.sta_mac, rd->ifname,
								    log_buf, sizeof(log_buf));
				}
			} else if (!self_is_new_owner) {
				log_buf[0] = '\0';
				(void)zmesh_agent_flush_sta(ag, fl.sta_mac, NULL,
							    log_buf, sizeof(log_buf));
			}

			/* Purge stale local STA cache entry unless still on new_bssid here */
			while (si < ag->sta_count) {
				if (memcmp(ag->stas[si].mac, fl.sta_mac, 6U) == 0 &&
				    (!self_is_new_owner ||
				     (!zmesh_mac_is_zero(fl.new_bssid) &&
				      memcmp(ag->stas[si].bssid, fl.new_bssid, 6U) != 0))) {
					if (si + 1U < ag->sta_count) {
						memmove(&ag->stas[si], &ag->stas[si + 1U],
							(ag->sta_count - si - 1U) *
							sizeof(ag->stas[0]));
					}
					ag->sta_count--;
				} else {
					si++;
				}
			}
			if (log_buf[0])
				(void)snprintf(ag->last_log, sizeof(ag->last_log), "%s", log_buf);
			return ZMESH_OK;
		}
	}

	{
		const uint8_t *p_nr;
		size_t nr_len = 0U, nr_cnt = 0U;

		p_nr = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_NEIGHBOR_LIST, NULL, &nr_len);
		if (p_nr && zmesh_ext_parse_neighbor_list(p_nr, nr_len, ag->rx_nr_entries,
							  ZMESH_MAX_NR_ENTRIES,
							  &nr_cnt) == ZMESH_OK) {
			ag->rx_nr_count = nr_cnt;
			log_buf[0] = '\0';
			(void)zmesh_agent_sync_neighbors(ag, ag->rx_nr_entries, nr_cnt,
							 log_buf, sizeof(log_buf));
			return ZMESH_OK;
		}
	}

	{
		const uint8_t *p_ft;
		size_t ft_len = 0U;
		struct zmesh_ext_ft_config_msg ftc;

		p_ft = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_FT_CONFIG, NULL, &ft_len);
		if (p_ft && zmesh_ext_parse_ft_config(p_ft, ft_len, &ftc) == ZMESH_OK) {
			struct zmesh_intent_ir profiles[2];
			if (ag->pending_2pc_armed) {
				ag->staged_intent.roam_11r = ftc.enable;
				ag->staged_intent.mdid = ftc.mdid;
				return ZMESH_OK;
			}
			ag->ft_known = true;
			if (ag->ft_enabled == ftc.enable && ag->mdid == ftc.mdid)
				return ZMESH_OK;
			ag->ft_enabled = ftc.enable;
			ag->mdid = ftc.mdid;
			if (ag->profile_count) {
				memcpy(profiles, ag->profiles, sizeof(profiles));
				for (size_t i = 0; i < ag->profile_count; i++) {
					profiles[i].roam_11r = ftc.enable;
					profiles[i].mdid = ftc.mdid;
				}
				zmesh_err_t rc = configure(ag, profiles, ag->profile_count, true);
				zmesh_wipe_secret(profiles, sizeof(profiles));
				if (rc != ZMESH_OK)
					set_config_due(ag, zmesh_mono_ms());
				return rc;
			}
			return ZMESH_OK;
		}
	}

	return ZMESH_OK;
}

static zmesh_err_t handle_assoc_ctrl_tlv(struct zmesh_agent_ctx *ag,
					 const struct zmesh_tlv_span *tlv)
{
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	const char *ifname = NULL;
	uint64_t now = zmesh_mono_ms();

	if (!ops || !ops->assoc_ctrl)
		return ZMESH_ERR_UNSUPPORTED;
	if (!tlv || tlv->len < 16 || tlv->val[6] > 2 ||
	    tlv->len != 10U + 6U * tlv->val[9])
		return ZMESH_ERR_PARSE;
	if (!ag->radio_count)
		(void)zmesh_agent_refresh_telemetry(ag);
	for (size_t i = 0; i < ag->radio_count; i++) {
		if (!memcmp(ag->radios[i].bssid, tlv->val, 6)) {
			ifname = ag->radios[i].ifname;
			break;
		}
	}
	if (!ifname)
		return ZMESH_ERR_NOENT;
	uint32_t seconds = ((uint32_t)tlv->val[7] << 8) | tlv->val[8];
	/* Retain the 30s safety bound. Reject longer requests explicitly. */
	if (tlv->val[6] == 1)
		seconds = 0;
	else if (seconds > 30)
		return ZMESH_ERR_INVAL;
	else if (!seconds)
		seconds = 30;
	for (size_t pos = 10; pos < tlv->len; pos += 6)
		if (!zmesh_is_verified_unicast_bssid(tlv->val + pos))
			return ZMESH_ERR_INVAL;
	for (size_t pos = 10; pos < tlv->len; pos += 6) {
		const uint8_t *mac = tlv->val + pos;
		struct zmesh_acl_block_slot *slot = NULL;
		for (size_t i = 0; i < ZMESH_AGENT_MAX_ACL_BLOCKS; i++) {
			struct zmesh_acl_block_slot *s = &ag->acl_blocks[i];
			if (s->active && !memcmp(s->sta_mac, mac, 6) &&
			    !memcmp(s->bssid, tlv->val, 6)) {
				slot = s;
				break;
			}
			if (!slot && (!s->active || now >= s->expire_ms))
				slot = s;
		}
		if (seconds && !slot)
			return ZMESH_ERR_NOSPC;
		zmesh_err_t rc = ops->assoc_ctrl(mac, ifname, seconds * 1000, NULL, 0);
		if (rc != ZMESH_OK)
			return rc;
		if (slot) {
			slot->active = seconds != 0;
			memcpy(slot->sta_mac, mac, 6);
			memcpy(slot->bssid, tlv->val, 6);
			slot->expire_ms = now + seconds * 1000;
		}
	}
	return ZMESH_OK;
}

zmesh_err_t zmesh_agent_handle_cmdu(struct zmesh_agent_ctx *ag,
				    const uint8_t src_mac[6],
				    const uint8_t *cmdu, size_t cmdu_len,
				    uint8_t *reply_buf, size_t reply_cap,
				    size_t *reply_len)
{
	struct zmesh_cmdu_hdr hdr;
	struct zmesh_tlv_index *tlvs;
	struct zmesh_ext_caps_msg ext;
	uint64_t now_ms;
	zmesh_err_t rc;

	if (reply_len)
		*reply_len = 0U;
	if (!ag || !src_mac || !cmdu || cmdu_len < ZMESH_1905_HDR_LEN)
		return ZMESH_ERR_INVAL;
	tlvs = &ag->rx_tlvs;

	rc = zmesh_cmdu_parse(cmdu, cmdu_len, &hdr, tlvs);
	if (rc != ZMESH_OK || tlvs->truncated)
		return ZMESH_ERR_PARSE;

	now_ms = zmesh_mono_ms();
	ag->rx_frames++;
	/* With a pairing key, vendor frames count only once their HMAC is verified */
	if (hdr.msg_type != ZMESH_CMDU_VENDOR_SPECIFIC || ag->ext_psk_len == 0U)
		note_controller_alive(ag, src_mac, now_ms);
	check_peer_ext_upgrade(ag, tlvs);

	if (hdr.msg_type == ZMESH_CMDU_TOPO_QUERY) {
		struct zmesh_ext_telemetry_msg tel;
		bool send_tel;

		if (!reply_buf || reply_cap == 0U)
			return ZMESH_OK;
		(void)zmesh_agent_refresh_telemetry(ag);
		fill_local_ext_caps(ag, &ext);
		fill_local_telemetry(ag, &tel);
		send_tel = (ag->proto_mode == ZMESH_PROTO_MODE_ZMESH_EXT);
		rc = zmesh_1905_build_topo_resp_full(reply_buf, reply_cap, reply_len,
						     hdr.mid, ag->al_mac,
						     ZMESH_MAP_SVC_AGENT,
						     ag->dev_name, ag->vendor, ag->model,
						     ag->radios, ag->radio_count,
						     ag->stas, ag->sta_count,
						     &ext, send_tel ? &tel : NULL);
		if (rc == ZMESH_OK && (ag->port_count > 0U || ag->gpon_sn[0] != '\0') && reply_len)
			(void)zmesh_1905_append_port_state(reply_buf, reply_cap, reply_len,
							   ag->ports, ag->port_count, ag->gpon_sn);
		if (rc == ZMESH_OK)
			ag->tx_frames++;
		return rc;
	}

	if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_RESP) {
		if (pin_blocks(ag, src_mac))
			return ZMESH_ERR_AUTH;
		pin_controller(ag, src_mac, now_ms);
#ifndef ZMESH_NO_WSC
		/* QWRT-038: 5s inflight guard prevents dual-band 0x0008 overwriting active DH keypair */
		if (ag->wsc.active && now_ms < ag->wsc_inflight_until_ms)
			return ZMESH_OK;
		if (reply_buf && reply_cap >= 512U) {
			const uint8_t *ruid = (ag->radio_count > 0U &&
					       !zmesh_mac_is_zero(ag->radios[0].ruid)) ?
					      ag->radios[0].ruid : ag->al_mac;
			fill_local_ext_caps(ag, &ext);
			zmesh_wsc_set_device_info(ag->vendor, ag->model, ag->gpon_sn);
			rc = zmesh_wsc_build_m1_cmdu(&ag->wsc, ag->al_mac, ruid,
						     ++ag->mid_seq, &ext,
						     reply_buf, reply_cap, reply_len);
			if (rc == ZMESH_OK) {
				ag->wsc_superseded = false;
				ag->wsc_inflight_until_ms = now_ms + 5000ULL;
				ag->tx_frames++;
			}
			return rc;
		}
#endif
		return ZMESH_OK;
	}

	/* QWRT-032: Handle 0x000A AP-Autoconfig Renew from Controller */
	if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_RENEW) {
		const struct zmesh_tlv_span *fb =
			zmesh_tlv_find(tlvs, ZMESH_TLV_SUPPORTED_FREQ_BAND);
		uint8_t band = (fb && fb->len >= 1U) ? fb->val[0] : ZMESH_1905_BAND_5G;

		/* Reject spoofed Renew from non-controller peers once pinned */
		if (pin_blocks(ag, src_mac))
			return ZMESH_ERR_AUTH;

		set_config_due(ag, now_ms);

		/* Debounce back-to-back Renews so in-flight WSC DH keypair is not overwritten */
		if (ag->controller_pinned &&
		    memcmp(ag->controller_mac, src_mac, 6U) == 0 &&
		    ag->wsc_inflight_until_ms > now_ms) {
			ag->wsc_superseded = true;
			return ZMESH_OK;
		}

		pin_controller(ag, src_mac, now_ms);
		ag->wsc_inflight_until_ms = 0ULL;
#ifndef ZMESH_NO_WSC
		if (reply_buf && reply_cap >= 512U) {
			const uint8_t *ruid = (ag->radio_count > 0U &&
					       !zmesh_mac_is_zero(ag->radios[0].ruid)) ?
					      ag->radios[0].ruid : ag->al_mac;
			fill_local_ext_caps(ag, &ext);
			zmesh_wsc_set_device_info(ag->vendor, ag->model, ag->gpon_sn);
			rc = zmesh_wsc_build_m1_cmdu(&ag->wsc, ag->al_mac, ruid,
						     ++ag->mid_seq, &ext,
						     reply_buf, reply_cap, reply_len);
			if (rc == ZMESH_OK) {
				ag->wsc_superseded = false;
				ag->wsc_inflight_until_ms = now_ms + 5000ULL;
				ag->tx_frames++;
			}
			return rc;
		}
#endif
		if (reply_buf && reply_cap >= 128U)
			return zmesh_agent_build_autocfg_search(ag, band, reply_buf,
								reply_cap, reply_len);
		return ZMESH_OK;
	}

#ifndef ZMESH_NO_WSC
	if (hdr.msg_type == ZMESH_CMDU_AP_AUTOCFG_WSC) {
		struct zmesh_intent_ir profiles[2];
		size_t count = 0;
		if (!ag->wsc.active)
			return ZMESH_ERR_NOENT;
		/* A PREPARE or another Renew arrived after our M1. Its policy and
		 * credentials must never be consumed by the older reply. */
		if (ag->wsc_superseded || now_ms >= ag->wsc_inflight_until_ms) {
			rc = ZMESH_ERR_NOENT;
			goto done;
		}
		for (size_t ti = 0; ti < tlvs->count; ti++) {
			const struct zmesh_tlv_span *t = &tlvs->items[ti];
			if (t->type != ZMESH_TLV_WSC)
				continue;
			if (count == 2) {
				rc = ZMESH_ERR_INVAL;
				goto done;
			}
			rc = zmesh_wsc_parse_m2_tlv(&ag->wsc, t->val, t->len, &profiles[count]);
			if (rc != ZMESH_OK)
				goto done;
			/* WSC carries SSID/AKM/key. FT is supplied separately or
			 * bundled with HX5's PREPARE, possibly before the first M2. */
			profiles[count].roam_11r = ag->pending_2pc_armed ?
				ag->staged_intent.roam_11r : ag->ft_enabled;
			profiles[count].mdid = ag->pending_2pc_armed ?
				ag->staged_intent.mdid : ag->mdid;
			count++;
		}
		const struct zmesh_agent_backend_ops *ops = active_ops(ag);
		if (ops && ops->bind_controller && !ag->binding_saved) {
			/* Validate the complete M2 first. Persist the binding before
			 * publishing either band. A crash between files then causes a
			 * pinned retry on startup, never an unbound Wi-Fi change. */
			rc = configure(ag, profiles, count, false);
			if (rc != ZMESH_OK)
				goto done;
			rc = ops->bind_controller(ag->controller_mac);
			if (rc != ZMESH_OK)
				goto done;
			ag->binding_saved = true;
		}
		rc = configure(ag, profiles, count, true);
		if (rc == ZMESH_OK) {
			if (ag->pending_2pc_armed)
				ag->ft_known = true;
			discard_pending(ag);
			ag->wsc_completed++;
			ag->last_profile_ms = now_ms;
			ag->config_due = false;
		}
done:
		if (rc != ZMESH_OK)
			set_config_due(ag, now_ms);
		ag->wsc_inflight_until_ms = 0;
		zmesh_wipe_secret(profiles, sizeof(profiles));
		zmesh_wsc_session_clear(&ag->wsc);
		return rc;
	}
#endif

	if (hdr.msg_type == ZMESH_CMDU_AP_CAP_QUERY) {
		if (!reply_buf || reply_cap == 0U)
			return ZMESH_OK;
		(void)zmesh_agent_refresh_telemetry(ag);
		rc = zmesh_1905_build_ap_cap_report(reply_buf, reply_cap, reply_len,
						    hdr.mid, ag->radios, ag->radio_count);
		if (rc == ZMESH_OK)
			ag->tx_frames++;
		return rc;
	}

	if (hdr.msg_type == ZMESH_CMDU_CHAN_SEL_REQ) {
		if (!reply_buf || reply_cap == 0U)
			return ZMESH_OK;
		(void)zmesh_agent_refresh_telemetry(ag);
		rc = zmesh_1905_build_chan_sel_resp(reply_buf, reply_cap, reply_len,
						    hdr.mid, ag->radios, ag->radio_count);
		if (rc == ZMESH_OK)
			ag->tx_frames++;
		return rc;
	}

	if (hdr.msg_type == ZMESH_CMDU_AP_METRICS_QUERY) {
		if (!reply_buf || reply_cap == 0U)
			return ZMESH_OK;
		(void)zmesh_agent_refresh_telemetry(ag);
		const struct zmesh_agent_backend_ops *ops = active_ops(ag);
		for (size_t i = 0; ops && ops->survey && i < ag->radio_count; i++)
			ops->survey(&ag->radios[i]);
		rc = zmesh_1905_build_ap_metrics_resp(reply_buf, reply_cap, reply_len,
						      hdr.mid, ag->radios, ag->radio_count,
						      ag->stas, ag->sta_count);
		if (rc == ZMESH_OK)
			ag->tx_frames++;
		return rc;
	}

	if (hdr.msg_type == ZMESH_CMDU_CLIENT_STEER_REQ) {
		const struct zmesh_tlv_span *st = zmesh_tlv_find(tlvs, ZMESH_TLV_STEERING_REQ);
		struct zmesh_roam_req_ir roam;
		char log_buf[128] = "";

		if (!ag->controller_pinned ||
		    memcmp(ag->controller_mac, src_mac, 6U) != 0)
			return ZMESH_ERR_AUTH;

		if (st && st->len >= 27U) {
			memset(&roam, 0, sizeof(roam));
			memcpy(roam.src_bssid, st->val, 6U);
			roam.steer_flags = ((st->val[6] & 0x40U) != 0U) ?
					   ZMESH_STEER_F_HARD : ZMESH_STEER_F_SOFT;
			roam.disassoc_timer = (uint16_t)(((uint16_t)st->val[9] << 8) | st->val[10]);
			memcpy(roam.sta_mac, st->val + 12, 6U);
			memcpy(roam.dst_bssid, st->val + 19, 6U);
			roam.dst_channel = st->val[26];
			/* HX5 includes the candidate preferences in its extension. */
			size_t ext_len = 0;
			const uint8_t *p = zmesh_ext_find_sub(tlvs, ZMESH_EXT_SUB_ROAM_STEER, NULL, &ext_len);
			if (p)
				(void)zmesh_ext_parse_roam(p, ext_len, &roam);
			rc = zmesh_agent_dispatch_btm(ag, &roam, log_buf, sizeof(log_buf));
			if (rc != ZMESH_OK)
				return rc;
		}
		if (reply_buf && reply_cap >= 32U) {
			if (zmesh_1905_build_ack(reply_buf, reply_cap, reply_len, hdr.mid) == ZMESH_OK)
				ag->tx_frames++;
		}
		return ZMESH_OK;
	}

	if (hdr.msg_type == ZMESH_CMDU_CLIENT_ASSOC_CTRL) {
		const struct zmesh_tlv_span *ac =
			zmesh_tlv_find(tlvs, ZMESH_TLV_CLIENT_ASSOC_CTRL);
		if (!ag->controller_pinned ||
		    memcmp(ag->controller_mac, src_mac, 6U) != 0)
			return ZMESH_ERR_AUTH;
		rc = handle_assoc_ctrl_tlv(ag, ac);
		if (rc != ZMESH_OK)
			return rc;
		if (reply_buf && reply_cap >= 32U) {
			if (zmesh_1905_build_ack(reply_buf, reply_cap, reply_len, hdr.mid) == ZMESH_OK)
				ag->tx_frames++;
		}
		return ZMESH_OK;
	}

	if (hdr.msg_type == ZMESH_CMDU_VENDOR_SPECIFIC) {
		return handle_ext_vendor_cmd(ag, src_mac, cmdu, cmdu_len, &hdr, tlvs,
					     reply_buf, reply_cap, reply_len);
	}

	return ZMESH_OK;
}

size_t zmesh_agent_list_backends_json(const struct zmesh_agent_ctx *ag,
				      char *out, size_t out_sz)
{
	size_t pos = 0U, i;
	int n;

	if (!ag || !out || out_sz == 0U)
		return 0U;
	n = snprintf(out, out_sz,
		     "{\"version\":\"%s\",\"static_only\":true,\"wsc_enabled\":%s,"
		     "\"proto_mode\":\"%s\",\"ext_caps\":\"0x%08x\","
		     "\"active_backend\":\"%s\",\"backends\":[",
		     ZMESH_VERSION_STR,
#ifdef ZMESH_NO_WSC
		     "false",
#else
		     "true",
#endif
		     (ag->proto_mode == ZMESH_PROTO_MODE_ZMESH_EXT) ? "zmesh_ext" : "easymesh_std",
		     (unsigned)zmesh_agent_local_ext_caps(ag),
		     ag->active_backend);
	if (n < 0 || (size_t)n >= out_sz)
		return 0U;
	pos = (size_t)n;

	for (i = 0U; i < ag->backend_count; ++i) {
		char esc[96];
		zmesh_json_escape(esc, sizeof(esc), ag->backends[i]->name);
		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"id\":\"%s\",\"name\":\"%s\"}",
			     (i > 0U) ? "," : "", ag->backends[i]->id, esc);
		if (n < 0 || (size_t)n >= out_sz - pos)
			break;
		pos += (size_t)n;
	}
	if (pos + 3U < out_sz) {
		memcpy(out + pos, "]}", 3U);
		pos += 2U;
	}
	return pos;
}

size_t zmesh_agent_dump_status_json(const struct zmesh_agent_ctx *ag,
				    char *out, size_t out_sz)
{
	char al_s[18], ctrl_s[18], elog[192], emod[96];
	size_t pos = 0U, i;
	int n;

	if (!ag || !out || out_sz < 64U)
		return 0U;
	const struct zmesh_agent_backend_ops *ops = active_ops(ag);
	zmesh_format_mac(ag->al_mac, al_s);
	zmesh_format_mac(ag->controller_mac, ctrl_s);
	zmesh_json_escape(elog, sizeof(elog), ag->last_log);
	zmesh_json_escape(emod, sizeof(emod), ag->model);

	n = snprintf(out, out_sz,
		     "{\"al_mac\":\"%s\",\"controller_mac\":\"%s\","
		     "\"controller_pinned\":%s,\"configured\":%s,\"sync_pending\":%s,"
		     "\"proto_mode\":\"%s\",\"backend\":\"%s\",\"model\":\"%s\","
		     "\"reload_pending\":%s,\"ft_policy_known\":%s,"
		     "\"pending_2pc\":%s,\"pending_tx_id\":%u,"
		     "\"rx_frames\":%llu,\"tx_frames\":%llu,\"wsc_completed\":%llu,"
		     "\"ext_upgrades\":%llu,\"intents_applied\":%llu,"
		     "\"btms_dispatched\":%llu,\"rollbacks_run\":%llu,"
		     "\"commits_run\":%llu,\"last_log\":\"%s\",\"radios\":[",
		     al_s, ctrl_s,
		     ag->controller_pinned ? "true" : "false",
		     ag->configured ? "true" : "false",
		     zmesh_agent_needs_search(ag) ? "true" : "false",
		     (ag->proto_mode == ZMESH_PROTO_MODE_ZMESH_EXT) ? "zmesh_ext" : "waiting",
		     ag->active_backend, emod,
		     ops && ops->reload_pending && ops->reload_pending() ? "true" : "false",
		     ag->ft_known ? "true" : "false",
		     ag->pending_2pc_armed ? "true" : "false",
		     (unsigned)ag->pending_tx_id,
		     (unsigned long long)ag->rx_frames,
		     (unsigned long long)ag->tx_frames,
		     (unsigned long long)ag->wsc_completed,
		     (unsigned long long)ag->ext_upgrades,
		     (unsigned long long)ag->intents_applied,
		     (unsigned long long)ag->btms_dispatched,
		     (unsigned long long)ag->rollbacks_run,
		     (unsigned long long)ag->commits_run, elog);
	if (n < 0 || (size_t)n >= out_sz - 16U)
		return 0U;
	pos = (size_t)n;

	for (i = 0U; i < ag->radio_count; ++i) {
		const struct zmesh_radio_ir *r = &ag->radios[i];
		char ruid_s[18], bssid_s[18], essid[72];

		zmesh_format_mac(r->ruid, ruid_s);
		zmesh_format_mac(r->bssid, bssid_s);
		zmesh_json_escape(essid, sizeof(essid), r->ssid);
		n = snprintf(out + pos, out_sz - pos,
			     "%s{\"phy\":\"%s\",\"ifname\":\"%s\",\"ruid\":\"%s\","
			     "\"bssid\":\"%s\",\"band\":%u,\"subband\":%u,"
			     "\"channel\":%u,\"bw_mhz\":%u,\"nss\":%u,\"ssid\":\"%s\"}",
			     (i > 0U) ? "," : "", r->phy_name, r->ifname,
			     ruid_s, bssid_s, (unsigned)r->band,
			     (unsigned)r->subband_mask, (unsigned)r->channel,
			     (unsigned)r->bw_mhz, (unsigned)r->max_nss, essid);
		if (n < 0 || (size_t)n >= out_sz - pos - 16U)
			break;
		pos += (size_t)n;
	}

	n = snprintf(out + pos, out_sz - pos, "],\"sta_count\":%zu}\n", ag->sta_count);
	if (n > 0 && (size_t)n < out_sz - pos)
		pos += (size_t)n;
	return pos;
}
