# Check the platform before resolving game files, SDKs or generated dependencies.
ifneq ($(filter windows Windows,$(MAKECMDGOALS))$(filter Windows_NT,$(OS)),)
$(error Windows builds are not available yet. Refresh currently builds Linux x86 binaries only. See README.md for supported downloads)
endif
ifneq ($(shell uname -s),Linux)
$(error Building Refresh requires Linux. See README.md for supported platforms)
endif

# Build with make linux GAME_DIR="/path/to/Monopoly Tycoon". Use port-drop-in to install.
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
all: linux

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
