/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef GB_IR_NETLINK_H
#define GB_IR_NETLINK_H

#include <mgba-util/common.h>

CXX_GUARD_START

#include <mgba/core/timing.h>
#include <mgba/gb/interface.h>

#include "libretro.h"
#include "gb_link_ports.h"

/* The Game Boy Color's infrared port as "gbc-ir" (libretro-common/link/
 * PROTOCOLS.md), on its own port beside the cable. LEVEL carries each LED
 * edge; every edge of a burst is stamped the same distance after it happened
 * and applied at its landing tick. The receiver reads lit while any peer's
 * LED is. Receiver warm-up and fade, and HuC1/HuC3 ports, are not emulated. */

/* Room for a peer toggling its LED as fast as possible for an idle horizon. */
enum { GBIR_EDGE_MAX = 1024 };

struct GBIRNetlinkEdge {
	uint64_t tick;
	uint8_t from;
	uint8_t on;
};

struct GBIRNetlink {
	struct GBInfraredDriver d;
	struct GBLinkPort port;

	const struct retro_link_interface* link;
	unsigned portNumber;

	int selfId;
	unsigned peers;

	/* The highest promise published and the last stamp. */
	uint64_t promise;
	uint64_t lastStamp;

	/* RP as last written, the LED out of it, and the LED as the peers last
	 * heard it. */
	uint8_t rp;
	bool led;
	bool told;

	/* How far after it happened an edge is stamped, fixed for a burst. */
	uint64_t delay;
	uint64_t lastEdge;
	bool edgeSeen;

	/* Which peers' LEDs are lit, one bit a peer. */
	uint32_t lit;

	/* Peers' edges, in landing order, not yet landed. */
	struct GBIRNetlinkEdge edges[GBIR_EDGE_MAX];
	unsigned edgeHead;
	unsigned edgeCount;
	bool overflowed;
};

void GBIRNetlinkCreate(struct GBIRNetlink*, const struct retro_link_interface* link, unsigned port);
void GBIRNetlinkDestroy(struct GBIRNetlink*);
bool GBIRNetlinkAttached(const struct GBIRNetlink*);

/* The port's record in a state, at a frame edge: fixed size. */
size_t GBIRNetlinkStateSize(void);
void GBIRNetlinkSave(struct GBIRNetlink*, uint8_t* out);
void GBIRNetlinkLoad(struct GBIRNetlink*, const uint8_t* in);
/* A state with no record of the port was loaded: forget the peers. */
void GBIRNetlinkForget(struct GBIRNetlink*);

CXX_GUARD_END

#endif
