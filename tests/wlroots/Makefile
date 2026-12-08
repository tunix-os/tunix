CPPFLAGS += -DWLR_USE_UNSTABLE
CFLAGS += $(shell $(PKG_CONFIG) --cflags wlroots-0.20 wayland-server wayland-client libdrm pixman-1)
LDLIBS += $(shell $(PKG_CONFIG) --libs wlroots-0.20 wayland-server wayland-client)
