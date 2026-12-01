/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "apple_picker.h"
#include "picker_font.h"
#ifdef PICKER_PRIVATE_SPRITES
#include "picker_private_sprites.h"
#else
#include "picker_sprites.h"
#endif

enum {
    DESIGN_W = 1600, DESIGN_H = 1068, ITEM_PITCH = 320, ICON_Y = 500, ICON_SIZE = 144,
    NAME_BASELINE = 604, ITEM_CARD_HALF_WIDTH = 104, ITEM_CARD_TOP = 400,
    ITEM_CARD_BOTTOM = 634, ITEM_CARD_RADIUS = 28,
    OPTION_Y = 545, OPTION_CARD_HALF_HEIGHT = 24, OPTION_CARD_PADDING = 22, OPTION_CARD_RADIUS = 18,
    COUNTDOWN_BASELINE = 714, COUNTDOWN_LINE_Y = 733, COUNTDOWN_HALF_WIDTH = 84,
    COLOR_SELECTED = 0xf5f5f7, COLOR_UNSELECTED = 0x8e8e93, COLOR_HINT = 0x636366
};

/* UEFI Simple Text Input scan codes, with volume codes from Input Ex. */
enum {
    UEFI_SCAN_UP = 0x01, UEFI_SCAN_DOWN = 0x02, UEFI_SCAN_RIGHT = 0x03,
    UEFI_SCAN_LEFT = 0x04, UEFI_SCAN_ESCAPE = 0x17,
    UEFI_SCAN_VOLUME_UP = 0x80, UEFI_SCAN_VOLUME_DOWN = 0x81
};

static const enum picker_action boot_actions[] = {
    PICKER_BOOT_MACOS, PICKER_BOOT_ANDROID, PICKER_BOOT_UBUNTU, PICKER_BOOT_WINDOWS
};
static const enum picker_action option_actions[] = {
    PICKER_FASTBOOT, PICKER_TOOLS, PICKER_SHUTDOWN, PICKER_RESTART, PICKER_NO_ACTION
};
enum { OPTION_COUNT = sizeof option_actions / sizeof option_actions[0] };

static const struct picker_mask *const option_names[OPTION_COUNT] = {
    &text_fastboot, &text_tools, &text_shutdown, &text_restart, &text_return
};

static unsigned item_mask(unsigned available_mask)
{
    return available_mask | (1u << PICKER_OPTIONS);
}

static unsigned option_mask(unsigned actions)
{
    return (actions >> PICKER_FASTBOOT) | (1u << (OPTION_COUNT - 1));
}

static unsigned count_bits(unsigned mask)
{
    unsigned count = 0;
    for (; mask; mask &= mask - 1)
        ++count;
    return count;
}

static unsigned move(unsigned index, unsigned mask, unsigned count, enum picker_event event)
{
    do {
        index = (index + (event == PICKER_NEXT ? 1u : count - 1u)) % count;
    } while (!(mask & (1u << index)));
    return index;
}

static int state_valid(const struct picker_state *s)
{
    return s && !(s->available_mask & ~PICKER_AVAIL_ALL) && !(s->option_actions & ~PICKER_ALL_OPTIONS) &&
           (s->in_options == 0 || s->in_options == 1) &&
           (unsigned)s->selected <= PICKER_OPTIONS &&
           (item_mask(s->available_mask) & (1u << s->selected)) &&
           (!s->in_options || (s->selected == PICKER_OPTIONS && s->option < OPTION_COUNT &&
                               (option_mask(s->option_actions) & (1u << s->option)))) &&
           s->remaining_ms <= s->duration_ms && s->duration_ms <= PICKER_MAX_COUNTDOWN_MS &&
           (!s->remaining_ms || s->selected != PICKER_OPTIONS);
}

enum picker_item picker_default_item(enum picker_item preferred, unsigned available_mask)
{
    if ((unsigned)preferred < PICKER_OPTIONS && (available_mask & (1u << preferred)))
        return preferred;
    return (enum picker_item)move(PICKER_OPTIONS, item_mask(available_mask),
                                  PICKER_OPTIONS + 1, PICKER_NEXT);
}

void picker_init(struct picker_state *s, enum picker_item preferred,
                 unsigned available_mask, unsigned option_actions, uint32_t countdown_ms)
{
    s->available_mask = available_mask & PICKER_AVAIL_ALL;
    s->option_actions = option_actions & PICKER_ALL_OPTIONS;
    s->selected = picker_default_item(preferred, s->available_mask);
    if (s->selected == PICKER_OPTIONS)
        countdown_ms = 0;
    s->duration_ms = countdown_ms > PICKER_MAX_COUNTDOWN_MS ? PICKER_MAX_COUNTDOWN_MS : countdown_ms;
    s->remaining_ms = s->duration_ms;
    s->option = 0;
    s->in_options = 0;
}

enum picker_event picker_event_from_uefi_key(uint16_t scan_code, uint16_t unicode_char)
{
    switch (scan_code) {
    case UEFI_SCAN_LEFT:
    case UEFI_SCAN_UP:
    case UEFI_SCAN_VOLUME_UP:
        return PICKER_PREVIOUS;
    case UEFI_SCAN_RIGHT:
    case UEFI_SCAN_DOWN:
    case UEFI_SCAN_VOLUME_DOWN:
        return PICKER_NEXT;
    case UEFI_SCAN_ESCAPE:
        return PICKER_BACK;
    case 0:
        break;
    default:
        return PICKER_IGNORE;
    }
    switch (unicode_char) {
    case '\r':
    case '\n':
    case ' ':
        return PICKER_CONFIRM;
    case '\b':
    case 0x1b:
        return PICKER_BACK;
    default:
        return PICKER_IGNORE;
    }
}

enum picker_event picker_event_from_button(enum picker_button button)
{
    switch (button) {
    case PICKER_BUTTON_VOLUME_UP:
        return PICKER_PREVIOUS;
    case PICKER_BUTTON_VOLUME_DOWN:
        return PICKER_NEXT;
    case PICKER_BUTTON_POWER:
        return PICKER_CONFIRM;
    default:
        return PICKER_IGNORE;
    }
}

enum picker_action picker_handle(struct picker_state *s, enum picker_event event,
                                 uint32_t elapsed_ms)
{
    if (event == PICKER_IGNORE || !state_valid(s))
        return PICKER_NO_ACTION;
    if (event == PICKER_TICK) {
        if (s->remaining_ms == 0)
            return PICKER_NO_ACTION;
        if (elapsed_ms < s->remaining_ms) {
            s->remaining_ms -= elapsed_ms;
            return PICKER_NO_ACTION;
        }
        s->remaining_ms = 0;
        return boot_actions[s->selected];
    }
    s->remaining_ms = 0;
    if (event == PICKER_CONFIRM) {
        if (s->in_options) {
            enum picker_action action = option_actions[s->option];
            if (action == PICKER_NO_ACTION)
                s->in_options = 0;
            return action;
        }
        if (s->selected != PICKER_OPTIONS)
            return boot_actions[s->selected];
        s->in_options = 1;
        s->option = move(OPTION_COUNT - 1, option_mask(s->option_actions), OPTION_COUNT, PICKER_NEXT);
    } else if (event == PICKER_BACK) {
        s->in_options = 0;
    } else if (event == PICKER_PREVIOUS || event == PICKER_NEXT) {
        if (s->in_options)
            s->option = move(s->option, option_mask(s->option_actions), OPTION_COUNT, event);
        else
            s->selected = (enum picker_item)move(s->selected, item_mask(s->available_mask),
                                                PICKER_OPTIONS + 1, event);
    }
    return PICKER_NO_ACTION;
}

/* 24 fractional bits keep the artwork geometry subpixel-accurate and leave
 * room for squared corner distances (the largest radius is 28 design pixels). */
typedef int64_t fixed;
#define ONE (INT64_C(1) << 24)
#define PX(n) ((fixed)(n) * ONE)

struct box { fixed x0, y0, x1, y1; };
struct color { unsigned r, g, b; };

struct painter {
    const struct picker_surface *surface;
    struct picker_rect clip;
    int64_t scale_num, scale_den;
    int64_t offset_x, offset_y; /* Physical offsets in units of 1 / (2 * scale_den). */
};

static int min(int a, int b) { return a < b ? a : b; }
static int max(int a, int b) { return a > b ? a : b; }
static int floor_div(int64_t n, int64_t d) { return (int)(n / d - (n % d < 0)); }
static int ceil_div(int64_t n, int64_t d) { return (int)(n / d + (n % d > 0)); }

static struct picker_rect intersection(struct picker_rect a, struct picker_rect b)
{
    int x = max(a.x, b.x), y = max(a.y, b.y);
    int64_t ax = (int64_t)a.x + a.width, bx = (int64_t)b.x + b.width;
    int64_t ay = (int64_t)a.y + a.height, by = (int64_t)b.y + b.height;
    int64_t right = ax < bx ? ax : bx, bottom = ay < by ? ay : by;

    if (right <= x || bottom <= y)
        return (struct picker_rect){0, 0, 0, 0};
    return (struct picker_rect){x, y, (int)(right - x), (int)(bottom - y)};
}

static struct picker_rect surround(struct picker_rect a, struct picker_rect b)
{
    if (!a.width)
        return b;
    if (!b.width)
        return a;
    int x = min(a.x, b.x), y = min(a.y, b.y);
    return (struct picker_rect){x, y, max(a.x + a.width, b.x + b.width) - x,
                                max(a.y + a.height, b.y + b.height) - y};
}

static int surface_valid(const struct picker_surface *s)
{
    if (!s || !s->pixels || s->width < 1 || s->height < 1 ||
        s->width > PICKER_MAX_DIMENSION || s->height > PICKER_MAX_DIMENSION)
        return 0;
    size_t row = (size_t)s->width * 4;
    return s->bytes >= row && s->stride_bytes >= row &&
           (size_t)(s->height - 1) <= (s->bytes - row) / s->stride_bytes;
}

static struct painter painter_for(const struct picker_surface *s)
{
    int width_limited = s->width * DESIGN_H <= s->height * DESIGN_W;
    int64_t n = width_limited ? s->width : s->height;
    int64_t d = width_limited ? DESIGN_W : DESIGN_H;
    return (struct painter){s, {0, 0, s->width, s->height}, n, d,
                            s->width * d - DESIGN_W * n, s->height * d - DESIGN_H * n};
}

static int64_t project(const struct painter *p, fixed design, int64_t offset)
{
    return 2 * design * p->scale_num + offset * ONE;
}

static struct picker_rect physical_box(const struct painter *p, struct box b)
{
    int64_t d = 2 * p->scale_den * ONE;
    int x = floor_div(project(p, b.x0, p->offset_x), d);
    int y = floor_div(project(p, b.y0, p->offset_y), d);
    int r = ceil_div(project(p, b.x1, p->offset_x), d);
    int bottom = ceil_div(project(p, b.y1, p->offset_y), d);
    return intersection(p->clip, (struct picker_rect){x, y, r - x, bottom - y});
}

static int center_x(unsigned index, unsigned mask, int pitch)
{
    int slot = (int)count_bits(mask & ((1u << index) - 1));
    return DESIGN_W / 2 + (2 * slot + 1 - (int)count_bits(mask)) * pitch / 2;
}

static struct box item_card(int x)
{
    return (struct box){PX(x - ITEM_CARD_HALF_WIDTH), PX(ITEM_CARD_TOP),
                        PX(x + ITEM_CARD_HALF_WIDTH), PX(ITEM_CARD_BOTTOM)};
}

static struct box option_card(unsigned option, int x)
{
    fixed half_width = PX(option_names[option]->width) / 4 + PX(OPTION_CARD_PADDING);
    return (struct box){PX(x) - half_width, PX(OPTION_Y - OPTION_CARD_HALF_HEIGHT),
                        PX(x) + half_width, PX(OPTION_Y + OPTION_CARD_HALF_HEIGHT)};
}

struct picker_rect picker_dirty(const struct picker_surface *s, const struct picker_state *before,
                                const struct picker_state *after)
{
    struct picker_rect dirty = {0, 0, 0, 0};
    if (!surface_valid(s) || !state_valid(after))
        return dirty;
    struct painter p = painter_for(s);
    if (!state_valid(before) || before->in_options != after->in_options ||
        before->available_mask != after->available_mask || before->option_actions != after->option_actions)
        return p.clip;
    if (after->in_options) {
        unsigned mask = option_mask(after->option_actions);
        if (before->option != after->option)
            dirty = surround(physical_box(&p, option_card(before->option, center_x(before->option, mask, 212))),
                             physical_box(&p, option_card(after->option, center_x(after->option, mask, 212))));
        return dirty;
    }
    if (before->selected != after->selected) {
        unsigned mask = item_mask(after->available_mask);
        int a = center_x(before->selected, mask, ITEM_PITCH);
        int b = center_x(after->selected, mask, ITEM_PITCH);
        dirty = surround(physical_box(&p, item_card(a)), physical_box(&p, item_card(b)));
    }
    if (before->remaining_ms != after->remaining_ms || before->duration_ms != after->duration_ms)
        dirty = surround(dirty, physical_box(&p, (struct box){
            PX(DESIGN_W / 2 - COUNTDOWN_HALF_WIDTH), PX(COUNTDOWN_BASELINE - 20),
            PX(DESIGN_W / 2 + COUNTDOWN_HALF_WIDTH), PX(COUNTDOWN_LINE_Y + 1)
        }));
    return dirty;
}

static struct color rgb(unsigned hex)
{
    return (struct color){(hex >> 16) & 255u, (hex >> 8) & 255u, hex & 255u};
}

static uint8_t *pixel(const struct painter *p, int x, int y)
{
    return p->surface->pixels + (size_t)y * p->surface->stride_bytes + (size_t)x * 4;
}

static void paint_span(const struct painter *p, int y, int left, int right,
                       struct color c, unsigned alpha)
{
    uint8_t *dst = pixel(p, left, y);
    for (int x = left; x < right; ++x, dst += 4) {
        dst[0] = (uint8_t)((c.b * alpha + dst[0] * (255 - alpha) + 127) / 255);
        dst[1] = (uint8_t)((c.g * alpha + dst[1] * (255 - alpha) + 127) / 255);
        dst[2] = (uint8_t)((c.r * alpha + dst[2] * (255 - alpha) + 127) / 255);
        dst[3] = 255;
    }
}

static void clear(const struct painter *p)
{
    for (int y = p->clip.y; y < p->clip.y + p->clip.height; ++y) {
        uint8_t *dst = pixel(p, p->clip.x, y);
        for (int x = 0; x < p->clip.width; ++x, dst += 4)
            dst[0] = dst[1] = dst[2] = 0, dst[3] = 255;
    }
}

static int in_rounded(struct box b, fixed r, fixed x, fixed y)
{
    if (x < b.x0 || x > b.x1 || y < b.y0 || y > b.y1)
        return 0;
    fixed dx = x < b.x0 + r ? b.x0 + r - x : x > b.x1 - r ? x - b.x1 + r : 0;
    fixed dy = y < b.y0 + r ? b.y0 + r - y : y > b.y1 - r ? y - b.y1 + r : 0;
    return dx * dx + dy * dy <= r * r;
}

static fixed unproject(const struct painter *p, int pixel, int64_t offset)
{
    return (2 * pixel * p->scale_den - offset) * ONE / (2 * p->scale_num);
}

/* Evaluate coverage at four subpixel positions. */
static void solid(const struct painter *p, struct box b, fixed radius, unsigned color)
{
    struct picker_rect r = physical_box(p, b);
    struct color c = rgb(color);
    fixed quarter = p->scale_den * ONE / (4 * p->scale_num);
    for (int y = r.y; y < r.y + r.height; ++y) {
        fixed dy = unproject(p, y, p->offset_y);
        for (int x = r.x; x < r.x + r.width; ++x) {
            fixed dx = unproject(p, x, p->offset_x);
            unsigned n = (unsigned)(in_rounded(b, radius, dx + quarter, dy + quarter) +
                in_rounded(b, radius, dx + 3 * quarter, dy + quarter) +
                in_rounded(b, radius, dx + quarter, dy + 3 * quarter) +
                in_rounded(b, radius, dx + 3 * quarter, dy + 3 * quarter));
            if (n)
                paint_span(p, y, x, x + 1, c, (255 * n + 2) / 4);
        }
    }
}

/* The glyph mask is sampled at pixel centers. */
static int glyph_edge(const struct painter *p, fixed design, int64_t offset)
{
    return ceil_div(project(p, design, offset) - p->scale_den * ONE, 2 * p->scale_den * ONE);
}

static void label(const struct painter *p, const struct picker_mask *mask,
                  fixed center, fixed baseline, unsigned color)
{
    const uint8_t *run = mask->data;
    fixed left = center - PX(mask->width) / 4;
    fixed top = baseline + PX(mask->top) / 2;
    struct box bounds = {left, top, left + PX(mask->width) / 2, top + PX(mask->height) / 2};
    if (!physical_box(p, bounds).width)
        return;
    struct color c = rgb(color);
    for (int sy = 0; sy < mask->height; ++sy) {
        int y0 = max(p->clip.y, glyph_edge(p, top + PX(sy) / 2, p->offset_y));
        int y1 = min(p->clip.y + p->clip.height, glyph_edge(p, top + PX(sy + 1) / 2, p->offset_y));
        for (int sx = 0; sx < mask->width;) {
            int end = sx + *run++ + 1;
            unsigned alpha = *run++;
            if (alpha && y1 > y0) {
                int x0 = max(p->clip.x, glyph_edge(p, left + PX(sx) / 2, p->offset_x));
                int x1 = min(p->clip.x + p->clip.width, glyph_edge(p, left + PX(end) / 2, p->offset_x));
                if (x1 > x0)
                    for (int y = y0; y < y1; ++y)
                        paint_span(p, y, x0, x1, c, alpha);
            }
            sx = end;
        }
    }
}

/* Premultiplied RGB and alpha, all scaled by 255. */
struct sample { unsigned r, g, b, a; };

static struct sample texel(const struct picker_sprite *sprite, int x, int y)
{
    if (y < 0 || y >= PICKER_SPRITE_SIZE)
        return (struct sample){0, 0, 0, 0};
    const struct picker_sprite_row *row = &sprite->rows[y];
    if (x < row->first || x >= row->end)
        return (struct sample){0, 0, 0, 0};
    unsigned coverage = 255;
    if (x < row->opaque_first)
        coverage = sprite->alpha[row->alpha_offset + x - row->first];
    else if (x >= row->opaque_end)
        coverage = sprite->alpha[row->alpha_offset + x - row->first -
                                 (row->opaque_end - row->opaque_first)];
    const uint8_t *rgb = sprite->palette + 3 * sprite->indices[row->index_offset + x - row->first];
    return (struct sample){rgb[0] * coverage, rgb[1] * coverage, rgb[2] * coverage, coverage};
}

static unsigned composite(unsigned a, unsigned b, unsigned c, unsigned d,
                          const uint64_t weights[4], uint64_t total)
{
    return (unsigned)((a * weights[0] + b * weights[1] + c * weights[2] + d * weights[3] + total / 2)
                      / total);
}

static int64_t texture_position(const struct painter *p, int pixel, int64_t offset, int start)
{
    /* Inverse-map pixel centers to sprite texel centers. Reduce 256 / 144
     * to 16 / 9 so the four bilinear weights and color sums fit in 64 bits. */
    return 16 * ((2 * pixel + 1) * p->scale_den - offset - 2 * start * p->scale_num)
           - 9 * p->scale_num;
}

/* The sprite tables preserve the v5 Apple Clang rounding at exact bilinear
 * ties on the native Retina mode. Each run carries a gap, length and BGR mask. */
static void retina_rounding(const struct painter *p, struct picker_rect clip,
                            int left, int top, const uint8_t *runs)
{
    unsigned at = 0;
    for (;;) {
        unsigned gap = 0, shift = 0, byte;
        do {
            byte = *runs++;
            gap |= (byte & 127u) << shift;
            shift += 7;
        } while (byte & 128u);

        unsigned run = *runs++;
        if (!run)
            return;

        at += gap;
        unsigned end = at + (run >> 3) + 1;
        for (; at < end; ++at) {
            int y = top + (int)(at / (2 * ICON_SIZE));
            int x = left + (int)(at % (2 * ICON_SIZE));
            if (x >= clip.x && x < clip.x + clip.width && y >= clip.y && y < clip.y + clip.height) {
                uint8_t *dst = pixel(p, x, y);
                dst[0] -= run & 1;
                dst[1] -= (run >> 1) & 1;
                dst[2] -= (run >> 2) & 1;
            }
        }
    }
}

static void volume(const struct painter *p, enum picker_item item, int x, int y, int focused)
{
    static const struct picker_sprite *const sprites[] = {
        &sprite_macos, &sprite_android, &sprite_ubuntu, &sprite_windows, &sprite_options
    };
    const struct picker_sprite *sprite = sprites[item];
    int left = x - ICON_SIZE / 2, top = y - ICON_SIZE / 2;
    struct picker_rect r = physical_box(p, (struct box){
        PX(left), PX(top), PX(left + ICON_SIZE), PX(top + ICON_SIZE)
    });
    if (!r.width)
        return;

    int64_t unit = 18 * p->scale_num;
    int64_t step = 32 * p->scale_den;
    uint64_t total = 255 * (uint64_t)unit * (uint64_t)unit;
    int64_t sy = texture_position(p, r.y, p->offset_y, top);
    int64_t first_x = texture_position(p, r.x, p->offset_x, left);
    for (int py = r.y; py < r.y + r.height; ++py, sy += step) {
        int iy = floor_div(sy, unit);
        uint64_t fy = (uint64_t)(sy - iy * unit);
        int64_t sx = first_x;
        uint8_t *dst = pixel(p, r.x, py);
        for (int px = r.x; px < r.x + r.width; ++px, dst += 4, sx += step) {
            int ix = floor_div(sx, unit);
            uint64_t fx = (uint64_t)(sx - ix * unit);
            struct sample a = texel(sprite, ix, iy), b = texel(sprite, ix + 1, iy);
            struct sample c = texel(sprite, ix, iy + 1), d = texel(sprite, ix + 1, iy + 1);
            uint64_t weights[4] = {(unit - fx) * (unit - fy), fx * (unit - fy),
                                   (unit - fx) * fy, fx * fy};
            /* Composite premultiplied samples to avoid dark fringes at the rim. */
            dst[0] = (uint8_t)composite(a.b + dst[0] * (255 - a.a), b.b + dst[0] * (255 - b.a),
                                       c.b + dst[0] * (255 - c.a), d.b + dst[0] * (255 - d.a), weights, total);
            dst[1] = (uint8_t)composite(a.g + dst[1] * (255 - a.a), b.g + dst[1] * (255 - b.a),
                                       c.g + dst[1] * (255 - c.a), d.g + dst[1] * (255 - d.a), weights, total);
            dst[2] = (uint8_t)composite(a.r + dst[2] * (255 - a.a), b.r + dst[2] * (255 - b.a),
                                       c.r + dst[2] * (255 - c.a), d.r + dst[2] * (255 - d.a), weights, total);
        }
    }
    if (p->surface->width == 2 * DESIGN_W && p->surface->height == 2 * DESIGN_H)
        retina_rounding(p, r, 2 * left, 2 * top, sprite->retina_rounding[focused]);
}

_Static_assert(PICKER_SPRITE_SIZE == 256 && ICON_SIZE == 144, "update texture projection");

enum { CARD_SAMPLE_GRID = 4, CARD_SAMPLES = CARD_SAMPLE_GRID * CARD_SAMPLE_GRID };

static unsigned card_coverage(struct box b, fixed radius, fixed x, fixed y, fixed step)
{
    if (x + step <= b.x0 || x >= b.x1 || y + step <= b.y0 || y >= b.y1)
        return 0;
    if (x >= b.x0 && x + step <= b.x1 && y >= b.y0 && y + step <= b.y1 &&
        ((x >= b.x0 + radius && x + step <= b.x1 - radius) ||
         (y >= b.y0 + radius && y + step <= b.y1 - radius)))
        return CARD_SAMPLES;

    unsigned count = 0;
    for (int sy = 0; sy < CARD_SAMPLE_GRID; ++sy)
        for (int sx = 0; sx < CARD_SAMPLE_GRID; ++sx)
            count += (unsigned)in_rounded(b, radius, x + (2 * sx + 1) * step / (2 * CARD_SAMPLE_GRID),
                                          y + (2 * sy + 1) * step / (2 * CARD_SAMPLE_GRID));
    return count;
}

static void highlight(const struct painter *p, struct box bounds, fixed radius)
{
    const fixed rim_width = ONE, step = p->scale_den * ONE / p->scale_num;
    const unsigned fill_alpha = 188, total = CARD_SAMPLES * 255;
    const struct color fill = rgb(0x262629), rim = rgb(0x3a3a3c);
    struct box inner = {bounds.x0 + rim_width, bounds.y0 + rim_width,
                        bounds.x1 - rim_width, bounds.y1 - rim_width};
    struct picker_rect r = physical_box(p, bounds);
    if (!r.width)
        return;

    /* Blend the translucent interior and the opaque rim separately against black. */
    for (int y = r.y; y < r.y + r.height; ++y) {
        fixed dy = unproject(p, y, p->offset_y);
        uint8_t *dst = pixel(p, r.x, y);
        for (int x = r.x; x < r.x + r.width; ++x, dst += 4) {
            fixed dx = unproject(p, x, p->offset_x);
            unsigned inside = card_coverage(inner, radius - rim_width, dx, dy, step);
            unsigned fill_weight = inside * fill_alpha;
            unsigned rim_weight = (card_coverage(bounds, radius, dx, dy, step) - inside) * 255;
            dst[0] = (uint8_t)((fill.b * fill_weight + rim.b * rim_weight + total / 2) / total);
            dst[1] = (uint8_t)((fill.g * fill_weight + rim.g * rim_weight + total / 2) / total);
            dst[2] = (uint8_t)((fill.r * fill_weight + rim.r * rim_weight + total / 2) / total);
        }
    }
}

static void picker_scene(const struct painter *p, const struct picker_state *s)
{
    static const struct picker_mask *const names[] = {
        &text_macos, &text_hyperos, &text_ubuntu, &text_windows, &text_options
    };
    unsigned mask = item_mask(s->available_mask);
    for (unsigned item = 0; item <= PICKER_OPTIONS; ++item) {
        if (!(mask & (1u << item)))
            continue;
        int x = center_x(item, mask, ITEM_PITCH);
        int focused = item == (unsigned)s->selected;
        if (focused)
            highlight(p, item_card(x), PX(ITEM_CARD_RADIUS));
        volume(p, (enum picker_item)item, x, ICON_Y, focused);
        label(p, names[item], PX(x), PX(NAME_BASELINE), focused ? COLOR_SELECTED : COLOR_UNSELECTED);
    }
    if (s->remaining_ms) {
        static const struct picker_mask *const digits[] = {
            &text_seconds_1, &text_seconds_2, &text_seconds_3, &text_seconds_4, &text_seconds_5,
            &text_seconds_6, &text_seconds_7, &text_seconds_8, &text_seconds_9
        };
        unsigned digit_index = (s->remaining_ms - 1) / 1000;
        fixed center = PX(DESIGN_W / 2), left = center - PX(COUNTDOWN_HALF_WIDTH);
        fixed y = PX(COUNTDOWN_LINE_Y);
        fixed extent = (PX(2 * COUNTDOWN_HALF_WIDTH) * s->remaining_ms + s->duration_ms / 2) / s->duration_ms;
        label(p, digits[digit_index], center, PX(COUNTDOWN_BASELINE), COLOR_HINT);
        solid(p, (struct box){left, y, center + PX(COUNTDOWN_HALF_WIDTH), y + ONE}, ONE / 2, 0x242426);
        solid(p, (struct box){left, y, left + extent, y + ONE}, extent < ONE ? extent / 2 : ONE / 2,
              COLOR_HINT);
    }
}

static void options_scene(const struct painter *p, const struct picker_state *s)
{
    volume(p, PICKER_OPTIONS, 800, 368, 0);
    label(p, &text_options, PX(800), PX(493), COLOR_SELECTED);
    unsigned mask = option_mask(s->option_actions);
    for (unsigned i = 0; i < OPTION_COUNT; ++i) {
        if (!(mask & (1u << i)))
            continue;
        int x = center_x(i, mask, 212);
        const struct picker_mask *name = option_names[i];
        int focused = i == s->option;
        if (focused)
            highlight(p, option_card(i, x), PX(OPTION_CARD_RADIUS));
        fixed baseline = PX(OPTION_Y) - PX(name->top) / 2 - PX(name->height) / 4;
        label(p, name, PX(x), baseline, focused ? COLOR_SELECTED : COLOR_UNSELECTED);
    }
}

int picker_render(const struct picker_surface *s, const struct picker_state *state,
                  const struct picker_rect *clip)
{
    if (!surface_valid(s) || !state_valid(state))
        return 0;
    struct painter p = painter_for(s);
    if (clip)
        p.clip = intersection(p.clip, *clip);
    if (!p.clip.width)
        return 1;
    clear(&p);
    if (state->in_options)
        options_scene(&p, state);
    else
        picker_scene(&p, state);
    label(&p, state->in_options ? &text_back_hints : &text_hints, PX(DESIGN_W / 2), PX(1027), COLOR_HINT);
    return 1;
}
