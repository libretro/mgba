/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "gb_sio_netlink.h"

#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>

/* mGBA's Game Boy timing rate in either speed. */
#define GBNL_CLOCK_RATE 8388608ull

/* Promise horizon: a quarter of a fast transfer while the cable is in use, a
 * quarter of a normal one while idle. Same values as gambatte. */
#define GBNL_HORIZON_IN_USE 64ull
#define GBNL_HORIZON_IDLE 2048ull

/* The cable counts as in use for 1/8 s after its last clock. */
#define GBNL_IN_USE_HOLD 1048576ull

enum {
	GBNL_STATE = 1,
	GBNL_CLOCK
};

enum {
	GBNL_FLAG_ARMED = 1,
	GBNL_FLAG_FAST = 2
};

#define GBNL_MSG_SIZE 8

/* GBSIONetlinkSave's fields, then the full-length queue. */
#define GBNL_ENTRY_SIZE (8 + 3)
#define GBNL_HEAD_SIZE (4 + 4 + 8 + 8 + 1 + 8 + 1 + 1 + 1 + 1 + 1 + 1 + 8 + 1 + 1 + 8 + 1 + 1 + \
                        1 + 1 + 4 + 1 + 4 + 1)
#define GBNL_STATE_SIZE (GBNL_HEAD_SIZE + GBNL_PENDING_MAX * GBNL_ENTRY_SIZE)

static bool GBSIONetlinkInit(struct GBSIODriver* driver);
static void GBSIONetlinkDeinit(struct GBSIODriver* driver);
static void GBSIONetlinkWriteSB(struct GBSIODriver* driver, uint8_t value);
static uint8_t GBSIONetlinkWriteSC(struct GBSIODriver* driver, uint8_t value);

static void _ask(struct GBLinkPort* port, uint64_t now, uint64_t frameEnd, uint64_t* safe, uint64_t* request);
static void _answered(struct GBLinkPort* port, uint32_t wakeFlags);
static void _due(struct GBLinkPort* port, uint64_t now);
static uint64_t _dueAt(const struct GBLinkPort* port);

static struct GB* _gb(struct GBSIONetlink* nl) {
	return nl->d.p->p;
}

static uint64_t _now(struct GBSIONetlink* nl) {
	return GBLinkPortsNow(nl->port.ports);
}

/* Transfer length in ticks, as GBSIOWriteSC books it. */
static uint64_t _transferTicks(struct GBSIONetlink* nl, bool fast) {
	int period = GBSIOCyclesPerTransfer[fast ? 1 : 0];
	return (uint64_t) period * (2 - _gb(nl)->doubleSpeed) * 8;
}

static bool _inUse(struct GBSIONetlink* nl, uint64_t now) {
	return nl->clockSeen && now - nl->lastClock < GBNL_IN_USE_HOLD;
}

static void _clocked(struct GBSIONetlink* nl, uint64_t tick) {
	nl->lastClock = tick;
	nl->clockSeen = true;
	nl->horizon = GBNL_HORIZON_IN_USE;
}

/* Stamped at `tick`, or later if the promise or earlier stamps require it.
 * Only inside a frame. */
static void _wire(struct GBSIONetlink* nl, uint64_t tick, uint8_t type, uint8_t sb, uint8_t flags) {
	uint8_t msg[GBNL_MSG_SIZE];

	if (tick < nl->promise) {
		tick = nl->promise;
	}
	if (tick < nl->lastStamp) {
		tick = nl->lastStamp;
	}
	nl->lastStamp = tick;

	memset(msg, 0, sizeof(msg));
	msg[0] = type;
	msg[1] = (uint8_t) nl->selfId;
	msg[2] = sb;
	msg[3] = flags;
	nl->link->send_msg(nl->port.handle, tick, RETRO_LINK_BROADCAST, msg, sizeof(msg));
}

/* Publish the serial register if it changed. A machine mid-transfer is not
 * armed. The registers are passed in because GBIOWrite calls the driver
 * before storing the value. */
static void _publish(struct GBSIONetlink* nl, uint8_t sb, uint8_t sc) {
	uint8_t flags = 0;
	uint8_t out;

	if (!nl->port.handle || nl->peers < 2 || !GBLinkPortsInFrame(nl->port.ports)) {
		nl->published = false;
		return;
	}

	if (GBRegisterSCIsEnable(sc) && !nl->busy) {
		flags |= GBNL_FLAG_ARMED;
	}
	out = (flags & GBNL_FLAG_ARMED) ? sb : 0xFF;

	if (nl->published && out == nl->lastSb && flags == nl->lastFlags) {
		return;
	}
	nl->lastSb = out;
	nl->lastFlags = flags;
	nl->published = true;
	_wire(nl, _now(nl) + nl->horizon, GBNL_STATE, out, flags);
}

static void _publishRegisters(struct GBSIONetlink* nl) {
	struct GB* gb = _gb(nl);
	_publish(nl, gb->memory.io[GB_REG_SB], gb->memory.io[GB_REG_SC]);
}

static void _apply(struct GBSIONetlink* nl, const struct GBSIONetlinkMessage* msg) {
	switch (msg->type) {
	case GBNL_STATE:
		nl->peerSb = msg->sb;
		nl->peerArmed = (msg->flags & GBNL_FLAG_ARMED) != 0;
		break;
	case GBNL_CLOCK:
		_clocked(nl, msg->tick);
		nl->clockReady = true;
		nl->clockAt = msg->tick;
		nl->clockSb = msg->sb;
		nl->clockFast = (msg->flags & GBNL_FLAG_FAST) != 0;
		break;
	default:
		break;
	}
}

/* Take part in a transfer the peer is clocking. */
static bool _acceptClock(struct GBSIONetlink* nl, uint64_t now) {
	struct GBSIO* sio = nl->d.p;
	struct GB* gb = _gb(nl);
	uint8_t sc = gb->memory.io[GB_REG_SC];
	int period;

	if (!nl->clockReady || now < nl->clockAt) {
		return false;
	}
	/* Not armed when the peer clocked: this machine missed that transfer. */
	if (now > nl->clockAt + _transferTicks(nl, nl->clockFast)) {
		nl->clockReady = false;
		return false;
	}
	if (!GBRegisterSCIsEnable(sc) || GBRegisterSCIsShiftClock(sc) || sio->remainingBits) {
		return false;
	}

	sio->pendingSB = nl->clockSb;
	sio->remainingBits = 8;
	period = GBSIOCyclesPerTransfer[nl->clockFast ? 1 : 0];
	sio->period = period;
	mTimingDeschedule(&gb->timing, &sio->event);
	mTimingSchedule(&gb->timing, &sio->event, period * (2 - gb->doubleSpeed));

	nl->clockReady = false;
	nl->fastSeen = nl->clockFast;
	nl->busy = true;
	nl->busyUntil = now + _transferTicks(nl, nl->clockFast);
	nl->published = false;
	_publish(nl, 0xFF, 0);
	return true;
}

static void _membership(struct GBSIONetlink* nl) {
	unsigned was = nl->peers;
	int wasId = nl->selfId;
	unsigned count = 0;
	int id = nl->link->peers(nl->port.handle, &count);

	if (id < 0) {
		nl->selfId = 0;
		nl->peers = 0;
	} else if (count > MAX_GBS) {
		/* The bus will join five machines; a Game Boy link cable joins two. */
		mLOG(GB_SIO, WARN, "netlink: %u machines on one wire; a Game Boy link cable carries %i", count, MAX_GBS);
		nl->selfId = 0;
		nl->peers = 0;
	} else {
		nl->selfId = id;
		nl->peers = count;
	}
	if (nl->peers != was || nl->selfId != wasId) {
		mLOG(GB_SIO, DEBUG, "netlink: %u machine(s) on the wire, this one is %i", nl->peers, nl->selfId);
	}
}

/* Forget the peer and publish everything again. */
static void _forgetPeer(struct GBSIONetlink* nl) {
	nl->peerSb = 0xFF;
	nl->peerArmed = false;
	nl->published = false;
	nl->clockReady = false;
	nl->pendingCount = 0;
}

void GBSIONetlinkCreate(struct GBSIONetlink* nl, const struct retro_link_interface* link, unsigned port) {
	memset(nl, 0, sizeof(*nl));
	nl->d.init = GBSIONetlinkInit;
	nl->d.deinit = GBSIONetlinkDeinit;
	nl->d.writeSB = GBSIONetlinkWriteSB;
	nl->d.writeSC = GBSIONetlinkWriteSC;

	nl->port.context = nl;
	nl->port.ask = _ask;
	nl->port.answered = _answered;
	nl->port.due = _due;
	nl->port.dueAt = _dueAt;
	nl->port.grant = RETRO_LINK_UNBOUNDED;

	nl->link = link;
	nl->portNumber = port;
	nl->horizon = GBNL_HORIZON_IDLE;
	nl->peerSb = 0xFF;
}

void GBSIONetlinkDestroy(struct GBSIONetlink* nl) {
	if (nl->port.handle && nl->link) {
		nl->link->detach(nl->port.handle);
	}
	nl->port.handle = NULL;
	nl->port.grant = RETRO_LINK_UNBOUNDED;
	nl->peers = 0;
	nl->selfId = 0;
}

bool GBSIONetlinkAttached(const struct GBSIONetlink* nl) {
	return nl->port.handle != NULL;
}

/* Called on install and on every reset. The link keeps its ticks, promise,
 * received messages and peer state; only this machine's side restarts. */
static bool GBSIONetlinkInit(struct GBSIODriver* driver) {
	struct GBSIONetlink* nl = (struct GBSIONetlink*) driver;
	if (!nl->link) {
		return false;
	}
	if (!nl->port.handle) {
		nl->port.handle = nl->link->attach(nl->portNumber, RETRO_LINK_PROTOCOL_GB_SIO, GBNL_CLOCK_RATE);
		if (!nl->port.handle) {
			mLOG(GB_SIO, WARN, "netlink: the frontend refused port %u", nl->portNumber);
			return false;
		}
		nl->port.grant = RETRO_LINK_UNBOUNDED;
		nl->promise = 0;
		nl->lastStamp = 0;
		nl->fastSeen = false;
		nl->clockSeen = false;
		_forgetPeer(nl);
		_membership(nl);
	}
	nl->published = false;
	nl->busy = false;
	return true;
}

/* Stays on the bus: GBSIOReset deinits the driver on every reset. */
static void GBSIONetlinkDeinit(struct GBSIODriver* driver) {
	UNUSED(driver);
}

static void GBSIONetlinkWriteSB(struct GBSIODriver* driver, uint8_t value) {
	struct GBSIONetlink* nl = (struct GBSIONetlink*) driver;
	_publish(nl, value, _gb(nl)->memory.io[GB_REG_SC]);
}

static uint8_t GBSIONetlinkWriteSC(struct GBSIODriver* driver, uint8_t value) {
	struct GBSIONetlink* nl = (struct GBSIONetlink*) driver;
	struct GB* gb = _gb(nl);
	bool fast = GBRegisterSCGetClockSpeed(value);
	uint64_t now;

	if (!nl->port.handle || !GBLinkPortsInFrame(nl->port.ports)) {
		nl->published = false;
		return value;
	}
	now = _now(nl);

	if (GBRegisterSCIsEnable(value) && GBRegisterSCIsShiftClock(value)) {
		/* Driving: GBSIOWriteSC has booked the completion. Tell the peer, at the
		 * promise. */
		nl->fastSeen = fast;
		if (nl->peers >= 2) {
			_clocked(nl, now);
			_wire(nl, now + nl->horizon, GBNL_CLOCK, gb->memory.io[GB_REG_SB], fast ? GBNL_FLAG_FAST : 0);
			/* An unarmed peer reads back as the 0xFF of an open line. */
			nl->d.p->pendingSB = nl->peerArmed ? nl->peerSb : 0xFF;
		} else {
			nl->d.p->pendingSB = 0xFF;
		}
		nl->busy = true;
		nl->busyUntil = now + _transferTicks(nl, fast);
		nl->published = false;
		_publish(nl, 0xFF, 0);
		GBLinkPortsRebook(nl->port.ports);
	} else {
		nl->published = false;
		_publish(nl, gb->memory.io[GB_REG_SB], value);
		if (GBRegisterSCIsEnable(value)) {
			/* A peer clock that landed before arming, within a transfer length. */
			gb->memory.io[GB_REG_SC] = value;
			if (_acceptClock(nl, now)) {
				GBLinkPortsRebook(nl->port.ports);
			}
		}
	}
	return value;
}

static void _ask(struct GBLinkPort* port, uint64_t now, uint64_t frameEnd, uint64_t* safe, uint64_t* request) {
	struct GBSIONetlink* nl = port->context;
	UNUSED(frameEnd);
	nl->horizon = (_inUse(nl, now) || nl->fastSeen) ? GBNL_HORIZON_IN_USE : GBNL_HORIZON_IDLE;
	if (nl->promise < now + nl->horizon) {
		nl->promise = now + nl->horizon;
	}
	*safe = nl->promise;
	*request = now + nl->horizon;
}

static void _answered(struct GBLinkPort* port, uint32_t wakeFlags) {
	struct GBSIONetlink* nl = port->context;
	uint8_t buf[GBNL_MSG_SIZE];
	uint64_t tick;
	unsigned from;
	size_t len;

	if (wakeFlags & (RETRO_LINK_WAKE_TOPOLOGY | RETRO_LINK_WAKE_DETACHED)) {
		_membership(nl);
		_forgetPeer(nl);
	}

	for (;;) {
		len = sizeof(buf);
		if (!nl->link->recv_msg(port->handle, &tick, &from, buf, &len)) {
			if (!len) {
				break;
			}
			/* A size this driver does not speak is dropped. */
			if (!nl->link->recv_msg(port->handle, &tick, &from, NULL, &len)) {
				break;
			}
			continue;
		}
		if (len != GBNL_MSG_SIZE) {
			continue;
		}
		if (nl->pendingCount >= GBNL_PENDING_MAX) {
			/* Cannot happen within one horizon; dropping is deterministic. */
			mLOG(GB_SIO, WARN, "netlink: inbox full, dropping a message");
			continue;
		}
		nl->pending[nl->pendingCount].tick = tick;
		nl->pending[nl->pendingCount].type = buf[0];
		nl->pending[nl->pendingCount].sb = buf[2];
		nl->pending[nl->pendingCount].flags = buf[3];
		++nl->pendingCount;
	}
}

static void _due(struct GBLinkPort* port, uint64_t now) {
	struct GBSIONetlink* nl = port->context;
	unsigned applied = 0;

	while (applied < nl->pendingCount && nl->pending[applied].tick <= now) {
		_apply(nl, &nl->pending[applied]);
		++applied;
	}
	if (applied) {
		nl->pendingCount -= applied;
		memmove(&nl->pending[0], &nl->pending[applied], sizeof(nl->pending[0]) * nl->pendingCount);
	}
	if (nl->busy && now >= nl->busyUntil) {
		nl->busy = false;
		nl->published = false;
	}
	_acceptClock(nl, now);
	_publishRegisters(nl);
}

static uint64_t _dueAt(const struct GBLinkPort* port) {
	const struct GBSIONetlink* nl = port->context;
	uint64_t at = RETRO_LINK_UNBOUNDED;
	if (nl->pendingCount) {
		at = nl->pending[0].tick;
	}
	if (nl->busy && nl->busyUntil < at) {
		at = nl->busyUntil;
	}
	return at;
}

size_t GBSIONetlinkStateSize(void) {
	return GBNL_STATE_SIZE;
}

/* At a frame edge. The membership is saved to compare on load. */
void GBSIONetlinkSave(struct GBSIONetlink* nl, uint8_t* out) {
	struct GBSIO* sio = nl->d.p;
	struct mTiming* timing = &_gb(nl)->timing;
	bool booked = mTimingIsScheduled(timing, &sio->event);
	uint8_t* p = out;
	unsigned i;

	memset(out, 0, GBNL_STATE_SIZE);
	GBLinkPut32(&p, (uint32_t) nl->selfId);
	GBLinkPut32(&p, nl->peers);
	GBLinkPut64(&p, nl->promise);
	GBLinkPut64(&p, nl->lastStamp);
	GBLinkPut8(&p, nl->fastSeen);
	GBLinkPut64(&p, nl->lastClock);
	GBLinkPut8(&p, nl->clockSeen);
	GBLinkPut8(&p, nl->peerSb);
	GBLinkPut8(&p, nl->peerArmed);
	GBLinkPut8(&p, nl->lastSb);
	GBLinkPut8(&p, nl->lastFlags);
	GBLinkPut8(&p, nl->published);
	GBLinkPut64(&p, nl->busyUntil);
	GBLinkPut8(&p, nl->busy);
	GBLinkPut8(&p, nl->clockReady);
	GBLinkPut64(&p, nl->clockAt);
	GBLinkPut8(&p, nl->clockSb);
	GBLinkPut8(&p, nl->clockFast);
	/* The serial port's transfer, which mGBA's state leaves out. */
	GBLinkPut8(&p, (uint8_t) sio->remainingBits);
	GBLinkPut8(&p, sio->pendingSB);
	GBLinkPut32(&p, (uint32_t) sio->period);
	GBLinkPut8(&p, booked);
	GBLinkPut32(&p, booked ? (uint32_t) mTimingUntil(timing, &sio->event) : 0);
	GBLinkPut8(&p, (uint8_t) nl->pendingCount);
	for (i = 0; i < nl->pendingCount; ++i) {
		GBLinkPut64(&p, nl->pending[i].tick);
		GBLinkPut8(&p, nl->pending[i].type);
		GBLinkPut8(&p, nl->pending[i].sb);
		GBLinkPut8(&p, nl->pending[i].flags);
	}
}

void GBSIONetlinkLoad(struct GBSIONetlink* nl, const uint8_t* in) {
	struct GBSIO* sio = nl->d.p;
	struct mTiming* timing = &_gb(nl)->timing;
	const uint8_t* p = in;
	int savedId;
	unsigned savedPeers;
	bool booked;
	int32_t until;
	unsigned i;

	savedId = (int) GBLinkTake32(&p);
	savedPeers = GBLinkTake32(&p);
	nl->promise = GBLinkTake64(&p);
	nl->lastStamp = GBLinkTake64(&p);
	nl->fastSeen = GBLinkTake8(&p);
	nl->lastClock = GBLinkTake64(&p);
	nl->clockSeen = GBLinkTake8(&p);
	nl->peerSb = GBLinkTake8(&p);
	nl->peerArmed = GBLinkTake8(&p);
	nl->lastSb = GBLinkTake8(&p);
	nl->lastFlags = GBLinkTake8(&p);
	nl->published = GBLinkTake8(&p);
	nl->busyUntil = GBLinkTake64(&p);
	nl->busy = GBLinkTake8(&p);
	nl->clockReady = GBLinkTake8(&p);
	nl->clockAt = GBLinkTake64(&p);
	nl->clockSb = GBLinkTake8(&p);
	nl->clockFast = GBLinkTake8(&p);
	sio->remainingBits = GBLinkTake8(&p);
	sio->pendingSB = GBLinkTake8(&p);
	sio->period = (int) GBLinkTake32(&p);
	booked = GBLinkTake8(&p);
	until = (int32_t) GBLinkTake32(&p);
	nl->pendingCount = GBLinkTake8(&p);
	if (nl->pendingCount > GBNL_PENDING_MAX) {
		nl->pendingCount = GBNL_PENDING_MAX;
	}
	for (i = 0; i < nl->pendingCount; ++i) {
		nl->pending[i].tick = GBLinkTake64(&p);
		nl->pending[i].type = GBLinkTake8(&p);
		nl->pending[i].sb = GBLinkTake8(&p);
		nl->pending[i].flags = GBLinkTake8(&p);
	}
	mTimingDeschedule(timing, &sio->event);
	if (booked) {
		mTimingSchedule(timing, &sio->event, until);
	}
	nl->port.grant = RETRO_LINK_UNBOUNDED;

	/* Peer state is kept only if the membership matches the save's. */
	if (nl->port.handle) {
		_membership(nl);
		if (nl->peers != savedPeers || nl->selfId != savedId) {
			_forgetPeer(nl);
		}
	}
}

void GBSIONetlinkForget(struct GBSIONetlink* nl) {
	_forgetPeer(nl);
	nl->busy = false;
	nl->port.grant = RETRO_LINK_UNBOUNDED;
	if (nl->port.handle) {
		_membership(nl);
	}
}
