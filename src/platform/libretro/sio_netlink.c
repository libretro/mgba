/* Copyright (c) 2026 Ryan McClelland
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "sio_netlink.h"

#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>

#define NETLINK_PROTOCOL "gba-sio"

/* The GameCube cable. */
#define JOYLINK_PROTOCOL "gba-joy"

/* Reply time from a command's landing: the reply bytes at 250 kbit/s, then
 * a 14 us stop bit, each term rounded down on its own (PROTOCOLS.md). */
#define JOY_GBA_BITS_PER_SECOND 250000
#define JOY_GBA_STOP_BIT_NS 14000
#define JOY_REPLY_CYCLES(BYTES) \
	((uint64_t) (BYTES) * 8 * GBA_ARM7TDMI_FREQUENCY / JOY_GBA_BITS_PER_SECOND + \
	 (uint64_t) JOY_GBA_STOP_BIT_NS * GBA_ARM7TDMI_FREQUENCY / 1000000000)
/* The shortest reply: how far past a command's landing nothing is sent. */
#define JOY_REPLY_MIN_CYCLES JOY_REPLY_CYCLES(1)

/* Floor for the rendezvous grain, used before the party is known. Every grain
 * is a rendezvous, so a finer one costs more than it buys. */
#define NETLINK_GRAIN 256
#define NETLINK_NEGOTIATING_GRAIN 512

/* Grain with no peer: one video frame. _refreshPeers returns to the active
 * grain once a peer appears. */
#define NETLINK_IDLE_GRAIN (GBA_ARM7TDMI_FREQUENCY / 60)
#define NETLINK_CONNECTED_IDLE_GRAIN 4096
#define NETLINK_ACTIVE_HOLD GBA_ARM7TDMI_FREQUENCY
/* Topology announcements repeat once per video frame until acknowledged. */
#define STATE_ANNOUNCE_RETRY (GBA_ARM7TDMI_FREQUENCY / 60)
#define STATE_TOKEN_CARTRIDGE 0x80000000u
#define STATE_TOKEN_MULTIBOOT_READY 0x40000000u
#define STATE_TOKEN_FLAGS (STATE_TOKEN_CARTRIDGE | STATE_TOKEN_MULTIBOOT_READY)


/* Multiplayer grain: 1/16 of the shortest transfer for the party size at the
 * fastest baud, never below NETLINK_GRAIN. Larger fractions delay back-to-back
 * transfers enough to break the e-Reader's receive deadline. */
static uint64_t _grainForMulti(struct GBASIONetlink* nl) {
	int32_t cycles;
	uint64_t grain;
	unsigned i;

	if (nl->peers < 2 || nl->peers > MAX_GBAS) {
		return NETLINK_GRAIN;
	}

	/* The coarse grain only while every peer is in multiplayer and every
	 * cartridge-less peer has left the BIOS: single-cartridge boot switches
	 * modes too often for it. */
	for (i = 0; i < nl->peers && i < MAX_GBAS; ++i) {
		if ((int) i == nl->selfId) {
			continue;
		}
		if (!(nl->peerModesSeen & (1u << i)) || nl->peerModes[i] != nl->mode) {
			return NETLINK_NEGOTIATING_GRAIN;
		}
	}

	{
		uint32_t expected = (1u << nl->peers) - 1u;
		expected &= ~(1u << nl->selfId);
		bool localCart = nl->d.p && nl->d.p->p && nl->d.p->p->memory.romSize > 0;
		bool localReady = localCart || nl->multibootReady;
		bool peersReady = (nl->peerCartridgesSeen & expected) == expected &&
		                  ((nl->peerCartridges | nl->peerMultibootReady) & expected) == expected;
		if (!localReady || !peersReady) {
			return NETLINK_NEGOTIATING_GRAIN;
		}
	}

	/* Baud 3 is 115200, the fastest and so the shortest transfer. */
	cycles = GBASIOTransferCycles(GBA_SIO_MULTI, 0x0003, (int) nl->peers - 1);
	if (cycles <= 0) {
		return NETLINK_GRAIN;
	}

	grain = (uint64_t) cycles / 16;
	return grain < NETLINK_GRAIN ? NETLINK_GRAIN : grain;
}

/* Rendezvous grain for a mode, in cycles: the shortest transfer at the fast
 * internal clock in normal mode. */
static uint64_t _grainForMode(struct GBASIONetlink* nl, enum GBASIOMode mode) {
	switch (mode) {
	case GBA_SIO_NORMAL_8:
		return 64;
	case GBA_SIO_NORMAL_32:
		return 256;
	case GBA_SIO_MULTI:
		return _grainForMulti(nl);
	default:
		return NETLINK_GRAIN;
	}
}

/* Whether this mode is one whose transfers cross the wire. */
static bool _carried(enum GBASIOMode mode) {
	return mode == GBA_SIO_MULTI || mode == GBA_SIO_NORMAL_8 || mode == GBA_SIO_NORMAL_32;
}

/* Message kinds, packed by hand. Append only. */
enum {
	NL_MODE = 1,
	NL_XFER_START,
	NL_XFER_DATA,
	NL_LINES,
	NL_STATE_ACK,

	/* The GameCube cable's command and reply. */
	NL_JOY_CMD,
	NL_JOY_REPLY
};
#define NL_MSG_SIZE GBA_NETLINK_MESSAGE_SIZE

static void _write32(uint8_t* p, uint32_t v) {
	p[0] = v & 0xFF;
	p[1] = (v >> 8) & 0xFF;
	p[2] = (v >> 16) & 0xFF;
	p[3] = (v >> 24) & 0xFF;
}

static uint32_t _read32(const uint8_t* p) {
	return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

/* The driver's savestate block, little-endian and fixed size: the version,
 * the fields in GBASIONetlinkSaveState's order, the GameCube port's part,
 * then any advance in progress. */
#define STATE_VERSION 3
#define STATE_ENTRY_SIZE (8 + 4 + NL_MSG_SIZE)
#define STATE_HEAD_SIZE 201
#define STATE_QUEUE_OFFSET STATE_HEAD_SIZE
#define STATE_HELD_OFFSET (STATE_QUEUE_OFFSET + 4 + GBA_NETLINK_MAX_QUEUED * STATE_ENTRY_SIZE)
#define STATE_JOY_OFFSET (STATE_HELD_OFFSET + 4 + GBA_NETLINK_MAX_HELD * STATE_ENTRY_SIZE)
#define STATE_JOY_QUEUE_OFFSET (STATE_JOY_OFFSET + 4 + 4 + 8 + 8 + 1 + 4)
#define STATE_ADVANCE_OFFSET (STATE_JOY_QUEUE_OFFSET + 4 + GBA_NETLINK_MAX_QUEUED * STATE_ENTRY_SIZE)
#define STATE_ADVANCE_ENTRY_SIZE (8 + 8 + 8 + 4)
#define STATE_ADVANCE_EVENT_OFFSET (STATE_ADVANCE_OFFSET + 1 + 4 + 2 * STATE_ADVANCE_ENTRY_SIZE)
#define STATE_SIZE (STATE_ADVANCE_EVENT_OFFSET + 8 + 4 + 4)
#define STATE_BOOKED_LINK 1
#define STATE_BOOKED_QUEUE 2
#define STATE_BOOKED_COMPLETE 4

static void _put8(uint8_t** p, uint8_t v) {
	*(*p)++ = v;
}

static void _put16(uint8_t** p, uint16_t v) {
	_put8(p, v & 0xFF);
	_put8(p, v >> 8);
}

static void _put32(uint8_t** p, uint32_t v) {
	_write32(*p, v);
	*p += 4;
}

static void _put64(uint8_t** p, uint64_t v) {
	_put32(p, (uint32_t) v);
	_put32(p, (uint32_t) (v >> 32));
}

static uint8_t _take8(const uint8_t** p) {
	return *(*p)++;
}

static uint16_t _take16(const uint8_t** p) {
	uint16_t v = _take8(p);
	return v | (uint16_t) (_take8(p) << 8);
}

static uint32_t _take32(const uint8_t** p) {
	uint32_t v = _read32(*p);
	*p += 4;
	return v;
}

static uint64_t _take64(const uint8_t** p) {
	uint64_t v = _take32(p);
	return v | ((uint64_t) _take32(p) << 32);
}

static bool GBASIONetlinkInit(struct GBASIODriver* driver);
static void GBASIONetlinkDeinit(struct GBASIODriver* driver);
static void GBASIONetlinkReset(struct GBASIODriver* driver);
static void GBASIONetlinkSetMode(struct GBASIODriver* driver, enum GBASIOMode mode);
static bool GBASIONetlinkHandlesMode(struct GBASIODriver* driver, enum GBASIOMode mode);
static int GBASIONetlinkConnectedDevices(struct GBASIODriver* driver);
static int GBASIONetlinkDeviceId(struct GBASIODriver* driver);
static uint16_t GBASIONetlinkWriteSIOCNT(struct GBASIODriver* driver, uint16_t value);
static uint16_t GBASIONetlinkWriteRCNT(struct GBASIODriver* driver, uint16_t value);
static bool GBASIONetlinkStart(struct GBASIODriver* driver);
static void GBASIONetlinkFinishMultiplayer(struct GBASIODriver* driver, uint16_t data[4]);
static uint8_t GBASIONetlinkFinishNormal8(struct GBASIODriver* driver);
static uint32_t GBASIONetlinkFinishNormal32(struct GBASIODriver* driver);
static uint32_t GBASIONetlinkDriverId(const struct GBASIODriver* driver);
static bool GBASIONetlinkLoadState(struct GBASIODriver* driver, const void* state, size_t size);
static void GBASIONetlinkSaveState(struct GBASIODriver* driver, void** state, size_t* size);
static void _netlinkEvent(struct mTiming* timing, void* context, uint32_t cyclesLate);
static void _joyQueueEvent(struct mTiming* timing, void* context, uint32_t cyclesLate);
static void _frameEndEvent(struct mTiming* timing, void* context, uint32_t cyclesLate);
static void _queueEvent(struct mTiming* timing, void* context, uint32_t cyclesLate);
static void _updateReady(struct GBASIONetlink* nl);
static void _send(struct GBASIONetlink* nl, uint64_t tick, uint8_t type, uint32_t a, uint32_t b);
static void _sendTo(struct GBASIONetlink* nl, uint64_t tick, unsigned to, uint8_t type, uint32_t a, uint32_t b);
static uint32_t _stateToken(struct GBASIONetlink* nl);
static void _updateMultibootReady(struct GBASIONetlink* nl);
static uint64_t _commitTick(struct GBASIONetlink* nl);
static uint64_t _schedulingGrain(struct GBASIONetlink* nl, enum GBASIOMode mode, uint64_t now);
static void _finishEvent(struct GBASIONetlink* nl, uint64_t now, uint32_t cyclesLate);

static uint64_t _now(struct GBASIONetlink* nl) {
	int32_t raw = mTimingCurrentTime(&nl->d.p->p->timing);
	int32_t delta;

	if (!nl->haveRaw) {
		nl->haveRaw = true;
		nl->lastRaw = raw;
		return nl->nowBase;
	}

	/* Signed, so a wrap is one more step forward. */
	delta = raw - nl->lastRaw;
	nl->lastRaw = raw;
	if (delta > 0) {
		nl->nowBase += (uint64_t) delta;
	}
	return nl->nowBase;
}

/* The cable's membership changed. Called from every path that refreshes it. */
static void _peersChanged(struct GBASIONetlink* nl) {
	/* Forget the peers: slots may now be other machines. */
	memset(nl->peerModes, 0, sizeof(nl->peerModes));
	nl->peerModesSeen = 0;
	memset(nl->peerLines, 0, sizeof(nl->peerLines));
	nl->peerLinesSeen = 0;
	nl->peerModeAcks = 0;
	nl->peerLineAcks = 0;
	nl->peerCartridges = 0;
	nl->peerCartridgesSeen = 0;
	nl->peerMultibootReady = 0;
	nl->multibootReady = false;
	nl->stateGeneration = (nl->stateGeneration + 1) & ~STATE_TOKEN_FLAGS;
	if (nl->stateGeneration == 0) {
		++nl->stateGeneration;
	}
	nl->nextStateAnnounce = 0;

	if (nl->attached) {
		/* Announce mode and lines again for new peers. */
		_send(nl, _commitTick(nl), NL_MODE, (uint32_t) nl->mode, _stateToken(nl));
		_send(nl, _commitTick(nl), NL_LINES, nl->lines, _stateToken(nl));
	}

	/* The party size sets the multiplayer grain. Changed only while nothing is in
	 * flight. */
	if (!nl->transferActive && !nl->pendingStart) {
		nl->syncGrain = _schedulingGrain(nl, nl->mode, _now(nl));
	}

	_updateReady(nl);
}

/* The word this machine sends in the current mode, latched at the transfer's
 * start. */
static uint32_t _localWord(struct GBASIONetlink* nl) {
	struct GBA* gba = nl->d.p->p;
	switch (nl->mode) {
	case GBA_SIO_NORMAL_8:
		return gba->memory.io[GBA_REG(SIODATA8)] & 0xFF;
	case GBA_SIO_NORMAL_32:
		return (uint32_t) gba->memory.io[GBA_REG(SIODATA32_LO)] |
		       ((uint32_t) gba->memory.io[GBA_REG(SIODATA32_HI)] << 16);
	default:
		return gba->memory.io[GBA_REG(SIOMLT_SEND)];
	}
}

/* Where this machine's word is kept, and where a peer's arrives. */
static void _storeWord(struct GBASIONetlink* nl, unsigned index, uint32_t word) {
	if (index >= MAX_GBAS) {
		return;
	}
	if (nl->mode == GBA_SIO_MULTI) {
		nl->multiData[index] = (uint16_t) word;
	} else {
		nl->normalData[index] = word;
	}
	nl->received |= 1u << index;
}

/* Reads the membership; true when it changed. */
static bool _readPeers(struct GBASIONetlink* nl) {
	unsigned was = nl->peers;
	/* The seat can change without the count changing. */
	int was_id = nl->selfId;
	unsigned count = 0;
	int id = nl->link->peers(nl->handle, &count);
	if (id < 0) {
		nl->selfId = 0;
		nl->peers = 0;
		return was != 0;
	}
	nl->selfId = id;
	nl->peers = count;

	/* A GBA link carries at most four. */
	if (nl->peers > MAX_GBAS || nl->selfId >= MAX_GBAS) {
		mLOG(GBA_SIO, WARN, "Link has %u machines on it; a GBA link cable carries %i", nl->peers, MAX_GBAS);
		nl->peers = 0;
		nl->selfId = 0;
	}

	/* A renumber changes SIOCNT's id and slave bits and which machine each slot
	 * is, as a count change does. */
	return nl->peers != was || nl->selfId != was_id;
}

static void _refreshPeers(struct GBASIONetlink* nl) {
	if (_readPeers(nl)) {
		_peersChanged(nl);
	}
}

/* The GameCube port's membership: whether a GameCube is on its lead, and
 * this port's index there, which a reply carries. Returns whether either
 * changed. */
static bool _readJoyPeers(struct GBASIONetlink* nl) {
	unsigned wasIndex = nl->joyIndex;
	unsigned wasPeers = nl->joyPeers;
	unsigned count = 0;
	int id = nl->joyAttached ? nl->link->peers(nl->joyHandle, &count) : -1;
	if (id < 0) {
		nl->joyIndex = 0;
		nl->joyPeers = 0;
	} else {
		nl->joyIndex = (unsigned) id;
		nl->joyPeers = count;
	}
	return nl->joyIndex != wasIndex || nl->joyPeers != wasPeers;
}

static void _send(struct GBASIONetlink* nl, uint64_t tick, uint8_t type, uint32_t a, uint32_t b) {
	_sendTo(nl, tick, RETRO_LINK_BROADCAST, type, a, b);
}

static bool _transferPhaseActive(struct GBASIONetlink* nl, uint64_t now) {
	return nl->transferActive || nl->pendingStart || now < nl->activeUntil;
}

static uint64_t _schedulingGrain(struct GBASIONetlink* nl, enum GBASIOMode mode, uint64_t now) {
	if (nl->peers >= 2 && !_transferPhaseActive(nl, now)) {
		return NETLINK_CONNECTED_IDLE_GRAIN;
	}
	return _grainForMode(nl, mode);
}

static uint32_t _stateToken(struct GBASIONetlink* nl) {
	uint32_t token = nl->stateGeneration & ~STATE_TOKEN_FLAGS;
	if (nl->d.p && nl->d.p->p && nl->d.p->p->memory.romSize > 0) {
		token |= STATE_TOKEN_CARTRIDGE;
	}
	if (nl->multibootReady) {
		token |= STATE_TOKEN_MULTIBOOT_READY;
	}
	return token;
}

static void _updateMultibootReady(struct GBASIONetlink* nl) {
	if (nl->multibootReady || !nl->attached || !nl->d.p || !nl->d.p->p ||
	    nl->d.p->p->memory.romSize > 0 || !nl->d.p->p->cpu) {
		return;
	}
	uint32_t pc = nl->d.p->p->cpu->gprs[ARM_PC];
	if (pc < GBA_BASE_EWRAM || pc >= GBA_BASE_ROM0) {
		return;
	}
	nl->multibootReady = true;
	nl->stateGeneration = (nl->stateGeneration + 1) & ~STATE_TOKEN_FLAGS;
	if (nl->stateGeneration == 0) {
		nl->stateGeneration = 1;
	}
	nl->peerModeAcks = 0;
	nl->peerLineAcks = 0;
	_send(nl, _commitTick(nl), NL_MODE, (uint32_t) nl->mode, _stateToken(nl));
	_send(nl, _commitTick(nl), NL_LINES, nl->lines, _stateToken(nl));
}

/* A call the header does not allow here. */
static void _outsideFrame(const char* call) {
	mLOG(GBA_SIO, ERROR, "netlink: %s outside the frame", call);
}

static void _hold(struct GBASIONetlink* nl, uint64_t tick, unsigned to, const uint8_t* msg) {
	struct GBASIONetlinkHeldSend* held;
	if (nl->heldCount >= GBA_NETLINK_MAX_HELD) {
		mLOG(GBA_SIO, ERROR, "netlink: more than %i sends held outside the frame", GBA_NETLINK_MAX_HELD);
		return;
	}
	held = &nl->held[nl->heldCount++];
	held->tick = tick;
	held->to = to;
	memcpy(held->message, msg, NL_MSG_SIZE);
}

static void _sendTo(struct GBASIONetlink* nl, uint64_t tick, unsigned to, uint8_t type, uint32_t a, uint32_t b) {
	uint8_t msg[NL_MSG_SIZE];
	memset(msg, 0, sizeof(msg));
	msg[0] = type;
	msg[1] = (uint8_t) nl->selfId;
	_write32(&msg[4], a);
	_write32(&msg[8], b);
	/* Outside a frame: held for the next frame-start advance. */
	if (nl->frame != GBA_NETLINK_IN_FRAME) {
		_hold(nl, tick, to, msg);
		return;
	}
	if (tick < nl->publishedSafeUntil) {
		mLOG(GBA_SIO, ERROR, "netlink: stamp %" PRIu64 " below the promise, %" PRIu64, tick, nl->publishedSafeUntil);
	}
	nl->link->send_msg(nl->handle, tick, to, msg, sizeof(msg));
}

/* In the order asked, none below the promise just published. */
static void _sendHeld(struct GBASIONetlink* nl) {
	unsigned i;
	for (i = 0; i < nl->heldCount; ++i) {
		struct GBASIONetlinkHeldSend* held = &nl->held[i];
		uint64_t tick = held->tick < nl->publishedSafeUntil ? nl->publishedSafeUntil : held->tick;
		nl->link->send_msg(nl->handle, tick, held->to, held->message, NL_MSG_SIZE);
	}
	nl->heldCount = 0;
}

/* The lower of the two ports' latest grants, which is how far the machine
 * may run. */
static uint64_t _lowGrant(const struct GBASIONetlink* nl) {
	return nl->joyGrant < nl->grant ? nl->joyGrant : nl->grant;
}

/* The machine's tick, clamped to the grant and the frame-end tick. */
static uint64_t _reported(const struct GBASIONetlink* nl, uint64_t now) {
	uint64_t local = now < nl->frameEnd ? now : nl->frameEnd;
	uint64_t grant = _lowGrant(nl);
	if (grant != RETRO_LINK_UNBOUNDED && grant < local) {
		local = grant;
	}
	return local;
}

/* The GameCube port's promise. A command not yet received lands at or after
 * the port's latest grant, or where the port stands when nothing bounds it,
 * and one received lands at its landing tick. None is answered sooner than
 * the shortest reply after it lands. */
static uint64_t _joySafe(const struct GBASIONetlink* nl, uint64_t local) {
	uint64_t from = nl->joyGrant == RETRO_LINK_UNBOUNDED ? local : nl->joyGrant;
	uint64_t safe;
	if (nl->joyQueueCount && nl->joyQueue[0].tick < from) {
		from = nl->joyQueue[0].tick;
	}
	safe = from + JOY_REPLY_MIN_CYCLES;
	return safe > nl->joyPublishedSafeUntil ? safe : nl->joyPublishedSafeUntil;
}

/* Makes the advance nl->advance holds and takes its grants. Returns the
 * lower grant. */
static uint64_t _makeAdvance(struct GBASIONetlink* nl, uint32_t* wakeFlags) {
	struct retro_link_wait waits[2];
	struct retro_link_wait* list[2];
	uint64_t grant;
	unsigned i;

	for (i = 0; i < nl->advanceCount; ++i) {
		waits[i].handle = i ? nl->joyHandle : nl->handle;
		waits[i].local_tick = nl->advance[i].local;
		waits[i].safe_tick = nl->advance[i].safe;
		waits[i].request_tick = nl->advance[i].request;
		waits[i].grant = RETRO_LINK_UNBOUNDED;
		waits[i].wake_flags = nl->advance[i].wake;
		list[i] = &waits[i];
	}
	nl->advancing = true;
	nl->link->advance_multi(list, nl->advanceCount);
	nl->advancing = false;

	nl->grant = waits[0].grant;
	nl->joyGrant = nl->advanceCount > 1 ? waits[1].grant : RETRO_LINK_UNBOUNDED;
	if (wakeFlags) {
		*wakeFlags = waits[0].wake_flags | (nl->advanceCount > 1 ? waits[1].wake_flags : RETRO_LINK_WAKE_NONE);
	}
	grant = _lowGrant(nl);
	if (grant == RETRO_LINK_UNBOUNDED) {
		nl->eventLimit = RETRO_LINK_UNBOUNDED;
	} else {
		uint64_t now = _now(nl);
		nl->eventLimit = grant > now ? grant : now + 1;
	}
	return grant;
}

/* Every attached port in one advance_multi. `sioSafe` becomes the link
 * cable's promise. Each request is clamped to the frame end and the promises
 * of the ports on a bus. Returns the lower grant. */
static uint64_t _advanceAll(struct GBASIONetlink* nl, uint64_t local, uint64_t sioSafe, uint64_t request, uint32_t* wakeFlags) {
	uint32_t ask = wakeFlags ? RETRO_LINK_WAKE_MESSAGE | RETRO_LINK_WAKE_TOPOLOGY | RETRO_LINK_WAKE_DETACHED : RETRO_LINK_WAKE_NONE;
	uint64_t bound;

	if (nl->frame == GBA_NETLINK_AT_EDGE) {
		_outsideFrame("advance");
	}
	if (nl->reportedLocalKnown && local < nl->reportedLocal) {
		mLOG(GBA_SIO, ERROR, "netlink: local tick %" PRIu64 " below the last, %" PRIu64, local, nl->reportedLocal);
	}
	if (sioSafe < nl->publishedSafeUntil) {
		mLOG(GBA_SIO, ERROR, "netlink: safe tick %" PRIu64 " below the promise, %" PRIu64, sioSafe, nl->publishedSafeUntil);
	} else {
		nl->publishedSafeUntil = sioSafe;
	}
	if (request > nl->frameEnd) {
		mLOG(GBA_SIO, ERROR, "netlink: request %" PRIu64 " past %" PRIu64, request, nl->frameEnd);
	}
	nl->reportedLocal = local;
	nl->reportedLocalKnown = true;
	if (nl->joyAttached) {
		nl->joyPublishedSafeUntil = _joySafe(nl, local);
	}

	bound = request < nl->frameEnd ? request : nl->frameEnd;
	if (nl->peers > 0 && nl->publishedSafeUntil < bound) {
		bound = nl->publishedSafeUntil;
	}
	if (nl->joyAttached && nl->joyPeers > 0 && nl->joyPublishedSafeUntil < bound) {
		bound = nl->joyPublishedSafeUntil;
	}

	nl->advance[0].local = local;
	nl->advance[0].safe = sioSafe;
	nl->advance[0].request = nl->publishedSafeUntil < bound ? nl->publishedSafeUntil : bound;
	nl->advance[0].wake = ask;
	nl->advanceCount = 1;
	if (nl->joyAttached) {
		nl->advance[1].local = local;
		nl->advance[1].safe = nl->joyPublishedSafeUntil;
		nl->advance[1].request = nl->joyPublishedSafeUntil < bound ? nl->joyPublishedSafeUntil : bound;
		nl->advance[1].wake = ask;
		nl->advanceCount = 2;
	}
	return _makeAdvance(nl, wakeFlags);
}

/* Inside a frame the link event falls due no later than the grant. */
static void _bookLinkEvent(struct GBASIONetlink* nl, int32_t step) {
	struct mTiming* timing = &nl->d.p->p->timing;
	uint64_t grant = _lowGrant(nl);
	if (nl->frame == GBA_NETLINK_IN_FRAME && grant != RETRO_LINK_UNBOUNDED) {
		uint64_t now = _now(nl);
		if (grant <= now) {
			/* Finishing an instruction past the grant. */
			step = 1;
			if (nl->eventLimit < now + 1) {
				nl->eventLimit = now + 1;
			}
		} else if (grant - now < (uint64_t) step) {
			step = (int32_t) (grant - now);
		}
	}
	mTimingDeschedule(timing, &nl->event);
	mTimingSchedule(timing, &nl->event, step);
}

/* The earliest tick this core may originate anything at: its promise. */
static uint64_t _commitTick(struct GBASIONetlink* nl) {
	uint64_t commit = _now(nl) + nl->syncGrain;
	return commit < nl->publishedSafeUntil ? nl->publishedSafeUntil : commit;
}

static void _scheduleFinish(struct GBASIONetlink* nl, uint64_t finishTick) {
	struct GBASIO* sio = nl->d.p;
	uint64_t now = _now(nl);
	int32_t delay = (finishTick > now) ? (int32_t) (finishTick - now) : 1;

	nl->transferActive = true;
	nl->finishTick = finishTick;
	sio->siocnt |= 0x80; /* busy */
	mTimingDeschedule(&sio->p->timing, &sio->completeEvent);
	mTimingSchedule(&sio->p->timing, &sio->completeEvent, delay);
}

static void _handleMessage(struct GBASIONetlink* nl, const uint8_t* msg, uint64_t tick, unsigned from) {

	switch (msg[0]) {
	case NL_MODE:
		if (from < MAX_GBAS) {
			uint32_t token = _read32(&msg[8]);
			nl->peerModes[from] = (enum GBASIOMode) _read32(&msg[4]);
			nl->peerModesSeen |= 1u << from;
			nl->peerCartridgesSeen |= 1u << from;
			if (token & STATE_TOKEN_CARTRIDGE) {
				nl->peerCartridges |= 1u << from;
			} else {
				nl->peerCartridges &= ~(1u << from);
			}
			if (token & STATE_TOKEN_MULTIBOOT_READY) {
				nl->peerMultibootReady |= 1u << from;
			} else {
				nl->peerMultibootReady &= ~(1u << from);
			}
			_sendTo(nl, _commitTick(nl), from, NL_STATE_ACK, 1, token);
			_updateReady(nl);

			/* Mode agreement sets the grain; only while nothing is in flight. */
			if (!nl->transferActive && !nl->pendingStart) {
				nl->syncGrain = _grainForMode(nl, nl->mode);
			}
		}
		break;
	case NL_XFER_START:
		nl->activeUntil = _now(nl) + NETLINK_ACTIVE_HOLD;
		if (nl->mode == GBA_SIO_MULTI && nl->selfId == 0) {
			/* Only the clock owner starts a multiplayer transfer; in normal mode, the
			 * unit driving SC. */
			break;
		}
		nl->received = 0;
		memset(nl->multiData, 0xFF, sizeof(nl->multiData));
		memset(nl->normalData, 0xFF, sizeof(nl->normalData));

		/* The child's word is latched at the transfer's start tick, not here. */
		nl->pendingStart = true;
		nl->pendingTick = tick;
		_scheduleFinish(nl, tick + (uint64_t) _read32(&msg[4]));
		break;
	case NL_LINES:
		if (from < MAX_GBAS) {
			nl->peerLines[from] = (uint8_t) _read32(&msg[4]);
			nl->peerLinesSeen |= 1u << from;
			_sendTo(nl, _commitTick(nl), from, NL_STATE_ACK, 2, _read32(&msg[8]));
		}
		break;
	case NL_STATE_ACK:
		if (from < MAX_GBAS && _read32(&msg[8]) == _stateToken(nl)) {
			if (_read32(&msg[4]) & 1) {
				nl->peerModeAcks |= 1u << from;
			}
			if (_read32(&msg[4]) & 2) {
				nl->peerLineAcks |= 1u << from;
			}
		}
		break;
	case NL_XFER_DATA:
		nl->activeUntil = _now(nl) + NETLINK_ACTIVE_HOLD;
		_storeWord(nl, from, _read32(&msg[4]));
		break;
	default:
		break;
	}
}

/* Maintain SIOCNT's read-only ready bit (SD), and the id and slave bits. */
static void _updateReady(struct GBASIONetlink* nl) {
	struct GBASIO* sio = nl->d.p;
	bool ready;

	if (!sio || nl->mode != GBA_SIO_MULTI) {
		return;
	}

	/* SD is pulled up and nothing here pulls it low, as with no driver. */
	ready = true;

	mLOG(GBA_SIO, DEBUG, "netlink: ready=%i (mode %i, peers %u, id %i)",
	     (int) ready, (int) nl->mode, nl->peers, nl->selfId);
	sio->siocnt = GBASIOMultiplayerSetReady(sio->siocnt, ready);
	sio->rcnt = GBASIORegisterRCNTSetSd(sio->rcnt, ready);

	/* Id and slave bits as GBASIOWriteSIOCNT derives them, kept current between
	 * writes so a cable seated mid-session is seen. */
	sio->siocnt = GBASIOMultiplayerSetId(sio->siocnt, nl->selfId);
	sio->siocnt = GBASIOMultiplayerSetSlave(sio->siocnt, nl->selfId || nl->peers < 2);
}

/* Answer a JOY bus command through GBASIOJOYSendCommand. The reply is stamped
 * at the command's landing tick plus its time on the wire; an unknown command
 * gets an empty reply after the shortest reply time. */
static void _answerJoy(struct GBASIONetlink* nl, const uint8_t* msg, uint64_t landing) {
	uint8_t buffer[8];
	uint8_t reply[NL_MSG_SIZE];
	uint8_t command = msg[4];
	uint64_t stamp;
	int sent;

	memset(buffer, 0, sizeof(buffer));
	memcpy(buffer, &msg[5], 4);

	switch (command) {
	case JOY_RESET:
	case JOY_POLL:
		stamp = landing + JOY_REPLY_CYCLES(3);
		break;
	case JOY_TRANS:
		stamp = landing + JOY_REPLY_CYCLES(5);
		break;
	case JOY_RECV:
		stamp = landing + JOY_REPLY_CYCLES(1);
		break;
	default:
		stamp = landing + JOY_REPLY_MIN_CYCLES;
		break;
	}

	sent = GBASIOJOYSendCommand(&nl->d, (enum GBASIOJOYCommand) command, buffer);
	if (sent < 0) {
		sent = 0;
	}
	if (sent > 5) {
		sent = 5;
	}

	memset(reply, 0, sizeof(reply));
	reply[0] = NL_JOY_REPLY;
	reply[1] = (uint8_t) nl->joyIndex;
	reply[4] = (uint8_t) sent;
	memcpy(&reply[5], buffer, (size_t) sent);
	if (stamp < nl->joyPublishedSafeUntil) {
		mLOG(GBA_SIO, ERROR, "netlink: JOY reply stamp %" PRIu64 " below the promise, %" PRIu64, stamp, nl->joyPublishedSafeUntil);
	}
	nl->link->send_msg(nl->joyHandle, stamp, RETRO_LINK_BROADCAST, reply, sizeof(reply));
}

static void _latchPendingStart(struct GBASIONetlink* nl) {
	uint32_t word;
	uint64_t now = _now(nl);
	if (!nl->pendingStart || now < nl->pendingTick || now < nl->wordReadyTick) {
		return;
	}

	nl->pendingStart = false;
	word = _localWord(nl);
	_storeWord(nl, (unsigned) nl->selfId, word);
	_send(nl, _commitTick(nl), NL_XFER_DATA, word, 0);
}


/* Books a queue's event at its earliest landing. */
static void _bookQueue(struct GBASIONetlink* nl, struct mTimingEvent* event, const struct GBASIONetlinkQueued* queue, unsigned count) {
	struct mTiming* timing = &nl->d.p->p->timing;
	uint64_t now;
	mTimingDeschedule(timing, event);
	if (!count) {
		return;
	}
	now = _now(nl);
	mTimingSchedule(timing, event, queue[0].tick > now ? (int32_t) (queue[0].tick - now) : 0);
}

/* Stable: after every message landing no later. */
static void _queueMessage(struct GBASIONetlinkQueued* queue, unsigned* count, uint64_t tick, unsigned from, const uint8_t* msg) {
	unsigned i;
	if (*count >= GBA_NETLINK_MAX_QUEUED) {
		mLOG(GBA_SIO, ERROR, "netlink: more than %i messages waiting to land", GBA_NETLINK_MAX_QUEUED);
		return;
	}
	i = *count;
	while (i > 0 && (queue[i - 1].tick > tick || (queue[i - 1].tick == tick && queue[i - 1].from > from))) {
		queue[i] = queue[i - 1];
		--i;
	}
	queue[i].tick = tick;
	queue[i].from = from;
	memcpy(queue[i].message, msg, NL_MSG_SIZE);
	++*count;
}

/* Takes every message the last advance made receivable. Each is applied at
 * its landing tick, not now. */
static void _pump(struct GBASIONetlink* nl) {
	uint8_t msg[NL_MSG_SIZE];
	uint64_t tick;
	unsigned from;
	size_t len;
	bool queued = false;

	if (nl->frame == GBA_NETLINK_AT_EDGE) {
		_outsideFrame("recv_msg");
		return;
	}

	for (;;) {
		len = sizeof(msg);
		if (!nl->link->recv_msg(nl->handle, &tick, &from, msg, &len)) {
			if (!len) {
				break;
			}
			/* Too long for any kind: dropped. */
			if (!nl->link->recv_msg(nl->handle, &tick, &from, NULL, &len)) {
				break;
			}
			continue;
		}
		if (len == NL_MSG_SIZE) {
			_queueMessage(nl->queue, &nl->queueCount, tick, from, msg);
			queued = true;
		}
	}
	if (queued) {
		_bookQueue(nl, &nl->queueEvent, nl->queue, nl->queueCount);
	}
}

/* The same for the GameCube port, kept apart because the two ports carry
 * different protocols and must never be read as one another. Each command is
 * answered at its landing tick. */
static void _pumpJoy(struct GBASIONetlink* nl) {
	uint8_t msg[NL_MSG_SIZE];
	uint64_t tick;
	unsigned from;
	size_t len;
	bool queued = false;

	if (!nl->joyAttached) {
		return;
	}
	if (nl->frame == GBA_NETLINK_AT_EDGE) {
		_outsideFrame("recv_msg");
		return;
	}

	for (;;) {
		len = sizeof(msg);
		if (!nl->link->recv_msg(nl->joyHandle, &tick, &from, msg, &len)) {
			if (!len) {
				break;
			}
			mLOG(GBA_SIO, WARN, "netlink: dropped a %u-byte message on the GameCube port", (unsigned) len);
			if (!nl->link->recv_msg(nl->joyHandle, &tick, &from, NULL, &len)) {
				break;
			}
			continue;
		}
		if (len == NL_MSG_SIZE && msg[0] == NL_JOY_CMD) {
			_queueMessage(nl->joyQueue, &nl->joyQueueCount, tick, from, msg);
			queued = true;
		}
	}
	if (queued) {
		_bookQueue(nl, &nl->joyQueueEvent, nl->joyQueue, nl->joyQueueCount);
	}
}

static void _queueEvent(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBASIONetlink* nl = context;
	uint64_t now;
	UNUSED(cyclesLate);

	if (!nl->attached) {
		return;
	}
	/* Applying a message may send, which waits for the next frame. */
	if (nl->frame != GBA_NETLINK_IN_FRAME) {
		if (nl->frame == GBA_NETLINK_AT_EDGE) {
			_outsideFrame("message event");
		}
		mTimingSchedule(timing, &nl->queueEvent, 1);
		return;
	}

	/* Each one that has landed, those inside the instruction just finished
	 * included. */
	now = _now(nl);
	while (nl->queueCount && nl->queue[0].tick <= now) {
		struct GBASIONetlinkQueued landed = nl->queue[0];
		--nl->queueCount;
		memmove(&nl->queue[0], &nl->queue[1], nl->queueCount * sizeof(nl->queue[0]));
		_handleMessage(nl, landed.message, landed.tick, landed.from);
		_latchPendingStart(nl);
	}
	_bookQueue(nl, &nl->queueEvent, nl->queue, nl->queueCount);
}

static void _joyQueueEvent(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBASIONetlink* nl = context;
	uint64_t now;
	UNUSED(cyclesLate);

	if (!nl->joyAttached) {
		return;
	}
	/* A command is answered by a send, which waits for the next frame. */
	if (nl->frame != GBA_NETLINK_IN_FRAME) {
		if (nl->frame == GBA_NETLINK_AT_EDGE) {
			_outsideFrame("JOY command event");
		}
		mTimingSchedule(timing, &nl->joyQueueEvent, 1);
		return;
	}

	now = _now(nl);
	while (nl->joyQueueCount && nl->joyQueue[0].tick <= now) {
		struct GBASIONetlinkQueued landed = nl->joyQueue[0];
		--nl->joyQueueCount;
		memmove(&nl->joyQueue[0], &nl->joyQueue[1], nl->joyQueueCount * sizeof(nl->joyQueue[0]));
		_answerJoy(nl, landed.message, landed.tick);
	}
	_bookQueue(nl, &nl->joyQueueEvent, nl->joyQueue, nl->joyQueueCount);
}

/* This machine's data lines as the cable leaves them: SI from the peer's SO,
 * SC and SD low if any unit pulls them low, undriven lines high. */
static uint16_t _wireLines(struct GBASIONetlink* nl, uint16_t value) {
	unsigned i;
	bool sc = true;
	bool sd = true;
	bool si = true;

	/* This machine's own contribution to the shared lines. */
	if (value & (1 << 4)) {         /* SC driven */
		sc = sc && !!(value & (1 << 0));
	}
	if (value & (1 << 5)) {         /* SD driven */
		sd = sd && !!(value & (1 << 1));
	}

	for (i = 0; i < MAX_GBAS; ++i) {
		uint8_t peer;
		if (!(nl->peerLinesSeen & (1u << i)) || (int) i == nl->selfId) {
			continue;
		}
		peer = nl->peerLines[i];
		if (peer & (1 << 4)) {
			sc = sc && !!(peer & (1 << 0));
		}
		if (peer & (1 << 5)) {
			sd = sd && !!(peer & (1 << 1));
		}
		/* SI from the unit driving SO into it. */
		if (peer & (1 << 7)) {
			si = si && !!(peer & (1 << 3));
		}
	}

	/* Driven lines read back what this machine wrote. */
	if (!(value & (1 << 4))) {
		value = (value & ~(uint16_t) (1 << 0)) | (sc ? (1 << 0) : 0);
	}
	if (!(value & (1 << 5))) {
		value = (value & ~(uint16_t) (1 << 1)) | (sd ? (1 << 1) : 0);
	}
	if (!(value & (1 << 6))) {
		value = (value & ~(uint16_t) (1 << 2)) | (si ? (1 << 2) : 0);
	}
	return value;
}

void GBASIONetlinkCreate(struct GBASIONetlink* nl, const struct retro_link_interface* link, unsigned port) {
	memset(nl, 0, sizeof(*nl));
	nl->d.init = GBASIONetlinkInit;
	nl->d.deinit = GBASIONetlinkDeinit;
	nl->d.reset = GBASIONetlinkReset;
	nl->d.setMode = GBASIONetlinkSetMode;
	nl->d.handlesMode = GBASIONetlinkHandlesMode;
	nl->d.connectedDevices = GBASIONetlinkConnectedDevices;
	nl->d.deviceId = GBASIONetlinkDeviceId;
	nl->d.writeSIOCNT = GBASIONetlinkWriteSIOCNT;
	nl->d.writeRCNT = GBASIONetlinkWriteRCNT;
	nl->d.start = GBASIONetlinkStart;
	nl->d.finishMultiplayer = GBASIONetlinkFinishMultiplayer;
	nl->d.finishNormal8 = GBASIONetlinkFinishNormal8;
	nl->d.finishNormal32 = GBASIONetlinkFinishNormal32;
	nl->d.driverId = GBASIONetlinkDriverId;
	nl->d.loadState = GBASIONetlinkLoadState;
	nl->d.saveState = GBASIONetlinkSaveState;

	nl->event.context = nl;
	nl->event.name = "GBA SIO Netlink";
	nl->event.callback = _netlinkEvent;
	nl->event.priority = 0x80;

	/* Priority 0: the other events due at the frame-end tick belong to the
	 * next frame. */
	nl->frameEndEvent.context = nl;
	nl->frameEndEvent.name = "GBA SIO Netlink Frame End";
	nl->frameEndEvent.callback = _frameEndEvent;
	nl->frameEndEvent.priority = 0;
	/* A message landing at the link event's tick is applied before it. */
	nl->queueEvent.context = nl;
	nl->queueEvent.name = "GBA SIO Netlink Messages";
	nl->queueEvent.callback = _queueEvent;
	nl->queueEvent.priority = 0x7F;
	nl->joyQueueEvent.context = nl;
	nl->joyQueueEvent.name = "GBA JOY Netlink Commands";
	nl->joyQueueEvent.callback = _joyQueueEvent;
	nl->joyQueueEvent.priority = 0x7F;
	nl->frame = GBA_NETLINK_AT_EDGE;
	nl->grant = RETRO_LINK_UNBOUNDED;
	nl->joyGrant = RETRO_LINK_UNBOUNDED;
	nl->eventLimit = RETRO_LINK_UNBOUNDED;

	nl->link = link;
	nl->port = port;
	/* The GameCube lead's port sits beside the link cable's. */
	nl->joyPort = port + 1;
	nl->syncGrain = NETLINK_GRAIN;
	nl->publishedSafeUntil = 0;
	nl->activeUntil = 0;
	nl->wordReadyTick = 0;
	nl->mode = (enum GBASIOMode) -1;
	memset(nl->multiData, 0xFF, sizeof(nl->multiData));
}

void GBASIONetlinkDestroy(struct GBASIONetlink* nl) {
	if (nl->attached && nl->link) {
		nl->link->detach(nl->handle);
		nl->attached = false;
	}
	if (nl->joyAttached && nl->link) {
		nl->link->detach(nl->joyHandle);
		nl->joyAttached = false;
	}
}

static bool GBASIONetlinkInit(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	if (!nl->link) {
		return false;
	}

	nl->handle = nl->link->attach(nl->port, NETLINK_PROTOCOL, GBA_ARM7TDMI_FREQUENCY);
	if (!nl->handle) {
		return false;
	}
	nl->attached = true;
	_refreshPeers(nl);

	/* The GameCube lead's port, alongside the link cable's. Attaching costs
	 * nothing while nothing is cabled to it: an unjoined port bounds no one and
	 * carries nothing, so a handheld that never meets a GameCube is unaffected. */
	nl->joyHandle = nl->link->attach(nl->joyPort, JOYLINK_PROTOCOL, GBA_ARM7TDMI_FREQUENCY);
	if (nl->joyHandle) {
		nl->joyAttached = true;
		_readJoyPeers(nl);
	}

	mTimingSchedule(&driver->p->p->timing, &nl->event, (int32_t) nl->syncGrain);
	return true;
}

static void GBASIONetlinkDeinit(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	mTimingDeschedule(&driver->p->p->timing, &nl->event);
	mTimingDeschedule(&driver->p->p->timing, &nl->frameEndEvent);
	mTimingDeschedule(&driver->p->p->timing, &nl->queueEvent);
	mTimingDeschedule(&driver->p->p->timing, &nl->joyQueueEvent);
	GBASIONetlinkDestroy(nl);
}

static void GBASIONetlinkReset(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	nl->transferActive = false;
	nl->pendingStart = false;
	nl->resume = false;
	nl->wordReadyTick = 0;
	nl->received = 0;
	memset(nl->multiData, 0xFF, sizeof(nl->multiData));

	/* Re-anchor: reset zeroes mGBA's counter, and the link's ticks go on. */
	nl->haveRaw = false;
	nl->linesPublished = false;

	/* The edge is taken from the clock again at the next frame-start advance,
	 * where the port's ticks may move on. Held sends stay held. */
	nl->frameEdgeKnown = false;
	nl->reportedLocalKnown = false;
	nl->grant = RETRO_LINK_UNBOUNDED;
	nl->joyGrant = RETRO_LINK_UNBOUNDED;
	nl->eventLimit = RETRO_LINK_UNBOUNDED;

	/* GBAReset's mTimingClear removed the event. */
	mTimingDeschedule(&driver->p->p->timing, &nl->event);
	mTimingSchedule(&driver->p->p->timing, &nl->event, (int32_t) nl->syncGrain);

	/* Messages for this console are applied after its reset. Every one has
	 * landed already, and the clock is left to anchor at its next reading. */
	mTimingDeschedule(&driver->p->p->timing, &nl->queueEvent);
	if (nl->queueCount) {
		mTimingSchedule(&driver->p->p->timing, &nl->queueEvent, 0);
	}
	mTimingDeschedule(&driver->p->p->timing, &nl->joyQueueEvent);
	if (nl->joyQueueCount) {
		mTimingSchedule(&driver->p->p->timing, &nl->joyQueueEvent, 0);
	}
}

static void GBASIONetlinkSetMode(struct GBASIODriver* driver, enum GBASIOMode mode) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	nl->mode = mode;

	/* The horizon follows the mode; the event is re-booked at the new grain. */
	nl->transferActive = false;
	nl->pendingStart = false;
	nl->wordReadyTick = 0;
	nl->received = 0;
	nl->syncGrain = _schedulingGrain(nl, mode, _now(nl));
	if (nl->d.p && nl->d.p->p) {
		_bookLinkEvent(nl, (int32_t) nl->syncGrain);
	}

	mLOG(GBA_SIO, DEBUG, "netlink: mode -> %i (peers %u, id %i)", (int) mode, nl->peers, nl->selfId);
	if (nl->attached) {
		_refreshPeers(nl);
		_send(nl, _commitTick(nl), NL_MODE, (uint32_t) mode, _stateToken(nl));
		_updateReady(nl);
	}
}

static bool GBASIONetlinkHandlesMode(struct GBASIODriver* driver, enum GBASIOMode mode) {
	UNUSED(driver);
	UNUSED(mode);
	/* Every mode: GBASIOWriteSIOCNT asks deviceId and connectedDevices only of a
	 * driver that handles the mode. start() declines what is not carried. */
	return true;
}

static int GBASIONetlinkConnectedDevices(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	if (nl->mode == GBA_SIO_JOYBUS) {
		/* A GameCube is one device. */
		return nl->joyPeers >= 2 ? 1 : 0;
	}
	/* Cached: the link event refreshes membership each grain. */
	/* mGBA counts the other machines on the cable, not including this one. */
	return nl->peers > 0 ? (int) (nl->peers - 1) : 0;
}

static int GBASIONetlinkDeviceId(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	return nl->selfId;
}

/* Pass-through, as the lockstep driver's are. */
static uint16_t GBASIONetlinkWriteSIOCNT(struct GBASIODriver* driver, uint16_t value) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;

	/* Unlinked, normal mode reads SI high, as with no driver. */
	if ((nl->mode == GBA_SIO_NORMAL_8 || nl->mode == GBA_SIO_NORMAL_32) && nl->peers < 2) {
		value = GBASIONormalFillSi(value);
	}
	return value;
}

static uint16_t GBASIONetlinkWriteRCNT(struct GBASIODriver* driver, uint16_t value) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	uint8_t mine = (uint8_t) (value & 0xFF);

	if (!nl->attached) {
		return value;
	}

	/* Publish on change, and always on the first write. */
	if (mine != nl->lines || !nl->linesPublished) {
		nl->lines = mine;
		nl->linesPublished = true;
		_send(nl, _commitTick(nl), NL_LINES, mine, _stateToken(nl));
	}

	_refreshPeers(nl);

	if (nl->peers < 2) {
		/* No peer: the guest reads back what it wrote, as with no driver. */
		return value;
	}
	return _wireLines(nl, value);
}

static bool GBASIONetlinkStart(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	uint64_t commit;
	uint64_t finish;
	int32_t cycles;

	/* Without a port no frame ever starts, so frame stays at the edge: let
	 * mGBA time the transfer, as it does with no driver. */
	if (!nl->attached) {
		return true;
	}
	/* At an edge only a state load can start one, and the state books its end. */
	if (nl->frame == GBA_NETLINK_AT_EDGE) {
		return false;
	}
	_refreshPeers(nl);

	if (!_carried(nl->mode)) {
		/* UART and JOY are not carried: mGBA times them as unanswered. */
		return true;
	}

	if (nl->peers < 2) {
		/* Nothing on the other end. Let mGBA time the transfer itself and read
		 * back the 0xFFFF an unanswered cable gives. */
		return true;
	}

	if (nl->mode == GBA_SIO_MULTI) {
		if (nl->selfId != 0) {
			mLOG(GBA_SIO, DEBUG, "Secondary player attempted to start a transfer");
			return false;
		}
	} else {
		/* In normal mode the unit driving SC owns the clock. An external-clock
		 * unit waits for the master's start message. */
		/* SC is bit 0; IsInternalSc (bit 1) is the clock speed. */
		if (!GBASIONormalGetSc(nl->d.p->siocnt)) {
			return false;
		}
		/* Any party size: single-cartridge boot uses normal mode with up to three
		 * clients. */
	}
	if (nl->transferActive) {
		mLOG(GBA_SIO, GAME_ERROR, "Transfer restarted unexpectedly");
		return false;
	}
	nl->activeUntil = _now(nl) + NETLINK_ACTIVE_HOLD;
	nl->syncGrain = _grainForMode(nl, nl->mode);

	commit = _commitTick(nl);
	cycles = GBASIOTransferCycles(nl->mode, nl->d.p->siocnt, (int) nl->peers - 1);
	finish = commit + (uint64_t) cycles;

	nl->received = 0;
	memset(nl->multiData, 0xFF, sizeof(nl->multiData));
	memset(nl->normalData, 0xFF, sizeof(nl->normalData));
	_storeWord(nl, (unsigned) nl->selfId, _localWord(nl));

	/* Ticks only mean something in the tick field; the body carries a duration. */
	/* Start, then data, both at the commit tick. */
	_send(nl, commit, NL_XFER_START, (uint32_t) cycles, 0);
	_send(nl, commit, NL_XFER_DATA,
	      nl->mode == GBA_SIO_MULTI ? nl->multiData[nl->selfId] : nl->normalData[nl->selfId], 0);

	/* Completes at the tick the peers were told. */
	_scheduleFinish(nl, finish);
	return false;
}

static void GBASIONetlinkFinishMultiplayer(struct GBASIODriver* driver, uint16_t data[4]) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	unsigned i;

	if (nl->peers < 2) {
		nl->transferActive = false;
		memset(data, 0xFF, sizeof(uint16_t) * 4);
		return;
	}

	for (i = 0; i < 4; ++i) {
		bool have = i < MAX_GBAS && (nl->received & (1u << i));
		data[i] = have ? nl->multiData[i] : 0xFFFF;
	}

	mLOG(GBA_SIO, DEBUG, "netlink: id %i siocnt %04X irq %i busy %i ready %i si %i xfer %04X %04X",
	     nl->selfId, driver->p->siocnt,
	     (int) !!(driver->p->siocnt & 0x4000), (int) !!(driver->p->siocnt & 0x0080),
	     (int) !!(driver->p->siocnt & 0x0008), (int) !!(driver->p->siocnt & 0x0004),
	     data[0], data[1]);

	if (nl->received != ((1u << nl->peers) - 1)) {
		mLOG(GBA_SIO, DEBUG, "netlink: id %i short: got %02X want %02X", nl->selfId, nl->received, (1u << nl->peers) - 1);
	}

	nl->transferActive = false;
	/* Give the child's IRQ handler a grain to write its next word before a later
	 * START latches it. */
	if (nl->selfId != 0) {
		nl->wordReadyTick = _now(nl) + nl->syncGrain;
	}
	nl->received = 0;
	memset(nl->multiData, 0xFF, sizeof(nl->multiData));
}

/* The word on this machine's SI in normal mode. */
static uint32_t _peerWord(struct GBASIONetlink* nl, uint32_t empty) {
	unsigned other;

	if (nl->peers < 2 || nl->mode == GBA_SIO_MULTI) {
		return empty;
	}

	if (nl->peers == 2) {
		/* A pair reads each other's word. */
		other = nl->selfId == 0 ? 1u : 0u;
	} else {
		/* A chain: each unit reads the one before it; the head reads nothing. */
		if (nl->selfId == 0) {
			return empty;
		}
		other = (unsigned) nl->selfId - 1u;
	}
	if (!(nl->received & (1u << other))) {
		mLOG(GBA_SIO, DEBUG, "netlink: normal transfer finished with no answer");
		return empty;
	}
	return nl->normalData[other];
}

static uint8_t GBASIONetlinkFinishNormal8(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	uint8_t data = (uint8_t) _peerWord(nl, 0xFF);
	nl->transferActive = false;
	nl->received = 0;
	return data;
}

static uint32_t GBASIONetlinkFinishNormal32(struct GBASIODriver* driver) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	uint32_t data = _peerWord(nl, 0xFFFFFFFF);
	nl->transferActive = false;
	nl->received = 0;
	return data;
}

static uint32_t GBASIONetlinkDriverId(const struct GBASIODriver* driver) {
	UNUSED(driver);
	return GBA_NETLINK_DRIVER_ID;
}

bool GBASIONetlinkStateValid(const void* state, size_t size) {
	const uint8_t* block = state;
	return size == STATE_SIZE && _read32(block) == STATE_VERSION &&
	       _read32(&block[STATE_QUEUE_OFFSET]) <= GBA_NETLINK_MAX_QUEUED &&
	       _read32(&block[STATE_HELD_OFFSET]) <= GBA_NETLINK_MAX_HELD &&
	       _read32(&block[STATE_JOY_QUEUE_OFFSET]) <= GBA_NETLINK_MAX_QUEUED &&
	       _read32(&block[STATE_ADVANCE_OFFSET + 1]) <= 2;
}

/* At a frame edge or inside the link event's advance. The GameCube port's
 * grant is kept for the next frame-start advance. Makes no link calls. */
static void GBASIONetlinkSaveState(struct GBASIODriver* driver, void** state, size_t* size) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	struct mTiming* timing = &driver->p->p->timing;
	uint32_t booked = 0;
	bool joyBooked;
	bool inAdvance;
	uint8_t* block;
	uint8_t* p;
	unsigned i;

	*state = NULL;
	*size = 0;
	if (!nl->attached) {
		return;
	}
	block = calloc(1, STATE_SIZE);
	if (!block) {
		return;
	}
	p = block;
	_put32(&p, STATE_VERSION);
	_put64(&p, nl->nowBase);
	_put32(&p, (uint32_t) nl->lastRaw);
	_put8(&p, nl->haveRaw);
	_put64(&p, nl->frameEdge);
	_put8(&p, nl->frameEdgeKnown);
	_put64(&p, nl->publishedSafeUntil);
	_put64(&p, nl->syncGrain);
	_put32(&p, (uint32_t) nl->mode);
	/* The membership the state was saved under, compared on a load. */
	_put32(&p, (uint32_t) nl->selfId);
	_put32(&p, nl->peers);
	_put8(&p, nl->lines);
	_put8(&p, nl->linesPublished);
	_put8(&p, nl->transferActive);
	_put8(&p, nl->pendingStart);
	_put64(&p, nl->pendingTick);
	_put64(&p, nl->finishTick);
	_put64(&p, nl->wordReadyTick);
	_put64(&p, nl->activeUntil);
	_put32(&p, nl->received);
	for (i = 0; i < MAX_GBAS; ++i) {
		_put16(&p, nl->multiData[i]);
	}
	for (i = 0; i < MAX_GBAS; ++i) {
		_put32(&p, nl->normalData[i]);
	}
	for (i = 0; i < MAX_GBAS; ++i) {
		_put32(&p, (uint32_t) nl->peerModes[i]);
	}
	_put32(&p, nl->peerModesSeen);
	for (i = 0; i < MAX_GBAS; ++i) {
		_put8(&p, nl->peerLines[i]);
	}
	_put32(&p, nl->peerLinesSeen);
	_put32(&p, nl->peerModeAcks);
	_put32(&p, nl->peerLineAcks);
	_put32(&p, nl->peerCartridges);
	_put32(&p, nl->peerCartridgesSeen);
	_put32(&p, nl->peerMultibootReady);
	_put8(&p, nl->multibootReady);
	_put32(&p, nl->stateGeneration);
	_put64(&p, nl->nextStateAnnounce);
	/* mGBA's state leaves out the word a child or normal-mode unit sends. */
	_put16(&p, driver->p->rcnt);
	_put16(&p, driver->p->siocnt);
	_put16(&p, driver->p->p->memory.io[GBA_REG(SIOMLT_SEND)]);
	/* The cycles until each event falls due; one may be overdue. */
	if (mTimingIsScheduled(timing, &nl->event)) {
		booked |= STATE_BOOKED_LINK;
	}
	if (mTimingIsScheduled(timing, &nl->queueEvent)) {
		booked |= STATE_BOOKED_QUEUE;
	}
	if (mTimingIsScheduled(timing, &driver->p->completeEvent)) {
		booked |= STATE_BOOKED_COMPLETE;
	}
	_put32(&p, booked);
	_put32(&p, (booked & STATE_BOOKED_LINK) ? (uint32_t) mTimingUntil(timing, &nl->event) : 0);
	_put32(&p, (booked & STATE_BOOKED_QUEUE) ? (uint32_t) mTimingUntil(timing, &nl->queueEvent) : 0);
	/* mGBA saves this one booked or not, so its tick is kept either way. */
	_put32(&p, (uint32_t) mTimingUntil(timing, &driver->p->completeEvent));
	if (p - block != STATE_QUEUE_OFFSET) {
		mLOG(GBA_SIO, ERROR, "netlink: state head is %i bytes, not %i", (int) (p - block), STATE_QUEUE_OFFSET);
	}

	_put32(&p, nl->queueCount);
	for (i = 0; i < nl->queueCount; ++i) {
		_put64(&p, nl->queue[i].tick);
		_put32(&p, nl->queue[i].from);
		memcpy(p, nl->queue[i].message, NL_MSG_SIZE);
		p += NL_MSG_SIZE;
	}
	p = &block[STATE_HELD_OFFSET];
	_put32(&p, nl->heldCount);
	for (i = 0; i < nl->heldCount; ++i) {
		_put64(&p, nl->held[i].tick);
		_put32(&p, nl->held[i].to);
		memcpy(p, nl->held[i].message, NL_MSG_SIZE);
		p += NL_MSG_SIZE;
	}

	p = &block[STATE_JOY_OFFSET];
	_put32(&p, nl->joyIndex);
	_put32(&p, nl->joyPeers);
	_put64(&p, nl->joyPublishedSafeUntil);
	_put64(&p, nl->joyGrant);
	joyBooked = mTimingIsScheduled(timing, &nl->joyQueueEvent);
	_put8(&p, joyBooked);
	_put32(&p, joyBooked ? (uint32_t) mTimingUntil(timing, &nl->joyQueueEvent) : 0);
	_put32(&p, nl->joyQueueCount);
	for (i = 0; i < nl->joyQueueCount; ++i) {
		_put64(&p, nl->joyQueue[i].tick);
		_put32(&p, nl->joyQueue[i].from);
		memcpy(p, nl->joyQueue[i].message, NL_MSG_SIZE);
		p += NL_MSG_SIZE;
	}

	/* An advance in progress, with the CPU's next event as it stands. */
	inAdvance = nl->advancing || nl->resume;
	p = &block[STATE_ADVANCE_OFFSET];
	_put8(&p, inAdvance);
	if (inAdvance) {
		_put32(&p, nl->advanceCount);
		for (i = 0; i < nl->advanceCount; ++i) {
			_put64(&p, nl->advance[i].local);
			_put64(&p, nl->advance[i].safe);
			_put64(&p, nl->advance[i].request);
			_put32(&p, nl->advance[i].wake);
		}
		p = &block[STATE_ADVANCE_EVENT_OFFSET];
		_put64(&p, nl->eventNow);
		_put32(&p, nl->eventLate);
		_put32(&p, (uint32_t) driver->p->p->cpu->nextEvent);
	}

	*state = block;
	*size = STATE_SIZE;
}

static void _bookSaved(struct mTiming* timing, struct mTimingEvent* event, bool booked, int32_t until) {
	mTimingDeschedule(timing, event);
	if (booked) {
		mTimingSchedule(timing, event, until);
	}
}

/* After the machine's own state is loaded: replaces every saved field. */
static bool GBASIONetlinkLoadState(struct GBASIODriver* driver, const void* state, size_t size) {
	struct GBASIONetlink* nl = (struct GBASIONetlink*) driver;
	struct mTiming* timing = &driver->p->p->timing;
	const uint8_t* block = state;
	const uint8_t* p;
	uint32_t booked;
	int32_t linkUntil;
	int32_t queueUntil;
	int32_t completeUntil;
	bool joyBooked;
	int32_t joyUntil;
	int32_t cpuNextEvent;
	unsigned i;

	if (!GBASIONetlinkStateValid(state, size)) {
		return false;
	}
	if (!nl->attached) {
		return true;
	}
	p = &block[4];
	nl->nowBase = _take64(&p);
	nl->lastRaw = (int32_t) _take32(&p);
	nl->haveRaw = _take8(&p);
	nl->frameEdge = _take64(&p);
	nl->frameEdgeKnown = _take8(&p);
	nl->publishedSafeUntil = _take64(&p);
	nl->syncGrain = _take64(&p);
	nl->mode = (enum GBASIOMode) (int32_t) _take32(&p);
	nl->selfId = (int) (int32_t) _take32(&p);
	nl->peers = _take32(&p);
	nl->lines = _take8(&p);
	nl->linesPublished = _take8(&p);
	nl->transferActive = _take8(&p);
	nl->pendingStart = _take8(&p);
	nl->pendingTick = _take64(&p);
	nl->finishTick = _take64(&p);
	nl->wordReadyTick = _take64(&p);
	nl->activeUntil = _take64(&p);
	nl->received = _take32(&p);
	for (i = 0; i < MAX_GBAS; ++i) {
		nl->multiData[i] = _take16(&p);
	}
	for (i = 0; i < MAX_GBAS; ++i) {
		nl->normalData[i] = _take32(&p);
	}
	for (i = 0; i < MAX_GBAS; ++i) {
		nl->peerModes[i] = (enum GBASIOMode) (int32_t) _take32(&p);
	}
	nl->peerModesSeen = _take32(&p);
	for (i = 0; i < MAX_GBAS; ++i) {
		nl->peerLines[i] = _take8(&p);
	}
	nl->peerLinesSeen = _take32(&p);
	nl->peerModeAcks = _take32(&p);
	nl->peerLineAcks = _take32(&p);
	nl->peerCartridges = _take32(&p);
	nl->peerCartridgesSeen = _take32(&p);
	nl->peerMultibootReady = _take32(&p);
	nl->multibootReady = _take8(&p);
	nl->stateGeneration = _take32(&p);
	nl->nextStateAnnounce = _take64(&p);
	driver->p->rcnt = _take16(&p);
	driver->p->siocnt = _take16(&p);
	driver->p->p->memory.io[GBA_REG(SIOMLT_SEND)] = _take16(&p);
	booked = _take32(&p);
	linkUntil = (int32_t) _take32(&p);
	queueUntil = (int32_t) _take32(&p);
	completeUntil = (int32_t) _take32(&p);

	p = &block[STATE_QUEUE_OFFSET];
	nl->queueCount = _take32(&p);
	for (i = 0; i < nl->queueCount; ++i) {
		nl->queue[i].tick = _take64(&p);
		nl->queue[i].from = _take32(&p);
		memcpy(nl->queue[i].message, p, NL_MSG_SIZE);
		p += NL_MSG_SIZE;
	}
	p = &block[STATE_HELD_OFFSET];
	nl->heldCount = _take32(&p);
	for (i = 0; i < nl->heldCount; ++i) {
		nl->held[i].tick = _take64(&p);
		nl->held[i].to = _take32(&p);
		memcpy(nl->held[i].message, p, NL_MSG_SIZE);
		p += NL_MSG_SIZE;
	}
	p = &block[STATE_JOY_OFFSET];
	nl->joyIndex = _take32(&p);
	nl->joyPeers = _take32(&p);
	nl->joyPublishedSafeUntil = _take64(&p);
	nl->joyGrant = _take64(&p);
	joyBooked = _take8(&p);
	joyUntil = (int32_t) _take32(&p);
	nl->joyQueueCount = _take32(&p);
	for (i = 0; i < nl->joyQueueCount; ++i) {
		nl->joyQueue[i].tick = _take64(&p);
		nl->joyQueue[i].from = _take32(&p);
		memcpy(nl->joyQueue[i].message, p, NL_MSG_SIZE);
		p += NL_MSG_SIZE;
	}
	p = &block[STATE_ADVANCE_OFFSET];
	nl->resume = _take8(&p);
	nl->advanceCount = _take32(&p);
	for (i = 0; i < nl->advanceCount; ++i) {
		nl->advance[i].local = _take64(&p);
		nl->advance[i].safe = _take64(&p);
		nl->advance[i].request = _take64(&p);
		nl->advance[i].wake = _take32(&p);
	}
	p = &block[STATE_ADVANCE_EVENT_OFFSET];
	nl->eventNow = _take64(&p);
	nl->eventLate = _take32(&p);
	cpuNextEvent = (int32_t) _take32(&p);

	/* The first advance of the next frame may report any local tick. */
	nl->frame = GBA_NETLINK_AT_EDGE;
	nl->reportedLocalKnown = false;
	nl->grant = RETRO_LINK_UNBOUNDED;
	nl->eventLimit = RETRO_LINK_UNBOUNDED;
	mTimingDeschedule(timing, &nl->frameEndEvent);
	_bookSaved(timing, &nl->event, booked & STATE_BOOKED_LINK, linkUntil);
	_bookSaved(timing, &nl->queueEvent, booked & STATE_BOOKED_QUEUE, queueUntil);
	_bookSaved(timing, &driver->p->completeEvent, booked & STATE_BOOKED_COMPLETE, completeUntil);
	if (!(booked & STATE_BOOKED_COMPLETE)) {
		driver->p->completeEvent.when = mTimingCurrentTime(timing) + completeUntil;
	}

	/* Commands are answered only under the membership they came in under. */
	if (_readJoyPeers(nl)) {
		nl->joyQueueCount = 0;
		joyBooked = false;
	}
	_bookSaved(timing, &nl->joyQueueEvent, joyBooked, joyUntil);

	/* Under different membership, queued messages name the wrong senders:
	 * forget them and have every peer announce again. */
	if (_readPeers(nl)) {
		nl->queueCount = 0;
		mTimingDeschedule(timing, &nl->queueEvent);
		_peersChanged(nl);
	}

	/* The next retro_run makes the saved advance again, from its local tick,
	 * and the bookings above leave the CPU's next event as it stood. */
	if (nl->resume) {
		nl->reportedLocal = nl->advance[0].local;
		nl->reportedLocalKnown = true;
		driver->p->p->cpu->nextEvent = cpuNextEvent;
	}
	return true;
}

void GBASIONetlinkForget(struct GBASIONetlink* nl) {
	struct mTiming* timing;

	if (!nl->attached) {
		return;
	}
	timing = &nl->d.p->p->timing;
	nl->transferActive = false;
	nl->pendingStart = false;
	nl->resume = false;
	nl->wordReadyTick = 0;
	nl->activeUntil = 0;
	nl->received = 0;
	memset(nl->multiData, 0xFF, sizeof(nl->multiData));
	memset(nl->normalData, 0xFF, sizeof(nl->normalData));
	nl->queueCount = 0;
	nl->heldCount = 0;
	nl->linesPublished = false;

	/* The ticks go on from where they stood, and the edge is taken from
	 * the clock again at the next frame-start advance. */
	nl->haveRaw = false;
	nl->frame = GBA_NETLINK_AT_EDGE;
	nl->frameEdgeKnown = false;
	nl->reportedLocalKnown = false;
	nl->grant = RETRO_LINK_UNBOUNDED;
	nl->joyGrant = RETRO_LINK_UNBOUNDED;
	nl->eventLimit = RETRO_LINK_UNBOUNDED;
	nl->joyQueueCount = 0;
	mTimingDeschedule(timing, &nl->frameEndEvent);
	mTimingDeschedule(timing, &nl->queueEvent);
	mTimingDeschedule(timing, &nl->joyQueueEvent);

	_readPeers(nl);
	_peersChanged(nl);
	_readJoyPeers(nl);
	mTimingDeschedule(timing, &nl->event);
	mTimingSchedule(timing, &nl->event, (int32_t) nl->syncGrain);
}

/* One advance of the link event, and the messages it made receivable. */
static uint64_t _eventAdvance(struct GBASIONetlink* nl, uint64_t now) {
	uint64_t local = _reported(nl, now);
	uint64_t safe = local + nl->syncGrain;
	uint64_t grant;
	if (safe < nl->publishedSafeUntil) {
		safe = nl->publishedSafeUntil;
	}
	grant = _advanceAll(nl, local, safe, nl->frameEnd, NULL);
	_pump(nl);
	_pumpJoy(nl);
	return grant;
}

/* Asked again while the machine stands at or past the grant, never past the
 * frame-end tick. */
static void _eventAdvanceOn(struct GBASIONetlink* nl, uint64_t now, uint64_t grant) {
	while (grant != RETRO_LINK_UNBOUNDED && grant <= now && grant < nl->frameEnd) {
		grant = _eventAdvance(nl, now);
	}
}

static void _netlinkEvent(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBASIONetlink* nl = context;
	uint64_t now;
	uint64_t due;
	uint64_t grant;

	if (!nl->attached) {
		return;
	}

	/* Not past the grant, measured from this event's own tick. */
	now = _now(nl);
	due = now - cyclesLate;
	if (*timing->relativeCycles > 0) {
		due -= (uint64_t) *timing->relativeCycles;
	}
	if (nl->frame == GBA_NETLINK_IN_FRAME && due > nl->eventLimit) {
		mLOG(GBA_SIO, ERROR, "netlink: link event due at %" PRIu64 ", past %" PRIu64, due, nl->eventLimit);
	}

	/* Due at or after the frame-end tick, this waits for the next frame. */
	if (nl->frame != GBA_NETLINK_IN_FRAME || now - cyclesLate >= nl->frameEnd) {
		if (nl->frame == GBA_NETLINK_AT_EDGE) {
			_outsideFrame("link event");
		}
		mTimingSchedule(timing, &nl->event, 1);
		return;
	}
	_updateMultibootReady(nl);

	/* Publish before reading, so a waiting peer can move. */
	/* Only with a peer on either wire. */
	grant = _lowGrant(nl);
	if (nl->peers >= 2 || nl->joyPeers >= 2 || nl->transferActive || nl->pendingStart || grant != RETRO_LINK_UNBOUNDED) {
		nl->eventNow = now;
		nl->eventLate = cyclesLate;
		_eventAdvanceOn(nl, now, _eventAdvance(nl, now));
	} else {
		_pump(nl);
		_pumpJoy(nl);
	}

	_finishEvent(nl, now, cyclesLate);
}

/* The link event's work after its advances. */
static void _finishEvent(struct GBASIONetlink* nl, uint64_t now, uint32_t cyclesLate) {
	int32_t step;

	/* Latch this machine's half once its clock reaches the transfer's start. */
	_latchPendingStart(nl);

	/* Notice a cable seated while the game is not using the port. */
	_refreshPeers(nl);

	/* Repeat the topology announcement until every peer acknowledges it. */
	if (nl->attached && nl->peers >= 2 && nl->peers <= MAX_GBAS && nl->selfId < (int) nl->peers) {
		uint32_t expected = (1u << nl->peers) - 1u;
		expected &= ~(1u << nl->selfId);
		if (((nl->peerModeAcks & expected) != expected ||
		     (nl->peerLineAcks & expected) != expected) && now >= nl->nextStateAnnounce) {
			_send(nl, _commitTick(nl), NL_MODE, (uint32_t) nl->mode, _stateToken(nl));
			_send(nl, _commitTick(nl), NL_LINES, nl->lines, _stateToken(nl));
			nl->nextStateAnnounce = now + STATE_ANNOUNCE_RETRY;
		}
	}

	/* The grain may have changed above. */
	nl->syncGrain = _schedulingGrain(nl, nl->mode, now);
	step = (int32_t) nl->syncGrain;

	/* Idle grain while nothing is on either wire or in flight. */
	if (!nl->transferActive && !nl->pendingStart && nl->peers < 2) {
		step = NETLINK_IDLE_GRAIN;
	}

	if (nl->pendingStart && nl->wordReadyTick > now &&
	    nl->wordReadyTick - now < (uint64_t) step) {
		step = (int32_t) (nl->wordReadyTick - now);
	}

	/* A GameCube on the other lead: each advance moves that port's promise
	 * on by at most the shortest reply, so ask again at least that often. */
	if (nl->joyPeers >= 2 && step > (int32_t) JOY_REPLY_MIN_CYCLES) {
		step = (int32_t) JOY_REPLY_MIN_CYCLES;
	}

	step -= (int32_t) cyclesLate;
	if (step < 1) {
		step = 1;
	}

	/* Counted from where the machine stands: time an instruction ran past an
	 * earlier grant is carried, not run again. */
	_bookLinkEvent(nl, step);
}

static void _frameEndEvent(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	struct GBASIONetlink* nl = context;
	UNUSED(timing);
	UNUSED(cyclesLate);
	nl->frame = GBA_NETLINK_FRAME_ENDED;
	/* Stop here, a halted CPU too. */
	GBAInterrupt(nl->d.p->p);
}

bool GBASIONetlinkAttached(const struct GBASIONetlink* nl) {
	return nl->attached;
}

void GBASIONetlinkFrameStart(struct GBASIONetlink* nl) {
	struct mTiming* timing;
	uint64_t now;
	uint64_t safe;
	uint32_t wakeFlags = RETRO_LINK_WAKE_NONE;

	if (!nl->attached) {
		return;
	}
	timing = &nl->d.p->p->timing;
	now = _now(nl);
	if (!nl->frameEdgeKnown) {
		nl->frameEdge = now;
		nl->frameEdgeKnown = true;
	}
	nl->frameEnd = nl->frameEdge + GBA_NETLINK_FRAME_SPAN;

	/* Before any other call on the port. It asks for nothing past the edge,
	 * so it returns without waiting. */
	nl->frame = GBA_NETLINK_IN_FRAME;
	safe = nl->publishedSafeUntil > nl->frameEdge ? nl->publishedSafeUntil : nl->frameEdge;
	_advanceAll(nl, nl->frameEdge, safe, nl->frameEdge, &wakeFlags);

	_sendHeld(nl);
	/* Membership changes only at a frame edge. */
	_refreshPeers(nl);
	_readJoyPeers(nl);
	_pump(nl);
	_pumpJoy(nl);

	/* The link event was booked under an earlier grant, or none. */
	if (mTimingIsScheduled(timing, &nl->event)) {
		int32_t until = mTimingUntil(timing, &nl->event);
		if (until > 0 && now + (uint64_t) until > nl->eventLimit) {
			_bookLinkEvent(nl, until);
		}
	}

	mTimingDeschedule(timing, &nl->frameEndEvent);
	mTimingSchedule(timing, &nl->frameEndEvent, now < nl->frameEnd ? (int32_t) (nl->frameEnd - now) : 1);
}

bool GBASIONetlinkInAdvance(const struct GBASIONetlink* nl) {
	return nl->resume;
}

void GBASIONetlinkFrameResume(struct GBASIONetlink* nl) {
	struct mTiming* timing;
	struct ARMCore* cpu;
	uint64_t grant;

	if (!nl->attached || !nl->resume) {
		GBASIONetlinkFrameStart(nl);
		return;
	}
	timing = &nl->d.p->p->timing;
	nl->resume = false;
	nl->frameEnd = nl->frameEdge + GBA_NETLINK_FRAME_SPAN;
	nl->frame = GBA_NETLINK_IN_FRAME;
	grant = _makeAdvance(nl, NULL);
	_pump(nl);
	_pumpJoy(nl);
	_eventAdvanceOn(nl, nl->eventNow, grant);
	_finishEvent(nl, nl->eventNow, nl->eventLate);

	/* Signed: a late link event may stand past the frame-end tick. */
	mTimingDeschedule(timing, &nl->frameEndEvent);
	mTimingSchedule(timing, &nl->frameEndEvent, (int32_t) (int64_t) (nl->frameEnd - nl->eventNow));

	/* The timing tick the link event ran in goes on: the other events due
	 * then, and a halted CPU's wait. */
	cpu = nl->d.p->p->cpu;
	cpu->nextEvent = cpu->cycles;
}

bool GBASIONetlinkFrameDone(const struct GBASIONetlink* nl) {
	return nl->frame != GBA_NETLINK_IN_FRAME;
}

void GBASIONetlinkFrameEnd(struct GBASIONetlink* nl) {
	uint64_t safe;

	if (!nl->attached) {
		return;
	}
	/* At the frame-end tick even when the last instruction ran past it: the
	 * time beyond is carried into the next frame. */
	safe = nl->publishedSafeUntil > nl->frameEnd ? nl->publishedSafeUntil : nl->frameEnd;
	_advanceAll(nl, nl->frameEnd, safe, nl->frameEnd, NULL);
	_pump(nl);
	_pumpJoy(nl);

	nl->frameEdge = nl->frameEnd;
	nl->frameEdgeKnown = true;
	nl->frame = GBA_NETLINK_AT_EDGE;
	/* Read the clock where the machine stopped, so a reset at this edge
	 * carries the ticks on from there. */
	_now(nl);
}
