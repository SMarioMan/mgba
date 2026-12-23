/* SPDX-License-Identifier: MPL-2.0 */
#ifndef GBA_SIO_RING_H
#define GBA_SIO_RING_H

#include <mgba/internal/gba/sio.h>
#include <mgba/core/timing.h>

CXX_GUARD_START

#define GBA_RING_MAX_PLAYERS 16

/* Single-threaded, shared-clock normal-mode cable: SO[i] -> SI[i+1].
 * Run attached cores in timestamp order. This is independent of the four
 * hardware multiplayer slots and does not change MAX_GBAS or savestates. */
struct GBASIORingDriver;
#define GBA_RING_MISS_SAMPLES 128
struct GBASIORingMiss {
    uint32_t frame, pc, lr, cpsr;
    uint16_t vcount, ime, ie, irq;
    int dma;
    unsigned slot;
};
struct GBASIORing {
	struct GBASIORingDriver* players[GBA_RING_MAX_PLAYERS];
	unsigned count;
	uint64_t transfers;
	uint64_t missedReceivers;
	uint64_t collisions;
	unsigned pending;
	struct GBASIORingDriver* clockOwner;
	bool ownerFinished;
	/* Test wiring: bit i opens the SO[i-1] -> SI[i] connection. */
	uint16_t openInputs;
    /* Optional bounded observation; it never changes cable scheduling. */
    bool captureMisses;
    unsigned missSampleCount;
    struct GBASIORingMiss missSamples[GBA_RING_MISS_SAMPLES];
    /* Opt-in fault injection for real-hardware cable stress testing (0 = off). */
    uint32_t faultState;
    int faultSlot; /* -1 = all receivers, otherwise 0..15 */
    uint32_t slipProbPpm;
    unsigned slipBits;
    unsigned slipSticky;
    unsigned stickyShift[GBA_RING_MAX_PLAYERS];
    uint32_t crcFlipProbPpm;
    uint32_t ffProbPpm;
    unsigned ffBurstLen;
    unsigned ffBurstLeft[GBA_RING_MAX_PLAYERS];
    uint32_t dropProbPpm;
    uint64_t faultSlips;
    uint64_t faultFlips;
    uint64_t faultFfs;
    uint64_t faultDrops;
};

struct GBASIORingDriver {
	struct GBASIODriver d;
	struct GBASIORing* ring;
	struct mTimingEvent event;
	unsigned slot;
	/* Align independently booted GUI cores on the shared cable clock. */
	int64_t timeOffset;
	uint32_t incoming;
	enum GBASIOMode transferMode;
	bool idleSo;
	bool active;
};

void GBASIORingInit(struct GBASIORing*);
bool GBASIORingAttach(struct GBASIORing*, struct GBASIORingDriver*);
void GBASIORingDetach(struct GBASIORingDriver*);

CXX_GUARD_END
#endif
