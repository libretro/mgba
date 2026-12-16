/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef GB_LINK_PORTS_H
#define GB_LINK_PORTS_H

#include <mgba-util/common.h>

CXX_GUARD_START

#include <mgba/core/timing.h>

#include "libretro.h"

/* A Game Boy's link ports. Ticks run at 8388608 Hz in either speed. While a
 * port is attached, each retro_run covers GB_LINK_SPAN ticks (70224 cycles),
 * advancing at the frame edges and stopping at the lowest grant. Two ports
 * advance through advance_multi. Messages apply at their landing ticks. */

#define GB_LINK_CLOCK_RATE 8388608
#define GB_LINK_SPAN 140448
#define GB_LINK_MAX_PORTS 2

struct GB;
struct GBLinkPorts;

struct GBLinkPort {
	struct GBLinkPorts* ports;
	/* NULL while not attached. */
	retro_link_port_t* handle;
	/* The latest grant, RETRO_LINK_UNBOUNDED for none. */
	uint64_t grant;
	void* context;

	/* The promise and the request of an advance made with the machine at
	 * `now`, in a span ending at `frameEnd`. */
	void (*ask)(struct GBLinkPort*, uint64_t now, uint64_t frameEnd, uint64_t* safe, uint64_t* request);
	/* The advance returned: take every message it made receivable, and read
	 * the membership again on RETRO_LINK_WAKE_TOPOLOGY. */
	void (*answered)(struct GBLinkPort*, uint32_t wakeFlags);
	/* The machine stands at `now`, inside a frame: act on what has come due. */
	void (*due)(struct GBLinkPort*, uint64_t now);
	/* The earliest tick the port next has something to do at, or
	 * RETRO_LINK_UNBOUNDED. */
	uint64_t (*dueAt)(const struct GBLinkPort*);
};

enum GBLinkFrame {
	GB_LINK_AT_EDGE,
	GB_LINK_IN_FRAME,
	GB_LINK_FRAME_ENDED
};

struct GBLinkPorts {
	const struct retro_link_interface* link;
	struct GB* gb;
	struct GBLinkPort* port[GB_LINK_MAX_PORTS];
	unsigned count;
	struct mTimingEvent event;

	/* 64-bit clock accumulated from mGBA's 32-bit one. */
	int32_t lastRaw;
	bool haveRaw;
	uint64_t nowBase;

	/* Frame edge; unknown after an attach or reset until the next frame. */
	uint64_t edge;
	bool edgeKnown;
	uint64_t frameEnd;
	enum GBLinkFrame frame;
};

void GBLinkPortsInit(struct GBLinkPorts*, const struct retro_link_interface* link);
void GBLinkPortsAdd(struct GBLinkPorts*, struct GBLinkPort*);
void GBLinkPortsSetBoard(struct GBLinkPorts*, struct GB* gb);
bool GBLinkPortsAttached(const struct GBLinkPorts*);

/* Where the machine stands on the link's clock. */
uint64_t GBLinkPortsNow(struct GBLinkPorts*);
bool GBLinkPortsInFrame(const struct GBLinkPorts*);

/* A port has something to do sooner than the event is booked for. */
void GBLinkPortsRebook(struct GBLinkPorts*);

/* Reset, or a state with no link record: the ticks go on and the edge is
 * taken again at the next frame. */
void GBLinkPortsRestart(struct GBLinkPorts*);

void GBLinkPortsFrameStart(struct GBLinkPorts*);
bool GBLinkPortsFrameDone(const struct GBLinkPorts*);
void GBLinkPortsFrameEnd(struct GBLinkPorts*);

/* The clock at a frame edge: 17 bytes. */
#define GB_LINK_PORTS_STATE_SIZE 17
void GBLinkPortsSave(struct GBLinkPorts*, uint8_t* out);
void GBLinkPortsLoad(struct GBLinkPorts*, const uint8_t* in);

/* Little-endian fields of a state record. */
void GBLinkPut8(uint8_t** p, uint8_t v);
void GBLinkPut32(uint8_t** p, uint32_t v);
void GBLinkPut64(uint8_t** p, uint64_t v);
uint8_t GBLinkTake8(const uint8_t** p);
uint32_t GBLinkTake32(const uint8_t** p);
uint64_t GBLinkTake64(const uint8_t** p);

CXX_GUARD_END

#endif
