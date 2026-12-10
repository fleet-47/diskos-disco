lv_markdown (https://github.com/prestonbrown/lv_markdown), commit 77ec2c0c91614a50575a44c39d8db52c057ae681
(2026-02-12): src/lv_markdown.{c,h}, src/lv_markdown_style.{c,h}, deps/md4c/md4c.{c,h} and LICENCE.txt. MIT
(LICENCE.txt); the bundled md4c (Martin Mitas, MIT, licence in the md4c.c/md4c.h headers) is unmodified.
Used by the Reader (ui/reader_view.c).

Patched for the vendored LVGL 9.2.2 (lv_markdown targets a newer LVGL), and for the Reader (5); every other file is as upstream:

1. lv_markdown.c: lv_spangroup_add_span -> lv_spangroup_new_span (three calls; 9.2.2 name, lvgl/src/widgets/span/lv_span.h).
2. lv_markdown.c: lv_spangroup_refresh -> lv_spangroup_refr_mode (two calls; 9.2.2 name, lv_span.h).
3. lv_markdown.c: lv_calloc(1, sizeof(lv_markdown_data_t)) -> lv_malloc_zeroed(sizeof(lv_markdown_data_t))
   (9.2.2 has no lv_calloc; lvgl/src/stdlib/lv_mem.h).
4. lv_markdown.c: lv_spangroup_set_mode(sg, LV_SPAN_MODE_BREAK) after each lv_obj_set_width(sg, LV_PCT(100)) (two
   places). Upstream removed these calls for LVGL 9.4 in commit 10ce6a2; in 9.2.2 a spangroup starts in
   LV_SPAN_MODE_EXPAND, whose self size is one line high (lv_span.c), so wrapped paragraphs would be clipped.
5. lv_markdown.c, lv_markdown_style.{c,h}: emphasis fallbacks for a reader with one font per block. Italic without an
   italic font is drawn in the new `italic_color` style field (default grey) instead of underlined; faux bold uses +1
   letter spacing instead of +2. Neither changes a span's font, so a block's lines keep one height.

Built with -I$(APP)/lvgl and this folder's src/ and deps/md4c/ on the include path (ui/Makefile), because the
sources include "lvgl.h" and "md4c.h". Under ui/vendor/ they are outside the check-theme scan (ui/Makefile).
