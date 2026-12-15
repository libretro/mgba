/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "gb_ir_netlink.h"

#include <mgba/internal/gb/gb.h>
#include <mgba/internal/gb/io.h>

/* Edge latency while in use: 15 us, under the 26 us Super Mario Bros. Deluxe
 * tolerates. Same value as gambatte. */
#define GBIR_LATENCY 128ull

/* Horizon while idle, about 2 ms. */
#define GBIR_IDLE_HORIZON 16384ull

/* The port counts as in use for 1/8 s after its last flash. */
#define GBIR_HOLD 1048576ull

enum {
	GBIR_LEVEL = 1
};

#define GBIR_MSG_SIZE 8

#define GBIR_ENTRY_SIZE (8 + 2)
#define GBIR_HEAD_SIZE (4 + 4 + 8 + 8 + 1 + 1 + 1 + 8 + 8 + 1 + 4 + 4)
#define GBIR_STATE_SIZE (GBIR_HEAD_SIZE + GBIR_EDGE_MAX * GBIR_ENTRY_SIZE)

static bool GBIRNetlinkInit(struct GBInfraredDriver* driver);
static void GBIRNetlinkDeinit(struct GBInfraredDriver* driver);
static void GBIRNetlinkWriteRP(struct GBInfraredDriver* driver, uint8_t value);
static bool GBIRNetlinkReadLight(struct GBInfraredDriver* driver);

static void _ask(struct GBLinkPort* port, uint64_t now, uint64_t frameEnd, uint64_t* safe, uint64_t* request);
static void _answered(struct GBLinkPort* port, uint32_t wakeFlags);
static void _due(struct GBLinkPort* port, uint64_t now);
static uint64_t _dueAt(const struct GBLinkPort* port);

/* Only a Game Boy Color has the port. */
static bool _hasPort(const struct GB* gb) {
	return gb->model == GB_MODEL_CGB || gb->model == GB_MODEL_SCGB;
}

static uint64_t _now(struct GBIRNetlink* nl) {
	return GBLinkPortsNow(nl->port.ports);
}

/* Receiver on, LED lit, or a recent flash. */
static bool _hot(const struct GBIRNetlink* nl, uint64_t now) {
	if (nl->rp & 0xC1) {
		return true;
	}
	return nl->edgeSeen && now - nl->lastEdge < GBIR_HOLD;
}

static void _wire(struct GBIRNetlink* nl, uint64_t now, bool on) {
	uint8_t msg[GBIR_MSG_SIZE];
	uint64_t stamp;

	/* An idle promise may reach further; the delay grows to meet it. */
	if (now + nl->delay < nl->promise) {
		nl->delay = nl->promise - now;
	}
	stamp = now + nl->delay;
	if (stamp < nl->lastStamp) {
		stamp = nl->lastStamp;
	}
	nl->lastStamp = stamp;

	memset(msg, 0, sizeof(msg));
	msg[0] = GBIR_LEVEL;
	msg[1] = (uint8_t) nl->selfId;
	msg[2] = on ? 1 : 0;
	nl->link->send_msg(nl->port.handle, stamp, RETRO_LINK_BROADCAST, msg, sizeof(msg));
}

/* Publish the LED if it changed. Only inside a frame. */
static void _publishLevel(struct GBIRNetlink* nl) {
	if (!nl->port.handle || nl->peers < 2 || nl->told == nl->led || !GBLinkPortsInFrame(nl->port.ports)) {
		return;
	}
	nl->told = nl->led;
	_wire(nl, _now(nl), nl->led);
}

static void _apply(struct GBIRNetlink* nl, const struct GBIRNetlinkEdge* edge) {
	uint32_t bit = 1u << (edge->from < 31 ? edge->from : 31);
	if (edge->on) {
		nl->lit |= bit;
	} else {
		nl->lit &= ~bit;
	}
}

static void _applyDue(struct GBIRNetlink* nl, uint64_t now) {
	while (nl->edgeCount > 0 && nl->edges[nl->edgeHead].tick <= now) {
		_apply(nl, &nl->edges[nl->edgeHead]);
		nl->edgeHead = (nl->edgeHead + 1) % GBIR_EDGE_MAX;
		--nl->edgeCount;
	}
}

static void _queue(struct GBIRNetlink* nl, const struct GBIRNetlinkEdge* edge) {
	if (nl->edgeCount >= GBIR_EDGE_MAX) {
		/* Full: apply the oldest edge early. Deterministic. */
		if (!nl->overflowed) {
			nl->overflowed = true;
			mLOG(GB_IO, WARN, "Infrared: more edges waiting than the horizon should allow");
		}
		_apply(nl, &nl->edges[nl->edgeHead]);
		nl->edgeHead = (nl->edgeHead + 1) % GBIR_EDGE_MAX;
		--nl->edgeCount;
	}
	nl->edges[(nl->edgeHead + nl->edgeCount) % GBIR_EDGE_MAX] = *edge;
	++nl->edgeCount;
}

static void _forgetPeers(struct GBIRNetlink* nl) {
	nl->lit = 0;
	nl->edgeHead = 0;
	nl->edgeCount = 0;
	nl->told = false;
}

static void _membership(struct GBIRNetlink* nl) {
	unsigned count = 0;
	int id = nl->link->peers(nl->port.handle, &count);
	if (id < 0) {
		nl->selfId = 0;
		nl->peers = 0;
	} else {
		nl->selfId = id;
		nl->peers = count;
	}
}

/* RP as the machine holds it, after a reset or a load replaced it. */
static void _syncRegister(struct GBIRNetlink* nl) {
	const struct GB* gb = nl->d.p;
	nl->rp = gb->memory.io[GB_REG_RP] & 0xC1;
	nl->led = nl->rp & 1;
}

static void _detach(struct GBIRNetlink* nl) {
	if (!nl->port.handle) {
		return;
	}
	nl->link->detach(nl->port.handle);
	nl->port.handle = NULL;
	nl->port.grant = RETRO_LINK_UNBOUNDED;
	nl->peers = 0;
	nl->selfId = 0;
	_forgetPeers(nl);
}

void GBIRNetlinkCreate(struct GBIRNetlink* nl, const struct retro_link_interface* link, unsigned port) {
	memset(nl, 0, sizeof(*nl));
	nl->d.init = GBIRNetlinkInit;
	nl->d.deinit = GBIRNetlinkDeinit;
	nl->d.writeRP = GBIRNetlinkWriteRP;
	nl->d.readLight = GBIRNetlinkReadLight;

	nl->port.context = nl;
	nl->port.ask = _ask;
	nl->port.answered = _answered;
	nl->port.due = _due;
	nl->port.dueAt = _dueAt;
	nl->port.grant = RETRO_LINK_UNBOUNDED;

	nl->link = link;
	nl->portNumber = port;
	nl->delay = GBIR_LATENCY;
}

void GBIRNetlinkDestroy(struct GBIRNetlink* nl) {
	if (nl->link) {
		_detach(nl);
	}
}

bool GBIRNetlinkAttached(const struct GBIRNetlink* nl) {
	return nl->port.handle != NULL;
}

/* Called on install and on every reset, once the model is known. The port
 * keeps its bus, ticks and received edges. */
static bool GBIRNetlinkInit(struct GBInfraredDriver* driver) {
	struct GBIRNetlink* nl = (struct GBIRNetlink*) driver;
	struct GB* gb = driver->p;

	if (!nl->link) {
		return false;
	}
	if (gb->model == GB_MODEL_AUTODETECT) {
		return true;
	}
	if (!_hasPort(gb)) {
		_detach(nl);
		return true;
	}
	if (!nl->port.handle) {
		nl->port.handle = nl->link->attach(nl->portNumber, RETRO_LINK_PROTOCOL_GBC_IR, GB_LINK_CLOCK_RATE);
		if (!nl->port.handle) {
			mLOG(GB_IO, WARN, "Infrared: the frontend refused port %u", nl->portNumber);
			return true;
		}
		nl->port.grant = RETRO_LINK_UNBOUNDED;
		nl->promise = 0;
		nl->lastStamp = 0;
		nl->delay = GBIR_LATENCY;
		nl->edgeSeen = false;
		nl->overflowed = false;
		_forgetPeers(nl);
		_membership(nl);
	}
	_syncRegister(nl);
	return true;
}

/* Off nothing: see GBSIONetlinkDeinit. */
static void GBIRNetlinkDeinit(struct GBInfraredDriver* driver) {
	UNUSED(driver);
}

/* GBIOWrite calls this before storing the register. */
static void GBIRNetlinkWriteRP(struct GBInfraredDriver* driver, uint8_t value) {
	struct GBIRNetlink* nl = (struct GBIRNetlink*) driver;
	bool on = value & 1;

	if (!nl->port.handle) {
		return;
	}
	nl->rp = value & 0xC1;
	if (on != nl->led) {
		uint64_t now = _now(nl);
		nl->led = on;
		/* A new burst after a long enough gap. */
		if (!nl->edgeSeen || now - nl->lastEdge >= GBIR_HOLD) {
			nl->delay = GBIR_LATENCY;
		}
		nl->edgeSeen = true;
		nl->lastEdge = now;
	}
	_publishLevel(nl);
}

static bool GBIRNetlinkReadLight(struct GBInfraredDriver* driver) {
	struct GBIRNetlink* nl = (struct GBIRNetlink*) driver;

	if (!nl->port.handle || nl->peers < 2 || !GBLinkPortsInFrame(nl->port.ports)) {
		return false;
	}
	_applyDue(nl, _now(nl));
	return nl->lit != 0;
}

static void _ask(struct GBLinkPort* port, uint64_t now, uint64_t frameEnd, uint64_t* safe, uint64_t* request) {
	struct GBIRNetlink* nl = port->context;
	uint64_t horizon = _hot(nl, now) ? GBIR_LATENCY : GBIR_IDLE_HORIZON;
	UNUSED(frameEnd);
	if (nl->promise < now + horizon) {
		nl->promise = now + horizon;
	}
	*safe = nl->promise;
	/* Never more than its own horizon. */
	*request = now + horizon;
}

static void _answered(struct GBLinkPort* port, uint32_t wakeFlags) {
	struct GBIRNetlink* nl = port->context;
	uint8_t buf[GBIR_MSG_SIZE];
	uint64_t tick;
	unsigned from;
	size_t len;

	if (wakeFlags & (RETRO_LINK_WAKE_TOPOLOGY | RETRO_LINK_WAKE_DETACHED)) {
		/* Membership changed: forget peers and publish again. */
		_membership(nl);
		_forgetPeers(nl);
	}

	for (;;) {
		struct GBIRNetlinkEdge edge;
		len = sizeof(buf);
		if (!nl->link->recv_msg(port->handle, &tick, &from, buf, &len)) {
			if (!len) {
				break;
			}
			if (!nl->link->recv_msg(port->handle, &tick, &from, NULL, &len)) {
				break;
			}
			continue;
		}
		if (len != GBIR_MSG_SIZE || buf[0] != GBIR_LEVEL) {
			continue;
		}
		edge.tick = tick;
		edge.from = (uint8_t) (from < 255 ? from : 255);
		edge.on = buf[2] & 1;
		_queue(nl, &edge);
	}
}

static void _due(struct GBLinkPort* port, uint64_t now) {
	struct GBIRNetlink* nl = port->context;
	_applyDue(nl, now);
	_publishLevel(nl);
}

static uint64_t _dueAt(const struct GBLinkPort* port) {
	const struct GBIRNetlink* nl = port->context;
	if (!nl->edgeCount) {
		return RETRO_LINK_UNBOUNDED;
	}
	return nl->edges[nl->edgeHead].tick;
}

size_t GBIRNetlinkStateSize(void) {
	return GBIR_STATE_SIZE;
}

/* Waiting edges oldest first, the rest zeroed, so equal states save equal
 * bytes. */
void GBIRNetlinkSave(struct GBIRNetlink* nl, uint8_t* out) {
	uint8_t* p = out;
	unsigned i;

	memset(out, 0, GBIR_STATE_SIZE);
	GBLinkPut32(&p, (uint32_t) nl->selfId);
	GBLinkPut32(&p, nl->peers);
	GBLinkPut64(&p, nl->promise);
	GBLinkPut64(&p, nl->lastStamp);
	GBLinkPut8(&p, nl->rp);
	GBLinkPut8(&p, nl->led);
	GBLinkPut8(&p, nl->told);
	GBLinkPut64(&p, nl->delay);
	GBLinkPut64(&p, nl->lastEdge);
	GBLinkPut8(&p, nl->edgeSeen);
	GBLinkPut32(&p, nl->lit);
	GBLinkPut32(&p, nl->edgeCount);
	for (i = 0; i < nl->edgeCount; ++i) {
		const struct GBIRNetlinkEdge* edge = &nl->edges[(nl->edgeHead + i) % GBIR_EDGE_MAX];
		GBLinkPut64(&p, edge->tick);
		GBLinkPut8(&p, edge->from);
		GBLinkPut8(&p, edge->on);
	}
}

void GBIRNetlinkLoad(struct GBIRNetlink* nl, const uint8_t* in) {
	const uint8_t* p = in;
	int savedId;
	unsigned savedPeers;
	unsigned i;

	savedId = (int) GBLinkTake32(&p);
	savedPeers = GBLinkTake32(&p);
	nl->promise = GBLinkTake64(&p);
	nl->lastStamp = GBLinkTake64(&p);
	nl->rp = GBLinkTake8(&p);
	nl->led = GBLinkTake8(&p);
	nl->told = GBLinkTake8(&p);
	nl->delay = GBLinkTake64(&p);
	if (nl->delay > GBIR_IDLE_HORIZON) {
		nl->delay = GBIR_IDLE_HORIZON;
	}
	nl->lastEdge = GBLinkTake64(&p);
	nl->edgeSeen = GBLinkTake8(&p);
	nl->lit = GBLinkTake32(&p);
	nl->edgeCount = GBLinkTake32(&p);
	if (nl->edgeCount > GBIR_EDGE_MAX) {
		nl->edgeCount = GBIR_EDGE_MAX;
	}
	nl->edgeHead = 0;
	for (i = 0; i < nl->edgeCount; ++i) {
		nl->edges[i].tick = GBLinkTake64(&p);
		nl->edges[i].from = GBLinkTake8(&p);
		nl->edges[i].on = GBLinkTake8(&p);
	}
	nl->port.grant = RETRO_LINK_UNBOUNDED;
	if (nl->port.handle) {
		_membership(nl);
		if (nl->peers != savedPeers || nl->selfId != savedId) {
			_forgetPeers(nl);
		}
	}
}

void GBIRNetlinkForget(struct GBIRNetlink* nl) {
	_forgetPeers(nl);
	nl->port.grant = RETRO_LINK_UNBOUNDED;
	if (nl->port.handle) {
		_membership(nl);
		_syncRegister(nl);
	}
}
