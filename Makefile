# Check the platform before resolving game files, SDKs or generated dependencies.
ifneq ($(filter windows Windows,$(MAKECMDGOALS))$(filter Windows_NT,$(OS)),)
$(error Windows builds are not available yet. Refresh currently builds Linux x86 binaries only. See README.md for supported downloads)
endif
ifneq ($(shell uname -s),Linux)
$(error Building Refresh requires Linux. See README.md for supported platforms)
endif

# Build with make GAME_DIR="/path/to/Monopoly Tycoon". Installation is explicit.
GAME_DIR ?= ..
GAME_EXE ?= $(GAME_DIR)/mc.exe
PYTHON ?= python3
OPTIMIZE := -O2
CFLAGS ?= $(OPTIMIZE) -g
PKG_CONFIG ?= pkg-config
WARN := -std=c11 -Wall -Wextra -Wpedantic -Werror

empty :=
space := $(empty) $(empty)
game_exe_dep := $(subst $(space),\ ,$(GAME_EXE))

.PHONY: all linux port port-drop-in
.DELETE_ON_ERROR:
all: $(if $(filter x86_64,$(shell uname -m)),linux64,linux)

# Retail host: the Linux i386 ABI can call the original engine directly.
# Wine supplies SDK type declarations at build time, never a runtime library.
HOST_DIR := Hosts/Linux
BIN_DIR := build/Linux
OBJ_DIR := $(BIN_DIR)/obj
PORT := $(BIN_DIR)/monopoly-tycoon-linux
LAUNCHER := $(BIN_DIR)/monopoly-tycoon-launcher
GTK_CONFIG := PKG_CONFIG_PATH=/usr/lib32/pkgconfig:/usr/lib/i386-linux-gnu/pkgconfig:$(PKG_CONFIG_PATH) $(PKG_CONFIG)
HOST_MODULES := main kernel locale files window window_input video audio media settings widescreen auction crash
LAUNCHER_FILES := $(addprefix $(HOST_DIR)/,launcher.c configuration.c diagnostics.c launcher.h settings.h)
HOST_OBJS := $(HOST_MODULES:%=$(OBJ_DIR)/%.o)
HOST_FLAGS := -m32 -std=gnu11 -fshort-wchar -mstackrealign -mincoming-stack-boundary=2 \
	-fno-strict-aliasing -fPIE -Wall -Wextra -Wno-unused-parameter -Wno-attributes \
	-D_GNU_SOURCE -D_REENTRANT -isystem /usr/include/wine/windows -I/usr/include/SDL2 -I$(OBJ_DIR)

linux port: $(PORT) $(LAUNCHER)

# Favor size outside the frame and audio loops. Explicit CFLAGS still win.
$(LAUNCHER) $(addprefix $(OBJ_DIR)/,settings.o files.o kernel.o locale.o crash.o): private OPTIMIZE := -Os

$(LAUNCHER): $(LAUNCHER_FILES) $(OBJ_DIR)/settings.o catalog.py Makefile
	@set -e; digest=$$($(PYTHON) -Bc 'import catalog; print(catalog.KNOWN_SHA256)'); \
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -m32 -s $(LDFLAGS) -o "$@" $(filter %.c %.o,$^) \
		-DRETAIL_SHA256=\"$$digest\" $$($(GTK_CONFIG) --cflags --libs gtk+-3.0 sdl2) -lGL

$(OBJ_DIR)/release.inc: $(HOST_DIR)/release.py catalog.py $(game_exe_dep)
	@mkdir -p "$(@D)"
	PYTHONPATH=. PYTHONDONTWRITEBYTECODE=1 $(PYTHON) "$<" "$(GAME_EXE)" > "$@"

$(OBJ_DIR)/live.inc: menu_lift.py catalog.py $(game_exe_dep)
	@mkdir -p "$(@D)"
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) "$<" "$(GAME_EXE)" --live > "$@"

$(OBJ_DIR)/main.o: $(OBJ_DIR)/release.inc $(OBJ_DIR)/live.inc
$(OBJ_DIR)/%.o: $(HOST_DIR)/%.c $(HOST_DIR)/host.h Makefile
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(CFLAGS) $(HOST_FLAGS) -MMD -MP -c "$<" -o "$@"

-include $(HOST_OBJS:.o=.d)

$(OBJ_DIR)/monopoly-tycoon-linux: $(HOST_OBJS)
	$(CC) -m32 -pie $(LDFLAGS) -o "$@" $^ -lSDL2 -lGL -lcrypto -lm -pthread

$(PORT): $(OBJ_DIR)/monopoly-tycoon-linux
	install -s -m755 "$<" "$@"

port-drop-in: $(PORT) $(LAUNCHER)
	"$<" --game-dir "$(GAME_DIR)" --check
	install -m755 $^ "$(GAME_DIR)/"

# Native x86-64 build. Only the freestanding adapter uses i386 code
# generation. ld links it directly, without startup files, libgcc or libc.
AMD := $(HOST_DIR)/amd64
OUT64 := build/Linux64
O64 := $(OUT64)/obj
PLAYER64 := $(OUT64)/monopoly-tycoon-linux
LAUNCHER64 := $(OUT64)/monopoly-tycoon-launcher
BRIDGE := runtime heap libc threads io graphics sdl
NATIVE64 := $(addprefix $(O64)/,$(addsuffix .o,$(BRIDGE) settings media crash switch image))
ADAPTER := $(HOST_MODULES:%=$(O64)/guest/%.o)
WINE_HEADERS ?= $(firstword $(wildcard /usr/include/wine/windows /usr/include/wine/wine/windows))
NATIVE_INCLUDES = $(shell $(PKG_CONFIG) --cflags sdl2)
NATIVE_FLAGS = -m64 -fPIE -std=gnu11 -Wall -Wextra -D_GNU_SOURCE -DREFRESH_NATIVE -I$(O64) $(NATIVE_INCLUDES)
GUEST_FLAGS = -m32 -std=gnu11 -ffreestanding -nostdlib -fno-pie -fno-stack-protector \
	-fno-asynchronous-unwind-tables -fno-strict-aliasing -fshort-wchar -mstackrealign \
	-mincoming-stack-boundary=2 -Wall -Wextra -Wno-unused-parameter -Wno-attributes \
	-D_GNU_SOURCE -D_REENTRANT -DREFRESH_GUEST -D_FILE_OFFSET_BITS=64 -U_TIME_BITS -U_FORTIFY_SOURCE \
	-I$(AMD)/freestanding -I$(OBJ_DIR) -isystem "$(WINE_HEADERS)" $(NATIVE_INCLUDES) \
	$(addprefix -isystem ,$(wildcard /usr/include/$(shell $(CC) -dumpmachine)))

.PHONY: linux64 install64
linux64: $(PLAYER64) $(LAUNCHER64)

install64: $(PLAYER64) $(LAUNCHER64)
	"$<" --game-dir "$(GAME_DIR)" --check
	install -m755 $^ "$(GAME_DIR)/"

.PHONY: check-wine-headers
check-wine-headers:
	@test -f "$(WINE_HEADERS)/windows.h" || { echo 'Install Wine SDK headers or set WINE_HEADERS to the directory containing windows.h.' >&2; exit 1; }

$(O64)/guest/main.o: $(OBJ_DIR)/release.inc $(OBJ_DIR)/live.inc
$(O64)/guest/%.o: $(HOST_DIR)/%.c Makefile | check-wine-headers
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(CFLAGS) $(GUEST_FLAGS) -MMD -MP -c "$<" -o "$@"

$(O64)/adapter.o: $(ADAPTER)
	$(LD) -m elf_i386 -r -o "$@" $^

$(O64)/calls.S $(O64)/calls.inc &: $(O64)/adapter.o $(AMD)/link.py
	cd $(O64) && $(PYTHON) ../../../$(AMD)/link.py gates adapter.o

$(O64)/engine: $(O64)/calls.S $(O64)/adapter.o $(AMD)/guest.ld
	$(AS) --32 -o $(O64)/calls.o "$<"
	$(LD) -m elf_i386 -z noexecstack -T $(AMD)/guest.ld -o "$@" $(O64)/adapter.o $(O64)/calls.o

$(O64)/exports.h: $(O64)/engine $(AMD)/link.py
	$(PYTHON) $(AMD)/link.py exports "$<" > "$@"

$(O64)/image.o: $(O64)/engine
	objcopy -O binary "$<" $(O64)/engine.bin
	printf '%s\n' '.section .rodata' '.globl image_start, image_end' 'image_start:' \
	    '.incbin "$(O64)/engine.bin"' 'image_end:' '.section .note.GNU-stack,"",@progbits' | $(AS) --64 -o "$@"

$(O64)/switch.o: $(AMD)/switch.S
	@mkdir -p "$(@D)"
	$(AS) --64 -o "$@" "$<"

$(O64)/runtime.o: $(O64)/calls.inc $(O64)/exports.h
$(O64)/crash.o: $(O64)/exports.h
$(O64)/%.o: $(AMD)/%.c Makefile
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(CFLAGS) $(NATIVE_FLAGS) -MMD -MP -c "$<" -o "$@"
$(O64)/%.o: $(HOST_DIR)/%.c Makefile
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(CFLAGS) $(NATIVE_FLAGS) -MMD -MP -c "$<" -o "$@"

$(O64)/monopoly-tycoon-linux: $(NATIVE64)
	$(CC) -m64 -pie $(LDFLAGS) -o "$@" $^ $$($(PKG_CONFIG) --libs sdl2) -lGL -lcrypto -lm -pthread

$(PLAYER64): $(O64)/monopoly-tycoon-linux
	install -s -m755 "$<" "$@"

$(LAUNCHER64): $(LAUNCHER_FILES) $(O64)/settings.o catalog.py Makefile
	@set -e; digest=$$($(PYTHON) -Bc 'import catalog; print(catalog.KNOWN_SHA256)'); \
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) -DREFRESH_NATIVE -m64 -s $(LDFLAGS) -o "$@" $(filter %.c %.o,$^) \
		-DRETAIL_SHA256=\"$$digest\" $$($(PKG_CONFIG) --cflags --libs gtk+-3.0 sdl2) -lGL

-include $(ADAPTER:.o=.d) $(NATIVE64:.o=.d)
