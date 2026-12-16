PACKAGES = gtk+-3.0 wayland-client freetype2
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES))
APPEARANCE_XML := $(shell $(PKG_CONFIG) --variable=pcfiledir wayland-client)/../../share/tunix-wayland/tunix-appearance-v1.xml

tunix-appearance: tvvt-shell-v1-client.h tvvt-shell-v1-protocol.c appearance.c appearance_config.h tvvt_config.h tunix-appearance-v1-client.h tunix-appearance-v1-protocol.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -Wall -Wextra -Werror $(LDFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

tunix-appearance-v1-client.h: $(APPEARANCE_XML)
	wayland-scanner client-header $< $@

tunix-appearance-v1-protocol.c: $(APPEARANCE_XML)
	wayland-scanner private-code $< $@

tvvt-shell-v1-client.h: $(dir $(APPEARANCE_XML))tvvt-shell-v1.xml
	wayland-scanner client-header $< $@

tvvt-shell-v1-protocol.c: $(dir $(APPEARANCE_XML))tvvt-shell-v1.xml
	wayland-scanner private-code $< $@
