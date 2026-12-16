/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef SIO_NETLINK_H
#define SIO_NETLINK_H

#include <mgba-util/common.h>

CXX_GUARD_START

#include <mgba/core/timing.h>
#include <mgba/internal/gba/sio.h>

#include "libretro.h"

/* One retro_run of a linked GBA in link ticks (VIDEO_TOTAL_LENGTH). */
#define GBA_NETLINK_FRAME_SPAN 280896

/* Sends made outside a frame are held until the next frame-start advance. */
#define GBA_NETLINK_MAX_HELD 16
#define GBA_NETLINK_MESSAGE_SIZE 12

/* The most messages taken off the bus and waiting for their landing ticks. */
#define GBA_NETLINK_MAX_QUEUED 64

struct GBASIONetlinkHeldSend {
	uint64_t tick;
	unsigned to;
	uint8_t message[GBA_NETLINK_MESSAGE_SIZE];
};

struct GBASIONetlinkQueued {
	uint64_t tick;
	unsigned from;
	uint8_t message[GBA_NETLINK_MESSAGE_SIZE];
};

/* One port's entry in an advance, as it was asked. */
struct GBASIONetlinkAdvance {
	uint64_t local;
	uint64_t safe;
	uint64_t request;
	uint32_t wake;
};

enum GBASIONetlinkFrame {
	/* Between two retro_run calls, as in retro_load_game, retro_reset and
	 * retro_unserialize. */
	GBA_NETLINK_AT_EDGE,
	/* From the frame-start advance until the frame-end event. */
	GBA_NETLINK_IN_FRAME,
	/* From the frame-end event until the frame-end publish. */
	GBA_NETLINK_FRAME_ENDED
};

/* The GBA link cable as "gba-sio" on the frontend's link interface, the role
 * GBASIOLockstepCoordinator plays inside one process. Multiplayer and normal
 * mode are carried, and JOY as "gba-joy" on a port of its own; UART is not.
 * The promise horizon follows the mode, since a normal-mode word can take as
 * little as 256 cycles. */

struct GBASIONetlink {
	struct GBASIODriver d;
	struct mTimingEvent event;

	const struct retro_link_interface* link;
	unsigned port;

	/* The handle attach returned. */
	retro_link_port_t *handle;
	bool attached;

	/* The GameCube cable, on a port of its own: the frontend decides which
	 * cable is seated. */
	unsigned joyPort;
	retro_link_port_t *joyHandle;
	bool joyAttached;
	unsigned joyPeers;
	/* This port's index on its bus, which a reply carries. */
	unsigned joyIndex;
	/* The port's promise and latest grant. */
	uint64_t joyPublishedSafeUntil;
	uint64_t joyGrant;
	/* Commands in landing order, answered at their landing ticks. */
	struct mTimingEvent joyQueueEvent;
	struct GBASIONetlinkQueued joyQueue[GBA_NETLINK_MAX_QUEUED];
	unsigned joyQueueCount;

	/* Index on the bus. Player 0 owns the clock. */
	int selfId;
	unsigned peers;

	/* Promise horizon, below the shortest transfer carried. */
	/* 64-bit clock accumulated from mTimingCurrentTime. mTimingGlobalTime only
	 * advances with ENABLE_DEBUGGERS. */
	int32_t lastRaw;
	bool haveRaw;
	uint64_t nowBase;

	/* Used for both the promise and the event cadence. */
	uint64_t syncGrain;
	/* The promise: the highest safe tick published, never lowered. */
	uint64_t publishedSafeUntil;
	uint64_t activeUntil;

	enum GBASIOMode mode;

	/* Each machine's mode, this one included. SIOCNT's ready bit is set when
	 * all are in the same mode. */
	enum GBASIOMode peerModes[MAX_GBAS];
	uint32_t peerModesSeen;

	/* Each machine's general-purpose lines: RCNT's low byte. */
	uint8_t lines;
	bool linesPublished;
	uint8_t peerLines[MAX_GBAS];
	uint32_t peerLinesSeen;

	/* A topology announcement repeats until every peer acknowledges it. */
	uint32_t stateGeneration;
	uint32_t peerModeAcks;
	uint32_t peerLineAcks;
	uint64_t nextStateAnnounce;
	uint32_t peerCartridges;
	uint32_t peerCartridgesSeen;
	uint32_t peerMultibootReady;
	bool multibootReady;

	/* An announced transfer whose start tick is not reached yet. */
	bool pendingStart;
	uint64_t pendingTick;

	bool transferActive;
	uint64_t finishTick;
	/* Lets a child's IRQ handler write the next SIOMLT_SEND word. */
	uint64_t wordReadyTick;
	uint16_t multiData[MAX_GBAS];

	/* Normal mode's 32-bit words, kept apart from multiData. */
	uint32_t normalData[MAX_GBAS];

	uint32_t received;

	/* Frame edge; unknown after an attach or reset until the next frame. */
	struct mTimingEvent frameEndEvent;
	enum GBASIONetlinkFrame frame;
	uint64_t frameEdge;
	bool frameEdgeKnown;
	uint64_t frameEnd;

	/* The link cable's latest grant, and the local tick last reported. */
	uint64_t grant;
	uint64_t reportedLocal;
	bool reportedLocalKnown;
	/* Latest tick the link event may fall due at. */
	uint64_t eventLimit;

	/* The advance in progress, the link cable's entry first. A state saved
	 * inside it keeps it, and a load sets resume until the next retro_run
	 * makes it again. */
	struct GBASIONetlinkAdvance advance[2];
	unsigned advanceCount;
	bool advancing;
	bool resume;
	uint64_t eventNow;
	uint32_t eventLate;

	struct GBASIONetlinkHeldSend held[GBA_NETLINK_MAX_HELD];
	unsigned heldCount;

	/* Received messages in landing order, applied at their landing ticks. */
	struct mTimingEvent queueEvent;
	struct GBASIONetlinkQueued queue[GBA_NETLINK_MAX_QUEUED];
	unsigned queueCount;
};

void GBASIONetlinkCreate(struct GBASIONetlink*, const struct retro_link_interface* link, unsigned port);
void GBASIONetlinkDestroy(struct GBASIONetlink*);

/* The driver's id on its block in a save state. */
#define GBA_NETLINK_DRIVER_ID 0x4B4E4C4E
/* Whether a block saved by this driver, after its id, is one it can load. */
bool GBASIONetlinkStateValid(const void* state, size_t size);
/* A state without this driver's block: keep the ticks, forget the rest. */
void GBASIONetlinkForget(struct GBASIONetlink*);

/* While attached, retro_run calls FrameStart (or FrameResume after loading a
 * state saved inside an advance), runs until FrameDone, then FrameEnd. */
bool GBASIONetlinkAttached(const struct GBASIONetlink*);
/* The frame-start advance; books the frame-end event. */
void GBASIONetlinkFrameStart(struct GBASIONetlink*);
/* The state loaded last was saved inside an advance. */
bool GBASIONetlinkInAdvance(const struct GBASIONetlink*);
/* Makes the saved advance again in place of the frame-start advance. */
void GBASIONetlinkFrameResume(struct GBASIONetlink*);
/* The frame-end event has fired. */
bool GBASIONetlinkFrameDone(const struct GBASIONetlink*);
/* The frame-end publish; the frame-end tick becomes the next edge. */
void GBASIONetlinkFrameEnd(struct GBASIONetlink*);

CXX_GUARD_END

#endif
