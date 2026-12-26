/* SPDX-License-Identifier: GPL-2.0-only */
/* mac80211 and hostapd support derived from ZWRT backend_zwrt.c. */
#include "pzl8.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static struct zmesh_radio_ir active[PZL8_BANDS];
static size_t active_count;
static uint64_t reload_due, nr_due;
static bool have_neighbors;

static bool managed(const char *ifname)
{
	return ifname && (!strcmp(ifname, pzl8_ifnames[0]) || !strcmp(ifname, pzl8_ifnames[1]));
}

static int run_exec_sync(char *const argv[])
{
	pid_t pid;
	int st = 0;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int fd = open("/dev/null", O_RDWR);
		if (fd >= 0) {
			(void)dup2(fd, STDIN_FILENO);
			(void)dup2(fd, STDOUT_FILENO);
			(void)dup2(fd, STDERR_FILENO);
			if (fd > 2)
				close(fd);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	{
		pid_t wr;
		do {
			wr = waitpid(pid, &st, 0);
		} while (wr < 0 && errno == EINTR);
		if (wr < 0)
			return -1;
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int run_exec_capture(char *const argv[], char *out, size_t out_cap)
{
	int pfd[2];
	pid_t pid;
	size_t used = 0U;
	int st = 0;

	if (!out || out_cap == 0U)
		return -1;
	out[0] = '\0';
	if (pipe(pfd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		int fd = open("/dev/null", O_RDWR);
		close(pfd[0]);
		(void)dup2(pfd[1], STDOUT_FILENO);
		if (fd >= 0) {
			(void)dup2(fd, STDIN_FILENO);
			(void)dup2(fd, STDERR_FILENO);
			if (fd > 2)
				close(fd);
		}
		if (pfd[1] > 2)
			close(pfd[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pfd[1]);
	while (used + 1U < out_cap) {
		ssize_t nr = read(pfd[0], out + used, out_cap - 1U - used);
		if (nr > 0) {
			used += (size_t)nr;
		} else if (nr < 0 && errno == EINTR) {
			continue;
		} else {
			break;
		}
	}
	out[used] = '\0';
	close(pfd[0]);
	{
		pid_t wr;
		do {
			wr = waitpid(pid, &st, 0);
		} while (wr < 0 && errno == EINTR);
		if (wr < 0)
			return -1;
	}
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static uint8_t pzl8_dbm_to_rcpi(int8_t dbm)
{
	int v = ((int)dbm + 110) * 2;
	if (v < 0)
		return 0U;
	if (v > 220)
		return 220U;
	return (uint8_t)v;
}

static size_t pzl8_parse_iw_station_dump(char *buf,
					 const char *ifname,
					 const uint8_t bssid[6],
					 uint8_t band,
					 struct zmesh_sta_metric_ir *out,
					 size_t max_out)
{
	char *line, *savep = NULL;
	struct zmesh_sta_metric_ir cur;
	bool have_cur = false, auth_ok = true, assoc_ok = true, have_avg = false;
	size_t count = 0U;

	memset(&cur, 0, sizeof(cur));
	for (line = strtok_r(buf, "\n", &savep); line; line = strtok_r(NULL, "\n", &savep)) {
		char *p = line;
		while (*p == ' ' || *p == '\t')
			p++;
		if (strncmp(p, "Station ", 8U) == 0) {
			if (have_cur && auth_ok && assoc_ok && count < max_out)
				out[count++] = cur;
			have_cur = false;
			auth_ok = true;
			assoc_ok = true;
			have_avg = false;
			memset(&cur, 0, sizeof(cur));
			/* iw appends " (on wlanN)" after the address. */
			if (strlen(p + 8U) < 17U)
				continue;
			p[25] = '\0';
			if (zmesh_parse_mac(p + 8U, cur.mac)) {
				memcpy(cur.bssid, bssid, 6U);
				(void)snprintf(cur.ifname, sizeof(cur.ifname), "%.15s", ifname);
				cur.band = band;
				have_cur = true;
			}
			continue;
		}
		if (!have_cur)
			continue;
		if (strncmp(p, "authorized:", 11U) == 0) {
			auth_ok = (strstr(p + 11U, "yes") != NULL);
		} else if (strncmp(p, "associated:", 11U) == 0) {
			assoc_ok = (strstr(p + 11U, "yes") != NULL);
		} else if (strncmp(p, "signal avg:", 11U) == 0) {
			int sig = atoi(p + 11U);
			if (sig < 0 && sig >= -120) {
				cur.rssi_dbm = (int8_t)sig;
				cur.rcpi = pzl8_dbm_to_rcpi(cur.rssi_dbm);
				have_avg = true;
			}
		} else if (strncmp(p, "signal:", 7U) == 0 && !have_avg) {
			int sig = atoi(p + 7U);
			if (sig < 0 && sig >= -120) {
				cur.rssi_dbm = (int8_t)sig;
				cur.rcpi = pzl8_dbm_to_rcpi(cur.rssi_dbm);
			}
		} else if (strncmp(p, "tx bitrate:", 11U) == 0) {
			long v = strtol(p + 11U, NULL, 10);
			if (v > 0L && v <= 65535L)
				cur.tx_mbps = (uint16_t)v;
		} else if (strncmp(p, "rx bitrate:", 11U) == 0) {
			long v = strtol(p + 11U, NULL, 10);
			if (v > 0L && v <= 65535L)
				cur.rx_mbps = (uint16_t)v;
		} else if (strncmp(p, "connected time:", 15U) == 0) {
			long v = strtol(p + 15U, NULL, 10);
			if (v > 0L)
				cur.online_sec = (uint32_t)v;
		}
	}
	if (have_cur && auth_ok && assoc_ok && count < max_out)
		out[count++] = cur;
	return count;
}

static zmesh_err_t pzl8_send_btm(const struct zmesh_roam_req_ir *req,
				 char *log_buf, size_t log_sz)
{
	char obj[48], payload[384], nbrs[160], sta_s[18], dst_s[18];
	char *av[6];
	bool is_soft;
	unsigned tmr;
	size_t npos = 0U;
	uint8_t ci, added = 0U;

	if (!req || !managed(req->ifname))
		return ZMESH_ERR_INVAL;
	is_soft = ((req->steer_flags & ZMESH_STEER_F_SOFT) != 0U) &&
		  ((req->steer_flags & ZMESH_STEER_F_HARD) == 0U);
	tmr = is_soft ? 0U : (unsigned)(req->disassoc_timer ? req->disassoc_timer : 100U);
	zmesh_format_mac(req->sta_mac, sta_s);
	zmesh_format_mac(req->dst_bssid, dst_s);
	(void)snprintf(obj, sizeof(obj), "hostapd.%.15s",
		       req->ifname);

	nbrs[0] = '\0';
	for (ci = 0U; ci < req->cand_count && ci < ZMESH_MAX_BTM_CANDS; ++ci) {
		if (strlen(req->cand_nr_hex[ci]) >= 26U) {
			int w = snprintf(nbrs + npos, sizeof(nbrs) - npos,
					 "%s\"%.32s\"", added ? "," : "",
					 req->cand_nr_hex[ci]);
			if (w > 0 && npos + (size_t)w < sizeof(nbrs)) {
				npos += (size_t)w;
				added++;
			}
		}
	}
	if (added == 0U && zmesh_is_verified_unicast_bssid(req->dst_bssid)) {
		char one_hex[34];
		uint8_t ch = req->dst_channel ? req->dst_channel : 36U;
		(void)zmesh_build_11k_nr_body(req->dst_bssid, (ch <= 14U) ? 0U : 1U,
					      ch, 80U, true, false, true, 0xFFU,
					      NULL, 0U, one_hex, sizeof(one_hex));
		if (one_hex[0]) {
			(void)snprintf(nbrs, sizeof(nbrs), "\"%s\"", one_hex);
			added = 1U;
		}
	}

	if (added > 0U) {
		(void)snprintf(payload, sizeof(payload),
			       "{\"addr\":\"%s\",\"neighbors\":[%s],"
			       "\"disassociation_imminent\":%s,"
			       "\"disassociation_timer\":%u,\"abridged\":true}",
			       sta_s, nbrs, is_soft ? "false" : "true", tmr);
	} else {
		(void)snprintf(payload, sizeof(payload),
			       "{\"addr\":\"%s\",\"disassociation_imminent\":%s,"
			       "\"disassociation_timer\":%u,\"abridged\":true}",
			       sta_s, is_soft ? "false" : "true", tmr);
	}
	av[0] = "ubus";
	av[1] = "call";
	av[2] = obj;
	av[3] = "bss_transition_request";
	av[4] = payload;
	av[5] = NULL;
	if (run_exec_sync(av) != 0)
		return ZMESH_ERR_IO;
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "pzl8: %s-btm %s -> %s ch=%u cands=%u",
			       is_soft ? "soft" : "hard", sta_s, dst_s,
			       (unsigned)req->dst_channel, (unsigned)added);
	return ZMESH_OK;
}

static void pzl8_flush_one_if(const char *ifn, const char *sta_s)
{
	char obj[48], payload[96], if_copy[16];
	char *av[8];

	if (!ifn || !ifn[0] || !sta_s)
		return;
	(void)snprintf(if_copy, sizeof(if_copy), "%.15s", ifn);
	(void)snprintf(obj, sizeof(obj), "hostapd.%s", if_copy);
	(void)snprintf(payload, sizeof(payload),
		       "{\"addr\":\"%s\",\"reason\":3,\"deauth\":true,\"ban_time\":0}", sta_s);
	av[0] = "ubus";
	av[1] = "call";
	av[2] = obj;
	av[3] = "del_client";
	av[4] = payload;
	av[5] = NULL;
	(void)run_exec_sync(av);

	av[0] = "bridge";
	av[1] = "fdb";
	av[2] = "del";
	av[3] = (char *)sta_s;
	av[4] = "dev";
	av[5] = if_copy;
	av[6] = "master";
	av[7] = NULL;
	(void)run_exec_sync(av);
}

static zmesh_err_t pzl8_assoc_ctrl(const uint8_t sta_mac[6], const char *ifname,
				   uint32_t ban_ms, char *log_buf, size_t log_sz)
{
	char obj[48], payload[112], addr[18];
	char *cmd[] = { "ubus", "call", obj, "del_client", payload, NULL };

	if (!sta_mac || !managed(ifname))
		return ZMESH_ERR_INVAL;
	zmesh_format_mac(sta_mac, addr);
	snprintf(obj, sizeof(obj), "hostapd.%s", ifname);
	/* ban_only prevents an explicit unban from kicking a rejoined STA. */
	snprintf(payload, sizeof(payload), "{\"addr\":\"%s\",\"ban_time\":%u,%s}",
		 addr, (unsigned)ban_ms, ban_ms ? "\"reason\":5,\"deauth\":true" : "\"ban_only\":true");
	if (run_exec_sync(cmd) != 0)
		return ZMESH_ERR_IO;
	if (log_buf && log_sz)
		snprintf(log_buf, log_sz, "pzl8: %s ban_ms=%u", addr, (unsigned)ban_ms);
	return ZMESH_OK;
}

static char g_pzl8_nr_json[2048];

static zmesh_err_t pzl8_sync_neighbors(const struct zmesh_nr_entry_ir *entries,
				       size_t count, char *log_buf, size_t log_sz)
{
	size_t rcnt = active_count, r, i, pushed_vaps = 0U;

	if (count > 0U && !entries)
		return ZMESH_ERR_INVAL;
	have_neighbors = true;
	if (!rcnt || reload_due) {
		nr_due = zmesh_mono_ms() + 2000;
		return ZMESH_OK;
	}

	for (r = 0U; r < rcnt && r < ZMESH_MAX_RADIOS; ++r) {
		const struct zmesh_radio_ir *rad = &active[r];
		char obj[48];
		size_t pos = 0U, added = 0U;
		int n;
		char *av[6];

		if (!rad->ifname[0])
			continue;
		n = snprintf(g_pzl8_nr_json, sizeof(g_pzl8_nr_json), "{\"list\":[");
		if (n <= 0)
			continue;
		pos = (size_t)n;

		for (i = 0U; i < count && i < ZMESH_MAX_NR_ENTRIES; ++i) {
			const struct zmesh_nr_entry_ir *e = &entries[i];
			char bmac[18], essid[136];

			if (!e->nr_hex26[0] || !e->ssid[0])
				continue;
			if (!zmesh_mac_is_zero(rad->bssid) &&
			    memcmp(rad->bssid, e->bssid, 6U) == 0)
				continue;
			/* FG-ZRM-31: strict exact SSID match when local VAP SSID is known */
			if (rad->ssid[0] && strcmp(rad->ssid, e->ssid) != 0)
				continue;

			zmesh_format_mac(e->bssid, bmac);
			zmesh_json_escape(essid, sizeof(essid), e->ssid);
			n = snprintf(g_pzl8_nr_json + pos, sizeof(g_pzl8_nr_json) - pos,
				     "%s[\"%s\",\"%s\",\"%s\"]",
				     (added > 0U) ? "," : "", bmac, essid, e->nr_hex26);
			if (n <= 0 || pos + (size_t)n + 4U >= sizeof(g_pzl8_nr_json))
				break;
			pos += (size_t)n;
			added++;
		}
		(void)snprintf(g_pzl8_nr_json + pos, sizeof(g_pzl8_nr_json) - pos, "]}");
		(void)snprintf(obj, sizeof(obj), "hostapd.%.15s", rad->ifname);
		av[0] = "ubus";
		av[1] = "call";
		av[2] = obj;
		av[3] = "rrm_nr_set";
		av[4] = g_pzl8_nr_json;
		av[5] = NULL;
		if (run_exec_sync(av) == 0)
			pushed_vaps++;
	}

	nr_due = (pushed_vaps < PZL8_BANDS) ? zmesh_mono_ms() + 5000 : 0;
	if (log_buf && log_sz > 0U)
		(void)snprintf(log_buf, log_sz, "pzl8: synced %zu neighbors across %zu VAPs",
			       count, pushed_vaps);
	return ZMESH_OK;
}

/* iw prints non-ASCII bytes, leading/trailing spaces and backslashes as
 * \xHH. Decode these for exact SSID matching in neighbor reports. */
static void read_ssid(const char *s, char out[33])
{
	size_t n = 0;
	while (*s && n < 32) {
		if (s[0] == '\\' && s[1] == 'x' && isxdigit((unsigned char)s[2]) &&
		    isxdigit((unsigned char)s[3])) {
			char hex[] = { s[2], s[3], 0 };
			out[n++] = (char)strtoul(hex, NULL, 16);
			s += 4;
		} else {
			out[n++] = *s++;
		}
	}
	out[n] = 0;
}

/* Only query survey data when the controller requests metrics. The driver
 * may omit counters, especially BSS RX. Do not synthesize the missing split. */
static uint8_t airtime(unsigned long long value, unsigned long long total)
{
	return (uint8_t)(255.0 * value / total);
}

static void read_survey(struct zmesh_radio_ir *r)
{
	static char buf[16384];
	char *cmd[] = { "iw", "dev", r->ifname, "survey", "dump", NULL };
	char *save = NULL;
	unsigned long long total = 0, busy = ~0ULL, tx = ~0ULL, rx = ~0ULL, bss = ~0ULL;
	int noise = 0;
	bool current = false;

	if (run_exec_capture(cmd, buf, sizeof(buf)))
		return;
	for (char *p = strtok_r(buf, "\n", &save); p; p = strtok_r(NULL, "\n", &save)) {
		p += strspn(p, " \t");
		if (!strncmp(p, "frequency:", 10)) {
			if (current)
				break;
			current = strstr(p, "[in use]") != NULL;
		}
		if (!current)
			continue;
		sscanf(p, "noise: %d", &noise);
		sscanf(p, "channel active time: %llu", &total);
		sscanf(p, "channel busy time: %llu", &busy);
		sscanf(p, "channel transmit time: %llu", &tx);
		sscanf(p, "channel receive time: %llu", &rx);
		sscanf(p, "channel BSS receive time: %llu", &bss);
	}
	if (!total)
		return;
	if (busy <= total) {
		r->have_util = true;
		r->utilization = airtime(busy, total);
	}
	if (noise < 0 && noise >= -127 && tx <= total && rx <= total && bss <= rx) {
		r->have_airtime = true;
		r->noise_rcpi = pzl8_dbm_to_rcpi(noise);
		r->tx_airtime = airtime(tx, total);
		r->rx_self = airtime(bss, total);
		r->rx_other = airtime(rx - bss, total);
	}
}

/* Report the running AP (including the ACS-selected channel), never a
 * fabricated BSSID derived from the bridge MAC or an assumed phy order. */
static bool read_ap(int band, struct zmesh_radio_ir *r)
{
	char buf[2048], *save = NULL;
	char *cmd[] = { "iw", "dev", (char *)pzl8_ifnames[band], "info", NULL };
	bool ap = false;

	if (run_exec_capture(cmd, buf, sizeof(buf)) != 0)
		return false;
	memset(r, 0, sizeof(*r));
	for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		unsigned ch, width, phy;
		line += strspn(line, " \t");
		if (!strncmp(line, "addr ", 5) && strlen(line + 5) == 17)
			zmesh_parse_mac(line + 5, r->bssid);
		else if (!strncmp(line, "ssid ", 5))
			read_ssid(line + 5, r->ssid);
		else if (!strcmp(line, "type AP"))
			ap = true;
		else if (sscanf(line, "wiphy %u", &phy) == 1)
			snprintf(r->phy_name, sizeof(r->phy_name), "phy%u", phy);
		else if (sscanf(line, "channel %u", &ch) == 1) {
			char *w = strstr(line, "width: ");
			r->channel = ch;
			r->bw_mhz = (w && sscanf(w, "width: %u", &width) == 1) ? width : 20;
		}
	}
	if (!ap || !r->channel || !zmesh_is_verified_unicast_bssid(r->bssid))
		return false;
	memcpy(r->ruid, r->bssid, sizeof(r->ruid));
	r->band = band;
	r->subband_mask = band ? ZMESH_SUBBAND_5GL | ZMESH_SUBBAND_5GH : ZMESH_SUBBAND_2G;
	r->max_nss = 2;
	r->dialect = ZMESH_DIALECT_NL80211;
	snprintf(r->ifname, sizeof(r->ifname), "%s", pzl8_ifnames[band]);
	return true;
}

static zmesh_err_t probe(struct zmesh_radio_ir *radios, size_t limit, size_t *count,
			 char *vendor, size_t vendor_sz, char *model, size_t model_sz)
{
	size_t prev = active_count;
	active_count = 0;
	for (int i = 0; i < PZL8_BANDS && active_count < limit; i++) {
		if (read_ap(i, &active[active_count])) {
			radios[active_count] = active[active_count];
			active_count++;
		}
	}
	if (have_neighbors && prev != active_count)
		nr_due = zmesh_mono_ms() + 2000;
	if (vendor && vendor_sz)
		snprintf(vendor, vendor_sz, "CMCC");
	if (model && model_sz)
		snprintf(model, model_sz, "PZ-L8");
	*count = active_count;
	return ZMESH_OK;
}

static zmesh_err_t stations(struct zmesh_sta_metric_ir *out, size_t max, size_t *count)
{
	static char buf[65536];
	*count = 0;
	for (size_t i = 0; i < active_count && *count < max; i++) {
		struct zmesh_radio_ir *r = &active[i];
		char *cmd[] = { "iw", "dev", r->ifname, "station", "dump", NULL };
		if (run_exec_capture(cmd, buf, sizeof(buf)) == 0)
			*count += pzl8_parse_iw_station_dump(buf, r->ifname, r->bssid, r->band,
							    out + *count, max - *count);
	}
	return ZMESH_OK;
}

static zmesh_err_t flush_sta(const uint8_t mac[6], const char *old_ifname,
			    char *log, size_t size)
{
	char addr[18];
	if (!managed(old_ifname) || !zmesh_is_verified_unicast_bssid(mac))
		return ZMESH_ERR_INVAL;
	zmesh_format_mac(mac, addr);
	/* The kernel notifies NSS/ECM on bridge FDB changes. Scope the
	 * deletion to the old AP port. Never flush the entire ECM table. */
	pzl8_flush_one_if(old_ifname, addr);
	if (log && size)
		snprintf(log, size, "roam cleanup %s on %s", addr, old_ifname);
	return ZMESH_OK;
}

void pzl8_status_led(bool ready)
{
	static int previous = -1;
	char *cmd[] = { "/usr/libexec/pzl8-status-led", ready ? "online" : "waiting", NULL };

	if (previous != (int)ready && run_exec_sync(cmd) == 0)
		previous = ready;
}

static bool reload_pending(void)
{
	return reload_due != 0;
}

void pzl8_resume_reload(void)
{
	/* /var/run survives procd restarts. A full boot reads UCI itself. */
	if (!access(PZL8_RELOAD_MARKER, F_OK))
		reload_due = zmesh_mono_ms() + 500;
}

bool pzl8_schedule_reload(void)
{
	int fd = open(PZL8_RELOAD_MARKER, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return false;
	close(fd);
	reload_due = zmesh_mono_ms() + 500;
	return true;
}

static zmesh_err_t bind_controller(uint8_t mac[6])
{
	return pzl8_controller(mac, true) == 1 ? ZMESH_OK : ZMESH_ERR_IO;
}

void pzl8_maintenance(struct zmesh_agent_ctx *ag, uint64_t now)
{
	if (reload_due && now >= reload_due) {
		char *cmd[] = { "wifi", "reload", NULL };
		if (run_exec_sync(cmd) != 0) {
			fprintf(stderr, "zmesh-agent: wifi reload failed, retrying\n");
			reload_due = now + 5000;
			return;
		}
		if (unlink(PZL8_RELOAD_MARKER) && errno != ENOENT)
			fprintf(stderr, "zmesh-agent: could not remove reload marker\n");
		reload_due = 0;
		if (have_neighbors)
			nr_due = zmesh_mono_ms() + 3000;
	}
	if (!reload_due && nr_due && now >= nr_due)
		pzl8_sync_neighbors(ag->rx_nr_entries, ag->rx_nr_count, NULL, 0);
}

const struct zmesh_agent_backend_ops pzl8_backend = {
	.id = "pzl8",
	.name = "CMCC PZ-L8 (ath11k)",
	.probe_radios = probe,
	.survey = read_survey,
	.collect_stas = stations,
	.configure = pzl8_configure,
	.bind_controller = bind_controller,
	.reload_pending = reload_pending,
	.send_btm = pzl8_send_btm,
	.flush_sta = flush_sta,
	.assoc_ctrl = pzl8_assoc_ctrl,
	.sync_neighbors = pzl8_sync_neighbors
};
