/*
 * pshd_vterm.c — Lightweight headless VT100/ANSI PTY screen buffer for pshd.
 *
 * Opt-in per PTY via PSHD_JOB_VTERM (0 bytes allocated when unused, libc-only).
 * Supports UTF-8 cells, SGR 16/256/24-bit colors & styles, primary + alternate
 * screen (?1049h/?1049l), scroll regions, dirty row tracking, OSC 0/2 title,
 * dynamic resize, and automatic DSR/DA query replies so TUIs never hang.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "pshd_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VT_ATTR_BOLD      (1u << 0)
#define VT_ATTR_DIM       (1u << 1)
#define VT_ATTR_ITALIC    (1u << 2)
#define VT_ATTR_UNDERLINE (1u << 3)
#define VT_ATTR_INVERSE   (1u << 4)

#define VT_COLOR_DEFAULT  0u
#define VT_COLOR_IDX_TAG  0x01000000u
#define VT_COLOR_RGB_TAG  0x02000000u
#define VT_CP_WIDE_CONT   0xFFFFFFFFu

#define VT_MAX_CSI_PARAMS 16
#define VT_MAX_TITLE      256

typedef struct {
    uint32_t cp;
    uint32_t fg;
    uint32_t bg;
    uint16_t attrs;
    uint16_t pad;
} vt_cell_t;

enum vt_state {
    VT_GROUND = 0,
    VT_ESC,
    VT_ESC_INTER,
    VT_CSI,
    VT_OSC,
    VT_OSC_ESC,
    VT_DCS,
    VT_DCS_ESC,
};

struct pshd_vterm {
    uint16_t rows;
    uint16_t cols;
    vt_cell_t *main_grid;
    vt_cell_t *alt_grid;
    vt_cell_t *grid;
    uint8_t *dirty;

    int alt_active;
    int cur_r;
    int cur_c;
    int cur_visible;
    int wrap_pending;

    int saved_r;
    int saved_c;
    int alt_saved_r;
    int alt_saved_c;

    int scroll_top;
    int scroll_bot;

    uint32_t fg;
    uint32_t bg;
    uint16_t attrs;

    /* Streaming UTF-8 decoder */
    uint32_t utf8_cp;
    int utf8_rem;

    /* VT parser state */
    enum vt_state st;
    char csi_priv;
    char csi_inter;
    int csi_params[VT_MAX_CSI_PARAMS];
    int csi_nparams;
    int csi_has_digit;

    char osc_buf[VT_MAX_TITLE + 16];
    size_t osc_len;
    char title[VT_MAX_TITLE];
};

static inline vt_cell_t blank_cell(uint32_t fg, uint32_t bg) {
    vt_cell_t c;
    c.cp = ' ';
    c.fg = fg;
    c.bg = bg;
    c.attrs = 0;
    c.pad = 0;
    return c;
}

static void grid_fill(vt_cell_t *g, size_t n, uint32_t fg, uint32_t bg) {
    vt_cell_t b = blank_cell(fg, bg);
    for (size_t i = 0; i < n; i++) g[i] = b;
}

static void mark_dirty(pshd_vterm_t *vt, int r) {
    if (r >= 0 && r < vt->rows && vt->dirty) vt->dirty[r] = 1;
}

static void mark_all_dirty(pshd_vterm_t *vt) {
    if (vt->dirty) memset(vt->dirty, 1, vt->rows);
}

static int cp_width(uint32_t cp) {
    if (cp == 0) return 0;
    /* Combining marks */
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x200B && cp <= 0x200F) || (cp >= 0xFE00 && cp <= 0xFE0F))
        return 0;
    /* Wide CJK / Fullwidth / Emoji */
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x9FFF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

static size_t encode_utf8(uint32_t cp, char out[4]) {
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (char)(0xF0u | (cp >> 18));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    out[0] = '?';
    return 1;
}

pshd_vterm_t *pshd_vterm_new(uint16_t rows, uint16_t cols) {
    if (rows == 0) rows = 24;
    if (cols == 0) cols = 80;
    if (rows > 500) rows = 500;
    if (cols > 500) cols = 500;

    pshd_vterm_t *vt = (pshd_vterm_t *)calloc(1, sizeof(*vt));
    if (!vt) return NULL;
    size_t n = (size_t)rows * (size_t)cols;
    vt->main_grid = (vt_cell_t *)malloc(n * sizeof(vt_cell_t));
    vt->dirty = (uint8_t *)malloc(rows);
    if (!vt->main_grid || !vt->dirty) {
        free(vt->main_grid);
        free(vt->dirty);
        free(vt);
        return NULL;
    }
    vt->rows = rows;
    vt->cols = cols;
    vt->grid = vt->main_grid;
    vt->cur_visible = 1;
    vt->scroll_top = 0;
    vt->scroll_bot = rows - 1;
    grid_fill(vt->main_grid, n, VT_COLOR_DEFAULT, VT_COLOR_DEFAULT);
    memset(vt->dirty, 1, rows);
    return vt;
}

void pshd_vterm_free(pshd_vterm_t *vt) {
    if (!vt) return;
    free(vt->main_grid);
    free(vt->alt_grid);
    free(vt->dirty);
    free(vt);
}

static vt_cell_t *resize_grid(vt_cell_t *old_g, uint16_t old_r, uint16_t old_c,
                              uint16_t new_r, uint16_t new_c) {
    size_t n = (size_t)new_r * (size_t)new_c;
    vt_cell_t *ng = (vt_cell_t *)malloc(n * sizeof(vt_cell_t));
    if (!ng) return NULL;
    grid_fill(ng, n, VT_COLOR_DEFAULT, VT_COLOR_DEFAULT);
    uint16_t copy_r = old_r < new_r ? old_r : new_r;
    uint16_t copy_c = old_c < new_c ? old_c : new_c;
    for (uint16_t r = 0; r < copy_r; r++) {
        memcpy(ng + (size_t)r * new_c, old_g + (size_t)r * old_c,
               (size_t)copy_c * sizeof(vt_cell_t));
    }
    return ng;
}

void pshd_vterm_resize(pshd_vterm_t *vt, uint16_t rows, uint16_t cols) {
    if (!vt || rows == 0 || cols == 0) return;
    if (rows > 500) rows = 500;
    if (cols > 500) cols = 500;
    if (rows == vt->rows && cols == vt->cols) return;

    vt_cell_t *nmain = resize_grid(vt->main_grid, vt->rows, vt->cols, rows, cols);
    if (!nmain) return;
    vt_cell_t *nalt = NULL;
    if (vt->alt_grid) {
        nalt = resize_grid(vt->alt_grid, vt->rows, vt->cols, rows, cols);
        if (!nalt) { free(nmain); return; }
    }
    uint8_t *ndirty = (uint8_t *)malloc(rows);
    if (!ndirty) { free(nmain); free(nalt); return; }

    free(vt->main_grid);
    free(vt->alt_grid);
    free(vt->dirty);
    vt->main_grid = nmain;
    vt->alt_grid = nalt;
    vt->dirty = ndirty;
    vt->rows = rows;
    vt->cols = cols;
    vt->grid = (vt->alt_active && vt->alt_grid) ? vt->alt_grid : vt->main_grid;
    if (vt->cur_r >= rows) vt->cur_r = rows - 1;
    if (vt->cur_c >= cols) vt->cur_c = cols - 1;
    vt->wrap_pending = 0;
    vt->scroll_top = 0;
    vt->scroll_bot = rows - 1;
    mark_all_dirty(vt);
}

static void scroll_up_region(pshd_vterm_t *vt, int top, int bot, int n) {
    if (top < 0) top = 0;
    if (bot >= vt->rows) bot = vt->rows - 1;
    if (top > bot || n <= 0) return;
    int height = bot - top + 1;
    if (n > height) n = height;
    int cols = vt->cols;
    if (n < height) {
        memmove(vt->grid + (size_t)top * cols,
                vt->grid + (size_t)(top + n) * cols,
                (size_t)(height - n) * (size_t)cols * sizeof(vt_cell_t));
    }
    grid_fill(vt->grid + (size_t)(bot - n + 1) * cols,
              (size_t)n * (size_t)cols, VT_COLOR_DEFAULT, vt->bg);
    for (int r = top; r <= bot; r++) mark_dirty(vt, r);
}

static void scroll_down_region(pshd_vterm_t *vt, int top, int bot, int n) {
    if (top < 0) top = 0;
    if (bot >= vt->rows) bot = vt->rows - 1;
    if (top > bot || n <= 0) return;
    int height = bot - top + 1;
    if (n > height) n = height;
    int cols = vt->cols;
    if (n < height) {
        memmove(vt->grid + (size_t)(top + n) * cols,
                vt->grid + (size_t)top * cols,
                (size_t)(height - n) * (size_t)cols * sizeof(vt_cell_t));
    }
    grid_fill(vt->grid + (size_t)top * cols,
              (size_t)n * (size_t)cols, VT_COLOR_DEFAULT, vt->bg);
    for (int r = top; r <= bot; r++) mark_dirty(vt, r);
}

static void vt_newline(pshd_vterm_t *vt) {
    vt->wrap_pending = 0;
    if (vt->cur_r == vt->scroll_bot) {
        scroll_up_region(vt, vt->scroll_top, vt->scroll_bot, 1);
    } else if (vt->cur_r + 1 < vt->rows) {
        vt->cur_r++;
    }
}

static void vt_put_codepoint(pshd_vterm_t *vt, uint32_t cp) {
    int w = cp_width(cp);
    if (w == 0) return;
    if (vt->wrap_pending) {
        vt->cur_c = 0;
        vt_newline(vt);
    }
    if (w == 2 && vt->cur_c == vt->cols - 1) {
        vt->grid[(size_t)vt->cur_r * vt->cols + vt->cur_c] = blank_cell(vt->fg, vt->bg);
        mark_dirty(vt, vt->cur_r);
        vt->cur_c = 0;
        vt_newline(vt);
    }
    size_t idx = (size_t)vt->cur_r * vt->cols + (size_t)vt->cur_c;
    /* Clear orphan half of wide char if overwriting */
    if (vt->grid[idx].cp == VT_CP_WIDE_CONT && vt->cur_c > 0) {
        vt->grid[idx - 1] = blank_cell(VT_COLOR_DEFAULT, VT_COLOR_DEFAULT);
    }
    vt->grid[idx].cp = cp;
    vt->grid[idx].fg = vt->fg;
    vt->grid[idx].bg = vt->bg;
    vt->grid[idx].attrs = vt->attrs;
    if (w == 2 && vt->cur_c + 1 < vt->cols) {
        vt->grid[idx + 1].cp = VT_CP_WIDE_CONT;
        vt->grid[idx + 1].fg = vt->fg;
        vt->grid[idx + 1].bg = vt->bg;
        vt->grid[idx + 1].attrs = vt->attrs;
    }
    mark_dirty(vt, vt->cur_r);
    if (vt->cur_c + w >= vt->cols) {
        vt->cur_c = vt->cols - 1;
        vt->wrap_pending = 1;
    } else {
        vt->cur_c += w;
    }
}

static void vt_reset(pshd_vterm_t *vt) {
    vt->alt_active = 0;
    vt->grid = vt->main_grid;
    grid_fill(vt->main_grid, (size_t)vt->rows * vt->cols, VT_COLOR_DEFAULT, VT_COLOR_DEFAULT);
    vt->cur_r = 0;
    vt->cur_c = 0;
    vt->cur_visible = 1;
    vt->wrap_pending = 0;
    vt->saved_r = 0;
    vt->saved_c = 0;
    vt->scroll_top = 0;
    vt->scroll_bot = vt->rows - 1;
    vt->fg = VT_COLOR_DEFAULT;
    vt->bg = VT_COLOR_DEFAULT;
    vt->attrs = 0;
    vt->title[0] = '\0';
    mark_all_dirty(vt);
}

static void vt_set_alt_screen(pshd_vterm_t *vt, int enable, int save_cursor) {
    if (enable) {
        if (!vt->alt_active) {
            if (save_cursor) { vt->alt_saved_r = vt->cur_r; vt->alt_saved_c = vt->cur_c; }
            if (!vt->alt_grid) {
                vt->alt_grid = (vt_cell_t *)malloc((size_t)vt->rows * vt->cols * sizeof(vt_cell_t));
                if (!vt->alt_grid) return;
            }
            grid_fill(vt->alt_grid, (size_t)vt->rows * vt->cols, VT_COLOR_DEFAULT, VT_COLOR_DEFAULT);
            vt->alt_active = 1;
            vt->grid = vt->alt_grid;
            vt->cur_r = 0;
            vt->cur_c = 0;
            vt->wrap_pending = 0;
            vt->scroll_top = 0;
            vt->scroll_bot = vt->rows - 1;
            mark_all_dirty(vt);
        }
    } else {
        if (vt->alt_active) {
            vt->alt_active = 0;
            vt->grid = vt->main_grid;
            if (save_cursor) {
                vt->cur_r = vt->alt_saved_r < vt->rows ? vt->alt_saved_r : vt->rows - 1;
                vt->cur_c = vt->alt_saved_c < vt->cols ? vt->alt_saved_c : vt->cols - 1;
            }
            vt->wrap_pending = 0;
            vt->scroll_top = 0;
            vt->scroll_bot = vt->rows - 1;
            mark_all_dirty(vt);
        }
    }
}

static void vt_handle_sgr(pshd_vterm_t *vt) {
    int n = vt->csi_nparams;
    if (n == 0) {
        vt->fg = VT_COLOR_DEFAULT;
        vt->bg = VT_COLOR_DEFAULT;
        vt->attrs = 0;
        return;
    }
    for (int i = 0; i < n; i++) {
        int p = vt->csi_params[i];
        if (p == 0) {
            vt->fg = VT_COLOR_DEFAULT;
            vt->bg = VT_COLOR_DEFAULT;
            vt->attrs = 0;
        } else if (p == 1) vt->attrs |= VT_ATTR_BOLD;
        else if (p == 2) vt->attrs |= VT_ATTR_DIM;
        else if (p == 3) vt->attrs |= VT_ATTR_ITALIC;
        else if (p == 4) vt->attrs |= VT_ATTR_UNDERLINE;
        else if (p == 7) vt->attrs |= VT_ATTR_INVERSE;
        else if (p == 22) vt->attrs &= (uint16_t)~(VT_ATTR_BOLD | VT_ATTR_DIM);
        else if (p == 23) vt->attrs &= (uint16_t)~VT_ATTR_ITALIC;
        else if (p == 24) vt->attrs &= (uint16_t)~VT_ATTR_UNDERLINE;
        else if (p == 27) vt->attrs &= (uint16_t)~VT_ATTR_INVERSE;
        else if (p >= 30 && p <= 37) vt->fg = VT_COLOR_IDX_TAG | (uint32_t)(p - 30);
        else if (p == 39) vt->fg = VT_COLOR_DEFAULT;
        else if (p >= 40 && p <= 47) vt->bg = VT_COLOR_IDX_TAG | (uint32_t)(p - 40);
        else if (p == 49) vt->bg = VT_COLOR_DEFAULT;
        else if (p >= 90 && p <= 97) vt->fg = VT_COLOR_IDX_TAG | (uint32_t)(p - 90 + 8);
        else if (p >= 100 && p <= 107) vt->bg = VT_COLOR_IDX_TAG | (uint32_t)(p - 100 + 8);
        else if ((p == 38 || p == 48) && i + 1 < n) {
            int is_fg = (p == 38);
            int mode = vt->csi_params[i + 1];
            if (mode == 5 && i + 2 < n) {
                uint32_t idx = (uint32_t)(vt->csi_params[i + 2] & 0xFF);
                if (is_fg) vt->fg = VT_COLOR_IDX_TAG | idx;
                else vt->bg = VT_COLOR_IDX_TAG | idx;
                i += 2;
            } else if (mode == 2 && i + 4 < n) {
                uint32_t r = (uint32_t)(vt->csi_params[i + 2] & 0xFF);
                uint32_t g = (uint32_t)(vt->csi_params[i + 3] & 0xFF);
                uint32_t b = (uint32_t)(vt->csi_params[i + 4] & 0xFF);
                uint32_t col = VT_COLOR_RGB_TAG | (r << 16) | (g << 8) | b;
                if (is_fg) vt->fg = col;
                else vt->bg = col;
                i += 4;
            }
        }
    }
}

static inline int csi_p(const pshd_vterm_t *vt, int idx, int def) {
    if (idx < vt->csi_nparams && vt->csi_params[idx] > 0)
        return vt->csi_params[idx];
    return def;
}

static inline int csi_p0(const pshd_vterm_t *vt, int idx, int def) {
    if (idx < vt->csi_nparams) return vt->csi_params[idx];
    return def;
}

static void vt_dispatch_csi(pshd_vterm_t *vt, char final_ch,
                            pshd_vterm_reply_fn reply_cb, void *reply_ctx) {
    if (vt->csi_priv == '?') {
        if (final_ch == 'h' || final_ch == 'l') {
            int set = (final_ch == 'h');
            for (int i = 0; i < vt->csi_nparams; i++) {
                int p = vt->csi_params[i];
                if (p == 25) vt->cur_visible = set;
                else if (p == 1049) vt_set_alt_screen(vt, set, 1);
                else if (p == 47 || p == 1047) vt_set_alt_screen(vt, set, 0);
            }
        }
        return;
    }
    if (vt->csi_priv == '>') {
        if (final_ch == 'c' && reply_cb) {
            static const char da2[] = "\x1b[>0;10;1c";
            reply_cb(reply_ctx, (const uint8_t *)da2, sizeof(da2) - 1);
        }
        return;
    }
    if (vt->csi_priv != 0) return;

    int cols = vt->cols, rows = vt->rows;
    switch (final_ch) {
    case 'A': /* CUU */
        vt->wrap_pending = 0;
        vt->cur_r -= csi_p(vt, 0, 1);
        if (vt->cur_r < 0) vt->cur_r = 0;
        break;
    case 'B': /* CUD */
        vt->wrap_pending = 0;
        vt->cur_r += csi_p(vt, 0, 1);
        if (vt->cur_r >= rows) vt->cur_r = rows - 1;
        break;
    case 'C': /* CUF */
        vt->wrap_pending = 0;
        vt->cur_c += csi_p(vt, 0, 1);
        if (vt->cur_c >= cols) vt->cur_c = cols - 1;
        break;
    case 'D': /* CUB */
        vt->wrap_pending = 0;
        vt->cur_c -= csi_p(vt, 0, 1);
        if (vt->cur_c < 0) vt->cur_c = 0;
        break;
    case 'E': /* CNL */
        vt->wrap_pending = 0;
        vt->cur_r += csi_p(vt, 0, 1);
        if (vt->cur_r >= rows) vt->cur_r = rows - 1;
        vt->cur_c = 0;
        break;
    case 'F': /* CPL */
        vt->wrap_pending = 0;
        vt->cur_r -= csi_p(vt, 0, 1);
        if (vt->cur_r < 0) vt->cur_r = 0;
        vt->cur_c = 0;
        break;
    case 'G': /* CHA */
        vt->wrap_pending = 0;
        vt->cur_c = csi_p(vt, 0, 1) - 1;
        if (vt->cur_c < 0) vt->cur_c = 0;
        if (vt->cur_c >= cols) vt->cur_c = cols - 1;
        break;
    case 'd': /* VPA */
        vt->wrap_pending = 0;
        vt->cur_r = csi_p(vt, 0, 1) - 1;
        if (vt->cur_r < 0) vt->cur_r = 0;
        if (vt->cur_r >= rows) vt->cur_r = rows - 1;
        break;
    case 'H':
    case 'f': /* CUP */
        vt->wrap_pending = 0;
        vt->cur_r = csi_p(vt, 0, 1) - 1;
        vt->cur_c = csi_p(vt, 1, 1) - 1;
        if (vt->cur_r < 0) vt->cur_r = 0;
        if (vt->cur_r >= rows) vt->cur_r = rows - 1;
        if (vt->cur_c < 0) vt->cur_c = 0;
        if (vt->cur_c >= cols) vt->cur_c = cols - 1;
        break;
    case 'J': { /* ED */
        int m = csi_p0(vt, 0, 0);
        if (m == 0) {
            size_t pos = (size_t)vt->cur_r * cols + (size_t)vt->cur_c;
            grid_fill(vt->grid + pos, (size_t)rows * cols - pos, VT_COLOR_DEFAULT, vt->bg);
            for (int r = vt->cur_r; r < rows; r++) mark_dirty(vt, r);
        } else if (m == 1) {
            size_t cnt = (size_t)vt->cur_r * cols + (size_t)vt->cur_c + 1u;
            grid_fill(vt->grid, cnt, VT_COLOR_DEFAULT, vt->bg);
            for (int r = 0; r <= vt->cur_r; r++) mark_dirty(vt, r);
        } else if (m == 2 || m == 3) {
            grid_fill(vt->grid, (size_t)rows * cols, VT_COLOR_DEFAULT, vt->bg);
            mark_all_dirty(vt);
        }
        break;
    }
    case 'K': { /* EL */
        int m = csi_p0(vt, 0, 0);
        vt_cell_t *row = vt->grid + (size_t)vt->cur_r * cols;
        if (m == 0) grid_fill(row + vt->cur_c, (size_t)(cols - vt->cur_c), VT_COLOR_DEFAULT, vt->bg);
        else if (m == 1) grid_fill(row, (size_t)vt->cur_c + 1u, VT_COLOR_DEFAULT, vt->bg);
        else if (m == 2) grid_fill(row, (size_t)cols, VT_COLOR_DEFAULT, vt->bg);
        mark_dirty(vt, vt->cur_r);
        break;
    }
    case 'L': /* IL */
        if (vt->cur_r >= vt->scroll_top && vt->cur_r <= vt->scroll_bot)
            scroll_down_region(vt, vt->cur_r, vt->scroll_bot, csi_p(vt, 0, 1));
        break;
    case 'M': /* DL */
        if (vt->cur_r >= vt->scroll_top && vt->cur_r <= vt->scroll_bot)
            scroll_up_region(vt, vt->cur_r, vt->scroll_bot, csi_p(vt, 0, 1));
        break;
    case 'P': { /* DCH */
        int n = csi_p(vt, 0, 1);
        int rem = cols - vt->cur_c;
        if (n > rem) n = rem;
        vt_cell_t *row = vt->grid + (size_t)vt->cur_r * cols;
        if (n < rem) memmove(row + vt->cur_c, row + vt->cur_c + n, (size_t)(rem - n) * sizeof(vt_cell_t));
        grid_fill(row + cols - n, (size_t)n, VT_COLOR_DEFAULT, vt->bg);
        mark_dirty(vt, vt->cur_r);
        break;
    }
    case '@': { /* ICH */
        int n = csi_p(vt, 0, 1);
        int rem = cols - vt->cur_c;
        if (n > rem) n = rem;
        vt_cell_t *row = vt->grid + (size_t)vt->cur_r * cols;
        if (n < rem) memmove(row + vt->cur_c + n, row + vt->cur_c, (size_t)(rem - n) * sizeof(vt_cell_t));
        grid_fill(row + vt->cur_c, (size_t)n, VT_COLOR_DEFAULT, vt->bg);
        mark_dirty(vt, vt->cur_r);
        break;
    }
    case 'X': { /* ECH */
        int n = csi_p(vt, 0, 1);
        int rem = cols - vt->cur_c;
        if (n > rem) n = rem;
        grid_fill(vt->grid + (size_t)vt->cur_r * cols + vt->cur_c, (size_t)n, VT_COLOR_DEFAULT, vt->bg);
        mark_dirty(vt, vt->cur_r);
        break;
    }
    case 'S': /* SU */
        scroll_up_region(vt, vt->scroll_top, vt->scroll_bot, csi_p(vt, 0, 1));
        break;
    case 'T': /* SD */
        scroll_down_region(vt, vt->scroll_top, vt->scroll_bot, csi_p(vt, 0, 1));
        break;
    case 'r': { /* DECSTBM */
        int top = csi_p(vt, 0, 1) - 1;
        int bot = csi_p(vt, 1, rows) - 1;
        if (top < 0) top = 0;
        if (bot >= rows) bot = rows - 1;
        if (top < bot) {
            vt->scroll_top = top;
            vt->scroll_bot = bot;
        } else {
            vt->scroll_top = 0;
            vt->scroll_bot = rows - 1;
        }
        vt->cur_r = 0;
        vt->cur_c = 0;
        vt->wrap_pending = 0;
        break;
    }
    case 's':
        vt->saved_r = vt->cur_r;
        vt->saved_c = vt->cur_c;
        break;
    case 'u':
        vt->cur_r = vt->saved_r < rows ? vt->saved_r : rows - 1;
        vt->cur_c = vt->saved_c < cols ? vt->saved_c : cols - 1;
        vt->wrap_pending = 0;
        break;
    case 'm':
        vt_handle_sgr(vt);
        break;
    case 'n': /* DSR */
        if (reply_cb) {
            int p = csi_p0(vt, 0, 0);
            if (p == 6) {
                char rep[32];
                int rl = snprintf(rep, sizeof(rep), "\x1b[%d;%dR", vt->cur_r + 1, vt->cur_c + 1);
                if (rl > 0) reply_cb(reply_ctx, (const uint8_t *)rep, (size_t)rl);
            } else if (p == 5) {
                static const char ok[] = "\x1b[0n";
                reply_cb(reply_ctx, (const uint8_t *)ok, sizeof(ok) - 1);
            }
        }
        break;
    case 'c': /* DA1 */
        if (reply_cb && csi_p0(vt, 0, 0) == 0) {
            static const char da1[] = "\x1b[?1;2c";
            reply_cb(reply_ctx, (const uint8_t *)da1, sizeof(da1) - 1);
        }
        break;
    default:
        break;
    }
}

static void vt_finish_osc(pshd_vterm_t *vt) {
    vt->osc_buf[vt->osc_len] = '\0';
    if ((vt->osc_buf[0] == '0' || vt->osc_buf[0] == '2') && vt->osc_buf[1] == ';') {
        size_t tlen = vt->osc_len - 2u;
        if (tlen >= sizeof(vt->title)) tlen = sizeof(vt->title) - 1u;
        memcpy(vt->title, vt->osc_buf + 2, tlen);
        vt->title[tlen] = '\0';
    }
    vt->osc_len = 0;
}

void pshd_vterm_feed(pshd_vterm_t *vt, const uint8_t *data, size_t len,
                     pshd_vterm_reply_fn reply_cb, void *reply_ctx) {
    if (!vt || !data || len == 0) return;

    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];

        if (vt->st == VT_OSC) {
            if (b == 0x07) {
                vt_finish_osc(vt);
                vt->st = VT_GROUND;
            } else if (b == 0x1B) {
                vt->st = VT_OSC_ESC;
            } else if (vt->osc_len + 1u < sizeof(vt->osc_buf)) {
                vt->osc_buf[vt->osc_len++] = (char)b;
            }
            continue;
        }
        if (vt->st == VT_OSC_ESC) {
            if (b == '\\') vt_finish_osc(vt);
            vt->st = VT_GROUND;
            continue;
        }
        if (vt->st == VT_DCS) {
            if (b == 0x1B) vt->st = VT_DCS_ESC;
            continue;
        }
        if (vt->st == VT_DCS_ESC) {
            if (b == '\\') vt->st = VT_GROUND;
            else vt->st = VT_DCS;
            continue;
        }

        if (b == 0x1B) {
            vt->utf8_rem = 0;
            vt->st = VT_ESC;
            continue;
        }

        if (vt->st == VT_ESC) {
            if (b == '[') {
                vt->st = VT_CSI;
                vt->csi_priv = 0;
                vt->csi_inter = 0;
                vt->csi_nparams = 0;
                vt->csi_has_digit = 0;
                vt->csi_params[0] = 0;
            } else if (b == ']') {
                vt->st = VT_OSC;
                vt->osc_len = 0;
            } else if (b == 'P') {
                vt->st = VT_DCS;
            } else if (b == '7') {
                vt->saved_r = vt->cur_r;
                vt->saved_c = vt->cur_c;
                vt->st = VT_GROUND;
            } else if (b == '8') {
                vt->cur_r = vt->saved_r < vt->rows ? vt->saved_r : vt->rows - 1;
                vt->cur_c = vt->saved_c < vt->cols ? vt->saved_c : vt->cols - 1;
                vt->wrap_pending = 0;
                vt->st = VT_GROUND;
            } else if (b == 'D') {
                vt_newline(vt);
                vt->st = VT_GROUND;
            } else if (b == 'M') {
                vt->wrap_pending = 0;
                if (vt->cur_r == vt->scroll_top)
                    scroll_down_region(vt, vt->scroll_top, vt->scroll_bot, 1);
                else if (vt->cur_r > 0)
                    vt->cur_r--;
                vt->st = VT_GROUND;
            } else if (b == 'E') {
                vt->cur_c = 0;
                vt_newline(vt);
                vt->st = VT_GROUND;
            } else if (b == 'c') {
                vt_reset(vt);
                vt->st = VT_GROUND;
            } else if (b >= 0x20 && b <= 0x2F) {
                vt->st = VT_ESC_INTER;
            } else {
                vt->st = VT_GROUND;
            }
            continue;
        }
        if (vt->st == VT_ESC_INTER) {
            if (b >= 0x30) vt->st = VT_GROUND;
            continue;
        }
        if (vt->st == VT_CSI) {
            if (b >= '0' && b <= '9') {
                if (!vt->csi_has_digit) {
                    if (vt->csi_nparams < VT_MAX_CSI_PARAMS)
                        vt->csi_params[vt->csi_nparams] = 0;
                    vt->csi_has_digit = 1;
                }
                if (vt->csi_nparams < VT_MAX_CSI_PARAMS) {
                    int v = vt->csi_params[vt->csi_nparams];
                    if (v < 100000) vt->csi_params[vt->csi_nparams] = v * 10 + (b - '0');
                }
            } else if (b == ';' || b == ':') {
                if (vt->csi_nparams < VT_MAX_CSI_PARAMS) {
                    if (!vt->csi_has_digit) vt->csi_params[vt->csi_nparams] = 0;
                    vt->csi_nparams++;
                }
                vt->csi_has_digit = 0;
            } else if (b >= 0x3C && b <= 0x3F) {
                if (vt->csi_nparams == 0 && !vt->csi_has_digit) vt->csi_priv = (char)b;
            } else if (b >= 0x20 && b <= 0x2F) {
                vt->csi_inter = (char)b;
            } else if (b >= 0x40 && b <= 0x7E) {
                if (vt->csi_has_digit && vt->csi_nparams < VT_MAX_CSI_PARAMS)
                    vt->csi_nparams++;
                vt_dispatch_csi(vt, (char)b, reply_cb, reply_ctx);
                vt->st = VT_GROUND;
            } else if (b < 0x20) {
                /* Execute C0 inside CSI */
                if (b == '\r') { vt->cur_c = 0; vt->wrap_pending = 0; }
                else if (b == '\n' || b == '\v' || b == '\f') vt_newline(vt);
                else if (b == '\b') { vt->wrap_pending = 0; if (vt->cur_c > 0) vt->cur_c--; }
            }
            continue;
        }

        /* VT_GROUND */
        if (vt->utf8_rem > 0) {
            if ((b & 0xC0u) == 0x80u) {
                vt->utf8_cp = (vt->utf8_cp << 6) | (b & 0x3Fu);
                vt->utf8_rem--;
                if (vt->utf8_rem == 0) vt_put_codepoint(vt, vt->utf8_cp);
                continue;
            }
            vt->utf8_rem = 0;
        }
        if (b < 0x20u) {
            if (b == '\r') { vt->cur_c = 0; vt->wrap_pending = 0; }
            else if (b == '\n' || b == '\v' || b == '\f') vt_newline(vt);
            else if (b == '\b') { vt->wrap_pending = 0; if (vt->cur_c > 0) vt->cur_c--; }
            else if (b == '\t') {
                vt->wrap_pending = 0;
                int next = ((vt->cur_c / 8) + 1) * 8;
                if (next >= vt->cols) next = vt->cols - 1;
                vt->cur_c = next;
            }
            continue;
        }
        if (b < 0x80u) {
            if (b != 0x7Fu) vt_put_codepoint(vt, b);
        } else if ((b & 0xE0u) == 0xC0u) {
            vt->utf8_cp = b & 0x1Fu; vt->utf8_rem = 1;
        } else if ((b & 0xF0u) == 0xE0u) {
            vt->utf8_cp = b & 0x0Fu; vt->utf8_rem = 2;
        } else if ((b & 0xF8u) == 0xF0u) {
            vt->utf8_cp = b & 0x07u; vt->utf8_rem = 3;
        }
    }
}

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} sb_t;

static void sb_append(sb_t *s, const char *p, size_t n) {
    if (n == 0) return;
    if (s->len + n + 1u > s->cap) {
        size_t nc = s->cap ? s->cap * 2u : 1024u;
        while (nc < s->len + n + 1u) nc *= 2u;
        char *nb = (char *)realloc(s->buf, nc);
        if (!nb) return;
        s->buf = nb;
        s->cap = nc;
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
}

static void sb_append_sgr(sb_t *s, uint32_t fg, uint32_t bg, uint16_t attrs) {
    char tmp[64];
    int pos = 0;
    tmp[pos++] = '\x1b'; tmp[pos++] = '['; tmp[pos++] = '0';
    if (attrs & VT_ATTR_BOLD)      { tmp[pos++] = ';'; tmp[pos++] = '1'; }
    if (attrs & VT_ATTR_DIM)       { tmp[pos++] = ';'; tmp[pos++] = '2'; }
    if (attrs & VT_ATTR_ITALIC)    { tmp[pos++] = ';'; tmp[pos++] = '3'; }
    if (attrs & VT_ATTR_UNDERLINE) { tmp[pos++] = ';'; tmp[pos++] = '4'; }
    if (attrs & VT_ATTR_INVERSE)   { tmp[pos++] = ';'; tmp[pos++] = '7'; }
    if ((fg & 0xFF000000u) == VT_COLOR_IDX_TAG) {
        uint32_t idx = fg & 0xFFu;
        if (idx < 8u) pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";%u", 30u + idx);
        else if (idx < 16u) pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";%u", 90u + (idx - 8u));
        else pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";38;5;%u", idx);
    } else if ((fg & 0xFF000000u) == VT_COLOR_RGB_TAG) {
        pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";38;2;%u;%u;%u",
                        (fg >> 16) & 0xFFu, (fg >> 8) & 0xFFu, fg & 0xFFu);
    }
    if ((bg & 0xFF000000u) == VT_COLOR_IDX_TAG) {
        uint32_t idx = bg & 0xFFu;
        if (idx < 8u) pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";%u", 40u + idx);
        else if (idx < 16u) pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";%u", 100u + (idx - 8u));
        else pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";48;5;%u", idx);
    } else if ((bg & 0xFF000000u) == VT_COLOR_RGB_TAG) {
        pos += snprintf(tmp + pos, sizeof(tmp) - (size_t)pos, ";48;2;%u;%u;%u",
                        (bg >> 16) & 0xFFu, (bg >> 8) & 0xFFu, bg & 0xFFu);
    }
    tmp[pos++] = 'm';
    sb_append(s, tmp, (size_t)pos);
}

void pshd_vterm_push_screen(int ci, uint32_t req_id, uint32_t job_id,
                            pshd_vterm_t *vt, uint32_t req_flags) {
    if (!vt) {
        pshd_client_push_frame(ci, PSHD_MSG_ERROR, req_id, "vterm not enabled", 17);
        return;
    }
    int with_ansi = (req_flags & PSHD_VTERM_F_ANSI) != 0;
    int clear_dirty = (req_flags & PSHD_VTERM_F_DIRTY) != 0;

    sb_t dirty_csv = {0};
    for (uint16_t r = 0; r < vt->rows; r++) {
        if (vt->dirty[r]) {
            char num[16];
            int nl = snprintf(num, sizeof(num), "%s%u", dirty_csv.len ? "," : "", (unsigned)(r + 1));
            if (nl > 0) sb_append(&dirty_csv, num, (size_t)nl);
        }
    }
    if (clear_dirty) memset(vt->dirty, 0, vt->rows);

    sb_t rows_buf = {0};
    for (uint16_t r = 0; r < vt->rows; r++) {
        const vt_cell_t *row = vt->grid + (size_t)r * vt->cols;
        int last = vt->cols - 1;
        while (last >= 0) {
            const vt_cell_t *c = &row[last];
            if (c->cp != ' ' && c->cp != 0) break;
            if (with_ansi && (c->bg != VT_COLOR_DEFAULT || c->attrs != 0)) break;
            last--;
        }
        uint32_t cur_fg = VT_COLOR_DEFAULT, cur_bg = VT_COLOR_DEFAULT;
        uint16_t cur_at = 0;
        int styled = 0;
        for (int col = 0; col <= last; col++) {
            const vt_cell_t *c = &row[col];
            if (c->cp == VT_CP_WIDE_CONT) continue;
            if (with_ansi && (c->fg != cur_fg || c->bg != cur_bg || c->attrs != cur_at)) {
                sb_append_sgr(&rows_buf, c->fg, c->bg, c->attrs);
                cur_fg = c->fg; cur_bg = c->bg; cur_at = c->attrs;
                styled = (cur_fg != VT_COLOR_DEFAULT || cur_bg != VT_COLOR_DEFAULT || cur_at != 0);
            }
            char u8[4];
            uint32_t cp = c->cp ? c->cp : ' ';
            size_t ul = encode_utf8(cp, u8);
            sb_append(&rows_buf, u8, ul);
        }
        if (with_ansi && styled) sb_append(&rows_buf, "\x1b[0m", 4);
        char nul = '\0';
        sb_append(&rows_buf, &nul, 1);
    }

    size_t tlen = strlen(vt->title);
    uint32_t rflags = (vt->alt_active ? 1u : 0u) | (vt->cur_visible ? 2u : 0u);

    uint8_t h1[20], h2[4], h3[4];
    pshd_put_u32(h1 + 0, job_id);
    pshd_put_u16(h1 + 4, vt->rows);
    pshd_put_u16(h1 + 6, vt->cols);
    pshd_put_u16(h1 + 8, (uint16_t)(vt->cur_r + 1));
    pshd_put_u16(h1 + 10, (uint16_t)(vt->cur_c + 1));
    pshd_put_u32(h1 + 12, rflags);
    pshd_put_u32(h1 + 16, (uint32_t)tlen);
    pshd_put_u32(h2 + 0, (uint32_t)dirty_csv.len);
    pshd_put_u32(h3 + 0, (uint32_t)rows_buf.len);

    struct iovec iov[6];
    int n = 0;
    iov[n].iov_base = h1; iov[n].iov_len = sizeof(h1); n++;
    if (tlen > 0) { iov[n].iov_base = vt->title; iov[n].iov_len = tlen; n++; }
    iov[n].iov_base = h2; iov[n].iov_len = sizeof(h2); n++;
    if (dirty_csv.len > 0) { iov[n].iov_base = dirty_csv.buf; iov[n].iov_len = dirty_csv.len; n++; }
    iov[n].iov_base = h3; iov[n].iov_len = sizeof(h3); n++;
    if (rows_buf.len > 0) { iov[n].iov_base = rows_buf.buf; iov[n].iov_len = rows_buf.len; n++; }

    pshd_client_push_framev(ci, PSHD_MSG_PTY_SCREEN_RESP, req_id, iov, n);
    free(dirty_csv.buf);
    free(rows_buf.buf);
}
