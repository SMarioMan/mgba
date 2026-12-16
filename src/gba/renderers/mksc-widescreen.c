/* Copyright (c) 2013-2026 Jeffrey Pfau and contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include "gba/renderers/mksc-widescreen.h"

#include <mgba/internal/gba/gba.h>

struct HudRect {
	int x0;
	int y0;
	int x1;
	int y1;
};

static const struct HudRect kLeftHud[] = {
	{ 0, 0, 100, 28 },    // Coins + Lap
	{ 0, 28, 32, 128 },   // Player portraits
	{ 0, 120, 64, 160 },  // Position indicator
	{ 0, 112, 48, 152 },  // Time Trial speedometer rim
};

static const struct HudRect kRightHud[] = {
	{ 140, 0, 240, 28 },  // Timer + indicators
	{ 160, 72, 240, 160 }, // Minimap
};

static inline bool _inRectList(const struct HudRect* rects, size_t count, int x, int y) {
	size_t i;
	for (i = 0; i < count; ++i) {
		if (x >= rects[i].x0 && x < rects[i].x1 && y >= rects[i].y0 && y < rects[i].y1) {
			return true;
		}
	}
	return false;
}

static inline bool _isLeftHud(int x, int y) {
	return _inRectList(kLeftHud, sizeof(kLeftHud) / sizeof(kLeftHud[0]), x, y);
}

static inline bool _isRightHud(int x, int y) {
	return _inRectList(kRightHud, sizeof(kRightHud) / sizeof(kRightHud[0]), x, y);
}

bool GBAMkscDetectWidescreen(struct GBA* gba, const uint16_t* vram, uint16_t dispcnt, uint16_t bg0cnt,
                             int extraLeft, int extraRight, bool* outBattle) {
	if (outBattle) {
		*outBattle = false;
	}

	if (extraLeft <= 0 && extraRight <= 0) {
		return false;
	}
	if (!gba || !vram || !gba->memory.rom || gba->memory.romSize < 0xC0) {
		return false;
	}

	const uint8_t* rom = (const uint8_t*) gba->memory.rom;
	if (rom[0xAC] != 'A' || rom[0xAD] != 'M' || rom[0xAE] != 'K') {
		return false;
	}
	if (rom[0xAF] != 'E' && rom[0xAF] != 'J' && rom[0xAF] != 'P') {
		return false;
	}

	if ((dispcnt & 7) > 1) {
		return false;
	}
	// Require BG0..BG3 and OBJ enabled; reject active non-fullscreen transition windows.
	if ((dispcnt & 0x1F00) != 0x1F00 || (dispcnt & 0x8000) != 0) {
		return false;
	}
	if (dispcnt & 0x2000) {
		uint16_t win0h = gba->memory.io[GBA_REG_WIN0H >> 1];
		uint16_t win0v = gba->memory.io[GBA_REG_WIN0V >> 1];
		if (win0h != 0x00F0 || win0v != 0x00A0) {
			return false;
		}
	}
	if (dispcnt & 0x4000) {
		uint16_t win1h = gba->memory.io[GBA_REG_WIN1H >> 1];
		uint16_t win1v = gba->memory.io[GBA_REG_WIN1V >> 1];
		if (win1h != 0x00F0 || win1v != 0x00A0) {
			return false;
		}
	}

	uint16_t bg0Base = bg0cnt & 0x1F0C;
	if (bg0Base != 0x0700 && bg0Base != 0x0600) {
		return false;
	}

	unsigned mapBlock = (bg0cnt >> 8) & 0x1F;
	const uint16_t* map = &vram[(mapBlock * 0x800) >> 1];

	uint16_t raceFlags = 0;
	LOAD_16LE(raceFlags, 0x361E, gba->memory.iwram);
	uint8_t humanCount = ((const uint8_t*) gba->memory.iwram)[0x361B];

	// Battle mode HUD: 1..8 players (1P Battle + stock 2..4 + mksc-ring 5..8).
	if ((raceFlags & 0x0800) && humanCount >= 1 && humanCount <= 8) {
		bool portraitFrame =
			(map[2 * 32 + 0] & 0x3FF) == 4 &&
			(map[2 * 32 + 1] & 0x3FF) == 5 &&
			(map[2 * 32 + 2] & 0x3FF) == 5 &&
			(map[2 * 32 + 3] & 0x3FF) == 4;
		bool itemBox =
			(map[13] & 0x3FF) == 0x74 &&
			(map[14] & 0x3FF) == 0x76 &&
			(map[15] & 0x3FF) == 0x76 &&
			(map[16] & 0x3FF) == 0x74;
		if (portraitFrame && itemBox) {
			if (outBattle) {
				*outBattle = true;
			}
			return true;
		}
	}

	// Race mode HUD (GP, Time Trial, Vs.): "LAP" at cols 4..6 and "TIME"/"LAP" at cols 18..20.
	bool hasLap =
		(map[4] & 0x3FF) == 0x044 &&
		(map[5] & 0x3FF) == 0x045 &&
		(map[6] & 0x3FF) == 0x046;
	bool hasTimeOrLap =
		((map[18] & 0x3FF) == 0x04A && (map[19] & 0x3FF) == 0x04B && (map[20] & 0x3FF) == 0x04C) ||
		((map[18] & 0x3FF) == 0x044 && (map[19] & 0x3FF) == 0x045 && (map[20] & 0x3FF) == 0x046);
	if (hasLap && hasTimeOrLap) {
		return true;
	}
	return false;
}

void GBAVideoSoftwareRendererDetectWidescreen(struct GBAVideoSoftwareRenderer* renderer) {
	uint16_t bg0cnt = renderer->gba ? renderer->gba->memory.io[GBA_REG_BG0CNT >> 1] : 0;
	renderer->wsActive = GBAMkscDetectWidescreen(
		renderer->gba, renderer->d.vram, renderer->dispcnt, bg0cnt,
		renderer->extraLeft, renderer->extraRight, &renderer->wsBattle);
}

void GBAVideoSoftwareRendererDrawBackgroundMode0Hud(struct GBAVideoSoftwareRenderer* renderer,
                                                    struct GBAVideoSoftwareBackground* background, int y) {
	if (background->mosaic) {
		int mosaicV = GBAMosaicControlGetBgV(renderer->mosaic) + 1;
		y -= y % mosaicV;
	}
	int inY = y + background->y - background->offsetY;
	unsigned yBase = inY & 0xF8;
	if (background->size == 2) {
		yBase += inY & 0x100;
	} else if (background->size == 3) {
		yBase += (inY & 0x100) << 1;
	}
	yBase = (background->screenBase >> 1) + (yBase << 2);

	uint32_t flags = background->flags;
	bool blend = (flags & FLAG_TARGET_2) != 0;
	mColor* palette = renderer->normalPalette;
	if (renderer->d.highlightAmount && background->highlight) {
		palette = renderer->highlightPalette;
	}
	if (background->variant) {
		palette = renderer->variantPalette;
		if (renderer->d.highlightAmount && background->highlight) {
			palette = renderer->highlightVariantPalette;
		}
	}

	uint16_t* vram = renderer->d.vram;
	int extraLeft = renderer->extraLeft;
	int rightShift = renderer->extraLeft + renderer->extraRight;

	int outX;
	for (outX = renderer->start; outX < renderer->end; ++outX) {
		int nativeX;
		if (_isLeftHud(outX, y)) {
			nativeX = outX;
		} else if (_isRightHud(outX - rightShift, y)) {
			nativeX = outX - rightShift;
		} else {
			int cx = outX - extraLeft;
			if (cx < 0 || cx >= GBA_VIDEO_HORIZONTAL_PIXELS || _isLeftHud(cx, y) || _isRightHud(cx, y)) {
				continue;
			}
			nativeX = cx;
		}

		uint32_t current = renderer->row[outX];
		if (!IS_WRITABLE(current)) {
			continue;
		}

		int localX = (nativeX + background->x - background->offsetX) & 0x1FF;
		unsigned xBase = localX & 0xF8;
		if (background->size & 1) {
			xBase += (localX & 0x100) << 5;
		}
		uint16_t mapData;
		LOAD_16(mapData, (yBase + (xBase >> 3)) << 1, vram);

		int tileLocalY = inY & 0x7;
		if (GBA_TEXT_MAP_VFLIP(mapData)) {
			tileLocalY = 7 - tileLocalY;
		}
		int tileLocalX = localX & 0x7;
		if (GBA_TEXT_MAP_HFLIP(mapData)) {
			tileLocalX = 7 - tileLocalX;
		}

		unsigned colorIdx = 0;
		if (!background->multipalette) {
			uint32_t charBase = (background->charBase + (GBA_TEXT_MAP_TILE(mapData) << 5)) + (tileLocalY << 2);
			if (UNLIKELY(charBase >= 0x10000)) {
				continue;
			}
			uint32_t tileData;
			LOAD_32(tileData, charBase, vram);
			unsigned pixelData = (tileData >> (tileLocalX * 4)) & 0xF;
			if (!pixelData) {
				continue;
			}
			colorIdx = (GBA_TEXT_MAP_PALETTE(mapData) << 4) | pixelData;
		} else {
			uint32_t charBase = (background->charBase + (GBA_TEXT_MAP_TILE(mapData) << 6)) + (tileLocalY << 3);
			if (UNLIKELY(charBase >= 0x10000)) {
				continue;
			}
			uint32_t tileData;
			if (tileLocalX >= 4) {
				LOAD_32(tileData, charBase + 4, vram);
				colorIdx = (tileData >> ((tileLocalX - 4) * 8)) & 0xFF;
			} else {
				LOAD_32(tileData, charBase, vram);
				colorIdx = (tileData >> (tileLocalX * 8)) & 0xFF;
			}
			if (!colorIdx) {
				continue;
			}
		}

		unsigned color;
		if ((current & (FLAG_IS_BACKGROUND | FLAG_REBLEND)) == FLAG_REBLEND) {
			color = renderer->normalPalette[colorIdx];
		} else {
			color = palette[colorIdx];
		}
		if (blend) {
			_compositeBlendNoObjwin(renderer, &renderer->row[outX], color | flags, current);
		} else {
			_compositeNoBlendNoObjwin(renderer, &renderer->row[outX], color | flags, current);
		}
	}
}

int32_t GBAMkscAdjustSpriteX(bool wsBattle, int extraLeft, int extraRight,
                             const struct GBAObj* sprite, int index, int32_t x) {
	uint16_t attr0 = sprite->a;
	uint16_t attr1 = sprite->b;
	uint16_t attr2 = sprite->c;
	int rawX = GBAObjAttributesBGetX(attr1);
	int rawY = GBAObjAttributesAGetY(attr0);

	// Time Trial speedometer needle (left-anchored).
	if (attr0 == 0x0168 && (attr1 & 0xC1FF) == 0xC1F8 && attr2 == 0x73C0) {
		return x;
	}

	// Battle HUD balloons (left-anchored; 0xDF00 matches both stock 4-bpp 0x8000 and mksc-ring 8-bpp 0xA000).
	if (wsBattle &&
	    (attr0 & 0xDF00) == 0x8000 &&
	    (attr1 & 0xFE00) == 0 &&
	    (rawX == 24 || rawX == 29 || rawX == 34) &&
	    rawY >= 24 && rawY <= 96 &&
	    ((rawY - 24) % 24) == 0) {
		return x;
	}

	// Minimap dots (right-anchored; matches both stock 4-bpp and mksc-ring 8-bpp dots, index < 24 covers Battle).
	if (index < 24 &&
	    (attr0 & 0xC300) == 0 &&
	    (attr1 & 0xC000) == 0 &&
	    rawX >= 160 && rawX < 240 &&
	    rawY >= 72 && rawY < 160) {
		return x + extraLeft + extraRight;
	}

	return x + extraLeft;
}

int32_t GBAVideoSoftwareRendererAdjustSpriteX(const struct GBAVideoSoftwareRenderer* renderer,
                                              const struct GBAObj* sprite, int index, int32_t x) {
	return GBAMkscAdjustSpriteX(renderer->wsBattle, renderer->extraLeft, renderer->extraRight, sprite, index, x);
}

int GBAVideoRendererCleanOAMExtended(struct GBAObj* oam, struct GBAVideoRendererSprite* sprites,
                                     int offsetY, int extraLeft, int extraRight) {
	int i;
	int oamMax = 0;
	for (i = 0; i < 128; ++i) {
		struct GBAObj obj;
		LOAD_16LE(obj.a, 0, &oam[i].a);
		LOAD_16LE(obj.b, 0, &oam[i].b);
		LOAD_16LE(obj.c, 0, &oam[i].c);
		if (GBAObjAttributesAIsTransformed(obj.a) || !GBAObjAttributesAIsDisable(obj.a)) {
			int width = GBAVideoObjSizes[GBAObjAttributesAGetShape(obj.a) * 4 + GBAObjAttributesBGetSize(obj.b)][0];
			int height = GBAVideoObjSizes[GBAObjAttributesAGetShape(obj.a) * 4 + GBAObjAttributesBGetSize(obj.b)][1];
			int32_t x = (uint32_t) GBAObjAttributesBGetX(obj.b) << 23;
			x >>= 23;
			int cycles;
			if (GBAObjAttributesAIsTransformed(obj.a)) {
				height <<= GBAObjAttributesAGetDoubleSize(obj.a);
				width <<= GBAObjAttributesAGetDoubleSize(obj.a);
				cycles = 8 + width * 2;
				if (x < 0) {
					cycles += x;
				}
			} else {
				cycles = width - 2;
				if (x < 0) {
					if (x + width <= -extraLeft) {
						continue;
					}
					cycles += x >> 1;
				}
			}
			if (GBAObjAttributesAGetY(obj.a) >= GBA_VIDEO_VERTICAL_PIXELS && GBAObjAttributesAGetY(obj.a) + height < VIDEO_VERTICAL_TOTAL_PIXELS) {
				continue;
			}
			if (x >= GBA_VIDEO_HORIZONTAL_PIXELS + extraRight || x + width <= -extraLeft) {
				continue;
			}
			int y = GBAObjAttributesAGetY(obj.a) + offsetY;
			if (y + height > 256) {
				y -= 256;
			}
			sprites[oamMax].y = y;
			sprites[oamMax].endY = y + height;
			sprites[oamMax].cycles = cycles;
			sprites[oamMax].obj = obj;
			sprites[oamMax].index = i;
			++oamMax;
		}
	}
	return oamMax;
}
