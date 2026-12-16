/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "gb_link_ports.h"

#include <mgba/internal/gb/gb.h>

enum {
	ADVANCE_START,
	ADVANCE_RUN,
	ADVANCE_PUBLISH
};

static void _event(struct mTiming* timing, void* context, uint32_t cyclesLate);

void GBLinkPut8(uint8_t** p, uint8_t v) {
	*(*p)++ = v;
}

void GBLinkPut32(uint8_t** p, uint32_t v) {
	GBLinkPut8(p, v & 0xFF);
	GBLinkPut8(p, (v >> 8) & 0xFF);
	GBLinkPut8(p, (v >> 16) & 0xFF);
	GBLinkPut8(p, v >> 24);
}

void GBLinkPut64(uint8_t** p, uint64_t v) {
	GBLinkPut32(p, (uint32_t) v);
	GBLinkPut32(p, (uint32_t) (v >> 32));
}

uint8_t GBLinkTake8(const uint8_t** p) {
	return *(*p)++;
}

uint32_t GBLinkTake32(const uint8_t** p) {
	uint32_t v = GBLinkTake8(p);
	v |= (uint32_t) GBLinkTake8(p) << 8;
	v |= (uint32_t) GBLinkTake8(p) << 16;
	v |= (uint32_t) GBLinkTake8(p) << 24;
	return v;
}

uint64_t GBLinkTake64(const uint8_t** p) {
	uint64_t v = GBLinkTake32(p);
	return v | ((uint64_t) GBLinkTake32(p) << 32);
}

void GBLinkPortsInit(struct GBLinkPorts* ports, const struct retro_link_interface* link) {
	memset(ports, 0, sizeof(*ports));
	ports->link = link;
	ports->event.context = ports;
	ports->event.name = "GB Link Ports";
	ports->event.callback = _event;
	ports->event.priority = 0x7F;
	ports->frame = GB_LINK_AT_EDGE;
}

void GBLinkPortsAdd(struct GBLinkPorts* ports, struct GBLinkPort* port) {
	unsigned i;
	for (i = 0; i < ports->count; ++i) {
		if (ports->port[i] == port) {
			return;
		}
	}
	if (ports->count < GB_LINK_MAX_PORTS) {
		port->ports = ports;
		port->grant = RETRO_LINK_UNBOUNDED;
		ports->port[ports->count++] = port;
	}
}

void GBLinkPortsSetBoard(struct GBLinkPorts* ports, struct GB* gb) {
	ports->gb = gb;
}

bool GBLinkPortsAttached(const struct GBLinkPorts* ports) {
	unsigned i;
	for (i = 0; i < ports->count; ++i) {
		if (ports->port[i]->handle) {
			return true;
		}
	}
	return false;
}

uint64_t GBLinkPortsNow(struct GBLinkPorts* ports) {
	int32_t raw;
	int32_t delta;

	if (!ports->gb) {
		return ports->nowBase;
	}
	raw = mTimingCurrentTime(&ports->gb->timing);
	if (!ports->haveRaw) {
		ports->haveRaw = true;
		ports->lastRaw = raw;
		return ports->nowBase;
	}
	/* Signed, so the counter wrapping round is one more step forward. It is
	 * read at least once a frame. */
	delta = raw - ports->lastRaw;
	ports->lastRaw = raw;
	if (delta > 0) {
		ports->nowBase += (uint64_t) delta;
	}
	return ports->nowBase;
}

bool GBLinkPortsInFrame(const struct GBLinkPorts* ports) {
	return ports->frame == GB_LINK_IN_FRAME;
}

static uint64_t _lowGrant(const struct GBLinkPorts* ports) {
	uint64_t grant = RETRO_LINK_UNBOUNDED;
	unsigned i;
	for (i = 0; i < ports->count; ++i) {
		if (ports->port[i]->handle && ports->port[i]->grant < grant) {
			grant = ports->port[i]->grant;
		}
	}
	return grant;
}

/* An instruction finished past a grant or the frame-end tick counts as
 * having stopped there. */
static uint64_t _reported(const struct GBLinkPorts* ports, const struct GBLinkPort* port, uint64_t now) {
	uint64_t local = now < ports->frameEnd ? now : ports->frameEnd;
	if (port->grant != RETRO_LINK_UNBOUNDED && port->grant < local) {
		local = port->grant;
	}
	return local;
}

static void _advance(struct GBLinkPorts* ports, int kind) {
	struct retro_link_wait waits[GB_LINK_MAX_PORTS];
	struct retro_link_wait* list[GB_LINK_MAX_PORTS];
	struct GBLinkPort* listed[GB_LINK_MAX_PORTS];
	uint64_t now = GBLinkPortsNow(ports);
	uint64_t earliest = RETRO_LINK_UNBOUNDED;
	unsigned n = 0;
	unsigned i;

	for (i = 0; i < ports->count; ++i) {
		struct GBLinkPort* port = ports->port[i];
		struct retro_link_wait* w = &waits[n];
		uint64_t safe;
		uint64_t request;
		if (!port->handle) {
			continue;
		}
		w->handle = port->handle;
		switch (kind) {
		case ADVANCE_START:
			w->local_tick = ports->edge;
			break;
		case ADVANCE_PUBLISH:
			w->local_tick = ports->frameEnd;
			break;
		default:
			w->local_tick = _reported(ports, port, now);
			break;
		}
		port->ask(port, now > w->local_tick ? now : w->local_tick, ports->frameEnd, &safe, &request);
		if (safe < w->local_tick) {
			safe = w->local_tick;
		}
		if (request > safe) {
			request = safe;
		}
		if (request > ports->frameEnd) {
			request = ports->frameEnd;
		}
		if (kind == ADVANCE_PUBLISH || request < w->local_tick) {
			request = w->local_tick;
		}
		w->safe_tick = safe;
		w->request_tick = request;
		w->grant = RETRO_LINK_UNBOUNDED;
		w->wake_flags = RETRO_LINK_WAKE_TOPOLOGY;
		/* A port joins a bus at a frame edge, so the frame-start advance
		 * counts every port's promise. */
		if ((kind == ADVANCE_START || port->grant != RETRO_LINK_UNBOUNDED) && safe < earliest) {
			earliest = safe;
		}
		list[n] = w;
		listed[n] = port;
		++n;
	}
	if (!n) {
		return;
	}
	if (n == 1) {
		waits[0].grant = ports->link->advance(waits[0].handle, waits[0].local_tick, waits[0].safe_tick,
		                                      waits[0].request_tick, &waits[0].wake_flags);
	} else {
		for (i = 0; i < n; ++i) {
			if (waits[i].request_tick > earliest) {
				waits[i].request_tick = earliest > waits[i].local_tick ? earliest : waits[i].local_tick;
			}
		}
		ports->link->advance_multi(list, n);
	}
	for (i = 0; i < n; ++i) {
		listed[i]->grant = waits[i].grant;
		listed[i]->answered(listed[i], waits[i].wake_flags);
	}
}

static void _due(struct GBLinkPorts* ports, uint64_t now) {
	unsigned i;
	for (i = 0; i < ports->count; ++i) {
		if (ports->port[i]->handle) {
			ports->port[i]->due(ports->port[i], now);
		}
	}
}

/* At the lowest grant, the frame-end tick, or the earliest tick a port has
 * something to do at, whichever comes first. */
static void _book(struct GBLinkPorts* ports, uint64_t now) {
	struct mTiming* timing = &ports->gb->timing;
	uint64_t at = ports->frameEnd;
	uint64_t grant = _lowGrant(ports);
	unsigned i;

	if (grant < at) {
		at = grant;
	}
	for (i = 0; i < ports->count; ++i) {
		uint64_t due;
		if (!ports->port[i]->handle) {
			continue;
		}
		due = ports->port[i]->dueAt(ports->port[i]);
		if (due < at) {
			at = due;
		}
	}
	mTimingDeschedule(timing, &ports->event);
	mTimingSchedule(timing, &ports->event, at > now ? (int32_t) (at - now) : 1);
}

void GBLinkPortsRebook(struct GBLinkPorts* ports) {
	if (ports->frame != GB_LINK_IN_FRAME || !ports->gb) {
		return;
	}
	_book(ports, GBLinkPortsNow(ports));
}

static void _event(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBLinkPorts* ports = context;
	uint64_t now;
	UNUSED(timing);
	UNUSED(cyclesLate);

	if (ports->frame != GB_LINK_IN_FRAME) {
		return;
	}
	now = GBLinkPortsNow(ports);
	_due(ports, now);
	if (now >= ports->frameEnd) {
		/* The other events of this tick are the next frame's. */
		ports->frame = GB_LINK_FRAME_ENDED;
		GBInterrupt(ports->gb);
		return;
	}
	while (_lowGrant(ports) <= now) {
		_advance(ports, ADVANCE_RUN);
		_due(ports, now);
	}
	_book(ports, now);
}

void GBLinkPortsRestart(struct GBLinkPorts* ports) {
	ports->haveRaw = false;
	ports->edgeKnown = false;
	ports->frame = GB_LINK_AT_EDGE;
}

void GBLinkPortsFrameStart(struct GBLinkPorts* ports) {
	uint64_t now;

	if (!GBLinkPortsAttached(ports) || !ports->gb) {
		return;
	}
	now = GBLinkPortsNow(ports);
	if (!ports->edgeKnown) {
		ports->edge = now;
		ports->edgeKnown = true;
	}
	ports->frameEnd = ports->edge + GB_LINK_SPAN;
	ports->frame = GB_LINK_IN_FRAME;
	_advance(ports, ADVANCE_START);
	_due(ports, now);
	if (now >= ports->frameEnd) {
		/* A loaded state's carry can reach that far. */
		ports->frame = GB_LINK_FRAME_ENDED;
		return;
	}
	while (_lowGrant(ports) <= now) {
		_advance(ports, ADVANCE_RUN);
		_due(ports, now);
	}
	_book(ports, now);
}

bool GBLinkPortsFrameDone(const struct GBLinkPorts* ports) {
	return ports->frame != GB_LINK_IN_FRAME;
}

void GBLinkPortsFrameEnd(struct GBLinkPorts* ports) {
	if (!GBLinkPortsAttached(ports) || !ports->gb) {
		ports->frame = GB_LINK_AT_EDGE;
		return;
	}
	ports->frame = GB_LINK_FRAME_ENDED;
	_advance(ports, ADVANCE_PUBLISH);
	mTimingDeschedule(&ports->gb->timing, &ports->event);
	ports->edge = ports->frameEnd;
	ports->edgeKnown = true;
	ports->frame = GB_LINK_AT_EDGE;
	/* Where the machine stopped, so the ticks of a reset at this edge go on
	 * from there. */
	GBLinkPortsNow(ports);
}

void GBLinkPortsSave(struct GBLinkPorts* ports, uint8_t* out) {
	uint8_t* p = out;
	GBLinkPortsNow(ports);
	GBLinkPut64(&p, ports->nowBase);
	GBLinkPut64(&p, ports->edge);
	GBLinkPut8(&p, ports->edgeKnown);
}

void GBLinkPortsLoad(struct GBLinkPorts* ports, const uint8_t* in) {
	const uint8_t* p = in;
	ports->nowBase = GBLinkTake64(&p);
	ports->edge = GBLinkTake64(&p);
	ports->edgeKnown = GBLinkTake8(&p);
	/* The machine's counter stands where it stood at the save. */
	ports->haveRaw = false;
	GBLinkPortsNow(ports);
	ports->frame = GB_LINK_AT_EDGE;
}
