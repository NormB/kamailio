/*
 * vcon module: media completion for Kamailio.
 *
 * vcon_notify() answers rtpengine-recording's notify-uri from
 * event_route[xhttp:request]; the vcon.media RPC serves any other recorder.
 * Both end in vcon_media_report() (shared/vcon_report.c), which only
 * records the file against the call.
 *
 * Copyright (C) 2026 Norm Brandinger
 *
 * This file is part of Kamailio, a free SIP server.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include <strings.h>

#include "../../core/dprint.h"
#include "../../core/parser/msg_parser.h"
#include "../../core/parser/parse_uri.h"
#include "../xhttp/api.h"
#include "core/vcon_name.h"
#include "core/vcon_uuid.h"
#include "shared/vcon_glue.h"
#include "shared/vcon_report.h"
#include "vcon_notify.h"

#define VCON_HDR_MAX 1024

static str notify_token;
static xhttp_api_t xhttp;
static int xhttp_ready;

int vcon_notify_init(const str *token)
{
	if(xhttp_load_api(&xhttp) < 0) {
		LM_ERR("notify_token needs the xhttp module (load xhttp.so before "
			   "vcon)\n");
		return -1;
	}
	notify_token = *token;
	xhttp_ready = 1;
	return 0;
}

static int hexval(char c)
{
	if(c >= '0' && c <= '9')
		return c - '0';
	if(c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if(c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/*
 * The decoded value of query argument name in the request URI, NUL
 * terminated in out.  Returns its length, or -1 when absent, too long,
 * or not cleanly percent-encoded (an encoded NUL is refused).
 */
static int query_arg(const str *uri, const char *name, char *out, int cap)
{
	const char *p, *end = uri->s + uri->len, *q;
	int nl = (int)strlen(name), n = 0, h1, h2;

	q = memchr(uri->s, '?', uri->len);
	if(!q)
		return -1;
	for(p = q + 1; p < end;) {
		const char *amp = memchr(p, '&', (size_t)(end - p));
		const char *e = amp ? amp : end;

		if(e - p > nl && !memcmp(p, name, nl) && p[nl] == '=') {
			for(p += nl + 1; p < e; p++) {
				char c = *p;
				if(c == '%') {
					if(e - p < 3 || (h1 = hexval(p[1])) < 0
							|| (h2 = hexval(p[2])) < 0)
						return -1;
					c = (char)(h1 * 16 + h2);
					if(!c)
						return -1;
					p += 2;
				}
				if(n >= cap - 1)
					return -1;
				out[n++] = c;
			}
			out[n] = '\0';
			return n;
		}
		p = amp ? amp + 1 : end;
	}
	return -1;
}

/* The trimmed value of header name, NUL terminated in out; -1 if absent. */
static int header_val(sip_msg_t *msg, const char *name, char *out, int cap)
{
	hdr_field_t *h;
	int nl = (int)strlen(name);
	str v;

	for(h = msg->headers; h; h = h->next) {
		if(h->name.len != nl || strncasecmp(h->name.s, name, nl))
			continue;
		v = h->body;
		while(v.len > 0 && (v.s[0] == ' ' || v.s[0] == '\t')) {
			v.s++;
			v.len--;
		}
		while(v.len > 0
				&& (v.s[v.len - 1] == ' ' || v.s[v.len - 1] == '\t'
						|| v.s[v.len - 1] == '\r' || v.s[v.len - 1] == '\n'))
			v.len--;
		if(v.len >= cap || memchr(v.s, '\0', v.len))
			return -1;
		memcpy(out, v.s, v.len);
		out[v.len] = '\0';
		return v.len;
	}
	return -1;
}

static int reply(sip_msg_t *msg, int code, char *text)
{
	str reason, ctype = str_init("text/plain"), body;

	reason.s = code == 200 ? "OK" : "Forbidden";
	reason.len = (int)strlen(reason.s);
	body.s = text;
	body.len = (int)strlen(text);
	return xhttp.reply(msg, code, &reason, &ctype, &body) < 0 ? -1 : 1;
}

int ki_vcon_notify(sip_msg_t *msg)
{
	static char tok[512], meta[VCON_HDR_MAX], name[VCON_HDR_MAX],
			start[64], tag[VCON_HDR_MAX];
	char uuid[VCON_UUID_STRLEN + 1];
	int tl;

	if(!xhttp_ready) {
		LM_ERR("vcon_notify() needs the notify_token parameter\n");
		return -1;
	}
	if(msg->first_line.type != SIP_REQUEST) {
		LM_ERR("vcon_notify() runs in event_route[xhttp:request]\n");
		return -1;
	}
	if(parse_headers(msg, HDR_EOH_F, 0) < 0)
		return reply(msg, 200, "ignored\n");
	tl = query_arg(&msg->first_line.u.request.uri, "token", tok, sizeof tok);
	if(tl < 0 || !vcon_token_ok(&notify_token, tok)) {
		vcon_stat_add(VCON_ST_NOTIFY_REJECTED, 1);
		return reply(msg, 403, "forbidden\n");
	}
	/* anything unusable is answered 200: rtpengine retries every other
	 * code, and a malformed notice can never succeed */
	if(header_val(msg, "X-Recording-Call-Metadata", meta, sizeof meta) < 0
			|| header_val(msg, "X-Recording-File-Name", name, sizeof name) < 0
			|| vcon_meta_uuid(meta, strlen(meta), uuid) < 0) {
		vcon_stat_add(VCON_ST_NOTIFY_IGNORED, 1);
		return reply(msg, 200, "ignored\n");
	}
	if(header_val(msg, "X-Recording-Stream-Start-Time", start, sizeof start)
			< 0)
		start[0] = '\0';
	if(header_val(msg, "X-Recording-Tag", tag, sizeof tag) < 0)
		tag[0] = '\0';
	if(vcon_media_report(uuid, name, strlen(name), vcon_parse_epoch(start),
			   tag, strlen(tag))
			!= VCON_REPORT_ACCEPTED)
		return reply(msg, 200, "ignored\n");
	return reply(msg, 200, "accepted\n");
}

int w_vcon_notify(sip_msg_t *msg, char *p1, char *p2)
{
	return ki_vcon_notify(msg);
}

int vcon_notify_rpc(const str *uuid, const str *file, const str *start,
		const str *tag)
{
	char u[VCON_UUID_STRLEN + 1], st[32];

	if(uuid->len != VCON_UUID_STRLEN)
		return -1;
	memcpy(u, uuid->s, VCON_UUID_STRLEN);
	u[VCON_UUID_STRLEN] = '\0';
	st[0] = '\0';
	if(start->len > 0 && start->len < (int)sizeof st) {
		memcpy(st, start->s, start->len);
		st[start->len] = '\0';
	}
	return vcon_media_report(u, file->s, (size_t)file->len,
				   vcon_parse_epoch(st), tag->s,
				   tag->len > 0 ? (size_t)tag->len : 0)
						   == VCON_REPORT_ACCEPTED
				   ? 0
				   : -1;
}
