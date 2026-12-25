#ifdef REFRESH_NATIVE
#include "amd64/bridge.h"
#include "settings.h"
#include "exports.h"
#include <SDL.h>
#else
#include "host.h"
#endif
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <spawn.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef REFRESH_GUEST
/* Prepared before SDL starts threads. Never copy a profile name, a device
 * string, the command line, or arbitrary guest memory into a report. */
static int directory = -1, notify = -1;
static char temporary[48], header[256];
static uintptr_t retail_base, retail_size;
extern char __executable_start[], etext[];
#endif

#ifdef REFRESH_NATIVE
/* Read the same lock-free snapshots the game thread publishes, including
 * its four-byte pointers to immutable labels in the embedded image. */
struct Item { uint32_t label; int id; };
#define frames (*(atomic_uint *)ptr(GUEST_frames))
#define last_click (*(atomic_uint *)ptr(GUEST_last_click))
#define last_item (*(_Atomic(struct Item) *)ptr(GUEST_last_item))
#define vehicle (*(_Atomic(struct Item) *)ptr(GUEST_vehicle))
#define host_settings (*(const Settings *)ptr(GUEST_host_settings))
#else
/* The native reporter reads these symbols via the generated exports.h,
 * not through a reference visible to the i386 compiler. */
static atomic_uint frames __attribute__((used));
/* Only immutable, host-owned labels. Never follow a game object or read a
 * tooltip string from a signal handler, even if the object is still alive. */
struct Item { const char *label; int id; };
static _Atomic(struct Item) last_item __attribute__((used)) = (struct Item){"None", -1};
static _Atomic(struct Item) vehicle __attribute__((used));
_Static_assert(__atomic_always_lock_free(sizeof(struct Item), 0), "signal-safe selection snapshot");
static atomic_uint last_click __attribute__((used));

void host_crash_frame(unsigned count)
{
    atomic_store_explicit(&frames, count, memory_order_relaxed);
}

void host_crash_item(const char *label, int id)
{
    struct Item item = {label, id};
    atomic_store_explicit(&last_item, item, memory_order_relaxed);
}

void host_crash_vehicle(const char *label, int id)
{
    struct Item item = {label, id};
    atomic_store_explicit(&vehicle, item, memory_order_relaxed);
}

void host_crash_press(const SDL_MouseButtonEvent *button)
{
    /* A fresh press supersedes the previous selection even on empty ground.
     * The UI or world picker can identify the target later in this tick. */
    host_crash_vehicle(NULL, -1);
    host_crash_item("Unidentified", -1);
    unsigned x = button->x, y = button->y;
    unsigned click = x < 16384 && y < 16384 && button->button <= 15
        ? (unsigned)button->button << 28 | y << 14 | x : 0;
    atomic_store_explicit(&last_click, click, memory_order_relaxed);
}

void host_crash_menu(bool single, unsigned item)
{
    static const char *const main_items[] = {
        "Name", "Tutorials", "Single Player", "Multiplayer", "Load Game", "Settings", "Quit to Desktop"
    };
    static const char *const single_items[] = {
        "Single Player Campaign", "Skirmish Mode", "Sandbox Mode", "Custom Scenarios", "Back"
    };
    if (item < (single ? SDL_arraysize(single_items) : SDL_arraysize(main_items)))
        host_crash_item(single ? single_items[item] : main_items[item], -1);
}

#endif

#ifndef REFRESH_GUEST
struct Notice {
    char saved;
    char text[640];
};

/* Run in a separate, still healthy process. The game's SDL context and
 * allocator may no longer be usable, even outside the signal handler. */
static void show_notice(const struct Notice *notice)
{
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Close"},
        {0, 1, "Open Report Folder"}
    };
    char message[1024];
    snprintf(message, sizeof message,
             "Monopoly Tycoon crashed and had to close.\n\n%s\n%s\n"
             "Please include what you were doing when the game closed.\n"
             "Nothing was uploaded automatically.",
             notice->text, notice->saved
                 ? "Attach last-crash.txt to your GitHub bug report."
                 : "The report could not be saved. Please take a screenshot.");
    SDL_MessageBoxData box = {SDL_MESSAGEBOX_ERROR, NULL, "Monopoly Tycoon - Crash Report",
                              message, notice->saved ? 2 : 1, buttons, NULL};
    /* A bad video driver override can itself be the reason for the crash. */
    unsetenv("SDL_VIDEODRIVER");
    unsetenv("SDL_VIDEO_DRIVER");
    int choice;
    if (SDL_ShowMessageBox(&box, &choice) || choice != 1) return;

    /* Inherited private state directory; no personal paths in screenshots. */
    char *args[] = {"xdg-open", ".", NULL};
    pid_t child;
    if (!posix_spawnp(&child, args[0], NULL, NULL, args, environ)) {
        int status;
        pid_t result;
        do result = waitpid(child, &status, 0); while (result < 0 && errno == EINTR);
        if (result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0) return;
    }
    const char *xdg = getenv("XDG_DATA_HOME");
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, box.title,
        xdg && *xdg == '/' ? "Could not open the folder. Report saved at:\n$XDG_DATA_HOME/monopoly-tycoon/retail/last-crash.txt"
                          : "Could not open the folder. Report saved at:\n~/.local/share/monopoly-tycoon/retail/last-crash.txt", NULL);
}

static void watch_for_crash(void)
{
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) return;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return;
    pid_t pid = fork();
    if (pid != 0) {
        close(pair[1]);
        if (pid > 0) notify = pair[0];
        else close(pair[0]);
        return;
    }

    /* Drop the profile lock, game descriptors and any caller's output pipes.
     * A normal exit closes the socket without a message. */
    if (dup2(pair[1], STDIN_FILENO) < 0) _exit(1);
    closefrom(3);
    int nullfd = open("/dev/null", O_RDWR);
    if (nullfd < 0) _exit(1);
    dup2(nullfd, STDOUT_FILENO);
    dup2(nullfd, STDERR_FILENO);
    if (nullfd > STDERR_FILENO) close(nullfd);
    struct Notice notice;
    ssize_t n;
    do n = recv(STDIN_FILENO, &notice, sizeof notice, 0); while (n < 0 && errno == EINTR);
    dup2(STDOUT_FILENO, STDIN_FILENO);
    if (n > 1 && notice.text[n - 2] == 0) show_notice(&notice);
    _exit(0);
}

/* From here through report(), only async-signal-safe operations. Build one
 * bounded snapshot for the file and dialog so a later run can't change it. */
struct Text { char *next, *end; };

static void put(struct Text *out, const char *value)
{
    size_t n = strlen(value), left = out->end - out->next;
    if (n > left) n = left;
    memcpy(out->next, value, n);
    out->next += n;
}

static void number(struct Text *out, unsigned value, unsigned base)
{
    char digits[11];
    char *p = digits + sizeof digits;
    *--p = 0;
    do {
        *--p = "0123456789abcdef"[value % base];
        value /= base;
    } while (value);
    put(out, p);
}

static void describe(struct Text *out, struct Item item)
{
    put(out, (const char *)(uintptr_t)item.label);
    if (item.id >= 0) {
        put(out, " #");
        number(out, item.id, 10);
    }
}

static void report(const char *reason, uintptr_t pc)
{
    if (directory < 0) return;
    struct Notice notice;
    struct Text out = {notice.text, notice.text + sizeof notice.text - 1};
    put(&out, header);
    put(&out, "Frames: ");
    number(&out, atomic_load_explicit(&frames, memory_order_relaxed), 10);
    put(&out, "\nLast Item Selected: ");
    describe(&out, atomic_load_explicit(&last_item, memory_order_relaxed));
    struct Item traffic = atomic_load_explicit(&vehicle, memory_order_relaxed);
    if (traffic.label) {
        put(&out, "\nUnder pointer: ");
        describe(&out, traffic);
    }
    unsigned click = atomic_load_explicit(&last_click, memory_order_relaxed);
    if (click) {
        unsigned button = click >> 28;
        put(&out, "\nLast click: ");
        put(&out, button == SDL_BUTTON_LEFT ? "Left" : button == SDL_BUTTON_RIGHT ? "Right" :
                  button == SDL_BUTTON_MIDDLE ? "Middle" : "Other");
        put(&out, " at (");
        number(&out, click & 0x3fff, 10);
        put(&out, ", ");
        number(&out, (click >> 14) & 0x3fff, 10);
        put(&out, ")");
    }
    put(&out, "\nFailure: ");
    put(&out, reason);
    put(&out, "\nLocation: ");
    if (pc - retail_base < retail_size) {
        put(&out, "mc.exe + 0x");
        number(&out, pc - retail_base, 16);
#ifdef REFRESH_NATIVE
    } else if (pc >= GUEST_BASE && pc < GUEST_TEXT_END) {
        put(&out, "monopoly-tycoon-linux guest + 0x");
        number(&out, pc - GUEST_BASE, 16);
#endif
    } else if (pc >= (uintptr_t)__executable_start && pc < (uintptr_t)etext) {
        put(&out, "monopoly-tycoon-linux + 0x");
        number(&out, pc - (uintptr_t)__executable_start, 16);
    } else {
        put(&out, "external or unknown");
    }
    put(&out, "\n");
    *out.next = 0;
    size_t length = out.next - notice.text;
    notice.saved = write_report(directory, temporary, "last-crash.txt", notice.text, length);
    if (notify >= 0)
        send(notify, &notice, offsetof(struct Notice, text) + length + 1, MSG_NOSIGNAL | MSG_DONTWAIT);
}

void host_crash_error(const char *format, uintptr_t caller)
{
    /* Only the literal diagnostic, not arbitrary text from drivers or the OS. */
    char reason[160];
    size_t n = strcspn(format, "%");
    if (n >= sizeof reason) n = sizeof reason - 1;
    if (n >= 4 && !memcmp(format + n - 4, " at ", 4)) n -= 4;
    while (n && (format[n - 1] == ' ' || format[n - 1] == ':')) n--;
    memcpy(reason, format, n);
    reason[n] = 0;
    report(reason, caller);
}

#ifdef REFRESH_NATIVE
extern void engine_signal(int, siginfo_t *, void *);
#else
#define engine_signal fatal_signal
static
#endif
void fatal_signal(int sig, siginfo_t *info, void *context)
{
    (void)info;
    const char *reason;
    switch (sig) {
    case SIGSEGV: reason = "SIGSEGV (invalid memory access)"; break;
    case SIGBUS:  reason = "SIGBUS (bus error)"; break;
    case SIGILL:  reason = "SIGILL (illegal instruction)"; break;
    case SIGFPE:  reason = "SIGFPE (arithmetic fault)"; break;
    default:      reason = "SIGABRT (abort)"; break;
    }
    ucontext_t *cpu = context;
#ifdef REFRESH_NATIVE
    report(reason, cpu->uc_mcontext.gregs[REG_RIP]);
#else
    report(reason, cpu->uc_mcontext.gregs[REG_EIP]);
#endif
    /* SA_RESETHAND restored the default action. Preserve signal exit status. */
    raise(sig);
}

void host_crash_init(int state, uintptr_t base, size_t size)
{
    const Settings *s = &host_settings;
    const DisplayMode *m = &display_modes[s->mode];
    snprintf(header, sizeof header, "MonopolyTycoon-Refresh " REFRESH_VERSION " | " REFRESH_PLATFORM " | retail 1.4 #543\n"
             "Display: %dx%dx%d %s, %s\nClean Play: %s\n",
             m->width, m->height, m->depth, s->windowed ? "windowed" : "fullscreen",
             s->software ? "software" : "OpenGL", s->clean_play ? "on" : "off");
    snprintf(temporary, sizeof temporary, ".last-crash-%ld.tmp", (long)getpid());
    retail_base = base;
    retail_size = size;
    directory = state; /* Borrow the locked directory for the player's lifetime. */
    watch_for_crash();

    static unsigned char stack[65536];
    stack_t alternate = {.ss_sp = stack, .ss_size = sizeof stack}, current;
    if (!sigaltstack(NULL, &current) && (current.ss_flags & SS_DISABLE))
        sigaltstack(&alternate, NULL);
    struct sigaction action = {.sa_sigaction = engine_signal, .sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK};
    sigfillset(&action.sa_mask);
    const int signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
    for (size_t i = 0; i < SDL_arraysize(signals); ++i)
        if (sigaction(signals[i], &action, NULL)) host_log("Cannot install crash handler for signal %d\n", signals[i]);
}
#endif
