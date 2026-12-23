/* SPDX-License-Identifier: GPL-2.0-only */
/* Drive the same packet admission, parsing and UCI commits as the service. */
#include <assert.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <uci.h>
#define main pzl8_daemon_main
#include "../src/pzl8_main.c"
#undef main

static const uint8_t ctrl[6] = {2, 0, 0, 0, 0, 1}, node[6] = {2, 0, 0, 0, 0, 2};
static int peer;
static bool actual;
static uint8_t frame[1536];
static size_t len;

static void deliver(void)
{
	uint8_t eth[1600] = {0};
	memcpy(eth, node, 6);
	memcpy(eth + 6, ctrl, 6);
	eth[12] = 0x89;
	eth[13] = 0x3a;
	memcpy(eth + 14, frame, len);
	assert(send(peer, eth, len + 14, 0) == (ssize_t)len + 14);
	receive_frames();
}

static void expect_reply(int type)
{
	uint8_t eth[1600];
	struct pollfd f = { .fd = peer, .events = POLLIN };
	assert(poll(&f, 1, 500) == 1);
	ssize_t n = recv(peer, eth, sizeof(eth), 0);
	assert(n >= 22 && (size_t)n <= sizeof(frame) + 14 && !memcmp(eth, ctrl, 6));
	assert((eth[16] << 8 | eth[17]) == type);
	len = n - 14;
	memcpy(frame, eth + 14, len);
}

static void hx5(const char *profile)
{
	char cmd[80];
	FILE *f = fopen("frame", "wb");
	assert(f && fwrite(frame, 1, len, f) == len);
	fclose(f);
	snprintf(cmd, sizeof(cmd), "./hx5 %s < frame", profile);
	assert(system(cmd) == 0);
}

static void load_frame(const char *file)
{
	FILE *f = fopen(file, "rb");
	assert(f);
	len = fread(frame, 1, sizeof(frame), f);
	assert(len > 8);
	fclose(f);
}

static void check_ap(int band, const char *name, const char *key, const char *enc, bool ft)
{
	struct uci_context *c = uci_alloc_context();
	struct uci_package *pkg = NULL;
	assert(c && uci_load(c, PZL8_CONFIG_DIR "/wireless", &pkg) == UCI_OK);
	struct uci_section *s = uci_lookup_section(c, pkg, band ? "default_radio1" : "default_radio0");
	assert(s);
#define GET(k) uci_lookup_option_string(c, s, k)
	assert(!strcmp(GET("ssid"), name));
	assert(!strcmp(GET("key"), key));
	assert(!strcmp(GET("encryption"), enc));
	assert(!strcmp(GET("ieee80211r"), ft ? "1" : "0"));
	assert(!strcmp(GET("ieee80211k"), "1") && !strcmp(GET("bss_transition"), "1"));
	assert(!strcmp(GET("network"), "lan"));
	if (ft) {
		assert(!strcmp(GET("mobility_domain"), "a1b2"));
		assert(!strcmp(GET("ft_over_ds"), "0"));
	} else {
		assert(!GET("mobility_domain") && !GET("ft_over_ds"));
	}
	for (int i = 0; i < 2; i++) {
		struct uci_option *o = uci_lookup_option(c, s, i ? "r1kh" : "r0kh");
		if (ft && !strncmp(enc, "sae", 3)) {
			char kh[33];
			assert(zmesh_derive_ft_kh_key(key, 0xa1b2, name, kh));
			assert(o && o->type == UCI_TYPE_LIST && o->v.list.next == o->v.list.prev);
			assert(strstr(list_to_element(o->v.list.next)->name, kh));
		} else {
			assert(!o);
		}
	}
	s = uci_lookup_section(c, pkg, "unmanaged");
	assert(s && !strcmp(GET("ssid"), "Do not change"));
#undef GET
	uci_free_context(c);
}

static void send_ft(bool enabled)
{
	struct zmesh_cmdu_writer w;
	struct zmesh_ext_ft_config_msg ft = { .enable = enabled, .mdid = 0xa1b2 };
	zmesh_cmdu_init(&w, frame, sizeof(frame), ZMESH_CMDU_VENDOR_SPECIFIC, 77, ZMESH_1905_FLAG_LAST_FRAG);
	assert(zmesh_ext_put_ft_config(&w, &ft, 0) == ZMESH_OK);
	assert(zmesh_cmdu_finish(&w, &len) == ZMESH_OK);
	deliver();
}

static void answer_m1(const char *profile)
{
	expect_reply(ZMESH_CMDU_AP_AUTOCFG_WSC);
	if (actual) {
		hx5(profile);
		load_frame("m2");
	} else {
		struct zmesh_cmdu_hdr h;
		struct zmesh_tlv_index tlvs;
		struct zmesh_wsc_session reg = {0};
		struct zmesh_intent_ir in = { .akm_mask = ZMESH_AKM_PSK2_SAE };
		strcpy(in.ssid, !strcmp(profile, "renamed") ? "家庭 Wi-Fi" : "HX5 Home");
		strcpy(in.passphrase, !strcmp(profile, "initial") ? "Pass-A-123" : "Pass-B-456");
		assert(zmesh_cmdu_parse(frame, len, &h, &tlvs) == ZMESH_OK);
		const struct zmesh_tlv_span *wsc = zmesh_tlv_find(&tlvs, ZMESH_TLV_WSC);
		assert(wsc && zmesh_wsc_parse_m1_tlv(wsc->val, wsc->len, &reg) == ZMESH_OK);
		assert(zmesh_wsc_build_m2_cmdu(&reg, ctrl, &in, 42, NULL, frame, sizeof(frame), &len) == ZMESH_OK);
		zmesh_wsc_session_clear(&reg);
	}
	deliver();
	assert(bound && agent.configured && !zmesh_agent_needs_search(&agent));
}

static void search(const char *profile)
{
	assert(zmesh_agent_search_due(&agent, zmesh_mono_ms()));
	assert(zmesh_agent_build_autocfg_search(&agent, ZMESH_1905_BAND_5G,
						frame, sizeof(frame), &len) == ZMESH_OK);
	if (actual) {
		hx5(profile);
		load_frame("response");
	} else {
		struct zmesh_ext_caps_msg caps = { .caps_bitmap = ZMESH_EXT_CAP_CONTROLLER_READY };
		assert(zmesh_1905_build_autocfg_resp(frame, sizeof(frame), &len, 11,
						     ZMESH_1905_BAND_5G, &caps) == ZMESH_OK);
	}
	if (!bound) {
		deliver();
		assert(!agent.controller_pinned);
		pair_until = zmesh_mono_ms() + 120000;
	}
	deliver();
	assert(agent.controller_pinned && agent.wsc.active);
	if (!bound) {
		if (actual) {
			load_frame("ft");
			deliver();
		} else {
			send_ft(true);
		}
		assert(!bound && agent.ft_enabled);
	}
	answer_m1(profile);
}

static void renew(const char *profile)
{
	if (actual) {
		/* The registrar only needs an enrolled node to dispatch sync. */
		load_frame("frame");
		hx5(profile);
		load_frame("update");
		deliver();
		expect_reply(ZMESH_CMDU_VENDOR_SPECIFIC);
		assert(agent.pending_2pc_armed);
		load_frame("renew");
	} else {
		assert(zmesh_1905_build_autocfg_renew(frame, sizeof(frame), &len, 10, ctrl,
						      ZMESH_1905_BAND_5G) == ZMESH_OK);
	}
	uint8_t other[6] = {2, 0, 0, 0, 0, 3};
	assert(!accept_peer(other, frame, len));
	deliver();
	answer_m1(profile);
}

int main(void)
{
	int fd[2];
	uint8_t mac[6];
	struct stat before, after;
	struct zmesh_roam_req_ir req = { .dst_bssid = {2, 3, 4, 5, 6, 7}, .dst_channel = 36 };
	actual = !access("./hx5", X_OK);
	assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, fd) == 0);
	peer = fd[1];
	zmesh_agent_net_init(&netdev, "br-lan", 0, NULL);
	zmesh_agent_net_attach_fds(&netdev, node, fd[0], -1);
	init_agent();
	memcpy(agent.al_mac, node, 6);
	assert(pzl8_controller(mac, false) == 0);
	assert(zmesh_agent_refresh_telemetry(&agent) == ZMESH_OK);
	assert(agent.radio_count == 2 && agent.radios[0].channel == 11 && agent.radios[1].channel == 36);
	assert(!strcmp(agent.radios[0].ssid, "家 Home"));
	assert(agent.radios[1].bw_mhz == 160 && agent.radios[1].bssid[5] == 2);
	assert(agent.sta_count == 1 && agent.stas[0].rssi_dbm == -65 && agent.stas[0].band == 1);
	search("initial");
	assert(pzl8_controller(mac, false) == 1 && !memcmp(mac, ctrl, 6));
	for (int b = 0; b < 2; b++)
		check_ap(b, "HX5 Home", "Pass-A-123", "sae-mixed", true);
	puts("PASS enrollment, controller binding and early FT policy");
	memcpy(req.sta_mac, agent.stas[0].mac, 6);
	assert(zmesh_agent_dispatch_btm(&agent, &req, NULL, 0) == ZMESH_OK);
	assert(zmesh_agent_flush_sta(&agent, req.sta_mac, "wlan1", NULL, 0) == ZMESH_OK);
	assert(zmesh_agent_sync_neighbors(&agent, NULL, 0, NULL, 0) == ZMESH_OK);
	pzl8_maintenance(&agent, zmesh_mono_ms() + 6000);
	renew("changed");
	for (int b = 0; b < 2; b++)
		check_ap(b, "HX5 Home", "Pass-B-456", "sae-mixed", true);
	pzl8_maintenance(&agent, zmesh_mono_ms() + 6000);
	assert(!stat("config/wireless", &before));
	renew("changed");
	pzl8_maintenance(&agent, zmesh_mono_ms() + 6000);
	assert(!stat("config/wireless", &after) && before.st_ino == after.st_ino);
	assert(zmesh_agent_dump_status_json(&agent, status_json, sizeof(status_json)) > 0);
	assert(strstr(status_json, "\"proto_mode\":\"zmesh_ext\""));
	assert(!strstr(status_json, "Pass-B-456") && !strstr(status_json, "Pass-A-123"));
	puts("PASS password-only sync and no flash rewrite on repeated sync");
	renew("renamed");
	for (int b = 0; b < 2; b++)
		check_ap(b, "家庭 Wi-Fi", "Pass-B-456", "sae-mixed", true);
	renew("changed");
	puts("PASS online SSID-only update and UTF-8 name");
	if (actual) {
		renew("split");
		check_ap(0, "HX5 Home", "Pass-B-456", "sae-mixed", true);
		check_ap(1, "Upstairs-5G", "Separate-789", "psk2+ccmp", true);
		send_ft(false);
		check_ap(0, "HX5 Home", "Pass-B-456", "sae-mixed", false);
		check_ap(1, "Upstairs-5G", "Separate-789", "psk2+ccmp", false);
		send_ft(true);
		puts("PASS HX5 zmesh_ext identification, automatic FT and split profiles");
		/* Lose Renew, let PREPARE expire and ensure neither a separate
		 * FT_CONFIG nor the timeout publishes a single-band proposal. */
		load_frame("update");
		deliver();
		expect_reply(ZMESH_CMDU_VENDOR_SPECIFIC);
		assert(agent.pending_2pc_armed && zmesh_agent_needs_search(&agent));
		send_ft(true);
		zmesh_agent_tick(&agent, agent.pending_armed_ms + 46000);
		assert(!agent.pending_2pc_armed && agent.rollbacks_run == 1);
		check_ap(1, "Upstairs-5G", "Separate-789", "psk2+ccmp", true);
		search("split");
		puts("PASS lost Renew, PREPARE timeout and automatic retry");
	}
	{
		struct zmesh_intent_ir bad[2] = {
			{ .ssid = "Partial", .passphrase = "Test-1234", .akm_mask = ZMESH_AKM_PSK2, .band_mask = 1 },
			{ .ssid = "Invalid", .passphrase = "x", .akm_mask = ZMESH_AKM_PSK2, .band_mask = 2 }
		};
		assert(pzl8_configure(bad, 2, true, NULL, 0) == ZMESH_ERR_INVAL);
		check_ap(0, "HX5 Home", "Pass-B-456", "sae-mixed", true);
		assert(!zmesh_agent_needs_search(&agent));
		zmesh_agent_tick(&agent, agent.last_profile_ms + ZMESH_AGENT_REFRESH_MS);
		search("renamed");
		check_ap(0, "家庭 Wi-Fi", "Pass-B-456", "sae-mixed", true);
		check_ap(1, "家庭 Wi-Fi", "Pass-B-456", "sae-mixed", true);
		puts("PASS atomic rejection of incomplete profiles and periodic reconciliation");
	}
	init_agent();
	memcpy(agent.al_mac, node, 6);
	assert(!pair_until && pzl8_controller(agent.controller_mac, false) == 1);
	agent.controller_pinned = true;
	pzl8_restore_ft(&agent);
	search("changed");
	for (int b = 0; b < 2; b++)
		check_ap(b, "HX5 Home", "Pass-B-456", "sae-mixed", true);
	puts("PASS offline rename and reconnect without a new pairing window");
	zmesh_agent_net_close(&netdev);
	close(peer);
	return 0;
}
