# fanbar: GNOME top-bar fan control.
#   make            build the daemon (release flags)
#   make check      unit + integration tests (mock hwmon tree, never touches hardware)
#   make lint       eslint on the extension
#   make pack       extension zip for extensions.gnome.org (build/*.shell-extension.zip)
#   make install-extension   install the extension for the current user
#   sudo ./install.sh        install the daemon, polkit action, D-Bus policy, systemd unit

UUID      := fanbar@trongio.github.io
BUILD     := build
CC        ?= cc
PKGS      := gio-2.0 gio-unix-2.0
CFLAGS    ?= -O2 -pipe
CFLAGS    += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Werror=implicit-function-declaration \
             -D_FORTIFY_SOURCE=3 -fstack-protector-strong -fPIE -flto=auto \
             $(shell pkg-config --cflags $(PKGS))
LDFLAGS   += -pie -Wl,-z,relro,-z,now -Wl,--as-needed -flto=auto
LDLIBS    := $(shell pkg-config --libs $(PKGS)) -ldl -lm

LIB_SRC   := daemon/src/curve.c daemon/src/config.c daemon/src/sysfs.c daemon/src/nvml.c \
             daemon/src/engine.c
LIB_OBJ   := $(LIB_SRC:daemon/src/%.c=$(BUILD)/%.o)
HDRS      := $(wildcard daemon/src/*.h)

.PHONY: all check lint pack install-extension clean

all: $(BUILD)/fanbard

$(BUILD)/%.o: daemon/src/%.c $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/fanbard: $(LIB_OBJ) $(BUILD)/main.o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)
	strip $@

$(BUILD)/test-fanbar: daemon/tests/test_main.c $(LIB_SRC) $(HDRS) | $(BUILD)
	$(CC) -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
		-Idaemon/src $(shell pkg-config --cflags $(PKGS)) -o $@ daemon/tests/test_main.c \
		$(LIB_SRC) $(LDLIBS)

$(BUILD)/fakenvml/libnvidia-ml.so.1: daemon/tests/fake_nvml.c
	mkdir -p $(dir $@)
	$(CC) -shared -fPIC -O1 -Wall -o $@ $<

check: $(BUILD)/test-fanbar $(BUILD)/fakenvml/libnvidia-ml.so.1
	d=$$(mktemp -d) && LD_LIBRARY_PATH=$(BUILD)/fakenvml FAKE_NVML_DIR=$$d \
		$(BUILD)/test-fanbar; r=$$?; rm -rf $$d; exit $$r

lint:
	npx --no-install eslint extension tools

$(BUILD):
	mkdir -p $@

extension/schemas/gschemas.compiled: extension/schemas/*.gschema.xml
	glib-compile-schemas --strict extension/schemas

pack: | $(BUILD)
	gnome-extensions pack extension --force --out-dir=$(BUILD) \
		--extra-source=lib --extra-source=icons \
		--schema=schemas/org.gnome.shell.extensions.fanbar.gschema.xml

install-extension: pack
	gnome-extensions install --force $(BUILD)/$(UUID).shell-extension.zip
	# extensions.gnome.org compiles schemas on install; a manual install must do it
	glib-compile-schemas $${XDG_DATA_HOME:-$$HOME/.local/share}/gnome-shell/extensions/$(UUID)/schemas
	@echo "Log out and back in (Wayland), then: gnome-extensions enable $(UUID)"

clean:
	rm -rf $(BUILD) extension/schemas/gschemas.compiled
