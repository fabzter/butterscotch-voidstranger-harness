#ifndef BUTTERSCOTCH_RENDER_CONSTANTS_H
#define BUTTERSCOTCH_RENDER_CONSTANTS_H

/* Canonical GameMaker renderer enum constants shared by the runtime renderer
 * and the dependency-free snapshot wire validator. */

/* GameMaker blend modes. */
#define bm_complex -1

#define bm_normal 0
#define bm_add 1
#define bm_max 2
#define bm_subtract 3
#define bm_min 4
#define bm_reverse_subtract 5

/* GameMaker blend-equation constants intentionally alias the simple blend-mode
 * values. */
#define bm_eq_add bm_add
#define bm_eq_max bm_max
#define bm_eq_subtract bm_subtract
#define bm_eq_min bm_min
#define bm_eq_reverse_subtract bm_reverse_subtract

#define bm_zero 1
#define bm_one 2
#define bm_src_color 3
#define bm_inv_src_color 4
#define bm_src_alpha 5
#define bm_inv_src_alpha 6
#define bm_dest_alpha 7
#define bm_inv_dest_alpha 8
#define bm_dest_color 9
#define bm_inv_dest_color 10
#define bm_src_alpha_sat 11

/* GameMaker text alignment constants. */
#define fa_left 0
#define fa_center 1
#define fa_right 2

#define fa_top 0
#define fa_middle 1
#define fa_bottom 2

#endif /* BUTTERSCOTCH_RENDER_CONSTANTS_H */
