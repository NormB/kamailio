/*
 * vcon module: build IETF vCons (draft-ietf-vcon-vcon-core-05) for the calls
 * the script selects.  doc/vcon_admin.xml is the user documentation.
 *
 * This file is the Kamailio glue: parameters, vcon_start(), the dialog
 * callbacks, $vcon(...), RPC, counters, the "vcon writer" process and the
 * event_route[vcon:ready].  The vCon itself comes from core/ and shared/,
 * identical to the OpenSIPS vcon module and pinned by their MANIFESTs.
 *
 * Copyright (C) 2026 Norm Brandinger
 *
 * This file is part of Kamailio, a free SIP server.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../core/sr_module.h"
#include "../../core/dprint.h"
#include "../../core/mod_fix.h"
#include "../../core/pvar.h"
#include "../../core/route.h"
#include "../../core/action.h"
#include "../../core/fmsg.h"
#include "../../core/receive.h"
#include "../../core/script_cb.h"
#include "../../core/kemi.h"
#include "../../core/rpc.h"
#include "../../core/rpc_lookup.h"
#include "../../core/counters.h"
#include "../../core/pt.h"
#include "../../core/cfg/cfg_struct.h"
#include "../../core/parser/msg_parser.h"
#include "../../core/parser/parse_from.h"
#include "../../core/parser/parse_to.h"
#include "../../core/parser/parse_ppi_pai.h"
#include "../dialog/dlg_load.h"
#include "../dialog/dlg_hash.h"
#include "core/vcon_uuid.h"
#include "shared/vcon_glue.h"
#include "shared/vcon_state.h"
#include "shared/vcon_writer.h"
#include "shared/vcon_journal.h"
#include "vcon_notify.h"

MODULE_VERSION

/* ---- parameters (doc: Parameters) ------------------------------------ */

static str spool_dir_p = STR_NULL, media_dir_p = STR_NULL,
		   media_url_base_p = STR_NULL, uuid_domain_p = STR_NULL,
		   server_id_p = STR_NULL, rtpengine_output_p = str_init("mixed"),
		   notify_token_p = STR_NULL;
static str vcon_event_callback = STR_NULL;
str vcon_spool_dir, vcon_media_dir, vcon_media_url_base, vcon_server_id;
int vcon_inline_max_bytes = 5000000;
static int vcon_media_wait = 120;
int vcon_single_settle = 5;
int vcon_complete_retries = 5;
static int vcon_max_calls = 10000;
static int vcon_single_default;

/* ---- counters --------------------------------------------------------- */

static counter_handle_t cnt[VCON_ST_COUNT];

void vcon_stat_add(enum vcon_stat s, long n)
{
	if(s >= 0 && s < VCON_ST_COUNT)
		counter_add(cnt[s], (int)n);
}

static counter_val_t cnt_active(counter_handle_t h, void *p)
{
	return (counter_val_t)vcon_ctx_count(VCON_ACTIVE);
}

static counter_val_t cnt_waiting(counter_handle_t h, void *p)
{
	return (counter_val_t)vcon_ctx_count(VCON_WAITING);
}

/* clang-format off */
static counter_def_t vcon_cnt_defs[] = {
	{&cnt[VCON_ST_STARTED], "started", 0, 0, 0, "calls vcon_start() accepted"},
	{&cnt[VCON_ST_WRITTEN], "written", 0, 0, 0, "vCons written"},
	{&cnt[VCON_ST_MEDIA_OK], "media_ok", 0, 0, 0, "vCons written with their media"},
	{&cnt[VCON_ST_MEDIA_MISSING], "media_missing", 0, 0, 0,
		"vCons written without the media expected"},
	{&cnt[VCON_ST_NOTIFY_ACCEPTED], "notify_accepted", 0, 0, 0,
		"media reports accepted"},
	{&cnt[VCON_ST_NOTIFY_IGNORED], "notify_ignored", 0, 0, 0,
		"media reports answered but not usable"},
	{&cnt[VCON_ST_NOTIFY_REJECTED], "notify_rejected", 0, 0, 0,
		"media reports refused for a bad token"},
	{&cnt[VCON_ST_FIELDS_DROPPED], "fields_dropped", 0, 0, 0,
		"identity fields left out as invalid"},
	{&cnt[VCON_ST_TABLE_FULL], "table_full", 0, 0, 0,
		"vcon_start() refused: max_calls reached"},
	{0, "active", 0, cnt_active, 0, "calls in progress"},
	{0, "waiting", 0, cnt_waiting, 0, "ended calls waiting for media"},
	{0, 0, 0, 0, 0, 0}
};
/* clang-format on */

static struct dlg_binds dlgb;
static str dlg_key = str_init("vcon_uuid");

static int mod_init(void);
static int child_init(int rank);
static void mod_destroy(void);
static int w_vcon_start0(sip_msg_t *msg, char *p1, char *p2);
static int w_vcon_start1(sip_msg_t *msg, char *p1, char *p2);
static int pv_parse_vcon(pv_spec_t *sp, str *in);
static int pv_get_vcon(sip_msg_t *msg, pv_param_t *param, pv_value_t *res);
static void rpc_vcon_list(rpc_t *rpc, void *c);
static void rpc_vcon_media(rpc_t *rpc, void *c);

/* clang-format off */
static cmd_export_t cmds[] = {
	{"vcon_start", (cmd_function)w_vcon_start0, 0, 0, 0, REQUEST_ROUTE},
	{"vcon_start", (cmd_function)w_vcon_start1, 1, fixup_spve_null,
		fixup_free_spve_null, REQUEST_ROUTE},
	{"vcon_notify", (cmd_function)w_vcon_notify, 0, 0, 0, EVENT_ROUTE},
	{0, 0, 0, 0, 0, 0}
};

static param_export_t params[] = {
	{"spool_dir",        PARAM_STR, &spool_dir_p},
	{"media_dir",        PARAM_STR, &media_dir_p},
	{"media_url_base",   PARAM_STR, &media_url_base_p},
	{"inline_max_bytes", PARAM_INT, &vcon_inline_max_bytes},
	{"media_wait",       PARAM_INT, &vcon_media_wait},
	{"single_settle",    PARAM_INT, &vcon_single_settle},
	{"complete_retries", PARAM_INT, &vcon_complete_retries},
	{"rtpengine_output", PARAM_STR, &rtpengine_output_p},
	{"max_calls",        PARAM_INT, &vcon_max_calls},
	{"uuid_domain",      PARAM_STR, &uuid_domain_p},
	{"server_id",        PARAM_STR, &server_id_p},
	{"notify_token",     PARAM_STR, &notify_token_p},
	{"event_callback",   PARAM_STR, &vcon_event_callback},
	{0, 0, 0}
};

static pv_export_t mod_pvs[] = {
	{{"vcon", (sizeof("vcon") - 1)}, PVT_OTHER, pv_get_vcon, 0,
		pv_parse_vcon, 0, 0, 0},
	{{0, 0}, 0, 0, 0, 0, 0, 0, 0}
};

static const char *rpc_vcon_list_doc[2] = {
	"List the calls the vcon module is tracking", 0};
static const char *rpc_vcon_media_doc[2] = {
	"Report a finished media file: uuid file [start_time] [tag]", 0};

static rpc_export_t rpc_cmds[] = {
	{"vcon.list", rpc_vcon_list, rpc_vcon_list_doc, RET_ARRAY},
	{"vcon.media", rpc_vcon_media, rpc_vcon_media_doc, 0},
	{0, 0, 0, 0}
};

struct module_exports exports = {
	"vcon",          /* module name */
	DEFAULT_DLFLAGS, /* dlopen flags */
	cmds,            /* exported functions */
	params,          /* exported parameters */
	rpc_cmds,        /* exported rpc functions */
	mod_pvs,         /* exported pseudo-variables */
	0,               /* response handling function */
	mod_init,        /* module init function */
	child_init,      /* per-child init function */
	mod_destroy      /* destroy function */
};
/* clang-format on */

/* ---- event_route[vcon:ready] ----------------------------------------- */

static int ready_rt = -1;

/* the values $vcon(...) reads inside the event route */
static struct
{
	int active;
	str uuid, path, call_id, status;
} ev;

void vcon_raise_ready(const char *uuid, const char *path, const str *call_id,
		const char *status)
{
	str evname = str_init("vcon:ready");
	sr_kemi_eng_t *keng = NULL;
	sip_msg_t *fmsg;
	int bkroute;

	if(vcon_event_callback.len > 0) {
		keng = sr_kemi_eng_get();
		if(keng == NULL) {
			LM_ERR("event_callback set, but no KEMI engine\n");
			return;
		}
	} else if(ready_rt < 0) {
		return;
	}
	fmsg = faked_msg_next();
	if(exec_pre_script_cb(fmsg, REQUEST_CB_TYPE) <= 0)
		return;
	ev.uuid.s = (char *)uuid;
	ev.uuid.len = (int)strlen(uuid);
	ev.path.s = (char *)path;
	ev.path.len = (int)strlen(path);
	ev.call_id = *call_id;
	ev.status.s = (char *)status;
	ev.status.len = (int)strlen(status);
	ev.active = 1;
	bkroute = get_route_type();
	set_route_type(EVENT_ROUTE);
	if(keng != NULL) {
		if(sr_kemi_route(
				   keng, fmsg, EVENT_ROUTE, &vcon_event_callback, &evname)
				< 0)
			LM_ERR("error running the KEMI callback of %s\n", evname.s);
	} else {
		run_top_route(event_rt.rlist[ready_rt], fmsg, 0);
	}
	set_route_type(bkroute);
	ev.active = 0;
	exec_post_script_cb(fmsg, REQUEST_CB_TYPE);
	/* what the route left behind (avps, xavps) goes with the event */
	ksr_msg_env_reset();
}

int vcon_shutting_down(void)
{
	return ksr_shutdown_phase();
}

/* the writer registered with the cfg framework: take configuration updates */
void vcon_writer_tick(void)
{
	cfg_update();
}

/* ---- init ------------------------------------------------------------ */

static int make_dir(const char *path)
{
	if(mkdir(path, 0750) < 0 && errno != EEXIST) {
		LM_ERR("cannot create %s: %s\n", path, strerror(errno));
		return -1;
	}
	return 0;
}

static int mod_init(void)
{
	static char host[256];
	char tmp[1024];

	const char *err;

	vcon_spool_dir = spool_dir_p;
	vcon_media_dir = media_dir_p;
	vcon_media_url_base = media_url_base_p;
	/* README 9; media_url_base: core-05 2.4.1, HTTPS MUST be used */
	if((err = vcon_config_error()) != NULL) {
		LM_ERR("%s\n", err);
		return -1;
	}
	if(rtpengine_output_p.len == 5
			&& !strncmp(rtpengine_output_p.s, "mixed", 5))
		vcon_single_default = 0;
	else if(rtpengine_output_p.len == 6
			&& !strncmp(rtpengine_output_p.s, "single", 6))
		vcon_single_default = 1;
	else {
		LM_ERR("rtpengine_output must be mixed or single (got \"%.*s\")\n",
				rtpengine_output_p.len, rtpengine_output_p.s);
		return -1;
	}
	if(vcon_max_calls <= 0 || vcon_media_wait <= 0 || vcon_inline_max_bytes < 0
			|| vcon_single_settle < 0 || vcon_complete_retries < 0) {
		LM_ERR("max_calls and media_wait must be positive, the other limits "
			   "not negative\n");
		return -1;
	}
	if(uuid_domain_p.len <= 0) {
		if(gethostname(host, sizeof host - 1) < 0 || !host[0]) {
			LM_ERR("uuid_domain is not set and the host name is unknown\n");
			return -1;
		}
		uuid_domain_p.s = host;
		uuid_domain_p.len = (int)strlen(host);
	}
	vcon_server_id = server_id_p.len > 0 ? server_id_p : uuid_domain_p;

	/* the shared layer builds paths with %s */
	if(memchr(vcon_spool_dir.s, '\0', vcon_spool_dir.len)
			|| vcon_spool_dir.s[vcon_spool_dir.len] != '\0') {
		LM_ERR("spool_dir is not a plain path\n");
		return -1;
	}
	if(make_dir(vcon_spool_dir.s) < 0)
		return -1;
	snprintf(tmp, sizeof tmp, "%s/.tmp", vcon_spool_dir.s);
	if(make_dir(tmp) < 0)
		return -1;
	snprintf(tmp, sizeof tmp, "%s/.pending", vcon_spool_dir.s);
	if(make_dir(tmp) < 0)
		return -1;

	if(load_dlg_api(&dlgb) != 0) {
		LM_ERR("cannot load the dialog API\n");
		return -1;
	}
	if(counter_register_array("vcon", vcon_cnt_defs) < 0) {
		LM_ERR("cannot register the counters\n");
		return -1;
	}
	if(vcon_state_init(vcon_max_calls, &uuid_domain_p) < 0)
		return -1;
	ready_rt = route_lookup(&event_rt, "vcon:ready");
	if(ready_rt >= 0 && event_rt.rlist[ready_rt] == NULL)
		ready_rt = -1;
	if(notify_token_p.len > 0 && vcon_notify_init(&notify_token_p) < 0)
		return -1;
	if(vcon_journal_restore(&vcon_spool_dir, vcon_media_wait) < 0)
		return -1;
	register_procs(1);
	cfg_register_child(1);
	srandom((unsigned)getpid() ^ (unsigned)vcon_now_ms());
	return 0;
}

static int child_init(int rank)
{
	int pid;

	if(rank != PROC_MAIN)
		return 0;
	pid = fork_process(PROC_NOCHLDINIT, "vcon writer", 1);
	if(pid < 0)
		return -1;
	if(pid == 0) {
		if(cfg_child_init())
			return -1;
		vcon_writer_proc(0);
		exit(0);
	}
	return 0;
}

static void mod_destroy(void)
{
	/* the call table is not freed: the dialog module's own destroy can run
	 * after this one and fires DLGCB_DESTROY for every dialog left, which
	 * looks the calls up.  Shared memory goes with the process. */
}

/* ---- capture from the INVITE ---------------------------------------- */

/*
 * A display name without its surrounding quotes and quoted-pair escapes
 * (RFC 3261 25.1).  The writer escapes it again for JSON.
 */
static void unquote(const str *in, str *out, char *buf, int bufsz)
{
	int i, n = 0, len = in->len;
	const char *s = in->s;

	while(len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t'))
		len--;
	while(len > 0 && (*s == ' ' || *s == '\t')) {
		s++;
		len--;
	}
	if(len >= 2 && s[0] == '"' && s[len - 1] == '"') {
		for(i = 1; i < len - 1 && n < bufsz; i++) {
			if(s[i] == '\\' && i + 1 < len - 1)
				i++;
			buf[n++] = s[i];
		}
		out->s = buf;
		out->len = n;
	} else {
		out->s = (char *)s;
		out->len = len;
	}
}

static hdr_field_t *find_hdr(sip_msg_t *msg, const char *name, int len)
{
	hdr_field_t *h;

	for(h = msg->headers; h; h = h->next)
		if(h->name.len == len && !strncasecmp(h->name.s, name, (size_t)len))
			return h;
	return NULL;
}

static int parse_flags(const str *f, unsigned int *flags)
{
	const char *p, *end;

	*flags = vcon_single_default ? VCON_F_SINGLE : 0;
	if(!f || !f->s || !f->len)
		return 0;
	p = f->s;
	end = f->s + f->len;
	while(p < end) {
		const char *c = memchr(p, ',', (size_t)(end - p));
		int n = (int)((c ? c : end) - p);

		while(n > 0 && (*p == ' ' || *p == '\t')) {
			p++;
			n--;
		}
		while(n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t'))
			n--;
		if(n == 8 && !strncmp(p, "no-media", 8))
			*flags |= VCON_F_NO_MEDIA;
		else if(n == 6 && !strncmp(p, "inline", 6))
			*flags |= VCON_F_INLINE;
		else if(n == 3 && !strncmp(p, "pai", 3))
			*flags |= VCON_F_PAI;
		else if(n == 11 && !strncmp(p, "media=mixed", 11))
			*flags &= ~VCON_F_SINGLE;
		else if(n == 12 && !strncmp(p, "media=single", 12))
			*flags |= VCON_F_SINGLE;
		else if(n) {
			LM_ERR("unknown vcon_start flag \"%.*s\"\n", n, p);
			return -1;
		}
		p = c ? c + 1 : end;
	}
	return 0;
}

/* ---- dialog callbacks ------------------------------------------------ */

/*
 * The dialog holds only the call's UUID (an shm copy freed with the
 * dialog): the writer frees the context once the vCon is written, which can
 * be before the dialog is gone, so every use looks the context up.
 */
static void free_key(void *key)
{
	shm_free(key);
}

static void dlg_cb(struct dlg_cell *dlg, int type, struct dlg_cb_params *params)
{
	const char *key = (const char *)*params->param;
	unsigned long long now = vcon_now_ms();
	struct vcon_ctx *ctx;
	sip_msg_t *rpl;
	struct to_body *to;
	str tag;

	if(!key)
		return;
	vcon_lock();
	ctx = vcon_ctx_find(key);
	if(!ctx) {
		vcon_unlock();
		return;
	}
	switch(type) {
		case DLGCB_CONFIRMED_NA: /* the 2xx */
			tag = dlg->tag[DLG_CALLEE_LEG];
			rpl = params->rpl;
			if(!tag.len && rpl && rpl != FAKED_REPLY && rpl->to
					&& (to = get_to(rpl)) != NULL)
				tag = to->tag_value;
			vcon_call_answered(ctx, now, &tag);
			break;
		case DLGCB_FAILED:
			rpl = params->rpl;
			vcon_call_failed(ctx, now,
					rpl && rpl != FAKED_REPLY
									&& rpl->first_line.type == SIP_REPLY
							? (int)rpl->first_line.u.reply.statuscode
							: 408);
			break;
		case DLGCB_TERMINATED:
		case DLGCB_EXPIRED:
			vcon_call_ended(ctx, now, vcon_media_wait);
			break;
		case DLGCB_DESTROY:
			/* the last word: a dialog that never had a transaction (a
			 * stateless reply, a dropped INVITE) or an early dialog
			 * cleaned up ends here, never left in the table */
			vcon_call_gone(ctx, now, vcon_media_wait);
			break;
	}
	vcon_unlock();
}

/* ---- vcon_start() --------------------------------------------------- */

static int ki_vcon_start_flags(sip_msg_t *msg, str *flags_s)
{
	static char caller_nbuf[256], callee_nbuf[256];
	struct dlg_cell *dlg;
	struct vcon_ctx *ctx;
	struct to_body *from, *to, *pai = NULL;
	hdr_field_t *sid;
	unsigned int flags;
	str caller_name = STR_NULL, callee_name = STR_NULL, empty = STR_NULL;
	str val, keyv;
	const str *v[7];
	char *key;
	int rc = -1;

	if(msg->first_line.type != SIP_REQUEST
			|| msg->first_line.u.request.method_value != METHOD_INVITE) {
		LM_ERR("vcon_start() works on an initial INVITE only\n");
		return -1;
	}
	if(parse_headers(msg, HDR_EOH_F, 0) < 0 || parse_from_header(msg) < 0
			|| !msg->to || !msg->callid || !(to = get_to(msg))) {
		LM_ERR("cannot parse the INVITE\n");
		return -1;
	}
	if(to->tag_value.len) {
		LM_ERR("vcon_start() works on an initial INVITE only (To has a "
			   "tag)\n");
		return -1;
	}
	if(parse_flags(flags_s, &flags) < 0)
		return -1;

	dlg = dlgb.get_dlg(msg);
	if(!dlg) {
		LM_ERR("no dialog for this INVITE: call dlg_manage() before "
			   "vcon_start()\n");
		return -1;
	}
	if(dlgb.get_dlg_vardup(dlg, &dlg_key, &val) == 0) {
		pkg_free(val.s);
		rc = -2;
		goto done;
	}

	ctx = vcon_ctx_new();
	if(!ctx) {
		vcon_stat_add(VCON_ST_TABLE_FULL, 1);
		LM_WARN("max_calls (%d) reached, no vCon for this call\n",
				vcon_max_calls);
		rc = -3;
		goto done;
	}
	ctx->flags = flags;
	ctx->invite_ms = vcon_now_ms();

	from = get_from(msg);
	if((flags & VCON_F_PAI) && parse_pai_header(msg) == 0 && msg->pai
			&& get_pai(msg))
		pai = get_pai(msg)->id;
	unquote(pai ? &pai->display : &from->display, &caller_name, caller_nbuf,
			sizeof caller_nbuf);
	unquote(&to->display, &callee_name, callee_nbuf, sizeof callee_nbuf);
	sid = find_hdr(msg, "Session-ID", 10);

	v[0] = pai ? &pai->uri : &from->uri;
	v[1] = &caller_name;
	v[2] = &to->uri;
	v[3] = &callee_name;
	v[4] = sid ? &sid->body : &empty;
	v[5] = &msg->callid->body;
	v[6] = &from->tag_value;
	key = shm_malloc(VCON_UUID_LEN + 1);
	if(key)
		memcpy(key, ctx->uuid, VCON_UUID_LEN + 1);
	keyv.s = ctx->uuid;
	keyv.len = VCON_UUID_LEN;
	if(!key || vcon_ctx_set_strings(ctx, v) < 0
			|| dlgb.register_dlgcb(dlg,
					   DLGCB_CONFIRMED_NA | DLGCB_FAILED | DLGCB_TERMINATED
							   | DLGCB_EXPIRED | DLGCB_DESTROY,
					   dlg_cb, key, free_key)
					   != 0) {
		LM_ERR("cannot track the call\n");
		if(key)
			shm_free(key);
		vcon_lock();
		vcon_ctx_free(ctx);
		vcon_unlock();
		goto done;
	}
	/* key now belongs to the dialog (freed with it); the callback finds no
	 * call if the context is freed below */
	if(dlgb.set_dlg_var(dlg, &dlg_key, &keyv) < 0) {
		LM_ERR("cannot track the call\n");
		vcon_lock();
		vcon_ctx_free(ctx);
		vcon_unlock();
		goto done;
	}
	vcon_stat_add(VCON_ST_STARTED, 1);
	rc = 1;
done:
	dlgb.release_dlg(dlg);
	return rc;
}

static int ki_vcon_start(sip_msg_t *msg)
{
	return ki_vcon_start_flags(msg, NULL);
}

static int w_vcon_start0(sip_msg_t *msg, char *p1, char *p2)
{
	return ki_vcon_start(msg);
}

static int w_vcon_start1(sip_msg_t *msg, char *p1, char *p2)
{
	str flags;

	if(fixup_get_svalue(msg, (gparam_t *)p1, &flags) < 0) {
		LM_ERR("cannot get the flags\n");
		return -1;
	}
	return ki_vcon_start_flags(msg, &flags);
}

/* ---- $vcon(name) ----------------------------------------------------- */

enum
{
	PV_UUID = 1,
	PV_RTPENGINE,
	PV_STATE,
	PV_PATH,
	PV_CALL_ID,
	PV_MEDIA_STATUS
};

static int pv_parse_vcon(pv_spec_t *sp, str *in)
{
	int id = 0;

	if(!in || !in->s || in->len <= 0)
		return -1;
	if(in->len == 4 && !strncmp(in->s, "uuid", 4))
		id = PV_UUID;
	else if(in->len == 9 && !strncmp(in->s, "rtpengine", 9))
		id = PV_RTPENGINE;
	else if(in->len == 5 && !strncmp(in->s, "state", 5))
		id = PV_STATE;
	else if(in->len == 4 && !strncmp(in->s, "path", 4))
		id = PV_PATH;
	else if(in->len == 7 && !strncmp(in->s, "call_id", 7))
		id = PV_CALL_ID;
	else if(in->len == 12 && !strncmp(in->s, "media_status", 12))
		id = PV_MEDIA_STATUS;
	else {
		LM_ERR("unknown $vcon(%.*s)\n", in->len, in->s);
		return -1;
	}
	sp->pvp.pvn.type = PV_NAME_INTSTR;
	sp->pvp.pvn.u.isname.type = 0;
	sp->pvp.pvn.u.isname.name.n = id;
	return 0;
}

static int pv_get_vcon(sip_msg_t *msg, pv_param_t *param, pv_value_t *res)
{
	static char out[160];
	static const char *states[] = {"active", "waiting_media", "ready", "writing"};
	struct dlg_cell *dlg;
	struct vcon_ctx *ctx;
	str key, s;
	int id = param->pvn.u.isname.name.n;

	/* inside event_route[vcon:ready] */
	if(ev.active) {
		switch(id) {
			case PV_UUID:
				return pv_get_strval(msg, param, res, &ev.uuid);
			case PV_PATH:
				return pv_get_strval(msg, param, res, &ev.path);
			case PV_CALL_ID:
				return pv_get_strval(msg, param, res, &ev.call_id);
			case PV_MEDIA_STATUS:
				return pv_get_strval(msg, param, res, &ev.status);
			default:
				return pv_get_null(msg, param, res);
		}
	}
	if(id == PV_PATH || id == PV_CALL_ID || id == PV_MEDIA_STATUS)
		return pv_get_null(msg, param, res);
	if(!msg || msg == FAKED_REPLY || !(dlg = dlgb.get_dlg(msg)))
		return pv_get_null(msg, param, res);
	if(dlgb.get_dlg_vardup(dlg, &dlg_key, &key) != 0
			|| key.len != VCON_UUID_LEN) {
		if(key.s)
			pkg_free(key.s);
		dlgb.release_dlg(dlg);
		return pv_get_null(msg, param, res);
	}
	dlgb.release_dlg(dlg);
	s.s = out;
	switch(id) {
		case PV_UUID:
			s.len = snprintf(out, sizeof out, "%s", key.s);
			break;
		case PV_RTPENGINE:
			s.len = snprintf(out, sizeof out,
					"record-call=yes metadata=vcon:%s recording-pattern=%s-%%t",
					key.s, key.s);
			break;
		default: /* PV_STATE: the writer releases a call once it is done */
			vcon_lock();
			ctx = vcon_ctx_find(key.s);
			s.len = snprintf(out, sizeof out, "%s",
					ctx ? states[ctx->state] : "done");
			vcon_unlock();
			break;
	}
	pkg_free(key.s);
	return pv_get_strval(msg, param, res, &s);
}

/* ---- RPC -------------------------------------------------------------- */

struct rpc_list_arg
{
	rpc_t *rpc;
	void *c;
};

static int rpc_list_one(struct vcon_ctx *ctx, void *arg)
{
	static const char *states[] = {"active", "waiting_media", "ready", "writing"};
	struct rpc_list_arg *a = arg;
	void *h;

	if(a->rpc->add(a->c, "{", &h) < 0)
		return 1;
	a->rpc->struct_add(h, "sSsSd", "uuid", ctx->uuid, "call_id", &ctx->call_id,
			"state", states[ctx->state], "from_tag", &ctx->from_tag, "files",
			ctx->nfiles);
	return 0;
}

static void rpc_vcon_list(rpc_t *rpc, void *c)
{
	struct rpc_list_arg a = {rpc, c};

	vcon_lock();
	vcon_ctx_foreach(rpc_list_one, &a);
	vcon_unlock();
}

static void rpc_vcon_media(rpc_t *rpc, void *c)
{
	str uuid = STR_NULL, file = STR_NULL, start = STR_NULL, tag = STR_NULL;

	if(rpc->scan(c, "SS", &uuid, &file) < 2) {
		rpc->fault(c, 400, "uuid and file are required");
		return;
	}
	if(rpc->scan(c, "*S", &start) < 1)
		start.len = 0;
	if(rpc->scan(c, "*S", &tag) < 1)
		tag.len = 0;
	if(vcon_notify_rpc(&uuid, &file, &start, &tag) < 0) {
		rpc->fault(c, 400,
				"Not accepted: unknown call, written call, or bad file name");
		return;
	}
	rpc->rpl_printf(c, "accepted");
}

/* ---- KEMI ------------------------------------------------------------ */

/* clang-format off */
static sr_kemi_t vcon_kemi_exports[] = {
	{ str_init("vcon"), str_init("vcon_start"),
		SR_KEMIP_INT, ki_vcon_start,
		{ SR_KEMIP_NONE, SR_KEMIP_NONE, SR_KEMIP_NONE,
			SR_KEMIP_NONE, SR_KEMIP_NONE, SR_KEMIP_NONE }
	},
	{ str_init("vcon"), str_init("vcon_start_flags"),
		SR_KEMIP_INT, ki_vcon_start_flags,
		{ SR_KEMIP_STR, SR_KEMIP_NONE, SR_KEMIP_NONE,
			SR_KEMIP_NONE, SR_KEMIP_NONE, SR_KEMIP_NONE }
	},
	{ str_init("vcon"), str_init("vcon_notify"),
		SR_KEMIP_INT, ki_vcon_notify,
		{ SR_KEMIP_NONE, SR_KEMIP_NONE, SR_KEMIP_NONE,
			SR_KEMIP_NONE, SR_KEMIP_NONE, SR_KEMIP_NONE }
	},
	{ {0, 0}, {0, 0}, 0, NULL, { 0, 0, 0, 0, 0, 0 } }
};
/* clang-format on */

int mod_register(char *path, int *dlflags, void *p1, void *p2)
{
	sr_kemi_modules_add(vcon_kemi_exports);
	return 0;
}
