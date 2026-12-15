/* Copyright (c) 2013-2026 Jeffrey Pfau and contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#ifndef GBA_MKSC_WIDESCREEN_H
#define GBA_MKSC_WIDESCREEN_H

#include "gba/renderers/software-private.h"

struct GBA;

bool GBAMkscDetectWidescreen(struct GBA* gba, const uint16_t* vram, uint16_t dispcnt, uint16_t bg0cnt,
                             int extraLeft, int extraRight, bool* outBattle);

int32_t GBAMkscAdjustSpriteX(bool wsBattle, int extraLeft, int extraRight,
                             const struct GBAObj* sprite, int index, int32_t x);

void GBAVideoSoftwareRendererDetectWidescreen(struct GBAVideoSoftwareRenderer* renderer);

void GBAVideoSoftwareRendererDrawBackgroundMode0Hud(struct GBAVideoSoftwareRenderer* renderer,
                                                    struct GBAVideoSoftwareBackground* background, int y);

int32_t GBAVideoSoftwareRendererAdjustSpriteX(const struct GBAVideoSoftwareRenderer* renderer,
                                              const struct GBAObj* sprite, int index, int32_t x);

int GBAVideoRendererCleanOAMExtended(struct GBAObj* oam, struct GBAVideoRendererSprite* sprites,
                                     int offsetY, int extraLeft, int extraRight);

#endif
