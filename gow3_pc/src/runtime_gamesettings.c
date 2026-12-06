/* Texture quality and object detail distance (see runtime_gamesettings.h). */
#include "runtime_gamesettings.h"
#include "gpu/gow3gpu.h"
#include <stdio.h>
#include <string.h>

#define RENDER_OPTIONS 0x181a770u
#define PAUSE_STREAMING (RENDER_OPTIONS + 0x7c7u)
#define FLUSH_HIGH_MIPS (RENDER_OPTIONS + 0x7c4u)
#define LOD_SCALE 0x1526070u

/* Code that reads the variables, as in update 1.11. */
typedef struct {
    uint32_t offset;
    unsigned char bytes[8];
    unsigned length;
} Check;
static const Check checks[] = {
    {0xb0760c, {0x41, 0x80, 0xbd, 0xc7, 0x07, 0x00, 0x00, 0x00}, 8}, /* cmp byte [r13 + 0x7c7], 0 */
    {0xb0a208, {0x48, 0x8d, 0x05, 0x61, 0x05, 0xd1, 0x00}, 7},       /* lea rax, [rip -> 0x181a770] */
    {0xb0a20f, {0x80, 0xb8, 0xc4, 0x07, 0x00, 0x00, 0x00}, 7},       /* cmp byte [rax + 0x7c4], 0 */
    {0xa97821, {0x48, 0x8d, 0x0d, 0x48, 0xe8, 0xa8, 0x00}, 7},       /* lea rcx, [rip -> 0x1526070] */
};

static unsigned char *game_image;
static int active;
static int applied_low = -1;
static float applied_scale = -1.0f;

void runtime_gamesettings_set_image(unsigned char *image, uint64_t size) {
    game_image = NULL;
    active = 0;
    if (!image || size < (uint64_t)PAUSE_STREAMING + 1) return;
    for (unsigned i = 0; i < sizeof(checks) / sizeof(checks[0]); ++i)
        if (memcmp(image + checks[i].offset, checks[i].bytes, checks[i].length)) {
            puts("Quality settings: unavailable (not The Last of Us Remastered 1.11)");
            return;
        }
    float scale;
    memcpy(&scale, image + LOD_SCALE, 4);
    if (scale != 1.0f) {
        puts("Quality settings: unavailable (the LOD scale is not the game's 1.0)");
        return;
    }
    game_image = image;
    active = 1;
    puts("Quality settings: ready (texture streaming switch, LOD distance scale)");
}

void runtime_gamesettings_tick(void) {
    if (!game_image) return;
    const int low = gow3gpu_settings_texture_quality() == 1;
    if (low != applied_low) {
        /* To Low after the start: the high mips already loaded go too. */
        if (low && applied_low == 0) game_image[FLUSH_HIGH_MIPS] = 1;
        printf("Quality settings: texture quality %s\n", low ? "low (no texture streaming)" : "high");
        applied_low = low;
    }
    game_image[PAUSE_STREAMING] = (unsigned char)low;

    int percent = gow3gpu_settings_fade_distance();
    percent = percent < 100 ? 100 : percent > 400 ? 400 : percent;
    const float scale = (float)percent / 100.0f;
    if (scale != applied_scale) {
        memcpy(game_image + LOD_SCALE, &scale, 4);
        printf("Quality settings: object detail distance %d%%\n", percent);
        applied_scale = scale;
    }
}

int runtime_gamesettings_active(void) { return active; }
