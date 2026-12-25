#ifndef REFRESH_ENGINE_H
#define REFRESH_ENGINE_H

#include "../Linux/host.h"
/* Single-release link map, generated from the same verified image as the lift. */
struct Section { uintptr_t start; size_t offset, raw, length; int protection; };
struct Binding { const char *name; uintptr_t slot; void (*missing)(void); };
#include "release.inc"
#define THISCALL __attribute__((thiscall))
#define GUEST32(address) (*(uint32_t *)(uintptr_t)(address))
typedef void (THISCALL *Method0)(uint32_t);
typedef void (THISCALL *Method1)(uint32_t, uint32_t);
typedef void (THISCALL *Method2)(uint32_t, uint32_t, uint32_t);
typedef void (THISCALL *Method3)(uint32_t, uint32_t, uint32_t, uint32_t);
#include "live.inc"

const char *host_game, *host_state;
bool host_verbose;
Settings host_settings;
extern const HostImport kernel_imports[], locale_imports[];
static void protect_release(void);
static const HostImport *const services[] = {kernel_imports, locale_imports, file_imports, window_imports, video_imports, audio_imports};

void host_bind_call(uintptr_t site, uintptr_t destination)
{
    uint32_t offset = destination - (site + 5);
    memcpy((void *)(site + 1), &offset, sizeof offset);
}

/* Level setup assigns pre-owned blocks through the normal purchase routine,
 * which closes building rights. Tutorials have already scripted those rights
 * and may enable only the build controls, not the activation button. */
static void THISCALL initial_lease(BYTE *player, int block, float price)
{
    void (THISCALL *acquire)(BYTE *, int, float) = (void *)0x48a8f0;
    const BYTE *level = (const BYTE *)GUEST32(0x86d338);
    if (!level || !level[0x85c]) return acquire(player, block, price);

    uint32_t *rights = &GUEST32(0x6176a0 + block * 0x17c);
    uint32_t scripted = *rights;
    acquire(player, block, price);
    *rights = scripted;
}

/* Traffic renders from a separate list (0x44bb20). A click on a car can
 * select the block behind it. Run the retail bounds test once per city
 * click, keeping its result and distance separate from the game's pick. */
static void record_traffic(bool selected_land)
{
    BYTE (*pick)(void *, const BYTE **, const BYTE *, float *) = (void *)0x500220;
    const BYTE *hit = NULL;
    float distance = 999999.f;
    if (!pick((void *)0x6876e8, &hit, NULL, &distance)) return;

    /* 0x44b94c indexes three sets of 29 models registered by 0x4bebf0.
     * Slot 13 has different colors at different detail levels. */
    static const char *const service[] = {"Ambulance", "Bus", "Fire engine", "Police car", "School bus", "Taxi"};
    static const char *const cars[][18] = {
        {"Blue car", "Brown car", "Cream car", "Green car", "Blue car", "Red car",
         "Brown car", "Car", "Green car", "Red car", "Black car", "Green car",
         "Blue car", "Brown car", "Cream car", "Blue car", "Green car", "Red car"},
        {"Green car", "Red car", "Blue car", "Green car", "Brown car", "Red car",
         "Cream car", "Green car", "Blue car", "Green car", "Cream car", "Grey car",
         "Black car", "Blue car", "Cream car", "Red car", "Blue car", "Pink car"},
        {"Green car", "Orange car", "Grey car", "Purple car", "Blue car", "Red car",
         "Blue car", "White car", "Black car", "Red car", "Green car", "Silver car",
         "Blue car", "Green car", "Black car", "Pink car", "Red car", "Yellow car"}
    };
    unsigned model = (GUEST32(hit) - 0x689080u) / 16, slot = model % 29;
    const char *label = "Vehicle";
    if (model < 29 * SDL_arraysize(cars)) {
        if (slot < SDL_arraysize(service)) label = service[slot];
        else if (slot >= 24) label = "Van";
        else label = cars[model / 29][slot - 6];
    }
    int id = GUEST32(hit + 0x38);
    if (selected_land) host_crash_vehicle(label, id);
    else host_crash_item(label, id);
}

/* Build 543's tooltip switch (0x43e108) reads the type at +0x30.
 * Snapshot the actual hit before the click handler changes the selection.
 * Do not log pointer values, hover changes, or user-defined names. */
static void record_world_pick(void)
{
    const BYTE *object = *(const BYTE **)0x823168;
    bool city = GUEST32(0x822d30) == 1;
    if (!object) {
        if (city) record_traffic(false);
        return;
    }
    static const char *const kinds[] = {
        [1] = "Person", [2] = "Person", [3] = "Vehicle", [4] = "Block",
        [5] = "Subway station", [6] = "Underground parking bay",
        [9] = "Building", [12] = "Player icon"
    };
    unsigned type = *(const uint16_t *)(object + 0x30);
    if (type == 4 && GUEST32(0x6175f8)) {
        const int *building = *(const int **)0x6175f8;
        host_crash_item("Building", (unsigned)*building < 65536 ? *building : -1);
    } else if (type < SDL_arraysize(kinds) && kinds[type]) {
        unsigned index = GUEST32(object + 0x38);
        host_crash_item(kinds[type], index < 65536 ? (int)index : -1);
    } else {
        host_crash_item("World object type", type);
    }
    if (type != 3 && city) record_traffic(true);
}

/* Read the press before the engine rejects roads with no selectable land.
 * Its existing selection code still runs with the original button value. */
static BYTE world_button(void)
{
    BYTE down = *(BYTE *)0x93c60c;
    if (down && !*(BYTE *)0x93c5d4 && !GUEST32(0x93c5f4) &&
        *(BYTE *)0x920888 && !GUEST32(0x8fcaa4))
        record_world_pick();
    return down;
}

static void activate_world(void)
{
    void (*activate)(void) = (void *)0x4c3b80;
    if (*(BYTE *)0x920888 && !GUEST32(0x8fcaa4)) record_world_pick();
    activate();
}

static void link_release(void)
{
    for (size_t i = 0; i < SDL_arraysize(bindings); i++) {
        const struct Binding *b = bindings + i;
        void (*fn)(void) = b->missing;
        for (size_t j = 0; j < SDL_arraysize(services); j++)
            for (const HostImport *p = services[j]; p->name; p++)
                if (!strcmp(b->name, p->name)) fn = p->function;
#ifdef _WIN32
        if (fn == b->missing) fn = win_service(b->name, b->missing);
#endif
        GUEST32(b->slot) = (uintptr_t)fn;
    }
    GUEST32(MENU_EVENT_SLOT) = (uintptr_t)menu_event;
    GUEST32(SINGLE_EVENT_SLOT) = (uintptr_t)single_event;
    host_bind_call(0x4ba0d1, (uintptr_t)initial_lease);
    host_music_bind();
    host_startup_bind();
    if (host_settings.clean_play) host_auction_bind();
    *(BYTE *)0x4ba91a = 0xe8; /* mov al,[0x93c60c] -> call world_button */
    host_bind_call(0x4ba91a, (uintptr_t)world_button);
    host_bind_call(0x4ba963, (uintptr_t)activate_world);
    host_panels_bind(&display_modes[host_settings.mode]);
    protect_release();
}

void host_presented(void)
{
    host_music_update();
    static uint32_t last, count;
    uint32_t now = SDL_GetTicks(), delta = now - last;
    if (delta < 16) SDL_Delay(16 - delta);
    last = SDL_GetTicks();
    host_crash_frame(++count);
    if (host_verbose && (count == 1 || !(count % 300)))
        host_log("frame=%u mode=%u scenario=%#x difficulty=%u\n", count, GUEST32(0x8fca9c), GUEST32(0x86d338), GUEST32(0x86d33c));
}

static void shutdown_host(void)
{
    host_audio_shutdown();
    host_video_shutdown();
    host_window_shutdown();
    SDL_Quit();
}

#endif
