/* SPDX-License-Identifier: MPL-2.0 */
/* Deterministic BIOS-backed link runner. No ROM or BIOS is bundled. */
#include <mgba/core/core.h>
#include <mgba/core/serialize.h>
#include <mgba/gba/core.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/sio/lockstep.h>
#include <mgba/internal/gba/sio/ring.h>
#include <mgba-util/vfs.h>
#include <mgba-util/audio-buffer.h>
#include <mgba-util/image.h>
#ifdef ENABLE_DEBUGGERS
#include <mgba/debugger/debugger.h>
#endif

#include <errno.h>
#include <math.h>

#include <mgba/core/interface.h>

struct LinkRumbleRecorder {
	struct mRumble d;
	uint32_t onCount;
	uint32_t offCount;
};

static void recordRumbleCallback(struct mRumble* rumble, bool on, uint32_t sinceLast) {
	(void) sinceLast;
	struct LinkRumbleRecorder* rec = (struct LinkRumbleRecorder*) rumble;
	if (on) ++rec->onCount;
	else ++rec->offCount;
}

struct Player {
	struct mLockstepUser user;
	struct mCore* core;
	struct GBASIOLockstepDriver stock;
	struct GBASIORingDriver ring;
	struct mTimingEvent quantum;
	struct LinkRumbleRecorder rumble;
	mColor pixels[GBA_VIDEO_MAX_HORIZONTAL_PIXELS * GBA_VIDEO_VERTICAL_PIXELS];
	mColor completedPixels[GBA_VIDEO_MAX_HORIZONTAL_PIXELS * GBA_VIDEO_VERTICAL_PIXELS];
	unsigned videoWidth, videoHeight;
	unsigned id;
	bool asleep;
    FILE* audio;
    uint32_t audioFrames;
    bool audioError;
    uint32_t captureLastScene;
    unsigned captureStartFrame;
    bool captureTaken;
    uint64_t phaseOffset;
};

static FILE* videoLog;
static FILE* progressLog;
static unsigned videoFrom;
static const char* capturePrefix;
static uint32_t captureScene;
static unsigned captureDelay = 60;
static bool captureFailed;
static const char* everyPrefix;
static unsigned everyFrames, everyFrom;
static unsigned ringQuantum = 256;
static uint32_t audioState, timingState, soundTable;
static uint32_t mapBuffer = 0x030006E0;
static uint32_t colorLut;
static struct { uint32_t address; uint64_t cycles; } cycleProfile[32768];

struct InstructionProfile {
    struct mCore* core;
    uint64_t time;
    uint32_t pc;
    bool pending, overflow;
};

static void flushInstructionProfile(struct InstructionProfile* profile) {
    if (!profile->pending) return;
    uint32_t key = (profile->pc & ~1U) + 1;
    unsigned index = (key >> 1) & 32767, probes = 0;
    while (cycleProfile[index].address && cycleProfile[index].address != key) {
        if (++probes == 32768) { profile->overflow = true; return; }
        index = (index + 1) & 32767;
    }
    cycleProfile[index].address = key;
    cycleProfile[index].cycles += mTimingGlobalTime(profile->core->timing) - profile->time;
    profile->pending = false;
}

static void profileInstruction(struct ARMCore* cpu, void* context) {
    struct InstructionProfile* profile = context;
    flushInstructionProfile(profile);
    /* PC contains the second prefetched instruction. */
    profile->pc = cpu->gprs[ARM_PC] - (cpu->executionMode == MODE_THUMB ? 2 : 4);
    profile->time = mTimingGlobalTime(profile->core->timing);
    profile->pending = true;
}

#define COV_ROM_BYTES   (8 * 1024 * 1024 / 16)
#define COV_IWRAM_BYTES (32 * 1024 / 16)
#define COV_EWRAM_BYTES (256 * 1024 / 16)
#define COV_TOTAL_BYTES (COV_ROM_BYTES + COV_IWRAM_BYTES + COV_EWRAM_BYTES)

static uint8_t* sCovBitmap = NULL;

static void recordCoverageInstruction(struct ARMCore* cpu, void* context) {
    (void) context;
    uint32_t pc = cpu->gprs[ARM_PC] - (cpu->executionMode == MODE_THUMB ? 2 : 4);
    if ((pc & 0xFF800000u) == 0x08000000u) {
        uint32_t idx = (pc & 0x007FFFFEu) >> 1;
        sCovBitmap[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
    } else if ((pc & 0xFFFF8000u) == 0x03000000u) {
        uint32_t idx = (pc & 0x00007FFEu) >> 1;
        sCovBitmap[COV_ROM_BYTES + (idx >> 3)] |= (uint8_t)(1u << (idx & 7u));
    } else if ((pc & 0xFFFC0000u) == 0x02000000u) {
        uint32_t idx = (pc & 0x0003FFFEu) >> 1;
        sCovBitmap[COV_ROM_BYTES + COV_IWRAM_BYTES + (idx >> 3)] |= (uint8_t)(1u << (idx & 7u));
    }
}

static void mergeCoverageFile(const char* path) {
    if (!path || !sCovBitmap) return;
    FILE* f = fopen(path, "r+b");
    if (!f) f = fopen(path, "w+b");
    if (!f) return;
    uint8_t* existing = calloc(1, COV_TOTAL_BYTES);
    if (existing) {
        size_t n = fread(existing, 1, COV_TOTAL_BYTES, f);
        (void) n;
        for (size_t i = 0; i < COV_TOTAL_BYTES; ++i)
            existing[i] |= sCovBitmap[i];
        rewind(f);
        fwrite(existing, 1, COV_TOTAL_BYTES, f);
        free(existing);
    }
    fclose(f);
}

static bool writeScreen(const char* path, const mColor* pixels, unsigned width, unsigned height) {
    FILE* f = fopen(path, "wb");
    if (!f) { perror(path); return false; }
    bool ok = fprintf(f, "P6\n%u %u\n255\n", width, height) > 0;
    for (unsigned j = 0; j < width * height; ++j) {
        mColor c = pixels[j];
#ifdef COLOR_16_BIT
#ifdef COLOR_5_6_5
        unsigned char rgb[] = { (c & 31) * 255 / 31, ((c >> 5) & 63) * 255 / 63, ((c >> 11) & 31) * 255 / 31 };
#else
        unsigned char rgb[] = { (c & 31) * 255 / 31, ((c >> 5) & 31) * 255 / 31, ((c >> 10) & 31) * 255 / 31 };
#endif
#else
        unsigned char rgb[] = { c & 255, (c >> 8) & 255, (c >> 16) & 255 };
#endif
        if (fwrite(rgb, 1, 3, f) != 3) ok = false;
    }
    if (fclose(f)) ok = false;
    return ok;
}

static void captureFrame(void* context) {
    struct Player* player = context;
    memcpy(player->completedPixels, player->pixels, player->videoWidth * player->videoHeight * sizeof(mColor));
    unsigned frame = player->core->frameCounter(player->core);
    if (everyPrefix && everyFrames && frame >= everyFrom && !((frame - everyFrom) % everyFrames)) {
        char path[4096];
        if (snprintf(path, sizeof(path), "%s-f%05u-p%u.ppm", everyPrefix, frame, player->id) < (int) sizeof(path))
            writeScreen(path, player->completedPixels, player->videoWidth, player->videoHeight);
    }
    if (capturePrefix) {
        uint32_t scene = player->core->rawRead32(player->core, 0x03002E20, -1);
        if (scene != player->captureLastScene) {
            player->captureLastScene = scene;
            player->captureStartFrame = frame;
            player->captureTaken = false;
        }
        if (scene == captureScene && !player->captureTaken && frame - player->captureStartFrame >= captureDelay) {
            char path[4096];
            player->captureTaken = true;
            if (snprintf(path, sizeof(path), "%s-f%u-p%u.ppm", capturePrefix, frame, player->id) >= (int) sizeof(path) ||
                !writeScreen(path, player->completedPixels, player->videoWidth, player->videoHeight)) captureFailed = true;
        }
    }

    struct mAudioBuffer* audio = player->core->getAudioBuffer(player->core);
    if (player->audio && frame >= videoFrom) {
        int16_t samples[2048];
        size_t count;
        while ((count = mAudioBufferRead(audio, samples, 1024))) {
            if (fwrite(samples, sizeof(int16_t) * 2, count, player->audio) != count)
                player->audioError = true;
            player->audioFrames += count;
        }
    } else mAudioBufferClear(audio);
    if (progressLog && !player->id && !(frame % 600)) {
        struct mCore* core = player->core;
        fprintf(progressLog, "%u,%u,%u,%u", frame, core->rawRead32(core, 0x03002E20, -1),
                core->rawRead8(core, 0x03003621, -1), core->rawRead8(core, 0x0300362B, -1));
        for (unsigned i = 0; i < 8; ++i) {
            uint32_t driver = core->rawRead32(core, 0x03003638 + i * 4, -1);
            bool valid = (driver >= 0x02000000 && driver < 0x0203FE00) || (driver >= 0x03000000 && driver < 0x03007E00);
            fprintf(progressLog, ",%d", valid ? (int) core->rawRead8(core, driver + 0xC7, -1) - 127 : 0);
        }
        fputc('\n', progressLog);
        fflush(progressLog);
    }
    if (videoLog && frame >= videoFrom) {
        struct GBA* gba = player->core->board;
        unsigned dispcnt = player->core->busRead16(player->core, 0x04000000);
        unsigned slots[8] = {0}, active = 0, invalid = 0, markers = 0, balloonForeignPixels = 0, menuCursors = 0;
        for (unsigned i = 0; i < 128; ++i) {
            uint16_t* obj = gba->video.oam.raw + i * 4;
            if ((obj[0] & 0x300) == 0x200) continue;
            ++active;
            if ((obj[0] >> 14) == 3) ++invalid;
            unsigned tile = obj[2] & 1023;
            if ((obj[0] & 0x2000) && tile >= 0x3C0 && tile < 0x3E0) menuCursors |= 16;
            if (tile >= 0x2C0 && tile < 0x300) menuCursors |= 1U << ((tile - 0x2C0) / 16);
            if (tile >= 512) ++slots[(tile - 512) / 64];
            unsigned shape = obj[0] >> 14;
            bool identity8 = (obj[0] & 0x2000) && (obj[2] >> 12) < 8;
            if ((tile == 0x132 && !identity8 && (obj[2] >> 12) >= 8) || (identity8 && shape == 1)) ++markers;
            if (identity8 && shape == 2 && (obj[2] & 0xC00) == 0x400) {
                unsigned color = ((obj[2] >> 12) + 1) * 16;
                for (unsigned pixel = 0; pixel < 128; ++pixel) {
                    unsigned index = ((uint8_t*)gba->video.vram)[0x10000 + tile * 32 + pixel];
                    if (index && index != color && !(index >= 16 && index < 32) && !(index >= 144 && !(index & 15))) ++balloonForeignPixels;
                }
            }
            if (tile == 0x09C && !(obj[0] & 0x2000) && (obj[2] >> 12) >= 8) {
                for (unsigned pixel = 0; pixel < 256; ++pixel) {
                    unsigned index = (((uint8_t*)gba->video.vram)[0x10000 + tile * 32 + pixel / 2] >> ((pixel & 1) * 4)) & 15;
                    if (index > 2) ++balloonForeignPixels;
                }
            }
        }
        fprintf(videoLog, "%u,%u,%u,%u,%u", frame, player->id,
                dispcnt, active,
                player->core->rawRead32(player->core, 0x03006B90, -1));
        for (unsigned i = 0; i < 8; ++i) fprintf(videoLog, ",%u", slots[i]);
        uint32_t bitmapHash = 0;
        if ((dispcnt & 7) == 4) {
            bitmapHash = 2166136261U;
            for (unsigned i = 0; i < 240 * 160; ++i)
                bitmapHash = (bitmapHash ^ player->completedPixels[i]) * 16777619U;
        }
        fprintf(videoLog, ",%u,%u,%u,%u", invalid, markers, bitmapHash,
                player->core->rawRead32(player->core, 0x03002E30, -1));
        uint32_t skyHash = 2166136261U;
        unsigned skyRoadPixels = 0;
        for (unsigned y = 10; y < 54; ++y)
            for (unsigned x = 100; x < 220; ++x)
                skyHash = (skyHash ^ player->completedPixels[y * 240 + x]) * 16777619U;
        for (unsigned y = 32; y < 54; ++y)
            for (unsigned x = 60; x < 180; ++x) {
                uint32_t color = player->completedPixels[y * 240 + x];
                unsigned red = color & 255, green = (color >> 8) & 255, blue = (color >> 16) & 255;
                if (red == green && green == blue && red >= 80 && red <= 160) ++skyRoadPixels;
            }
        unsigned lap = 0, starMask = 0, shrinkMask = 0, booMask = 0;
        uint32_t kartPositions[8] = { 0 };
        unsigned count = player->core->rawRead8(player->core, 0x03003634, -1);
        if (count > 8) count = 0;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t driver = player->core->rawRead32(player->core, 0x03003638 + i*4, -1);
            if (driver >= 0x02000000 && driver < 0x03007000) {
                kartPositions[i] = (2166136261U ^ (player->core->rawRead32(player->core, driver, -1) >> 16)) * 16777619U;
                kartPositions[i] = (kartPositions[i] ^ (player->core->rawRead32(player->core, driver + 4, -1) >> 16)) * 16777619U;
                if ((int16_t)player->core->rawRead16(player->core, driver + 0x6A, -1) > 0) starMask |= 1U << i;
                if ((int16_t)player->core->rawRead16(player->core, driver + 0x66, -1) > 0) booMask |= 1U << i;
                if ((int16_t)player->core->rawRead16(player->core, driver + 0x68, -1) > 0) shrinkMask |= 1U << i;
                unsigned rawLap = player->core->rawRead8(player->core, driver + 0xC7, -1);
                unsigned racerLap = rawLap >= 127 ? rawLap - 127 : 0;
                if (racerLap > lap) lap = racerLap;
            }
        }
        fprintf(videoLog, ",%u,%u,%u,%u", skyHash,
                player->core->rawRead32(player->core, 0x030066E0, -1),
                player->core->rawRead16(player->core, 0x030066FE, -1), lap);
        fprintf(videoLog, ",%u,%u,%u,%u", skyRoadPixels, player->core->rawRead32(player->core, 0x03002E20, -1), balloonForeignPixels, player->core->rawRead32(player->core, 0x030066E4, -1));
        fprintf(videoLog, ",%u,%u,%u,%u", menuCursors, starMask, shrinkMask, booMask);
        unsigned displayBank = player->core->rawRead32(player->core, 0x030036B4, -1);
        unsigned writeBank = player->core->rawRead32(player->core, 0x030036B8, -1);
        uint32_t roadProjectionHash = 2166136261U;
        if (displayBank < 2) {
            for (unsigned offset = 0; offset < 96 * 16; offset += 4)
                roadProjectionHash = (roadProjectionHash ^ player->core->rawRead32(player->core,
                    0x03004FE0 + displayBank * 0x600 + offset, -1)) * 16777619U;
        } else roadProjectionHash = 0;
        fprintf(videoLog, ",%u,%u,%u,%u", displayBank, writeBank, roadProjectionHash, player->core->rawRead16(player->core, 0x05000000, -1));
        uint32_t cursorPaletteHash = 2166136261U;
        for (unsigned color = 1; color <= 14; ++color)
            cursorPaletteHash = (cursorPaletteHash ^ player->core->rawRead16(player->core, 0x05000200 + color * 32, -1)) * 16777619U;
        fprintf(videoLog, ",%u", cursorPaletteHash);
        uint32_t mapOverviewHash = 0;
        if (dispcnt == 0x1441) {
            mapOverviewHash = 2166136261U;
            for (unsigned i = 0; i < 4096; ++i)
                mapOverviewHash = (mapOverviewHash ^ ((uint8_t*)gba->video.vram)[0x4000 + i]) * 16777619U;
            for (unsigned i = 0; i < 16; ++i)
                mapOverviewHash = (mapOverviewHash ^ (gba->video.palette[176 + i] & 0x7FFF)) * 16777619U;
        }
        fprintf(videoLog, ",%u", mapOverviewHash);
        unsigned coloredPixels = 0;
        if (dispcnt == 0x1441) {
            for (unsigned i = 0; i < 4096; ++i) {
                unsigned color = ((uint8_t*)gba->video.vram)[0x4000 + i];
                if (color && (gba->video.palette[color] & 0x7FFF)) ++coloredPixels;
            }
        }
        fprintf(videoLog, ",%u,%u", player->core->rawRead8(player->core, 0x03003621, -1), coloredPixels);
        unsigned portraitShown = 0;
        for (unsigned row = 0; row < 8; ++row) {
            unsigned matched = 0, opaque = 0;
            uint32_t hash = 0;
            if (captureScene && player->core->rawRead32(player->core, 0x03002E20, -1) == captureScene && (dispcnt & 0x107) == 0x101) {
                hash = 2166136261U;
                uint16_t control = player->core->rawRead16(player->core, 0x04000008, -1);
                unsigned map = ((control >> 8) & 31) * 0x800, base = ((control >> 2) & 3) * 0x4000;
                for (unsigned cell = 0; cell < 4; ++cell) {
                    unsigned location = ((3 + row * 2 + cell / 2) * 32 + 4 + cell % 2) * 2;
                    unsigned tile = ((uint8_t*)gba->video.vram)[map + location] | ((uint8_t*)gba->video.vram)[map + location + 1] << 8;
                    for (unsigned byte = 0; byte < 32; ++byte)
                        hash = (hash ^ ((uint8_t*)gba->video.vram)[(base + (tile & 1023) * 32 + byte) & 0x1FFFF]) * 16777619U;
                    for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 8; ++x) {
                        unsigned tx = tile & 0x400 ? 7 - x : x, ty = tile & 0x800 ? 7 - y : y;
                        unsigned packed = ((uint8_t*)gba->video.vram)[base + (tile & 1023) * 32 + ty * 4 + tx / 2];
                        unsigned color = (packed >> ((tx & 1) * 4)) & 15;
                        if (!color) continue;
                        mColor expected = mColorFrom555(gba->video.palette[(tile >> 12) * 16 + color]);
                        mColor actual = player->completedPixels[(24 + row * 16 + cell / 2 * 8 + y) * 240 + 32 + cell % 2 * 8 + x];
#ifdef COLOR_16_BIT
                        if (expected == actual) ++matched;
#else
                        if ((expected & 0xFFFFFF) == (actual & 0xFFFFFF)) ++matched;
#endif
                        ++opaque;
                    }
                }
            }
            if (opaque >= 128 && matched * 100 >= opaque * 95) portraitShown |= 1U << row;
            fprintf(videoLog, ",%u", hash);
        }
        for (unsigned row = 0; row < 8; ++row)
            fprintf(videoLog, ",%u", player->core->rawRead16(player->core, 0x0300007E + row * 16, -1));
        uint32_t resultPaletteHash = 2166136261U;
        for (unsigned i = 192; i < 256; ++i)
            resultPaletteHash = (resultPaletteHash ^ (gba->video.palette[i] & 0x7FFF)) * 16777619U;
        fprintf(videoLog, ",%u,%u", portraitShown, resultPaletteHash);

        for (unsigned i = 0; i < 8; ++i) fprintf(videoLog, ",%u", kartPositions[i]);
        if (soundTable) {
            uint32_t camera = player->core->rawRead32(player->core, 0x03003658, -1);
            bool validCamera = (camera >= 0x02000000 && camera < 0x0203FE00) || (camera >= 0x03000000 && camera < 0x03007E00);
            fprintf(videoLog, ",%u,%u", player->core->rawRead8(player->core, 0x0300361C, -1),
                validCamera ? player->core->rawRead8(player->core, camera + 0xEC, -1) : 255);
            uint32_t sound = player->core->rawRead32(player->core, 0x03007FF0, -1);
            fprintf(videoLog, ",%u,%u,%u,%u", gba->memory.dma[1].nextSource,
                sound + 0x350 + 1584, player->core->rawRead8(player->core, sound + 4, -1),
                player->core->rawRead32(player->core, sound, -1));
            const unsigned channels[] = {1, 2, 6};
            for (unsigned i = 0; i < 3; ++i) {
                uint32_t info = player->core->rawRead32(player->core, soundTable + 12 * channels[i], -1);
                uint32_t status = player->core->rawRead32(player->core, info + 4, -1);
                fprintf(videoLog, ",%u", (status & 0xFFFF) && !(status & 0x80000000)
                    ? player->core->rawRead32(player->core, info, -1) : 0);
            }
        }
        if (timingState) for (unsigned i = 0; i < 5; ++i)
            fprintf(videoLog, ",%u", player->core->rawRead32(player->core, timingState + i * 4, -1));
        if (audioState) for (unsigned i = 0; i < 16; ++i)
            fprintf(videoLog, ",%u", player->core->rawRead32(player->core, audioState + i * 4, -1));
        fputc('\n', videoLog);
    }
}

static uint32_t snapshotWord(struct mCore* core, uint32_t address) {
    struct GBA* gba = core->board;
    uint32_t value;
    if (address >= 0x07000000 && address < 0x07000400) {
        memcpy(&value, (uint8_t*)gba->video.oam.raw + (address & 0x3FC), 4);
        return value;
    }
    return core->rawRead32(core, address, -1);
}

static void yieldRingCore(struct mTiming* timing, void* context, uint32_t late) {
	struct Player* player = context;
	/* HALT normally processes events until an IRQ wakes the CPU. Bound that
	 * advance so one console cannot pass its neighbours' serial edges. */
	((struct GBA*) player->core->board)->earlyExit = true;
	mTimingSchedule(timing, &player->quantum, late < ringQuantum ? ringQuantum - late : 1);
}

struct Input {
	unsigned frame, player, keys;
};

static int compareInputs(const void* left, const void* right) {
    const struct Input* a = left;
    const struct Input* b = right;
    if (a->frame != b->frame) return a->frame < b->frame ? -1 : 1;
    return a->player < b->player ? -1 : a->player != b->player;
}

static unsigned emulationErrors;

#ifdef ENABLE_DEBUGGERS
struct MemoryTrace {
	struct mDebuggerModule module;
	FILE* output;
	unsigned stopFromFrame;
	bool stopped;
};

static void traceMemory(struct mDebuggerModule* module, enum mDebuggerEntryReason reason, struct mDebuggerEntryInfo* info) {
    module->isPaused = false;
    struct MemoryTrace* trace = (struct MemoryTrace*) module;
    if (reason == DEBUGGER_ENTER_BREAKPOINT || reason == DEBUGGER_ENTER_ILLEGAL_OP) {
        if (reason == DEBUGGER_ENTER_ILLEGAL_OP) {
            ++emulationErrors;
            ((struct GBA*) module->p->core->board)->earlyExit = true;
            if (emulationErrors > 20) return;
        }
        int32_t divisor = 0;
        module->p->core->readRegister(module->p->core, "r1", &divisor);
        if (reason == DEBUGGER_ENTER_ILLEGAL_OP || !divisor || (info && info->address < 8 && module->p->core->frameCounter(module->p->core) > 500)) {
            fprintf(stderr, "Debugger event %u frame %u:", reason, module->p->core->frameCounter(module->p->core));
            for (unsigned i = 0; i < 16; ++i) {
                char name[8]; int32_t value = 0;
                snprintf(name, sizeof(name), "r%u", i);
                module->p->core->readRegister(module->p->core, name, &value);
                fprintf(stderr, " %s=%08x", name, (unsigned)value);
            }
            fputc('\n', stderr);
        }
        return;
    }
    if (reason != DEBUGGER_ENTER_WATCHPOINT || !info) return;
	int32_t pc = 0;
	module->p->core->readRegister(module->p->core, "pc", &pc);
	fprintf(trace->output, "%u,%08x,%08x,%u,%u,%08x\n", module->p->core->frameCounter(module->p->core), (unsigned) pc, info->address, info->width, info->type.wp.accessType, info->type.wp.newValue);
    if (!trace->stopped && (info->type.wp.accessType & WATCHPOINT_WRITE) &&
        module->p->core->frameCounter(module->p->core) >= trace->stopFromFrame) {
        trace->stopped = true;
        ++emulationErrors;
        ((struct GBA*) module->p->core->board)->earlyExit = true;
        fprintf(stderr, "Stopped at traced write frame %u pc %08x address %08x:",
                module->p->core->frameCounter(module->p->core), (unsigned) pc, info->address);
        for (unsigned i = 0; i < 16; ++i) {
            char name[8]; int32_t value = 0;
            snprintf(name, sizeof(name), "r%u", i);
            module->p->core->readRegister(module->p->core, name, &value);
            fprintf(stderr, " %s=%08x", name, (unsigned) value);
        }
        fputc('\n', stderr);
    }
}

#endif

static void logMessage(struct mLogger* logger, int category, enum mLogLevel level, const char* format, va_list args) {
	UNUSED(logger);
	/* CpuSet alignment diagnostics still execute the BIOS implementation.
	 * Unsupported BIOS calls, unlike those diagnostics, fail the run. */
	if ((level & (mLOG_ERROR | mLOG_FATAL)) ||
	    (!strcmp(mLogCategoryName(category), "GBA") && (level & mLOG_WARN) && strstr(format, "Illegal opcode")) ||
	    (!strcmp(mLogCategoryName(category), "GBA BIOS") && (level & mLOG_STUB))) {
        if (++emulationErrors > 20) return;
		fprintf(stderr, "%s: ", mLogCategoryName(category));
		vfprintf(stderr, format, args);
		fputc('\n', stderr);
	}
}

static void sleepPlayer(struct mLockstepUser* user) {
	((struct Player*) user)->asleep = true;
}

static void wakePlayer(struct mLockstepUser* user) {
	((struct Player*) user)->asleep = false;
}

static int playerId(struct mLockstepUser* user) {
	return ((struct Player*) user)->id;
}

struct Route {
    int x[128], y[128], count[128];
    unsigned checkpoints, headerIndex;
    uint32_t track;
    unsigned lastCheckpoint, motionFrame, retreatCheckpoint;
    int motionX, motionY;
    bool recovering, retreating;
    bool inMenu;
};

/* Keypad events are tied to a video boundary, never to how frequently the
 * host happens to return from runLoop. This also matches the Qt test adapter. */
static struct {
    const struct Input* events;
    size_t count, next[GBA_RING_MAX_PLAYERS];
    struct Route routes[GBA_RING_MAX_PLAYERS];
    unsigned driveFrom, driveMask, firePeriod, fireSpread;
    uint32_t barrierState, confirmScene, releaseScene, watch, watchValue, watchMask;
    bool autofire, untilWatch, recording, recordingError;
    struct Input* recordedInputs;
    size_t recordedCount, recordedCapacity;
    unsigned recordedKeys[GBA_RING_MAX_PLAYERS];
} playback;

/* A test driver sends only keypad input. It observes the native checkpoint
 * route and kart heading, and never changes race RAM or human/CPU flags. */
static void drivePlayer(struct mCore* core, unsigned slot, struct Route* route, bool autofire, unsigned firePeriod, unsigned fireSpread, uint32_t ringState) {
    if (ringState && !core->busRead8(core, ringState + 117)) {
        /* Results retain the old race-state bytes. Stop the driving keys;
         * only the explicit auto-confirm-scene option may advance menus. */
        core->setKeys(core, 0);
        route->checkpoints = 0;
        return;
    }
    unsigned videoMode = core->busRead16(core, 0x04000000) & 7;
    if (videoMode == 3 || videoMode == 4) {
        if (!route->inMenu) {
            core->setKeys(core, 0);
            route->checkpoints = 0;
        }
        route->inMenu = true;
        return;
    }
    route->inMenu = false;
    /* Do not steer during track loading/countdown. GP reuses the same racer
     * addresses between courses, while their coordinates/checkpoints reset. */
    if ((core->busRead8(core, 0x03003618) & 3) != 3) {
        core->setKeys(core, 0);
        route->checkpoints = 0;
        return;
    }
    slot = core->busRead8(core, 0x0300361C);
    uint32_t driver = core->busRead32(core, 0x03003638 + slot * 4);
    if (driver < 0x03000000 || driver >= 0x03007E00) return;
    unsigned checkpoints = core->busRead16(core, 0x03002E58);
    unsigned headerIndex = core->busRead8(core, 0x03003621);
    if (route->track != core->busRead32(core, 0x030033B8) ||
        route->checkpoints != checkpoints || route->headerIndex != headerIndex)
        route->checkpoints = 0;
    if (!route->checkpoints) {
        unsigned n = core->busRead16(core, 0x03002E58);
        uint32_t track = core->busRead32(core, 0x030033B8);
        uint32_t routeOffset = core->busRead32(core, track + 0xCC);
        if (n < 2 || n > 128 || !routeOffset || track < 0x08000000 || track >= 0x0A000000) return;
        uint32_t header = track + routeOffset;
        uint32_t points = header + core->busRead8(core, header + 3) + (core->busRead8(core, header + 4) << 8);
        route->checkpoints = n;
        route->track = track;
        route->headerIndex = headerIndex;
        route->motionFrame = 0;
        route->retreating = false;
        route->recovering = false;
        for (unsigned cp = 0; cp < n; ++cp) {
            route->x[cp] = core->busRead16(core, points + cp * 8) * 8;
            route->y[cp] = core->busRead16(core, points + cp * 8 + 2) * 8;
            route->count[cp] = 1;
        }
    }
    unsigned cp = core->busRead8(core, driver + 0x90) & 127;
    int x = (int32_t) core->busRead32(core, driver) >> 16;
    int y = (int32_t) core->busRead32(core, driver + 4) >> 16;
    unsigned frame = core->frameCounter(core);
    if (!route->motionFrame) {
        route->lastCheckpoint = cp;
        route->motionFrame = frame;
        route->motionX = x; route->motionY = y;
    } else if (cp != route->lastCheckpoint) {
        int dx = x - route->motionX, dy = y - route->motionY;
        route->lastCheckpoint = cp;
        /* A kart pressed against a checkpoint boundary can alternate zones
         * without moving. Only actual progress clears obstacle recovery. */
        if (!route->retreating && (int64_t) dx * dx + (int64_t) dy * dy >= 144)
            route->recovering = false;
    }
    if (frame - route->motionFrame >= 120) {
        int dx = x - route->motionX, dy = y - route->motionY;
        /* An early turn can cut a corner into a tree or pipe. Revisit the
         * current route point instead of accelerating into that obstacle
         * indefinitely. This is keypad steering, not a game-state write. */
        if ((int64_t) dx * dx + (int64_t) dy * dy < 144) {
            /* If returning to this waypoint is blocked too, revisit the
             * preceding road waypoint. Keep that target across checkpoint
             * boundary changes until it is reached, avoiding a grass/water
             * shortcut back into the same obstacle. */
            if (route->recovering) {
                route->retreatCheckpoint = ((route->retreating ? route->retreatCheckpoint : cp)
                                            + route->checkpoints - 1) % route->checkpoints;
                route->retreating = true;
            }
            route->recovering = true;
        }
        route->motionFrame = frame;
        route->motionX = x; route->motionY = y;
    }
    unsigned target = route->retreating ? route->retreatCheckpoint :
                      (route->recovering ? cp : cp + 1) % route->checkpoints;
    if (route->retreating) {
        int dx = route->x[target] - x, dy = route->y[target] - y;
        if ((int64_t) dx * dx + (int64_t) dy * dy < 576) {
            route->retreating = route->recovering = false;
            route->motionFrame = frame;
            route->motionX = x; route->motionY = y;
            target = (cp + 1) % route->checkpoints;
        }
    } else if (route->recovering) {
        int dx = route->x[target] - x, dy = route->y[target] - y;
        if ((int64_t) dx * dx + (int64_t) dy * dy < 576) {
            route->recovering = false;
            route->motionFrame = frame;
            route->motionX = x; route->motionY = y;
            target = (cp + 1) % route->checkpoints;
        }
    }
    if (!route->count[target]) return;
    double direction = atan2(route->x[target] - x, y - route->y[target]);
    int desired = (int) (direction * 65536.0 / (2 * 3.141592653589793));
    int16_t error = desired - core->busRead16(core, driver + 0x7C);
    unsigned keys = abs(error) > 8000 ? (3 | 256) : 1;
    if (error > 700) keys |= 16;
    if (error < -700) keys |= 32;
    if (autofire && (core->frameCounter(core) + slot * fireSpread) % firePeriod == 0) keys |= 512;
    core->setKeys(core, keys);
}

static void applyFrameInputs(void* context) {
    struct Player* player = context;
    struct mCore* core = player->core;
    unsigned i = player->id, frame = core->frameCounter(core);
    while (playback.next[i] < playback.count) {
        const struct Input* event = &playback.events[playback.next[i]];
        if (event->frame > frame) break;
        ++playback.next[i];
        if (event->player == i) core->setKeys(core, event->keys);
    }
    if (frame >= playback.driveFrom) {
        if (playback.driveMask & (1U << i))
            drivePlayer(core, i, &playback.routes[i], playback.autofire,
                        playback.firePeriod, playback.fireSpread, playback.barrierState);
        if (playback.confirmScene && core->busRead32(core, 0x03002E20) == playback.confirmScene &&
            !(playback.untilWatch && (core->busRead32(core, playback.watch) & playback.watchMask) == playback.watchValue))
            core->setKeys(core, frame % 60 < 15 ? 1 : 0);
    }
    /* Release only the keypad: results remain free to animate naturally. */
    if (playback.releaseScene && core->busRead32(core, 0x03002E20) == playback.releaseScene)
        core->setKeys(core, 0);
    if (playback.recording && !playback.recordingError) {
        unsigned keys = core->getKeys(core);
        if (playback.recordedKeys[i] == keys) return;
        if (playback.recordedCount == playback.recordedCapacity) {
            size_t capacity = playback.recordedCapacity ? playback.recordedCapacity * 2 : 1024;
            struct Input* grown = realloc(playback.recordedInputs, capacity * sizeof(*grown));
            if (!grown) { playback.recordingError = true; return; }
            playback.recordedInputs = grown;
            playback.recordedCapacity = capacity;
        }
        playback.recordedInputs[playback.recordedCount++] = (struct Input) {frame, i, keys};
        playback.recordedKeys[i] = keys;
    }
}

static bool number(const char* text, unsigned long* out) {
	char* end;
	errno = 0;
	*out = strtoul(text, &end, 0);
	return !errno && *text && !*end;
}

int main(int argc, char** argv) {
	struct mLogger logger = { .log = logMessage };
	mLogSetDefaultLogger(&logger);
	const char *rom = NULL, *bios = NULL, *inputPath = NULL, *prefix = NULL, *tracePath = NULL, *videoPath = NULL;
	const char* profilePath = NULL;
    const char* audioPrefix = NULL;
	const char* progressPath = NULL;
	unsigned players = 0, frames = 600;
	unsigned expectHost = 0, breakFrame = UINT_MAX, restoreFrame = UINT_MAX;
	uint32_t watch = 0, untilWatchValue = 0, untilWatchMask = UINT32_MAX;
    bool untilWatch = false;
	uint32_t traceAddress = 0;
	unsigned tracePlayer = 0;
    unsigned missedFromFrame = UINT_MAX;
	unsigned traceFromFrame = 0, traceStopFrame = UINT_MAX, profileUntil = UINT_MAX, profileFrom = UINT_MAX;
	uint32_t dumpAddress = 0, keysAddress = 0x03004F30;
	uint32_t barrierState = 0, untilScene = 0, autoConfirmScene = 0, releaseScene = 0;
    unsigned settleFrames = 0, firePeriod = 120, fireSpread = 0, autodriveMask = 255;
	unsigned dumpWords = 32;
	unsigned keySlots = 4, autodriveFrame = UINT_MAX, debugStepFrame = UINT_MAX;
	const char* recordInputPath = NULL;
	const char* aspectMode = NULL;
	const char* saveType = NULL;
	const char* saveFile = NULL;
	const char* saveStatePrefix = NULL;
	const char* loadStatePrefix = NULL;
	const char* playerRoms[GBA_RING_MAX_PLAYERS] = { NULL };
	const char* playerSaves[GBA_RING_MAX_PLAYERS] = { NULL };
	unsigned cartlessFrom = UINT_MAX;
	unsigned switchTopologyFrame = UINT_MAX;
	const char* covPath = getenv("MKSC_COVERAGE_FILE");
	if (covPath && covPath[0]) sCovBitmap = calloc(1, COV_TOTAL_BYTES);
	bool topologySwitched = false;
	uint32_t faultSeed = 0x6D2B79F5u, slipProbPpm = 0, crcFlipProbPpm = 0, ffProbPpm = 0, dropProbPpm = 0;
	int faultSlot = -1;
	unsigned slipBits = 1, ffBurstLen = 1, slipSticky = 0, ringPhaseSkew = 0;
	unsigned glScale = 1;
	unsigned aspectWidth = 0;
	struct Poke { unsigned frame; uint32_t addr, value; bool applied; } pokes[32] = {{0}};
	unsigned nPokes = 0;
    bool threadedVideo = false;
	bool ringMode = false, expectPoc = false, autofire = false, hle = false, barrierBeforeInput = false, noGbp = false, noVideo = false;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--threaded-video")) { threadedVideo = true; continue; }
		if (!strcmp(argv[i], "--no-video")) { noVideo = true; continue; }
		if (!strcmp(argv[i], "--save-state-prefix") && i + 1 < argc) { saveStatePrefix = argv[++i]; continue; }
		if (!strcmp(argv[i], "--load-state-prefix") && i + 1 < argc) { loadStatePrefix = argv[++i]; continue; }
		if (!strcmp(argv[i], "--hle")) { hle = true; continue; }
		if (!strcmp(argv[i], "--no-gbp")) { noGbp = true; continue; }
		if (!strcmp(argv[i], "--barrier-before-input")) { barrierBeforeInput = true; continue; }
		if (!strcmp(argv[i], "--autofire")) { autofire = true; continue; }
		if (!strcmp(argv[i], "--ring")) { ringMode = true; continue; }
		if (!strcmp(argv[i], "--expect-poc")) { expectPoc = true; continue; }
		if (i + 1 == argc) { fprintf(stderr, "Missing option value\n"); return 2; }
		const char* option = argv[i++];
		const char* value = argv[i];
		unsigned long n;
		if (!strcmp(option, "--rom")) rom = value;
		else if (!strcmp(option, "--bios")) bios = value;
		else if (!strcmp(option, "--input")) inputPath = value;
		else if (!strcmp(option, "--screens")) prefix = value;
		else if (!strcmp(option, "--aspect")) aspectMode = value;
		else if (!strcmp(option, "--aspect-width") && number(value, &n) && n >= GBA_VIDEO_HORIZONTAL_PIXELS && n <= GBA_VIDEO_MAX_HORIZONTAL_PIXELS) aspectWidth = n;
        else if (!strcmp(option, "--capture-prefix")) capturePrefix = value;
        else if (!strcmp(option, "--every-prefix")) everyPrefix = value;
        else if (!strcmp(option, "--every-frames") && number(value, &n)) everyFrames = n;
        else if (!strcmp(option, "--every-from") && number(value, &n)) everyFrom = n;
        else if (!strcmp(option, "--capture-scene") && number(value, &n) && n >= 0x08000000 && n < 0x0A000000) captureScene = n;
        else if (!strcmp(option, "--capture-delay") && number(value, &n) && n <= 10000) captureDelay = n;
		else if (!strcmp(option, "--video-log")) videoPath = value;
		else if (!strcmp(option, "--progress-file")) progressPath = value;
		else if (!strcmp(option, "--profile-file")) profilePath = value;
        else if (!strcmp(option, "--audio-prefix")) audioPrefix = value;
        else if (!strcmp(option, "--color-lut") && number(value, &n) && n >= 0x08000000 && n < 0x0A000000) colorLut = n;
        else if (!strcmp(option, "--map-buffer") && number(value, &n) && n >= 0x03000000 && n < 0x03008000) mapBuffer = n;
        else if (!strcmp(option, "--sound-table") && number(value, &n) && n >= 0x08000000 && n < 0x0A000000) soundTable = n;
        else if (!strcmp(option, "--profile-from") && number(value, &n) && n <= 100000) profileFrom = n;
        else if (!strcmp(option, "--timing-state") && number(value, &n) && n >= 0x02000000 && n < 0x03008000) timingState = n;
        else if (!strcmp(option, "--profile-until") && number(value, &n) && n <= 100000) profileUntil = n;
        else if (!strcmp(option, "--audio-state") && number(value, &n) && n >= 0x02000000 && n < 0x03008000) audioState = n;
		else if (!strcmp(option, "--video-from") && number(value, &n) && n <= 100000) videoFrom = n;
		else if (!strcmp(option, "--trace-file")) tracePath = value;
		else if (!strcmp(option, "--trace-player") && number(value, &n) && n < GBA_RING_MAX_PLAYERS) tracePlayer = n;
		else if (!strcmp(option, "--ring-missed-from") && number(value, &n) && n <= 100000) missedFromFrame = n;
		else if (!strcmp(option, "--trace-from-frame") && number(value, &n) && n <= 100000) traceFromFrame = n;
		else if (!strcmp(option, "--trace-stop-frame") && number(value, &n) && n <= 100000) traceStopFrame = n;
		else if (!strcmp(option, "--release-inputs-scene") && number(value, &n) && n >= 0x08000000 && n < 0x0A000000) releaseScene = n;
		else if (!strcmp(option, "--until-scene") && number(value, &n) && n >= 0x08000000 && n < 0x0A000000) untilScene = n;
        else if (!strcmp(option, "--settle-frames") && number(value, &n) && n <= 10000) settleFrames = n;
		else if (!strcmp(option, "--auto-confirm-scene") && number(value, &n) && n >= 0x08000000 && n < 0x0A000000) autoConfirmScene = n;
		else if (!strcmp(option, "--barrier-state") && number(value, &n) && n >= 0x03000000 && n <= 0x03007F88) barrierState = n;
		else if (!strcmp(option, "--trace-memory") && number(value, &n) && n < UINT32_MAX - 16) traceAddress = n;
		else if (!strcmp(option, "--dump-words") && number(value, &n) && n > 0 && n <= 4096) dumpWords = n;
		else if (!strcmp(option, "--dump") && number(value, &n) && n < UINT32_MAX - 128) dumpAddress = n;
		else if (!strcmp(option, "--keys-address") && number(value, &n) && n < UINT32_MAX - 16) keysAddress = n;
		else if (!strcmp(option, "--key-slots") && number(value, &n) && n > 0 && n <= 8) keySlots = n;
		else if (!strcmp(option, "--players") && number(value, &n) && n <= GBA_RING_MAX_PLAYERS) players = n;
		else if (!strcmp(option, "--debug-step-frame") && number(value, &n) && n < UINT_MAX) debugStepFrame = n;
		else if (!strcmp(option, "--ring-quantum") && number(value, &n) && n >= 64 && n <= 16384) ringQuantum = n;
        else if (!strcmp(option, "--autofire-period") && number(value, &n) && n >= 10 && n <= 600) firePeriod = n;
        else if (!strcmp(option, "--autofire-spread") && number(value, &n) && n <= 600) fireSpread = n;
        else if (!strcmp(option, "--record-inputs")) recordInputPath = value;
        else if (!strcmp(option, "--autodrive-frame") && number(value, &n) && n < UINT_MAX) autodriveFrame = n;
        else if (!strcmp(option, "--autodrive-mask") && number(value, &n) && n <= 255) autodriveMask = n;
		else if (!strcmp(option, "--frames") && number(value, &n) && n <= 100000) frames = n;
		else if (!strcmp(option, "--until-watch-value") && number(value, &n) && n <= UINT32_MAX) { untilWatchValue = n; untilWatch = true; }
        else if (!strcmp(option, "--until-watch-mask") && number(value, &n) && n <= UINT32_MAX) untilWatchMask = n;
		else if (!strcmp(option, "--watch") && number(value, &n) && n <= UINT32_MAX) watch = n;
		else if (!strcmp(option, "--expect-host") && number(value, &n) && n < GBA_RING_MAX_PLAYERS) expectHost = n;
		else if (!strcmp(option, "--break-frame") && number(value, &n) && n < UINT_MAX) breakFrame = n;
		else if (!strcmp(option, "--restore-frame") && number(value, &n) && n < UINT_MAX) restoreFrame = n;
		else if (!strcmp(option, "--gl-scale") && number(value, &n) && n >= 1 && n <= 8) glScale = n;
		else if (!strcmp(option, "--save-type")) saveType = value;
		else if (!strcmp(option, "--save-file")) saveFile = value;
		else if (!strcmp(option, "--rom-p2")) playerRoms[1] = value;
		else if (!strcmp(option, "--save-p2")) playerSaves[1] = value;
		else if (!strcmp(option, "--player-rom") || !strcmp(option, "--player-save")) {
			const char* colon = strchr(value, ':');
			if (!colon || colon == value || !colon[1]) { fprintf(stderr, "Invalid %s: %s\n", option, value); return 2; }
			char idxBuf[8];
			size_t idxLen = (size_t)(colon - value);
			if (idxLen >= sizeof(idxBuf)) { fprintf(stderr, "Invalid player index in %s\n", option); return 2; }
			memcpy(idxBuf, value, idxLen);
			idxBuf[idxLen] = '\0';
			if (!number(idxBuf, &n) || n >= GBA_RING_MAX_PLAYERS) { fprintf(stderr, "Invalid player index in %s\n", option); return 2; }
			if (!strcmp(option, "--player-rom")) playerRoms[n] = colon + 1;
			else playerSaves[n] = colon + 1;
		}
		else if (!strcmp(option, "--cartless-from") && number(value, &n) && n < GBA_RING_MAX_PLAYERS) cartlessFrom = n;
		else if (!strcmp(option, "--switch-topology-at") && number(value, &n) && n < UINT_MAX) switchTopologyFrame = n;
		else if (!strcmp(option, "--ring-fault-seed") && number(value, &n) && n <= UINT32_MAX) faultSeed = n;
		else if (!strcmp(option, "--ring-fault-slot") && number(value, &n) && n < GBA_RING_MAX_PLAYERS) faultSlot = (int) n;
		else if (!strcmp(option, "--ring-slip-prob") && number(value, &n) && n <= 1000000) slipProbPpm = n;
		else if (!strcmp(option, "--ring-slip-bits") && number(value, &n) && n >= 1 && n <= 15) slipBits = n;
		else if (!strcmp(option, "--ring-crc-flip-prob") && number(value, &n) && n <= 1000000) crcFlipProbPpm = n;
		else if (!strcmp(option, "--ring-ff-prob") && number(value, &n) && n <= 1000000) ffProbPpm = n;
		else if (!strcmp(option, "--ring-ff-burst") && number(value, &n) && n >= 1 && n <= 64) ffBurstLen = n;
		else if (!strcmp(option, "--ring-drop-prob") && number(value, &n) && n <= 1000000) dropProbPpm = n;
		else if (!strcmp(option, "--ring-slip-sticky") && number(value, &n) && n <= 1) slipSticky = n;
		else if (!strcmp(option, "--ring-phase-skew") && number(value, &n) && n <= 280896) ringPhaseSkew = n;
		else if (!strcmp(option, "--poke") && nPokes < 32) {
			unsigned pf = 0; uint32_t pa = 0, pv = 0;
			if (sscanf(value, "%u:%x:%x", &pf, &pa, &pv) != 3) { fprintf(stderr, "Invalid --poke: %s\n", value); return 2; }
			pokes[nPokes++] = (struct Poke) { .frame = pf, .addr = pa, .value = pv, .applied = false };
		}
		else { fprintf(stderr, "Invalid option: %s %s\n", option, value); return 2; }
	}
	if ((capturePrefix && !captureScene) || (!capturePrefix && captureScene) || !rom || (!hle && !bios) || (hle && bios) || players < 1U || players > (ringMode ? GBA_RING_MAX_PLAYERS : 4U) || !frames || expectHost >= players || tracePlayer >= players || (traceStopFrame != UINT_MAX && !tracePath) || (traceFromFrame && (!tracePath || !traceAddress || traceFromFrame > frames || traceFromFrame > traceStopFrame)) || (dumpAddress > UINT32_MAX - dumpWords * 4) || (untilWatch && (!watch || !untilScene)) || (untilScene && !barrierState) || (settleFrames && !untilScene) || (barrierState && !ringMode) || (missedFromFrame != UINT_MAX && (!ringMode || missedFromFrame > frames)) || (expectPoc && !ringMode) || (breakFrame != UINT_MAX && (!ringMode || restoreFrame <= breakFrame))) {
		fprintf(stderr, "Usage: mgba-link --rom FILE (--bios FILE | --hle) --players 1..4 [--ring (1..16 consoles)] [--ring-missed-from N] [--frames N] [--input CSV] [--screens PREFIX] [--aspect stock|widescreen|auto] [--aspect-width N] [--watch ADDRESS] [--expect-poc]\n");
		return 2;
	}
	struct Input* inputs = NULL;
	size_t nInputs = 0;
	if (inputPath) {
		FILE* f = fopen(inputPath, "r");
		if (!f) { perror(inputPath); return 2; }
		char line[128];
		while (fgets(line, sizeof(line), f)) {
			if (line[0] == '#' || line[0] == '\n') continue;
			struct Input event;
			char extra;
			if (sscanf(line, "%u,%u,%x %c", &event.frame, &event.player, &event.keys, &extra) != 3 || event.player >= players || event.keys > 0x3FF || (nInputs && event.frame < inputs[nInputs - 1].frame)) {
				fprintf(stderr, "Invalid or unsorted input CSV row: %s", line); fclose(f); free(inputs); return 2;
			}
			struct Input* grown = realloc(inputs, (nInputs + 1) * sizeof(*inputs));
			if (!grown) { fclose(f); free(inputs); return 2; }
			inputs = grown;
			inputs[nInputs++] = event;
		}
		fclose(f);
	}
    playback.events = inputs;
    playback.count = nInputs;
    playback.driveFrom = autodriveFrame;
    playback.driveMask = autodriveMask;
    playback.firePeriod = firePeriod;
    playback.fireSpread = fireSpread;
    playback.barrierState = barrierState;
    playback.confirmScene = autoConfirmScene;
    playback.releaseScene = releaseScene;
    playback.watch = watch;
    playback.watchValue = untilWatchValue;
    playback.watchMask = untilWatchMask;
    playback.untilWatch = untilWatch;
    playback.autofire = autofire;
    playback.recording = recordInputPath != NULL;
    for (unsigned i = 0; i < GBA_RING_MAX_PLAYERS; ++i) playback.recordedKeys[i] = UINT_MAX;
	struct Player* p = calloc(players, sizeof(*p));
	if (!p) { free(inputs); return 2; }
	struct GBASIOLockstepCoordinator stock;
	struct GBASIORing ring;
	GBASIOLockstepCoordinatorInit(&stock);
	GBASIORingInit(&ring);
	ring.faultState = faultSeed;
	ring.faultSlot = faultSlot;
	ring.slipProbPpm = slipProbPpm;
	ring.slipBits = slipBits;
	ring.slipSticky = slipSticky;
	ring.crcFlipProbPpm = crcFlipProbPpm;
	ring.ffProbPpm = ffProbPpm;
	ring.ffBurstLen = ffBurstLen;
	ring.dropProbPpm = dropProbPpm;
	unsigned initialized = 0;
	int result = 1;
#ifdef ENABLE_DEBUGGERS
	struct mDebugger debugger;
	struct MemoryTrace trace = { .module = { .type = DEBUGGER_CUSTOM, .entered = traceMemory }, .stopFromFrame = traceStopFrame };
	bool debuggerAttached = false;
#else
    if (tracePath || traceAddress) { fprintf(stderr, "Memory tracing requires ENABLE_DEBUGGERS\n"); goto done; }
#endif
	if (videoPath) {
		videoLog = fopen(videoPath, "w");
		if (!videoLog) { perror(videoPath); goto done; }
        fprintf(videoLog, "frame,player,dispcnt,objects,commits,kart0,kart1,kart2,kart3,kart4,kart5,kart6,kart7,invalidObjects,markers,bitmapHash,simulationFrames,skyHash,musicHeader,musicTempo,leadLap,skyRoadPixels,sceneMain,balloonForeignPixels,musicStatus,menuCursors,starMask,shrinkMask,booMask,roadDisplayBuffer,roadWriteBuffer,roadProjectionHash,backdropColor,cursorPaletteHash,mapOverviewHash,headerIndex,mapOverviewColoredPixels");
        for (unsigned i = 0; i < 8; ++i) fprintf(videoLog, ",resultPortrait%uHash", i);
        for (unsigned i = 0; i < 8; ++i) fprintf(videoLog, ",resultCharacter%u", i);
        fprintf(videoLog, ",resultPortraitShown,resultPaletteHash");
        for (unsigned i = 0; i < 8; ++i) fprintf(videoLog, ",kartPosition%u", i);
        if (soundTable) fprintf(videoLog, ",localPlayer,cameraPlayer,fifoSource,pcmBufferEnd,pcmCounter,soundIdent,engineHeader,voiceHeader,effectHeader");
        if (timingState) fprintf(videoLog, ",exchangeCycles,renderCycles,profileFrame,publishCycles,mixCycles");
        if (audioState) {
            for (unsigned i = 0; i < 11; ++i) fprintf(videoLog, ",audioStarts%u", i);
            fprintf(videoLog, ",audioMixFrames,audioMissedFrames,audioMaxGap,audioRecoveredFrames,audioLateSegments");
        }
        fputc('\n', videoLog);
	}
	if (progressPath) {
		progressLog = fopen(progressPath, "w");
		if (!progressLog) { perror(progressPath); goto done; }
		fprintf(progressLog, "frame,sceneMain,headerIndex,finishLap,lap0,lap1,lap2,lap3,lap4,lap5,lap6,lap7\n");
	}
	for (unsigned i = 0; i < players; ++i) {
		p[i].id = i;
		p[i].core = GBACoreCreate();
		struct mCore* core = p[i].core;
		if (!core || !core->init(core)) { fprintf(stderr, "Core init failed\n"); goto done; }
		++initialized;
		mCoreInitConfig(core, "link-test");
		mCoreConfigSetDefaultIntValue(&core->config, "useBios", !hle);
		mCoreConfigSetDefaultIntValue(&core->config, "skipBios", hle);
		mCoreConfigSetDefaultValue(&core->config, "idleOptimization", "ignore");
		mCoreConfigSetOverrideIntValue(&core->config, "threadedVideo", threadedVideo);
		mCoreConfigSetOverrideIntValue(&core->config, "mute", false);
        mCoreConfigSetOverrideIntValue(&core->config, "volume", 0x100);
		mCoreConfigSetOverrideIntValue(&core->config, "gba.forceGbp", !noGbp);
		if (aspectMode) {
			mCoreConfigSetOverrideValue(&core->config, "gba.aspectMode", aspectMode);
		}
		if (aspectWidth) {
			mCoreConfigSetOverrideIntValue(&core->config, "gba.aspectWidth", aspectWidth);
		}
		mCoreLoadConfig(core);
		p[i].rumble.d.setRumble = recordRumbleCallback;
		core->setPeripheral(core, mPERIPH_RUMBLE, &p[i].rumble.d);
		core->opts.useBios = !hle;
		core->opts.skipBios = hle;
		core->currentVideoSize(core, &p[i].videoWidth, &p[i].videoHeight);
		core->setVideoBuffer(core, p[i].pixels, p[i].videoWidth);
        if (audioPrefix) {
            char path[PATH_MAX];
            if (snprintf(path, sizeof(path), "%s-%u.wav", audioPrefix, i) >= (int)sizeof(path)) {
                fprintf(stderr, "Audio path too long\n"); goto done;
            }
            p[i].audio = fopen(path, "wb+");
            if (!p[i].audio) { perror(path); goto done; }
            uint8_t blank[44] = {0};
            if (fwrite(blank, 1, sizeof(blank), p[i].audio) != sizeof(blank)) goto done;
        }
        struct mCoreCallbacks callbacks = { .context = &p[i], .videoFrameEnded = captureFrame, .videoFrameStarted = applyFrameInputs };
        core->addCoreCallbacks(core, &callbacks);
		if (!hle) {
			struct VFile* vf = VFileOpen(bios, O_RDONLY);
			if (!vf || vf->size(vf) != 16384 || !GBAIsBIOS(vf)) {
				if (vf) vf->close(vf);
				fprintf(stderr, "A valid 16 KiB GBA BIOS is required\n"); goto done;
			}
			if (!core->loadBIOS(core, vf, 0)) {
				fprintf(stderr, "BIOS/ROM load failed\n"); goto done;
			}
		}
		if (i < cartlessFrom) {
			const char* romForPlayer = playerRoms[i] ? playerRoms[i] : rom;
			if (!mCoreLoadFile(core, romForPlayer)) { fprintf(stderr, "ROM load failed: %s\n", romForPlayer); goto done; }
		}
		struct GBA* gba = core->board;
		const char* saveForPlayer = playerSaves[i] ? playerSaves[i] : (i == 0 ? saveFile : NULL);
		if (saveForPlayer) {
			struct VFile* sf = VFileOpen(saveForPlayer, O_RDWR | O_CREAT);
			if (!sf || !core->loadSave(core, sf)) {
				if (sf) sf->close(sf);
				fprintf(stderr, "Save load failed: %s\n", saveForPlayer); goto done;
			}
		}
		if (saveType) {
			if (!strcmp(saveType, "sram")) GBASavedataForceType(&gba->memory.savedata, GBA_SAVEDATA_SRAM);
			else if (!strcmp(saveType, "sram512")) GBASavedataForceType(&gba->memory.savedata, GBA_SAVEDATA_SRAM512);
			else if (!strcmp(saveType, "flash512")) GBASavedataForceType(&gba->memory.savedata, GBA_SAVEDATA_FLASH512);
			else { fprintf(stderr, "Unknown --save-type: %s\n", saveType); goto done; }
		}
		if (ringMode) {
			if (!GBASIORingAttach(&ring, &p[i].ring)) goto done;
			GBASIOSetDriver(&gba->sio, &p[i].ring.d);
		} else if (players > 1) {
			p[i].user.sleep = sleepPlayer;
			p[i].user.wake = wakePlayer;
			p[i].user.requestedId = playerId;
			GBASIOLockstepDriverCreate(&p[i].stock, &p[i].user);
			GBASIOLockstepCoordinatorAttach(&stock, &p[i].stock);
			GBASIOSetDriver(&gba->sio, &p[i].stock.d);
		}
		core->reset(core);
		if (noVideo) {
			static struct GBAVideoRenderer dummyRenderers[GBA_RING_MAX_PLAYERS];
			GBAVideoDummyRendererCreate(&dummyRenderers[i]);
			GBAVideoAssociateRenderer(&gba->video, &dummyRenderers[i]);
		}
		if (loadStatePrefix) {
			char spath[PATH_MAX];
			snprintf(spath, sizeof(spath), "%s-%u.ss", loadStatePrefix, i);
			struct VFile* svf = VFileOpen(spath, O_RDONLY);
			if (!svf || !mCoreLoadStateNamed(core, svf, SAVESTATE_ALL)) {
				if (svf) svf->close(svf);
				fprintf(stderr, "Failed to load savestate %s\n", spath); goto done;
			}
			svf->close(svf);
			if (ringMode) {
				GBASIOSetDriver(&gba->sio, &p[i].ring.d);
				gba->sio.mode = GBA_SIO_UART;
				gba->sio.siocnt = gba->memory.io[0x128 >> 1];
			}
			if (i == 0) {
				frames += core->frameCounter(core);
			}
		}
		if (glScale > 1) {
			gba->video.renderScale = glScale;
		}
		if ((hle && gba->biosVf) || (!hle && !gba->biosVf)) { fprintf(stderr, "Requested BIOS mode was not applied\n"); goto done; }
		if (ringMode) {
			p[i].quantum = (struct mTimingEvent) { .context = &p[i], .callback = yieldRingCore, .name = "Ring runner scheduling quantum", .priority = 0xFF };
			mTimingSchedule(core->timing, &p[i].quantum, ringQuantum);
			if (ringPhaseSkew && i > 0) {
				p[i].phaseOffset = (uint64_t)i * ringPhaseSkew;
				p[i].ring.timeOffset = -(int64_t)p[i].phaseOffset;
				while (mTimingGlobalTime(core->timing) < p[i].phaseOffset) {
					core->runLoop(core);
				}
				p[i].phaseOffset = mTimingGlobalTime(core->timing);
				p[i].ring.timeOffset = -(int64_t)p[i].phaseOffset;
			}
		}
	}

	/* Input rows affect only the hardware keypad. The ring scheduling event
     * bounds BIOS HALT intervals to the selected quantum; stock sleep/wake is respected. */
	uint64_t steps = 0;
	unsigned lastMinFrame = 0;
    struct InstructionHistory { uint32_t pc, instruction, sp, lr, top; } history[1024] = {{0}};
    unsigned historyIndex = 0;
    unsigned sceneCheckFrame = UINT_MAX;
    unsigned sceneMatchedFrame = UINT_MAX;
    bool allSceneMatch = false, snapshotFailed = false;
	uint64_t stagnantSteps = 0;
	uint32_t barrierRound = 0;
	int barrierOwner = -1;
	bool barrierCommitDone = false;
	bool frozen[GBA_RING_MAX_PLAYERS] = { false };
	for (;;) {
        if (emulationErrors) {
#ifdef ENABLE_DEBUGGERS
            if (trace.stopped) fprintf(stderr, "Requested traced write reached; stopping the run\n");
            else
#endif
            fprintf(stderr, "Emulator reported an error; stopping the run\n");
            goto done;
        }
		int selected = -1;
		uint64_t earliest = UINT64_MAX;
		bool complete = true;
		unsigned minFrame = UINT_MAX;
		for (unsigned i = 0; i < players; ++i) {
			unsigned f = p[i].core->frameCounter(p[i].core);
			if (f < minFrame) minFrame = f;
		}
		if (!ringMode && !topologySwitched && minFrame >= switchTopologyFrame) {
			topologySwitched = true;
			for (unsigned i = 0; i < players; ++i) {
				struct GBA* gba = p[i].core->board;
				GBASIOSetDriver(&gba->sio, NULL);
				p[i].asleep = false;
			}
			for (unsigned i = 0; i < players; ++i) {
				struct GBA* gba = p[i].core->board;
				if (!GBASIORingAttach(&ring, &p[i].ring)) goto done;
				GBASIOSetDriver(&gba->sio, &p[i].ring.d);
				p[i].quantum = (struct mTimingEvent) { .context = &p[i], .callback = yieldRingCore, .name = "Ring runner scheduling quantum", .priority = 0xFF };
				mTimingSchedule(p[i].core->timing, &p[i].quantum, ringQuantum);
			}
			ringMode = true;
		}
#ifdef ENABLE_DEBUGGERS
	if (tracePath && traceAddress && !debuggerAttached && minFrame >= traceFromFrame) {
		trace.output = fopen(tracePath, "w");
		if (!trace.output) { perror(tracePath); goto done; }
		mDebuggerInit(&debugger);
		mDebuggerAttach(&debugger, p[tracePlayer].core);
		mDebuggerAttachModule(&debugger, &trace.module);
		debuggerAttached = true;
		struct mWatchpoint wp = { .segment = -1, .minAddress = traceAddress, .maxAddress = traceAddress + 16, .type = WATCHPOINT_RW };
		if (debugger.platform->setWatchpoint(debugger.platform, &trace.module, &wp) < 0) goto done;
        struct mBreakpoint bp = { .segment = -1, .address = 0x3B4, .type = BREAKPOINT_HARDWARE };
        if (debugger.platform->setBreakpoint(debugger.platform, &trace.module, &bp) < 0) goto done;
        bp.address = 0;
        if (debugger.platform->setBreakpoint(debugger.platform, &trace.module, &bp) < 0) goto done;
        bp.address = 4;
        if (debugger.platform->setBreakpoint(debugger.platform, &trace.module, &bp) < 0) goto done;
	}
#endif
		if (minFrame >= missedFromFrame) ring.captureMisses = true;
		if (minFrame >= breakFrame) ring.openInputs = 1;
		if (minFrame >= restoreFrame) ring.openInputs = 0;
		if (barrierState && minFrame > frames + 240) {
            fprintf(stderr, "Requested game barrier was not reached within 240 video frames\n");
            snapshotFailed = true;
            break;
        }
        if (untilScene && minFrame != sceneCheckFrame) {
            sceneCheckFrame = minFrame;
            allSceneMatch = true;
            for (unsigned i = 0; i < players; ++i)
                if (p[i].core->busRead32(p[i].core, 0x03002E20) != untilScene ||
                    (untilWatch && (p[i].core->busRead32(p[i].core, watch) & untilWatchMask) != untilWatchValue)) allSceneMatch = false;
            if (!allSceneMatch) sceneMatchedFrame = UINT_MAX;
            else if (sceneMatchedFrame == UINT_MAX) sceneMatchedFrame = minFrame;
            /* Scene pointers can change before their initialization runs.
             * Allow published UI state to settle before a review snapshot. */
            if (allSceneMatch && minFrame - sceneMatchedFrame < settleFrames) allSceneMatch = false;
        }
        if (untilScene && !allSceneMatch && minFrame >= frames) {
            fprintf(stderr, "Requested scene was not reached within the video-frame budget\n");
            break;
        }
        if (barrierState && (untilScene ? allSceneMatch : minFrame >= frames) && !barrierRound) {
			for (unsigned i = 0; i < players; ++i) {
				uint32_t round = p[i].core->busRead32(p[i].core, barrierState + 80);
				if (round > barrierRound) barrierRound = round;
				if (p[i].core->busRead8(p[i].core, barrierState + 110)) barrierOwner = (int)i;
			}
			barrierRound += 2;
			if (ringQuantum > 32) ringQuantum = 32;
		}
		if (minFrame != lastMinFrame) {
			lastMinFrame = minFrame;
			stagnantSteps = 0;
			for (unsigned k = 0; k < nPokes; ++k) {
				if (!pokes[k].applied && minFrame >= pokes[k].frame) {
					pokes[k].applied = true;
					for (unsigned i = 0; i < players; ++i)
						p[i].core->busWrite32(p[i].core, pokes[k].addr, pokes[k].value);
				}
			}
		} else if (++stagnantSteps > (ringMode ? 4000000U : 1000000U)) {
			fprintf(stderr, "No video-frame progress; nodes:");
			for (unsigned i = 0; i < players; ++i) {
				int32_t pc = 0;
				p[i].core->readRegister(p[i].core, "pc", &pc);
				fprintf(stderr, " %u(frame=%u,pc=%08x,sleep=%u)", i, p[i].core->frameCounter(p[i].core), (unsigned) pc, p[i].asleep);
			}
			fputc('\n', stderr);
			if (barrierState) {
				snapshotFailed = true;
				break;
			}
			goto done;
		}
		if (barrierRound && !barrierCommitDone) {
			if (barrierOwner < 0) {
				barrierCommitDone = true;
			} else {
				struct mCore* oc = p[barrierOwner].core;
				uint32_t oround = oc->busRead32(oc, barrierState + 80);
				uint8_t oseq = oc->busRead8(oc, barrierState + 108);
				if (oround >= barrierRound && oseq != ((barrierRound - 1) & 3))
					barrierCommitDone = true;
			}
		}
		for (unsigned i = 0; i < players; ++i) {
			struct mCore* core = p[i].core;
			unsigned frame = core->frameCounter(core);
			if (barrierCommitDone && core->busRead32(core, barrierState + 80) == barrierRound) {
				bool nextInput = core->busRead8(core, barrierState + 113) &&
				                 !core->busRead8(core, barrierState + 112) &&
				                 !core->busRead8(core, barrierState + 119);
				if (!barrierBeforeInput) frozen[i] |= nextInput;
				else frozen[i] |= core->busRead8(core, barrierState + 144);
			}
			if (barrierState ? !frozen[i] : frame < frames) complete = false;
			if (p[i].asleep || frozen[i]) continue;
			uint64_t now = mTimingGlobalTime(core->timing) - p[i].phaseOffset;
			if (now < earliest) { earliest = now; selected = i; }
		}
		if (complete) break;
		if (selected < 0 || ++steps > (uint64_t) frames * players * 400000) {
			fprintf(stderr, "Link deadlock or instruction budget exhausted\n"); goto done;
		}
		bool profiling = profilePath && selected == (int)tracePlayer &&
		                 p[selected].core->frameCounter(p[selected].core) >= (profileFrom == UINT_MAX ? videoFrom : profileFrom) &&
		                 p[selected].core->frameCounter(p[selected].core) < frames &&
                         p[selected].core->frameCounter(p[selected].core) < profileUntil;
		struct InstructionProfile instructionProfile = { .core = p[selected].core };
#ifdef ENABLE_DEBUGGERS
        if (selected == (int) tracePlayer && debuggerAttached && p[tracePlayer].core->frameCounter(p[tracePlayer].core) >= debugStepFrame)
            {
            struct mCore* traced = p[tracePlayer].core;
            int32_t pc, sp, lr;
            traced->readRegister(traced, "pc", &pc);
            traced->readRegister(traced, "sp", &sp);
            traced->readRegister(traced, "lr", &lr);
            history[historyIndex++ & 1023] = (struct InstructionHistory) { pc, traced->busRead32(traced, pc & ~1), sp, lr, traced->busRead32(traced, sp) };
            if ((uint32_t)sp < 0x03000000 || (uint32_t)sp >= 0x03008000) {
                for (unsigned h = 0; h < 1024; ++h) {
                    unsigned index = (historyIndex + h) & 1023;
                    fprintf(stderr, "History %08x ins=%08x sp=%08x lr=%08x top=%08x\n", history[index].pc, history[index].instruction, history[index].sp, history[index].lr, history[index].top);
                }
                fprintf(stderr, "Invalid stack at frame %u\n", traced->frameCounter(traced));
                goto done;
            }
            if (profiling) profileInstruction(traced->cpu, &instructionProfile);
            mDebuggerRun(&debugger);
        }
        else
#endif
		    if (barrierBeforeInput && barrierRound) {
		        /* The pre-input marker lasts only a few instructions. Keep
		         * coarse scheduling for the run and step precisely at its end. */
		        if (profiling) profileInstruction(p[selected].core->cpu, &instructionProfile);
		        if (sCovBitmap) recordCoverageInstruction(p[selected].core->cpu, NULL);
		        p[selected].core->step(p[selected].core);
		    } else if (profiling) {
		        /* Observe instructions inside the normal scheduling quantum.
		         * Yielding one console after every instruction changes relative
		         * serial IRQ delivery and perturbs the workload being measured. */
		        ARMRunLoopWithHook(p[selected].core->cpu, profileInstruction, &instructionProfile);
		    } else if (sCovBitmap) {
		        ARMRunLoopWithHook(p[selected].core->cpu, recordCoverageInstruction, NULL);
		    } else {
		        p[selected].core->runLoop(p[selected].core);
		    }
		if (profiling) {
			flushInstructionProfile(&instructionProfile);
			if (instructionProfile.overflow) {
				fprintf(stderr, "CPU profile exceeded 32768 distinct instruction addresses\n");
				goto done;
			}
		}
	}
	if (profilePath) {
		FILE* profile = fopen(profilePath, "w");
		if (!profile) { perror(profilePath); goto done; }
		fprintf(profile, "pc,cycles\n");
		for (unsigned i = 0; i < 32768; ++i) if (cycleProfile[i].address)
			fprintf(profile, "%08x,%" PRIu64 "\n", cycleProfile[i].address - 1, cycleProfile[i].cycles);
		fclose(profile);
	}
	result = captureFailed || snapshotFailed || (untilScene && !allSceneMatch) ? 1 : 0;
	printf("{\"bios\":\"%s\",\"topology\":\"%s\",\"profileScheduling\":\"%s\",\"players\":%u,\"frames\":%u,\"steps\":%llu,\"transfers\":%llu,\"missedReceivers\":%llu,\"collisions\":%llu,\"faults\":{\"slips\":%llu,\"flips\":%llu,\"ffs\":%llu,\"drops\":%llu},\"nodes\":[", hle ? "hle" : "real", ringMode ? "ring" : "stock", profilePath ? "quantum" : "none", players, frames, (unsigned long long) steps, (unsigned long long) ring.transfers, (unsigned long long) ring.missedReceivers, (unsigned long long) ring.collisions, (unsigned long long) ring.faultSlips, (unsigned long long) ring.faultFlips, (unsigned long long) ring.faultFfs, (unsigned long long) ring.faultDrops);
	for (unsigned i = 0; i < players; ++i) {
		struct mCore* core = p[i].core;
		int32_t pc = 0;
		core->readRegister(core, "pc", &pc);
		int32_t lr = 0, sp = 0;
		core->readRegister(core, "lr", &lr);
		core->readRegister(core, "sp", &sp);
		uint32_t magic = core->busRead32(core, 0x02000000);
		uint32_t id = core->busRead32(core, 0x02000004);
		uint32_t count = core->busRead32(core, 0x02000008);
		uint32_t rounds = core->busRead32(core, 0x0200000C);
		uint32_t errors = core->busRead32(core, 0x02000010);
		uint32_t timeouts = core->busRead32(core, 0x02000014);
		if (expectPoc && (magic != 0x52494E47 || id != (i + players - expectHost) % players || count != players || rounds < 100 || errors || timeouts)) result = 1;
		printf("%s{\"slot\":%u,\"frame\":%u,\"siocnt\":%u,\"watch\":%u,\"poc\":{\"magic\":%u,\"id\":%u,\"count\":%u,\"rounds\":%u,\"errors\":%u,\"timeouts\":%u,\"frameCycles\":%u,\"inputs\":[", i ? "," : "", i, core->frameCounter(core), core->busRead16(core, 0x04000128), watch ? core->busRead32(core, watch) : 0, magic, id, count, rounds, errors, timeouts, core->busRead32(core, 0x02000040));
		for (unsigned j = 0; j < 8; ++j) printf("%s%u", j ? "," : "", core->busRead32(core, 0x02000020 + j * 4));
		printf("]},\"pc\":%u,\"lr\":%u,\"sp\":%u,\"irq\":%u,\"ime\":%u,\"gameFrames\":%u", (unsigned) pc, (unsigned) lr, (unsigned) sp, core->busRead16(core, 0x04000200), core->busRead16(core, 0x04000208), core->busRead32(core, 0x03002E30));
        if (playback.routes[i].checkpoints) {
            printf(",\"routeCheckpoints\":%u,\"nativeCheckpoints\":%u,\"routeHeader\":%u,\"nativeHeader\":%u,\"route\":[", playback.routes[i].checkpoints,
                   core->busRead16(core, 0x03002E58), playback.routes[i].headerIndex, core->busRead8(core, 0x03003621));
            for (unsigned cp = 0; cp < playback.routes[i].checkpoints; ++cp)
                printf("%s[%d,%d,%d]", cp ? "," : "", playback.routes[i].x[cp], playback.routes[i].y[cp], playback.routes[i].count[cp]);
            printf("]");
        }
        if (barrierState) {
            printf(",\"barrier\":{\"round\":%u,\"errors\":%u,\"timeouts\":%u,\"id\":%u,\"count\":%u}",
                   core->busRead32(core, barrierState + 80), core->busRead32(core, barrierState + 88),
                   core->busRead32(core, barrierState + 92), core->busRead8(core, barrierState + 106),
                   core->busRead8(core, barrierState + 107));
        }
		if (dumpAddress) {
			printf(",\"dump\":[");
			for (unsigned j = 0; j < dumpWords; ++j) printf("%s%u", j ? "," : "", snapshotWord(core, dumpAddress + j * 4));
			printf("]");
		}
        {
            struct GBA* gba = core->board;
            if (saveStatePrefix) {
                char spath[PATH_MAX];
                snprintf(spath, sizeof(spath), "%s-%u.ss", saveStatePrefix, i);
                struct VFile* svf = VFileOpen(spath, O_CREAT | O_TRUNC | O_RDWR);
                if (svf) {
                    mCoreSaveStateNamed(core, svf, SAVESTATE_ALL);
                    svf->close(svf);
                }
            }
            printf(",\"rumble\":{\"on\":%u,\"off\":%u,\"hwDevices\":%u}",
                   p[i].rumble.onCount, p[i].rumble.offCount, gba->memory.hw.devices);
            printf(",\"hwAudit\":{\"nestedIrq\":%u,\"ieWriteWhileIme\":%u,\"irqDuringRomDma\":%u,\"uartRxOverrun\":%u,\"swiInIrq\":%u,\"lastIeWritePc\":%u,\"lastNestedIrqPc\":%u,\"lastUartOverrunPc\":%u,\"spIrqMin\":%u,\"spUsrMin\":%u}",
                   gba->hwAudit.nestedIrqCount, gba->hwAudit.ieWriteWhileImeCount,
                   gba->hwAudit.irqDuringRomDmaCount, gba->hwAudit.uartRxOverrunCount,
                   gba->hwAudit.swiInIrqCount, gba->hwAudit.lastIeWritePc,
                   gba->hwAudit.lastNestedIrqPc, gba->hwAudit.lastUartOverrunPc,
                   gba->hwAudit.spIrqMin, gba->hwAudit.spUsrMin);
            printf(",\"displayRegisters\":[");
            for (unsigned j = 0; j < 48; ++j) printf("%s%u", j ? "," : "", gba->memory.io[j]);
            printf("]");
        }
		{
			printf(",\"game\":{\"sceneMain\":%u,\"humanCount\":%u,\"localId\":%u,\"raceFlags\":%u,\"finishLap\":%u,\"engineClass\":%u,\"headerIndex\":%u,\"drivers\":[", core->busRead32(core, 0x03002E20), core->busRead8(core, 0x0300361B), core->busRead8(core, 0x0300361C), core->busRead16(core, 0x0300361E), core->busRead8(core, 0x0300362B), core->busRead8(core, 0x03003620), core->busRead8(core, 0x03003621));
			for (unsigned j = 0; j < 8; ++j) {
				uint32_t driver = core->busRead32(core, 0x03003638 + j * 4);
				bool valid = (driver >= 0x02000000 && driver < 0x0203FFBC) || (driver >= 0x03000000 && driver < 0x03007FBC);
				uint32_t graphics = valid ? core->busRead32(core, driver + 0xD0) : 0;
				unsigned mip = valid ? core->busRead8(core, driver + 0x19C) : 255;
				unsigned bytes = mip <= 2 ? 2048U >> (mip * 2) : 0;
				bool graphicsMatch = bytes && graphics >= 0x08000000 && graphics < 0x0A000000 - bytes;
				for (unsigned offset = 0; graphicsMatch && offset < bytes; offset += 4)
					graphicsMatch = core->rawRead32(core, graphics + offset, -1) == core->rawRead32(core, 0x06014000 + j * 2048 + offset, -1);
				printf("%s{\"address\":%u,\"position\":[%d,%d,%d]", j ? "," : "", driver,
				       valid ? (int32_t) core->busRead32(core, driver) : 0,
				       valid ? (int32_t) core->busRead32(core, driver + 4) : 0,
				       valid ? (int32_t) core->busRead32(core, driver + 8) : 0);
                printf(",\"id\":%u,\"character\":%u,\"yaw\":%u,\"checkpoint\":%u,\"lap\":%u,\"points\":%u,\"balloons\":%u,\"graphicsSource\":%u,\"graphicsBytes\":%u,\"graphicsMatch\":%s}",
                       valid ? core->busRead8(core, driver + 0xEC) : 255,
                       valid ? core->busRead8(core, driver + 0x4C) : 255,
                       valid ? core->busRead16(core, driver + 0x7C) : 0,
                       valid ? core->busRead8(core, driver + 0x90) & 127 : 0,
                       valid ? (int) core->busRead8(core, driver + 0xC7) - 127 : 0,
                       valid ? core->busRead8(core, driver + 0xC4) : 0,
                       valid ? core->busRead8(core, driver + 0x17D) : 0,
                       graphics, bytes, graphicsMatch ? "true" : "false");
			}
            printf("],\"nativeStandings\":[");
            for (unsigned j = 0; j < 8; ++j) {
                uint32_t row = 0x0300007C + j * 16;
                printf("%s{\"place\":%d,\"menuCharacter\":%d,\"points\":%d}", j ? "," : "",
                       (int16_t) core->busRead16(core, row),
                       (int16_t) core->busRead16(core, row + 2),
                       (int16_t) core->busRead16(core, row + 6));
            }
            printf("],\"hud\":{\"skyPalette\":[");
            for (unsigned j = 0; j < 16; ++j)
                printf("%s%u", j ? "," : "", core->rawRead16(core, 0x05000120 + j * 2, -1));
            printf("],\"portraits\":[");
            for (unsigned row = 0; row < 4; ++row) {
                printf("%s[", row ? "," : "");
                for (unsigned tile = 0; tile < 4; ++tile)
                    printf("%s%u", tile ? "," : "", core->rawRead16(core, mapBuffer + ((3 + row * 3 + tile / 2) * 32 + 1 + tile % 2) * 2, -1));
                printf("]");
            }
            printf("],\"minimapTiles\":[");
            for (unsigned tile = 0; tile < 64; ++tile)
                printf("%s%u", tile ? "," : "", core->rawRead16(core, mapBuffer + ((12 + tile / 8) * 32 + 22 + tile % 8) * 2, -1));
            unsigned balloons[8] = {0};
            struct GBA* gba = core->board;
            for (unsigned object = 0; object < 128; ++object) {
                uint16_t* obj = gba->video.oam.raw + object * 4;
                if ((obj[0] & 0x300) == 0x200) continue;
                if (((obj[2] & 1023) == 0x09C && !(obj[0] & 0x2000) && (obj[2] >> 12) >= 8) ||
                    ((obj[0] & 0x2000) && (obj[0] >> 14) == 2 && (obj[2] & 0xC00) == 0x400 && (obj[2] >> 12) < 8))
                    ++balloons[(obj[2] >> 12) - ((obj[0] & 0x2000) ? 0 : 8)];
            }
            printf("],\"balloonSprites\":[");
            for (unsigned j = 0; j < 8; ++j) printf("%s%u", j ? "," : "", balloons[j]);
            printf("],\"identityPalette\":[");
            for (unsigned j = 0; j < 8; ++j)
                printf("%s[%u,%u]", j ? "," : "", core->rawRead16(core, 0x05000220 + j * 32, -1), core->rawRead16(core, 0x05000320, -1));
            uint32_t trackDef = core->rawRead32(core, 0x030033B8, -1);
            unsigned minimapShift = (core->rawRead8(core, 0x03003621, -1) & 32) || core->rawRead8(core, trackDef + 0xCA, -1) ? 20 : 21;
            printf("],\"minimapShift\":%u,\"minimapDots\":[", minimapShift);
            bool firstDot = true;
            for (unsigned j = 0; j < 128; ++j) {
                uint16_t* obj = gba->video.oam.raw + j * 4;
                bool identityDot = (obj[0] & 0x2000) && (obj[0] >> 14) == 0 && (obj[1] >> 14) == 0 && (obj[2] >> 12) < 8;
                bool legacyDot = !(obj[0] & 0x2000) && (obj[2] & 1023) == 0x133 && (obj[2] >> 12) >= 8;
                if ((obj[0] & 0x300) == 0x200 || (!identityDot && !legacyDot)) continue;
                printf("%s[%u,%u,%u]", firstDot ? "" : ",", (obj[2] >> 12) - (identityDot ? 0 : 8), obj[1] & 511, obj[0] & 255);
                firstDot = false;
            }
            printf("],\"mapDisplayMarkers\":[");
            bool firstMapMarker = true;
            if (core->rawRead16(core, 0x04000000, -1) == 0x1441) {
                for (unsigned j = 0; j < 128; ++j) {
                    uint16_t* obj = gba->video.oam.raw + j * 4;
                    unsigned tile = obj[2] & 1023;
                    unsigned size = obj[1] >> 14;
                    if ((obj[0] & 0x300) || (obj[0] >> 14) || size > 1 ||
                        (obj[2] >> 12) != 15 || tile < 0x3E0 || (size == 1 && (tile & 3))) continue;
                    int x = obj[1] & 511, y = obj[0] & 255;
                    if (x >= 256) x -= 512;
                    if (y >= 128) y -= 256;
                    /* 8x8 colored dots (tile 0x3E0+id, centred) or legacy
                     * 16x16 numbered markers (tile 0x3E0+id*4). */
                    if (size == 0)
                        printf("%s[%u,%d,%d]", firstMapMarker ? "" : ",", tile - 0x3E0, x + 4, y + 4);
                    else
                        printf("%s[%u,%d,%d]", firstMapMarker ? "" : ",", (tile - 0x3E0) / 4, x + 7, y + 13);
                    firstMapMarker = false;
                }
            }
            printf("],\"kartPalettesMatch\":[");
            for (unsigned j = 0; j < 8; ++j) {
                bool matches = true, mapped = colorLut != 0;
                /* Matching AMKE's OBJ palette buffer; ignore the transparent
                 * zero entry, now shared by the 8-bpp indicator sprites.
                 * Colour profiles (GBP/DS) store LUT[buffer] in PRAM. */
                for (unsigned entry = 1; entry < 16; ++entry) {
                    uint16_t source = core->rawRead16(core, 0x030004D8 + (8 + j) * 32 + entry * 2, -1);
                    uint16_t shown = core->rawRead16(core, 0x05000200 + (8 + j) * 32 + entry * 2, -1);
                    if (source != shown) matches = false;
                    if (colorLut && core->rawRead16(core, colorLut + (source & 0x7FFF) * 2, -1) != shown) mapped = false;
                }
                printf("%s%s", j ? "," : "", matches || mapped ? "true" : "false");
            }
            printf("]}}");
			uint32_t menu = core->busRead32(core, 0x0203EBE8);
            bool menuActive = menu >= 0x02000000 && menu <= 0x0203F278;
			printf(",\"menu\":{\"address\":%u,\"active\":%s,\"playersMinusOne\":%u,\"localId\":%u,\"state\":%u,\"selection\":[", menu, menuActive ? "true" : "false", menuActive ? core->busRead32(core, menu + 8) : 0, menuActive ? core->busRead32(core, menu + 12) : 0, menuActive ? core->busRead32(core, menu + 0xD84) : 0);
			for (unsigned j = 0; j < 4; ++j) printf("%s%u", j ? "," : "", menuActive ? core->busRead32(core, menu + 0x4FC + j * 4) : 0);
			printf("],\"characters\":[");
			for (unsigned j = 0; j < 4; ++j) printf("%s%u", j ? "," : "", menuActive ? core->busRead32(core, menu + 0x4EC + j * 4) : 0);
			printf("],\"heldKeys\":[");
			for (unsigned j = 0; j < keySlots; ++j) printf("%s%u", j ? "," : "", core->busRead16(core, keysAddress + j * 2));
			printf("]}");
		}
		printf("}");
		if (prefix) {
			char path[4096];
			if (snprintf(path, sizeof(path), "%s-%u.ppm", prefix, i) >= (int) sizeof(path)) { result = 1; continue; }
            if (!writeScreen(path, p[i].completedPixels, p[i].videoWidth, p[i].videoHeight)) result = 1;
		}
	}
	printf("],\"missedSamples\":[");
    for (unsigned i = 0; i < ring.missSampleCount; ++i) {
        const struct GBASIORingMiss* m = &ring.missSamples[i];
        printf("%s{\"slot\":%u,\"frame\":%u,\"pc\":%u,\"lr\":%u,\"cpsr\":%u,\"vcount\":%u,\"ime\":%u,\"ie\":%u,\"irq\":%u,\"dma\":%d}",
               i ? "," : "", m->slot, m->frame, m->pc, m->lr, m->cpsr, m->vcount, m->ime, m->ie, m->irq, m->dma);
    }
    printf("]}\n");
	if (expectPoc && (!ring.transfers || ring.collisions || ring.missedReceivers)) result = 1;
done:
#ifdef ENABLE_DEBUGGERS
	if (debuggerAttached) {
		mDebuggerDetachModule(&debugger, &trace.module);
		p[tracePlayer].core->detachDebugger(p[tracePlayer].core);
		mDebuggerDeinit(&debugger);
	}
	if (trace.output) fclose(trace.output);
#endif
	if (videoLog && fclose(videoLog)) result = 1;
	if (progressLog && fclose(progressLog)) result = 1;
	for (unsigned i = 0; i < initialized; ++i) {
        if (p[i].audio) {
            uint32_t bytes = p[i].audioFrames * 4;
            unsigned rate = p[i].core->audioSampleRate(p[i].core);
            uint8_t header[44] = {0};
            memcpy(header, "RIFF", 4); memcpy(header + 8, "WAVEfmt ", 8);
            memcpy(header + 36, "data", 4);
            STORE_32LE(bytes + 36, 4, header); STORE_32LE(16, 16, header);
            STORE_16LE(1, 20, header); STORE_16LE(2, 22, header);
            STORE_32LE(rate, 24, header); STORE_32LE(rate * 4, 28, header);
            STORE_16LE(4, 32, header); STORE_16LE(16, 34, header); STORE_32LE(bytes, 40, header);
            if (fseek(p[i].audio, 0, SEEK_SET) || fwrite(header, 1, 44, p[i].audio) != 44 || p[i].audioError) result = 1;
            if (fclose(p[i].audio)) result = 1;
        }
		if (ringMode) mTimingDeschedule(p[i].core->timing, &p[i].quantum);
		if (ringMode && p[i].ring.ring) GBASIORingDetach(&p[i].ring);
		mCoreConfigDeinit(&p[i].core->config);
		p[i].core->deinit(p[i].core);
	}
	GBASIOLockstepCoordinatorDeinit(&stock);
	free(p);
    if (recordInputPath) {
        qsort(playback.recordedInputs, playback.recordedCount, sizeof(*playback.recordedInputs), compareInputs);
        FILE* recording = fopen(recordInputPath, "w");
        if (!recording) result = 1;
        else {
            for (size_t i = 0; i < playback.recordedCount; ++i)
                if (fprintf(recording, "%u,%u,%x\n", playback.recordedInputs[i].frame, playback.recordedInputs[i].player, playback.recordedInputs[i].keys) < 0) playback.recordingError = true;
            if (fclose(recording) || playback.recordingError) result = 1;
        }
    }
    free(playback.recordedInputs);
	free(inputs);
	mergeCoverageFile(covPath);
	free(sCovBitmap);
	sCovBitmap = NULL;
	mLogSetDefaultLogger(NULL);
	return result;
}
