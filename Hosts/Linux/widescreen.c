#include "host.h"
#include <math.h>
#include <string.h>

/* Build 543 has separate physical and 640x480 logical orthographic passes.
 * Leave physical pixels, perspective, frustum planes and city picking alone. */
static int panel_width, margin, right_margin;
static float panel_fraction, screen_per_panel;
static int *const mouse_x = (void *)0x93c5c0;

static void init_window(void)
{
    void (*init)(void) = (void *)0x4c71c0;
    init();

    /* The texture loader falls back to GenericTextures1024. Window setup
     * remaps 1280 and 1600 to their atlas sizes but leaves larger widths in
     * display pixels. These divisors size both the controls and their hits. */
    uint32_t *atlas_width = (void *)0x535918, *atlas_height = (void *)0x53591c;
    if (*atlas_width > 1024) {
        *atlas_width = 1024;
        *atlas_height = 768;
    }
}

static void panel_projection(float *matrix, float near_z, float far_z, float width, float height)
{
    void (*ortho)(float *, float, float, float, float) = (void *)0x4f0f60;
    ortho(matrix, near_z, far_z, width, height);
    if (host_splash) return; /* Already in a native 640x480 viewport. */
    /* Contract clip X about zero, including the translation term. */
    matrix[0] *= panel_fraction;
    matrix[12] *= panel_fraction;
}

/* Map and auction overlays normalize projected pixels by the full screen
 * width. Invert the drawing panel's actual origin and scale first, including
 * for the bidder annotations drawn by the left-hand Block Layout panel. */
static void project_anchor(const float *view, const float *world, float *xy,
                           float *camera, int count)
{
    void (*project)(const float *, const float *, float *, float *, int) = (void *)0x4e3a50;
    project(view, world, xy, camera, count);
    int origin = margin + host_get_panel_offset();
    for (int i = 0; i < count; ++i)
        xy[2 * i] = (xy[2 * i] - origin) * screen_per_panel;
}

/* Interface.AddArrow supplies a point, not a control ID. Match both authored
 * coordinates: e.g. (180,315) is on the standings, (180,257) on a bidder.
 * The stock scripts reuse points, but never across different anchors. Leave
 * the fixed-camera world, bidder cards, centered dialogs and unknown tips alone. */
static int tutorial_offset(float x, float y)
{
    static const struct { short x, y; } left[] = {
        /* Information, standings and Strategic View (lessons 1-4). */
        {107,103}, {187,66}, {190,328}, {180,315}, {25,315}, {190,27}, {29,288},
        {107,154}, {83,50}, {30,92}, {81,51}, {30,115}, {98,120}, {70,52}, {107,52}, {30,145},
        {46,55}, {73,54}, {153,156}, {29,285}, {104,54}, {155,87}, {128,52}, {131,87},
        {159,52}, {153,93}, {153,140}, {30,97}, {140,131}, {27,118},
        /* Construction, business details, forecasts and polls (5-8). */
        {100,52}, {188,104}, {30,117}, {112,66}, {155,240}, {131,110}, {129,80},
        {129,59}, {114,141}, {102,170}, {115,197}, {100,265},
        {180,154}, {167,178}, {80,47}, {101,107}, {32,93}, {31,137}, {30,93},
        {29,125}, {118,56}, {28,140}, {188,221}, {158,110}, {29,165},
        {180,338}, {46,336}, {29,146}, {180,100},
        /* Lease, auction layout and timer, utilities, railroads and sets (9-12). */
        {29,92}, {158,128}, {118,393}, {137,75},
        {183,122}, {75,57}, {183,165}, {183,160}, {189,191}, {73,52},
        {30,94}, {115,143}, {157,53}, {176,117}, {30,118}, {125,78}, {175,63},
    }, right[] = {
        /* Clock, player, navigator, compass and pre-auction countdown. */
        {507,18}, {509,79}, {615,57}, {547,355}, {534,461}, {560,372}, {534,460},
        {619,104}, {550,30}, {616,114}, {613,88}, {523,372},
        {611,385}, {623,438}, {559,435}, {611,395}, {579,435}, {545,393},
    };
    for (size_t i = 0; i < SDL_arraysize(left); ++i)
        if (x == left[i].x && y == left[i].y) return -margin;
    for (size_t i = 0; i < SDL_arraysize(right); ++i)
        if (x == right[i].x && y == right[i].y) return right_margin;
    return 0;
}

static void __attribute__((thiscall)) tutorial_arrow(BYTE *prompt, float x, float y)
{
    void (__attribute__((thiscall)) *add)(BYTE *, float, float) = (void *)0x42a330;
    /* Correct the destination before the game derives the animated line
     * from the prompt's final position. Edge tips can lie outside 0..640. */
    add(prompt, x + tutorial_offset(x, y) * 640.f / panel_width, y);
}

static int logical_x(int pixel, int offset)
{
    return (int)floor((pixel - margin - offset) * 640.0 / panel_width);
}

/* Anchor whole subtrees of the gameplay and auction managers. Each vtable
 * must be hooked once, even when both managers use the same panel class.
 * Leave prompts, bid controls and the pointer on the centered canvas. */
typedef void (__attribute__((thiscall)) *PanelEvent)(BYTE *, int, int, int);
typedef struct {
    uintptr_t gameplay, auction, vtable;
    int edge;
    PanelEvent event;
    const char *label;
} HudPanel;

static HudPanel hud[] = {
    {0x58e8d0,        0, 0x52562c, -1, NULL, "Block details"},
    {0x58e3c0,        0, 0x525668, -1, NULL, "Instructions"},
    {0x57e798,        0, 0x5256a4, -1, NULL, "Main panel"},
    {0x56f3f0,        0, 0x525758, -1, NULL, "Standings"},
    {0x58fb40, 0x565bb0, 0x525484,  1, NULL, "Clock / Options / Player"},
    {0x575280,        0, 0x5257d0,  1, NULL, "Auction countdown"},
    {0x58cdb0,        0, 0x525578,  1, NULL, "City minimap"},
    {0x58ca08,        0, 0x525794,  1, NULL, "Navigation / Speed"},
    {       0, 0x5641a8, 0x525394, -1, NULL, "Bidding timer"},
    {       0, 0x563230, 0x525448, -1, NULL, "Block layout"},
    {       0, 0x566578, 0x52540c,  1, NULL, "Auction minimap"},
};

static bool panel_owns(const HudPanel *panel, uintptr_t root)
{
    return root && (panel->gameplay == root || panel->auction == root);
}

static HudPanel *hud_panel(uintptr_t root)
{
    for (size_t i = 0; i < SDL_arraysize(hud); ++i)
        if (panel_owns(&hud[i], root)) return &hud[i];
    return NULL;
}

static int panel_mouse(const HudPanel *panel)
{
    int saved = *mouse_x;
    *mouse_x = logical_x(*(int *)0x93c5e8, panel->edge);
    return saved;
}

static void __attribute__((thiscall)) draw_hud(BYTE *root)
{
    void (__attribute__((thiscall)) *draw)(BYTE *) = (void *)0x43c3a0;
    HudPanel *panel = hud_panel((uintptr_t)root);
    if (!panel) return draw(root);
    int saved = panel_mouse(panel);
    host_panel_offset(panel->edge);
    draw(root); /* Includes children and the retail batch flush at 0x43c533. */
    host_panel_offset(0);
    *mouse_x = saved;
}

static void *__attribute__((thiscall)) pick_hud(BYTE *root)
{
    void *(__attribute__((thiscall)) *pick)(BYTE *) = (void *)0x43bca0;
    HudPanel *panel = hud_panel((uintptr_t)root);
    if (!panel) return pick(root);
    int saved = panel_mouse(panel);
    void *hit = pick(root);
    *mouse_x = saved;
    return hit;
}

/* Resolve the original handler by class, but adjust pointer input only
 * for anchored instances, including on ticks before picking. */
static void __attribute__((thiscall)) hud_event(BYTE *root, int msg, int id, int data)
{
    uintptr_t vtable = *(uintptr_t *)root;
    for (size_t i = 0; i < SDL_arraysize(hud); ++i) {
        HudPanel *panel = &hud[i];
        if (panel->vtable != vtable) continue;
        if (!panel_owns(panel, (uintptr_t)root))
            return panel->event(root, msg, id, data);
        int saved = panel_mouse(panel);
        panel->event(root, msg, id, data);
        *mouse_x = saved;
        return;
    }
}

/* Capture MAIN_INFOGRAMES_LOGO's actual mesh rectangle. The logo is drawn
 * by the main panel, not registered as one of its seven buttons. */
static float logo[4];

static float *logo_bounds(float *out, const char *name, void *mesh, int frame)
{
    float *(*bounds)(float *, const char *, void *, int) = (void *)0x43af30;
    float *result = bounds(out, name, mesh, frame);
    memcpy(logo, out, sizeof logo);
    return result;
}

static void record_control(BYTE *control, const HudPanel *panel)
{
    if ((uintptr_t)control == 0x88343c) {
        /* Same logical coordinates and edge rules as the retail hit test. */
        int y = *(int *)0x93c5dc;
        if (*mouse_x > logo[0] && *mouse_x < logo[2] && y >= logo[1] && y <= logo[3]) {
            host_crash_item("Infogrames logo", -1);
            return;
        }
    }
    /* Only the numeric tooltip resource ID, never free-form tooltip text. */
    int tooltip = *(int *)(control + 0x34);
    host_crash_item(panel ? panel->label : "Interface", !control[0x38] && tooltip > 0 && tooltip < 65536 ? tooltip : -1);
}

/* A pressed child can retain capture without another pick. Its +0x24 is
 * the owning root. Use that root even if the mouse has since left it. */
static void __attribute__((thiscall)) dispatch_control(BYTE *control, int msg, int id, int data)
{
    PanelEvent dispatch = (*(PanelEvent **)control)[5];
    HudPanel *panel = hud_panel((uintptr_t)control);
    if (!panel) panel = hud_panel(*(uintptr_t *)(control + 0x24));
    if (msg == 4) record_control(control, panel);
    if (!panel || !margin) return dispatch(control, msg, id, data);
    int saved = panel_mouse(panel);
    dispatch(control, msg, id, data);
    *mouse_x = saved;
}

/* Input method 0x4e4f50 supplies two independent coordinate pairs. Preserve
 * recording/playback and the pixel pair; only undo the panel inset for UI X.
 * Negative and >639 positions must miss, not snap to edge buttons. */
static void __attribute__((thiscall)) pointer_move(BYTE *input, int x, int y, BYTE force)
{
    if (force || !input[0x19219]) {
        int pixel_x = (int)(x * *(float *)(input + 0x3c));
        *(int *)0x93c5e8 = pixel_x;
        *(int *)0x93c5e4 = (int)(y * *(float *)(input + 0x40));
        *mouse_x = logical_x(pixel_x, 0);
        *(int *)0x93c5dc = (int)(y * *(float *)(input + 0x38));
    }
    if (input[0x19218]) {
        void (__attribute__((thiscall)) *record)(BYTE *, int) = (void *)0x4e4ff0;
        record(input, 1);
    }
}

void host_panels_bind(const DisplayMode *mode)
{
    host_bind_call(0x4957f0, (uintptr_t)logo_bounds);
    /* Replace the five-byte mov eax,[ecx]; call [eax+0x14] in 0x43c8e0. */
    *(BYTE *)0x43cad1 = 0xe8;
    host_bind_call(0x43cad1, (uintptr_t)dispatch_control);
    if (mode->width * 3 <= mode->height * 4) return;
    panel_width = mode->height * 4 / 3;
    margin = (mode->width - panel_width) / 2;
    right_margin = mode->width - panel_width - margin;
    panel_fraction = (float)panel_width / mode->width;
    screen_per_panel = (float)mode->width / panel_width;
    /* Only callers that convert projected pixels to logical UI coordinates. */
    static const uintptr_t anchors[] = {
        0x414c8e, 0x414d75, 0x415781, /* auction marker, cards and annotations */
        0x42a7bd, 0x42a92a, 0x42adc9, 0x42b27d, /* strategic view */
        0x42b714, 0x42b9a1, 0x42bebe, 0x4b74ad,
    };
    for (size_t i = 0; i < SDL_arraysize(anchors); ++i)
        host_bind_call(anchors[i], (uintptr_t)project_anchor);

    host_bind_call(0x4c68ab, (uintptr_t)init_window);
    host_bind_call(0x4f0957, (uintptr_t)panel_projection);
    host_bind_call(0x4db702, (uintptr_t)tutorial_arrow); /* auction */
    host_bind_call(0x4db72b, (uintptr_t)tutorial_arrow); /* city */
    *(uintptr_t *)0x52aeac = (uintptr_t)pointer_move;
    for (size_t i = 0; i < SDL_arraysize(hud); ++i) {
        HudPanel *panel = &hud[i];
        panel->edge = panel->edge < 0 ? -margin : right_margin;
        uintptr_t *slots = (void *)panel->vtable;
        panel->event = (PanelEvent)slots[6];
        slots[2] = (uintptr_t)draw_hud;
        slots[6] = (uintptr_t)hud_event;
        slots[9] = (uintptr_t)pick_hud;
    }

    /* The flyby's two solid letterbox quads share the panel projection
     * with its logos. Extend just their four left and right vertices. */
    static const uintptr_t left[] = {0x4b282c, 0x4b2853, 0x4b28a0, 0x4b28b6};
    static const uintptr_t right[] = {0x4b2869, 0x4b287f, 0x4b28d7, 0x4b28f8};
    float extra = margin * 640.f / panel_width, x0 = -extra, x1 = 640.f + extra;
    for (size_t i = 0; i < SDL_arraysize(left); ++i) {
        memcpy((void *)left[i], &x0, sizeof x0);
        memcpy((void *)right[i], &x1, sizeof x1);
    }
}
