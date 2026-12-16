#include "host.h"

/* Build 543, save chunk 0x8000. Only the bidding portion belongs to the
 * resumed round. The engine must rebuild the room, camera and timers. */
typedef struct {
    BYTE seats[6][12]; /* participation, last bid, pass and withdrawal flags */
    int32_t owner, previous, turn, leader, winner, passes, opening, bid;
} Bids;

typedef struct {
    int32_t id, block;
    Bids bids;
    int32_t finished, phase, elapsed;
    BYTE in_room, countdown;
} Auction;

_Static_assert(offsetof(Auction, in_room) == 0x7c, "build 543 auction layout");
static Auction *const *const current = (void *)0x7f8d38;

static void load_auction(uint32_t size, const BYTE *data)
{
    void (*load)(uint32_t, const BYTE *) = (void *)0x465810;
    load(size, data);

    /* The original loader starts again at the opening offer. Keep its
     * behavior for countdowns, introductions and settled auctions. Save
     * chunks can be unaligned, so copy the prefix before reading indices. */
    Auction *room = *current;
    if (size != 0x158 || !room->in_room) return;
    Auction saved;
    memcpy(&saved, data, sizeof saved);
    if (!saved.in_room || saved.phase != 2 || saved.finished || saved.bids.winner != -1) return;
    const Bids *b = &saved.bids;
    int count = *(int *)0x86d1f8;
    if (count < 1 || count > 6 || b->turn < 0 || b->turn >= count || !b->seats[b->turn][0] ||
        b->leader < -1 || b->leader >= count || b->previous < -1 || b->previous >= count ||
        b->owner != room->bids.owner || b->opening != room->bids.opening || b->bid < b->opening) return;
    room->bids = *b;
    /* Refresh the seat highlight and cards AFTER the turn-advance loop. */
    void (__attribute__((thiscall)) *refresh)(Auction *) = (void *)0x4648b9;
    refresh(room);
}

static void __attribute__((thiscall)) load_opponent(BYTE *player)
{
    void (__attribute__((thiscall)) *init)(BYTE *) = (void *)0x478ea0;
    Auction *room = *current;
    unsigned seat = player[0x1bc];
    if (!room || !room->in_room || room->countdown || seat >= 6 || !room->bids.seats[seat][0])
        return init(player);

    /* Player saves omit the AI's bid limit. The load initializer requests a
     * valuation for either phase, but 0x477be0 only accepts the countdown.
     * Expose that flag for this synchronous calculation, not during play. */
    room->countdown = 1;
    init(player);
    room->countdown = 0;
}

void host_auction_bind(void)
{
    host_bind_call(0x4bc52e, (uintptr_t)load_auction);
    host_bind_call(0x4bbd9b, (uintptr_t)load_opponent);
}
