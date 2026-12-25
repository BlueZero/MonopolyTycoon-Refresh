#ifndef REFRESH_MENU_H
#define REFRESH_MENU_H

/* Included by live.inc after its verified-release operand map. Keep three
 * stack arguments and the receiver at both retail thiscall boundaries. */
static void THISCALL menu_event(uint32_t ecx, uint32_t event, uint32_t item, uint32_t extra)
{
    (void)extra;
    if (event == 12) {
        host_crash_menu(0, item);
        host_log("menu_event item=%u\n", item);
        if (item >= MENU_BUTTONS) return;
        if (item < MENU_BUTTONS - 1) {
            ((Method0)MENU_HIDE)(ecx);
            ((Method0)MENU_SHOW)(menu_panels[item]);
            return;
        }

        ((Method2)MENU_DIALOG_INIT)(MENU_DIALOG, 0, 0);
        ((Method0)MENU_DIALOG_RESET)(MENU_DIALOG);
        ((Method0)MENU_SHOW)(MENU_DIALOG);
        ((Method3)MENU_DIALOG_TITLE)(MENU_DIALOG, 0, MENU_QUIT_TITLE, 0);
        ((Method1)MENU_DIALOG_COUNT)(MENU_DIALOG, MENU_QUIT_CHOICES);
        ((Method2)MENU_DIALOG_CHOICE)(MENU_DIALOG, 0, MENU_QUIT_YES);
        ((Method2)MENU_DIALOG_CHOICE)(MENU_DIALOG, 1, MENU_QUIT_NO);
        /* Each call can replace the dialog object. Do not cache its slot. */
        ((Method0)MENU_TEXT_RESET)(GUEST32(MENU_DIALOG_SLOT) + MENU_TEXT_OFFSET);
        ((Method1)MENU_TEXT_SET)(GUEST32(MENU_DIALOG_SLOT) + MENU_TEXT_OFFSET, MENU_QUIT_TEXT);
        GUEST32(GUEST32(MENU_DIALOG_SLOT)) = MENU_REPLY;
        ((Method1)MENU_DIALOG_SELECT)(MENU_DIALOG, 0);
        ((Method1)MENU_MODAL_SHOW)(MENU_MANAGER, MENU_DIALOG);
    } else if (event == 1) {
        /* The retail counter wraps as a dword, then uses a signed comparison. */
        uint32_t ticks = GUEST32(ecx + MENU_TICK_OFFSET) + 1u;
        GUEST32(ecx + MENU_TICK_OFFSET) = ticks;
        if ((int32_t)ticks >= MENU_IDLE_TICKS) {
            ((Method0)MENU_HIDE)(ecx);
            ((Method1)MENU_IDLE_RUN)(MENU_IDLE_RECEIVER, MENU_IDLE_SCRIPT);
        }
    }
}

static void THISCALL single_event(uint32_t ecx, uint32_t event, uint32_t item, uint32_t extra)
{
    (void)extra;
    if (event != 12) return;
    host_crash_menu(1, item);
    host_log("single_event item=%u\n", item);
    if (item >= SINGLE_BUTTONS) return;

    ((Method0)MENU_HIDE)(ecx);
    if (item == 2)
        ((Method2)SINGLE_SETUP)(SINGLE_SETUP_RECEIVER, SINGLE_SETUP_ID, 0);
    if (item < SINGLE_BUTTONS - 1) GUEST32(SINGLE_MODE) = single_modes[item];
    ((Method0)MENU_SHOW)(single_panels[item]);
}

#endif
