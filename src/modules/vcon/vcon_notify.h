/*
 * vcon module: media completion for Kamailio.  See vcon_notify.c.
 *
 * Copyright (C) 2026 Norm Brandinger
 *
 * This file is part of Kamailio, a free SIP server.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef VCON_NOTIFY_H
#define VCON_NOTIFY_H

#include "../../core/str.h"
#include "../../core/parser/msg_parser.h"

/* Bind the xhttp API (mod_init, when notify_token is set). */
int vcon_notify_init(const str *token);

/* vcon_notify(): answer one notice from event_route[xhttp:request]. */
int ki_vcon_notify(sip_msg_t *msg);
int w_vcon_notify(sip_msg_t *msg, char *p1, char *p2);

/* vcon.media RPC: 0 accepted, -1 not. */
int vcon_notify_rpc(const str *uuid, const str *file, const str *start,
		const str *tag);

#endif
