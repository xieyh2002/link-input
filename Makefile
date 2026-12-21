PKGS = wayland-client xkbcommon pangocairo gio-unix-2.0
RIME_CFLAGS ?= $(shell pkg-config --cflags rime 2>/dev/null)
RIME_LIBS ?= $(shell pkg-config --libs rime 2>/dev/null || echo -lrime)
CPPFLAGS += -Ibuild $(shell pkg-config --cflags $(PKGS)) $(RIME_CFLAGS)
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-unused-parameter
LDLIBS += $(shell pkg-config --libs $(PKGS)) $(RIME_LIBS) -lm
PROTOCOLS = input-method-unstable-v2 virtual-keyboard-unstable-v1
HEADERS = $(PROTOCOLS:%=build/%.h)
SOURCES = $(PROTOCOLS:%=build/%.c)

all: build/linkinput

build:
	mkdir -p $@

build/%.h: protocol/%.xml | build
	wayland-scanner client-header $< $@

build/%.c: protocol/%.xml | build
	wayland-scanner private-code $< $@

CORE_SOURCES = panel.c theme.c japanese.c settings.c
CORE_HEADERS = panel.h theme.h japanese.h settings.h input-mode.h emoji.h pinyin-phrases.h pinyin-correction.h pinyin-fuzzy.h

build/linkinput: main.c $(CORE_SOURCES) $(CORE_HEADERS) $(HEADERS) $(SOURCES)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ main.c $(CORE_SOURCES) $(SOURCES) $(LDLIBS) -ldl

KWIN_PROTOCOLS = input-method-unstable-v1 fractional-scale-v1 viewporter
KWIN_HEADERS = $(KWIN_PROTOCOLS:%=build/%.h)
KWIN_SOURCES = $(KWIN_PROTOCOLS:%=build/%.c)
build/linkinput-kwin: main.c kwin-input.h $(CORE_SOURCES) $(CORE_HEADERS) $(KWIN_HEADERS) $(KWIN_SOURCES)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -DLINK_KWIN -o $@ main.c $(CORE_SOURCES) $(KWIN_SOURCES) $(LDLIBS) -ldl

clean:
	rm -rf build

.PHONY: all clean

build/demo-entry: demo/probe.c | build
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --cflags --libs gtk4)

build/panel-preview: panel.c panel.h settings.c settings.h | build
	$(CC) $(CFLAGS) -DPANEL_PREVIEW -o $@ panel.c settings.c $(shell pkg-config --cflags --libs pangocairo) -lm

preview: build/panel-preview
	cd build && ./panel-preview && ./panel-preview --dark

.PHONY: preview

IBUS_CFLAGS ?= $(shell pkg-config --cflags ibus-1.0)
IBUS_LIBS ?= $(shell pkg-config --libs ibus-1.0)

X11_PANEL_PKGS = cairo-xlib-xrender x11 xext xrender xrandr
build/linkinput-ibus: ibus.c x11-panel.c x11-panel.h $(CORE_SOURCES) $(CORE_HEADERS) | build
	$(CC) $(CPPFLAGS) $(IBUS_CFLAGS) $(shell pkg-config --cflags $(X11_PANEL_PKGS)) $(CFLAGS) $(LDFLAGS) -o $@ ibus.c x11-panel.c $(CORE_SOURCES) $(LDLIBS) -ldl $(IBUS_LIBS) $(shell pkg-config --libs $(X11_PANEL_PKGS))

XIM_PKGS = $(X11_PANEL_PKGS) xcb-imdkit xcb-util
build/linkinput-xim: xim.c x11-panel.c x11-panel.h $(CORE_SOURCES) $(CORE_HEADERS) | build
	$(CC) $(CPPFLAGS) $(shell pkg-config --cflags $(XIM_PKGS)) $(CFLAGS) $(LDFLAGS) -o $@ xim.c x11-panel.c $(CORE_SOURCES) $(LDLIBS) -ldl $(shell pkg-config --libs $(XIM_PKGS))

kde: build/linkinput-kwin build/linkinput-xim

.PHONY: kde

PREFIX ?= $(HOME)/.local
SYSTEMD_USER_DIR ?= $(HOME)/.config/systemd/user
SETTINGS_COMMAND ?= $(if $(filter /usr,$(PREFIX)),link-input,link)
install-settings: integration/link integration/link-settings.py integration/link-input-apply integration/link-rime-ice integration/io.github.linkinput.LinkSettings.desktop assets/icon.svg
	install -Dm755 integration/link "$(DESTDIR)$(PREFIX)/bin/$(SETTINGS_COMMAND)"
	install -Dm644 integration/link-settings.py "$(DESTDIR)$(PREFIX)/libexec/link-input/link-settings.py"
	install -Dm755 integration/link-input-apply "$(DESTDIR)$(PREFIX)/libexec/link-input/link-input-apply"
	install -Dm755 integration/link-rime-ice "$(DESTDIR)$(PREFIX)/libexec/link-input/link-rime-ice"

	install -Dm644 assets/icon.svg "$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/link-input.svg"
	install -Dm644 integration/io.github.linkinput.LinkSettings.desktop "$(DESTDIR)$(PREFIX)/share/applications/io.github.linkinput.LinkSettings.desktop"
	sed -i 's|^Exec=link --settings$$|Exec="$(PREFIX)/bin/$(SETTINGS_COMMAND)" --settings|' "$(DESTDIR)$(PREFIX)/share/applications/io.github.linkinput.LinkSettings.desktop"

install: build/linkinput build/linkinput-ibus install-settings
	install -Dm755 build/linkinput "$(DESTDIR)$(PREFIX)/bin/linkinput"
	install -Dm755 build/linkinput-ibus "$(DESTDIR)$(PREFIX)/bin/linkinput-ibus"
	install -Dm755 integration/start-ibus.sh "$(DESTDIR)$(PREFIX)/bin/linkinput-start-ibus"
	install -Dm644 integration/linkinput-ibus.service "$(DESTDIR)$(SYSTEMD_USER_DIR)/linkinput-ibus.service"
	sed -i 's|@BINDIR@|$(PREFIX)/bin|' "$(DESTDIR)$(SYSTEMD_USER_DIR)/linkinput-ibus.service"

.PHONY: install install-settings

install-kde: kde install-settings
	install -Dm755 build/linkinput-kwin "$(DESTDIR)$(PREFIX)/libexec/link-input/linkinput-kwin"
	install -Dm755 build/linkinput-xim "$(DESTDIR)$(PREFIX)/libexec/link-input/linkinput-xim"
	install -Dm755 integration/link-input-apply-kde "$(DESTDIR)$(PREFIX)/libexec/link-input/link-input-apply-kde"
	install -Dm644 integration/io.github.linkinput.LinkInput.KWin.desktop "$(DESTDIR)$(PREFIX)/share/applications/io.github.linkinput.LinkInput.KWin.desktop"
	install -Dm644 integration/link-xim.service "$(DESTDIR)$(SYSTEMD_USER_DIR)/link-xim.service"
	sed -i 's|@LIBEXECDIR@|$(PREFIX)/libexec/link-input|g' "$(DESTDIR)$(PREFIX)/share/applications/io.github.linkinput.LinkInput.KWin.desktop" "$(DESTDIR)$(SYSTEMD_USER_DIR)/link-xim.service"

.PHONY: install-kde
