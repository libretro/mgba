/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef GB_SIO_NETLINK_H
#define GB_SIO_NETLINK_H

#include <mgba-util/common.h>

CXX_GUARD_START

#include <mgba/core/timing.h>
#include <mgba/internal/gb/sio.h>

#include "libretro.h"
#include "gb_link_ports.h"

/* The Game Boy link cable as "gb-sio" (libretro-common/link/PROTOCOLS.md).
 * STATE carries the serial register and whether it is armed; CLOCK carries a
 * transfer the internal-clock side drives. Both are stamped at the sender's
 * promise and applied at their landing ticks. Pairs only. */

enum { GBNL_PENDING_MAX = 16 };

struct GBSIONetlinkMessage {
	uint64_t tick;
	uint8_t type;
	uint8_t sb;
	uint8_t flags;
};

struct GBSIONetlink {
	struct GBSIODriver d;
	struct GBLinkPort port;

	const struct retro_link_interface* link;
	unsigned portNumber;

	int selfId;
	unsigned peers;

	/* Highest promise published, and the last stamp. */
	uint64_t promise;
	uint64_t lastStamp;

	/* Short while the cable is in use or ran at the fast rate. */
	uint64_t horizon;
	bool fastSeen;
	uint64_t lastClock;
	bool clockSeen;

	/* The peer's serial register, as of its last STATE that has landed. */
	uint8_t peerSb;
	bool peerArmed;

	/* What this machine last told the bus. */
	uint8_t lastSb;
	uint8_t lastFlags;
	bool published;

	/* A transfer this machine is in the middle of. */
	uint64_t busyUntil;
	bool busy;

	/* A CLOCK that has landed, waiting for this machine to be armed. */
	bool clockReady;
	uint64_t clockAt;
	uint8_t clockSb;
	bool clockFast;

	/* Taken off the bus, in landing order, not yet landed. */
	struct GBSIONetlinkMessage pending[GBNL_PENDING_MAX];
	unsigned pendingCount;
};

void GBSIONetlinkCreate(struct GBSIONetlink*, const struct retro_link_interface* link, unsigned port);
void GBSIONetlinkDestroy(struct GBSIONetlink*);
bool GBSIONetlinkAttached(const struct GBSIONetlink*);

/* The port's state at a frame edge, including the transfer in progress. */
size_t GBSIONetlinkStateSize(void);
void GBSIONetlinkSave(struct GBSIONetlink*, uint8_t* out);
void GBSIONetlinkLoad(struct GBSIONetlink*, const uint8_t* in);
/* A state with no record of the port was loaded: forget the other end. */
void GBSIONetlinkForget(struct GBSIONetlink*);

CXX_GUARD_END

#endif
