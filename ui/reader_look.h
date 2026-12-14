/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Reader's look, chosen in the Reader's own screens and kept in the device config (config.h), apart from the device
 * Font Size: the body size and the page colour. Implemented in reader_view.c. */
#ifndef READER_LOOK_H
#define READER_LOOK_H
#include "lvgl/lvgl.h"
#define RLOOK_CFG_PX "reader_font_px"     /* 14, 16, 18, 20 or 22; anything else reads as 16 */
int rlook_px(void);                        /* the body size in px */
const lv_font_t *rlook_font(int px);       /* the Reader face of px (14 to 28, even), with the international fallback chain */
#define RLOOK_CFG_PAGE "reader_page"      /* 1 white, anything else black */
void rlook_next_px(void);                  /* the next size up, after 22 back to 14; saved */
int  rlook_white(void);                    /* 1: the page is white, 0: black */
void rlook_toggle_page(void);              /* saved */
lv_color_t rlook_paper(void);              /* the page */
lv_color_t rlook_ink(lv_opa_t opa);        /* text and marks: ink over the page at opa (LV_OPA_COVER: the ink itself) */
#define RLOOK_SOFT   184                   /* italic, code, End of book, the progress */
#define RLOOK_QUOTE  112                   /* the block quote bar */
#define RLOOK_RULE    80                   /* a thematic break */
#define RLOOK_CODEBG  36                   /* a code block's background */
#endif
