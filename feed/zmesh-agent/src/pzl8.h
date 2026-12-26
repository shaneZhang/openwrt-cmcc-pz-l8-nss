/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef PZL8_H
#define PZL8_H
#include "zmesh_agent.h"

#define PZL8_BANDS 2
extern const struct zmesh_agent_backend_ops pzl8_backend;
extern const char *const pzl8_ifnames[PZL8_BANDS];

/* Use absolute paths to avoid picking up unrelated pending LuCI edits. */
#ifndef PZL8_CONFIG_DIR
#define PZL8_CONFIG_DIR "/etc/config"
#endif
int pzl8_controller(uint8_t mac[6], bool save);
void pzl8_restore_ft(struct zmesh_agent_ctx *ag);
zmesh_err_t pzl8_configure(const struct zmesh_intent_ir *profiles, size_t count,
			   bool commit, char *log, size_t size);
#ifndef PZL8_RELOAD_MARKER
#define PZL8_RELOAD_MARKER "/var/run/pzl8-wifi.pending"
#endif
bool pzl8_schedule_reload(void);
void pzl8_resume_reload(void);
void pzl8_status_led(bool ready);
void pzl8_maintenance(struct zmesh_agent_ctx *ag, uint64_t now);
#endif
