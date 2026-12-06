/* The Last of Us Remastered 1.11: texture quality and object detail distance (29 Nov 2026), live
 * from the launcher, the overlay menu (Image tab) and Options > PC SETTINGS.
 *
 * Reverse engineered from the game's render debug menu, which is still compiled in (built at
 * 0x8B7000-0x8B8900; each item names the variable it edits):
 * - The render options are a global struct at 0x181A770 (BSS). +0x7C7 "Pause Texture Streaming"
 *   skips the texture streamer's update (0xB0BEE0, called from 0xB07631, 0xB0809B, 0xB08BA1 only
 *   when the byte is 0): the textures keep the mips they log in with and never get their high
 *   mips from the -tstrm.pak files. Low texture quality = this switch. On a walk in the suburbs
 *   at 1080p it saved ~200 MiB of video memory (1182 -> 984 MiB allocated), with visibly blurrier
 *   ground and bark. +0x7C4 "Flush High Mips" drops the high mips already loaded (read and cleared
 *   at 0xB0A20F / 0xB0A264); it is set together with the pause so that switching to Low in game
 *   gives the memory back.
 * - Foreground LOD (objects, characters): the distance at which a model switches to a coarser LOD
 *   is base * [0x1526068] * [0x152606C] * [0x1526070] + [0x180CB94] (0xA977FC, 0xACF0E7), so a
 *   larger scale keeps the detailed model farther away. 0x1526070 is the debug menu's "Foreground
 *   LOD Distance Scale" (1.0 in .data, nothing else writes it): the detail distance in percent / 100.
 *
 * Everything is checked against the 1.11 image first (the code that reads these variables and the
 * scale's default); with another image nothing is written and the options stay disabled. */
#pragma once
#include <stdint.h>

void runtime_gamesettings_set_image(unsigned char *image, uint64_t size);
/* Called often (the pad's sampling, on the game's thread): applies the settings' values. */
void runtime_gamesettings_tick(void);
/* 1 once the variables were found in this image. */
int runtime_gamesettings_active(void);
