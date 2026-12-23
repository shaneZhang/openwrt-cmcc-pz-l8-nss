/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional interop test. Compile against an isolated HX5 source tree with the companion patch.
 * Only the raw socket send is replaced. No live network or controller files. */
#include <assert.h>
#include <stdio.h>
#include "zmeshd_net.h"

static unsigned ft_frames;
static zmesh_err_t capture(struct zmeshd_net *net, const uint8_t dst[6],
			   uint16_t et, const uint8_t *payload, size_t n);
#define ZMESHD_NO_MAIN 1
#define zmeshd_net_send_l2 capture
#include "zmeshd_main.c"

static zmesh_err_t capture(struct zmeshd_net *net, const uint8_t dst[6],
			   uint16_t et, const uint8_t *payload, size_t n)
{
	struct zmesh_cmdu_hdr h;
	struct zmesh_tlv_index tlvs;
	const char *name = NULL;
	(void)net;
	(void)dst;
	assert(et == ZMESH_ETH_P_1905);
	assert(zmesh_cmdu_parse(payload, n, &h, &tlvs) == ZMESH_OK);
	switch (h.msg_type) {
	case ZMESH_CMDU_AP_AUTOCFG_RESP: name = "response"; break;
	case ZMESH_CMDU_AP_AUTOCFG_WSC: name = "m2"; break;
	case ZMESH_CMDU_AP_AUTOCFG_RENEW: name = "renew"; break;
	case ZMESH_CMDU_VENDOR_SPECIFIC:
		name = zmesh_ext_find_sub(&tlvs, ZMESH_EXT_SUB_INTENT_DELTA, NULL, NULL) ?
			"update" : "ft";
		break;
	}
	if (name && !strcmp(name, "ft"))
		ft_frames++;
	if (name) {
		FILE *f = fopen(name, "wb");
		assert(f && fwrite(payload, 1, n, f) == n);
		fclose(f);
	}
	return ZMESH_OK;
}

int main(int argc, char **argv)
{
	const uint8_t ctrl[6] = {2, 0, 0, 0, 0, 1}, node[6] = {2, 0, 0, 0, 0, 2};
	struct zmeshd_state *st = zmeshd_state_alloc();
	uint8_t buf[1536];
	char response[1024];
	size_t n = fread(buf, 1, sizeof(buf), stdin);
	assert(st && argc == 2 && n >= 8);
	zmeshd_ir_register_builtins(&st->ir);
	memcpy(st->net.local_mac, ctrl, 6);
	st->net.l2_active = true;
	st->wps_gate = true;
	snprintf(st->enroll_path, sizeof(st->enroll_path), "%s/enrolled", getenv("ZMESH_STATE_DIR"));
	enrolled_load(st);
	if (!strcmp(argv[1], "initial"))
		st->pair_until_ms = zmesh_mono_ms() + 120000;
	else
		assert(enrolled_has(st, node));
	st->roam_cfg.mobility_domain = 0xa1b2;
	st->roam_cfg.roam_11r_mode = ZMESH_11R_AUTO;
	strcpy(st->intent.ssid, !strcmp(argv[1], "renamed") ? "家庭 Wi-Fi" : "HX5 Home");
	strcpy(st->intent.passphrase, !strcmp(argv[1], "initial") ? "Pass-A-123" : "Pass-B-456");
	st->intent.akm_mask = ZMESH_AKM_PSK2_SAE;
	st->intent.split_band = !strcmp(argv[1], "split");
	strcpy(st->intent.ssid_5g, "Upstairs-5G");
	strcpy(st->intent.passphrase_5g, "Separate-789");
	st->intent.akm_mask_5g = ZMESH_AKM_PSK2;
	assert(process_rx_cmdu(st, node, ctrl, ZMESH_ETH_P_1905, buf, n, NULL) == ZMESH_OK);
	zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
	assert(st->node_count == 1 && !strcmp(st->nodes[0].proto_id, "zmesh_ext"));
	assert(st->effective_11r && !st->has_hetero_11r);
	if (buf[3] == ZMESH_CMDU_AP_AUTOCFG_SEARCH) {
		assert(ft_frames == 1);
		/* Simulate a dropped FT_CONFIG in the same controller process. */
		assert(process_rx_cmdu(st, node, ctrl, ZMESH_ETH_P_1905, buf, n, NULL) == ZMESH_OK);
		zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
		assert(ft_frames == 2);
		zmeshd_reconcile_ft_state(st, zmesh_mono_ms());
		assert(ft_frames == 2);
	}
	if (buf[3] == ZMESH_CMDU_AP_AUTOCFG_WSC) {
		assert(st->wsc_handshakes == 1);
		rpc_handle_sync(st, "{}", response, sizeof(response));
		assert(strstr(response, "\"dispatched\":1"));
	}
	zmeshd_state_free(st);
	return 0;
}
