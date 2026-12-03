// Button prompts in the controller's own style: the game's button glyph pictures relabelled as they are uploaded
// (runtime/nvn/glyphs.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "nvn.h"

// A buffer -> texture copy of one whole level (blocks: linear BC3, `row` bytes a row of blocks), about to go to the
// GPU: a glyph's level is redrawn in place. true: changed.
bool glyphs_on_copy(NvnTexture *t, int level, uint8_t *blocks, uint32_t w, uint32_t h, uint32_t row);
// Once a frame: glyphs drawn in an older style (another controller, the setting) are redrawn and uploaded again
void glyphs_restyle(void (*upload)(NvnTexture *t, int level, const uint8_t *blocks, uint32_t w, uint32_t h));
// A texture finalized
void glyphs_forget(NvnTexture *t);
