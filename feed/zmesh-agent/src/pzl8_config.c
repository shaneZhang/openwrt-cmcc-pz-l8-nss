/* SPDX-License-Identifier: GPL-2.0-only */
/* PZ-L8 only owns the two primary LAN APs. Leave the switch, IP, radio
 * settings, guest networks and any other UCI sections alone. */
#include "pzl8.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <uci.h>

const char *const pzl8_ifnames[] = { "wlan0", "wlan1" };
static const char *const sections[] = { "default_radio0", "default_radio1" };

struct config {
	struct uci_context *ctx;
	struct uci_package *pkg;
	bool dirty;
};

static void close_config(struct config *c)
{
	if (c->ctx)
		uci_free_context(c->ctx);
	memset(c, 0, sizeof(*c));
}

static bool open_config(struct config *c, const char *path)
{
	c->ctx = uci_alloc_context();
	if (c->ctx && uci_set_confdir(c->ctx, PZL8_CONFIG_DIR) == UCI_OK &&
	    uci_load(c->ctx, path, &c->pkg) == UCI_OK)
		return true;
	close_config(c);
	return false;
}

static const char *get(struct config *c, struct uci_section *s, const char *key)
{
	const char *v = uci_lookup_option_string(c->ctx, s, key);
	return v ? v : "";
}

static bool put(struct config *c, struct uci_section *s, const char *key,
		const char *value, bool list)
{
	struct uci_option *o = uci_lookup_option(c->ctx, s, key);
	struct uci_ptr p = { .p = c->pkg, .s = s, .o = o, .option = key };

	if (!value && !o)
		return true;
	if (value && o) {
		if (!list && o->type == UCI_TYPE_STRING && !strcmp(o->v.string, value))
			return true;
		if (list && o->type == UCI_TYPE_LIST && !uci_list_empty(&o->v.list) &&
		    o->v.list.next == o->v.list.prev &&
		    !strcmp(list_to_element(o->v.list.next)->name, value))
			return true;
	}
	c->dirty = true;
	if (o && (list || !value)) {
		if (uci_delete(c->ctx, &p) != UCI_OK)
			return false;
		if (!value)
			return true;
		p = (struct uci_ptr){ .p = c->pkg, .s = s, .option = key };
	}
	p.value = value;
	return (list ? uci_add_list(c->ctx, &p) : uci_set(c->ctx, &p)) == UCI_OK;
}

int pzl8_controller(uint8_t mac[6], bool save)
{
	struct config c = {0};
	struct uci_section *s;
	char addr[18];
	int rc = -1;

	if (!open_config(&c, PZL8_CONFIG_DIR "/zmesh-agent"))
		return -1;
	s = uci_lookup_section(c.ctx, c.pkg, "main");
	if (s && save) {
		zmesh_format_mac(mac, addr);
		if (put(&c, s, "controller", addr, false) &&
		    (!c.dirty || uci_commit(c.ctx, &c.pkg, true) == UCI_OK))
			rc = 1;
	} else if (s) {
		const char *v = get(&c, s, "controller");
		if (!v[0])
			rc = 0;
		else if (strlen(v) == 17 && zmesh_parse_mac(v, mac) &&
			 !zmesh_mac_is_zero(mac) && !(mac[0] & 1))
			rc = 1;
	}
	close_config(&c);
	return rc;
}

/* zmeshd caches its last FT_CONFIG per AL MAC. A rebooted, already-bound
 * node can get WSC M2 again without a new FT_CONFIG. */
void pzl8_restore_ft(struct zmesh_agent_ctx *ag)
{
	struct config c = {0};
	if (!open_config(&c, PZL8_CONFIG_DIR "/wireless"))
		return;
	for (int i = 0; i < PZL8_BANDS; i++) {
		struct uci_section *s = uci_lookup_section(c.ctx, c.pkg, sections[i]);
		unsigned md;
		if (s && !strcmp(get(&c, s, "ieee80211r"), "1") &&
		    sscanf(get(&c, s, "mobility_domain"), "%4x", &md) == 1 && md) {
			ag->ft_known = true;
			ag->ft_enabled = true;
			ag->mdid = md;
			break;
		}
	}
	close_config(&c);
}

static bool valid_text(const char *s)
{
	for (; *s; s++)
		if (iscntrl((unsigned char)*s))
			return false;
	return true;
}

static bool lan_only(struct config *c, struct uci_section *s)
{
	struct uci_option *o = uci_lookup_option(c->ctx, s, "network");
	if (!o)
		return false;
	if (o->type == UCI_TYPE_STRING)
		return !strcmp(o->v.string, "lan");
	return o->type == UCI_TYPE_LIST && !uci_list_empty(&o->v.list) &&
	       o->v.list.next == o->v.list.prev &&
	       !strcmp(list_to_element(o->v.list.next)->name, "lan");
}

static bool stage_ap(struct config *c, int i, const struct zmesh_intent_ir *in,
		     const char *enc)
{
	struct uci_section *s = uci_lookup_section(c->ctx, c->pkg, sections[i]);
	struct uci_section *radio = uci_lookup_section(c->ctx, c->pkg, i ? "radio1" : "radio0");
	bool sae = (in->akm_mask & ZMESH_AKM_SAE) != 0;
	bool secure = sae || (in->akm_mask & ZMESH_AKM_PSK2);
	bool ft = secure && in->roam_11r;
	unsigned mdid = in->mdid ? in->mdid : 0x5a4d;
	char md[5], r0[64], r1[80];

	if (!radio || strcmp(radio->type, "wifi-device") ||
	    !s || strcmp(s->type, "wifi-iface") || strcmp(get(c, s, "mode"), "ap") ||
	    !lan_only(c, s) || strcmp(get(c, s, "ifname"), pzl8_ifnames[i]) ||
	    strcmp(get(c, s, "device"), i ? "radio1" : "radio0"))
		return false;
	snprintf(md, sizeof(md), "%04x", mdid);
	if (ft && sae) {
		char kh[33];
		if (!zmesh_derive_ft_kh_key(in->passphrase, mdid, in->ssid, kh))
			return false;
		snprintf(r0, sizeof(r0), "ff:ff:ff:ff:ff:ff,*,%s", kh);
		snprintf(r1, sizeof(r1), "00:00:00:00:00:00,00:00:00:00:00:00,%s", kh);
		zmesh_wipe_secret(kh, sizeof(kh));
	}
	return put(c, radio, "disabled", NULL, false) &&
	       put(c, s, "ssid", in->ssid, false) &&
	       put(c, s, "encryption", enc, false) &&
	       put(c, s, "key", secure ? in->passphrase : NULL, false) &&
	       put(c, s, "disabled", "0", false) &&
	       put(c, s, "wps_pushbutton", NULL, false) &&
	       put(c, s, "ieee80211k", in->roam_11k ? "1" : "0", false) &&
	       put(c, s, "bss_transition", in->roam_11v ? "1" : "0", false) &&
	       put(c, s, "ieee80211r", ft ? "1" : "0", false) &&
	       put(c, s, "mobility_domain", ft ? md : NULL, false) &&
	       put(c, s, "ft_over_ds", ft ? "0" : NULL, false) &&
	       put(c, s, "ft_psk_generate_local", ft ? (sae ? "0" : "1") : NULL, false) &&
	       put(c, s, "r0kh", ft && sae ? r0 : NULL, true) &&
	       put(c, s, "r1kh", ft && sae ? r1 : NULL, true);
}

static zmesh_err_t stage_profile(struct config *c, const struct zmesh_intent_ir *in,
				 unsigned *bands)
{
	const char *enc;
	if (!in || !*in->ssid || !memchr(in->ssid, 0, sizeof(in->ssid)) ||
	    !memchr(in->passphrase, 0, sizeof(in->passphrase)) ||
	    !valid_text(in->ssid) || !valid_text(in->passphrase) ||
	    (in->band_mask & ~3U))
		return ZMESH_ERR_INVAL;
	switch (in->akm_mask) {
	case ZMESH_AKM_PSK2: enc = "psk2+ccmp"; break;
	case ZMESH_AKM_SAE: enc = "sae"; break;
	case ZMESH_AKM_PSK2_SAE: enc = "sae-mixed"; break;
	case ZMESH_AKM_OPEN: enc = "none"; break;
	case ZMESH_AKM_OWE: enc = "owe"; break;
	default: return ZMESH_ERR_UNSUPPORTED;
	}
	size_t len = strlen(in->passphrase);
	if (in->akm_mask & ZMESH_AKM_PSK2_SAE) {
		if (len < 8 || (len == 64 && (in->akm_mask != ZMESH_AKM_PSK2 ||
		    strspn(in->passphrase, "0123456789abcdefABCDEF") != len)))
			return ZMESH_ERR_INVAL;
	} else if (len) {
		return ZMESH_ERR_INVAL;
	}
	for (int i = 0; i < PZL8_BANDS; i++) {
		if (in->band_mask && !(in->band_mask & (1U << i)))
			continue;
		if (*bands & (1U << i))
			return ZMESH_ERR_INVAL;
		if (!stage_ap(c, i, in, enc))
			return ZMESH_ERR_IO;
		*bands |= 1U << i;
	}
	return ZMESH_OK;
}

/* PREPARE only validates. Reload the latest file on COMMIT so a delayed
 * transaction cannot restore unrelated settings. Both bands of an M2 must
 * validate before a single atomic rename and a single Wi-Fi reload. */
zmesh_err_t pzl8_configure(const struct zmesh_intent_ir *profiles, size_t count,
			   bool commit, char *log, size_t size)
{
	struct config c = {0};
	unsigned bands = 0;
	zmesh_err_t rc = ZMESH_OK;

	if (!profiles || !count || count > PZL8_BANDS)
		return ZMESH_ERR_INVAL;
	if (!open_config(&c, PZL8_CONFIG_DIR "/wireless"))
		return ZMESH_ERR_IO;
	for (size_t i = 0; i < count && rc == ZMESH_OK; i++)
		rc = stage_profile(&c, &profiles[i], &bands);
	if (rc == ZMESH_OK && bands != (1U << PZL8_BANDS) - 1U)
		rc = ZMESH_ERR_INVAL;
	if (rc == ZMESH_OK && commit && c.dirty) {
		/* Write ahead of the atomic rename. An interrupted/failed commit
		 * can at worst reload the old, still valid configuration. */
		if (!pzl8_schedule_reload() || uci_commit(c.ctx, &c.pkg, true) != UCI_OK)
			rc = ZMESH_ERR_IO;
	}
	if (log && size)
		snprintf(log, size, "wireless %s", rc != ZMESH_OK ? "rejected" :
			 !commit ? "staged" : c.dirty ? "committed" : "unchanged");
	close_config(&c);
	return rc;
}
