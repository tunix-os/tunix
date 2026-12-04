# Set DRIVER, DRIVER_CLASS and DRIVER_OBJECTS before including this file.
TUNIX_DRIVER_SDK ?= /usr/share/tunix/driver-sdk
CPPFLAGS += -I$(TUNIX_DRIVER_SDK)/include
DRIVER_PROFILE ?= $(DRIVER_CLASS)
$(DRIVER): $(DRIVER_OBJECTS) $(TUNIX_DRIVER_SDK)/$(DRIVER_PROFILE).S
	$(CC) $(LDFLAGS) -static-pie -Wl,-z,shstk,-z,now,-z,relro -o "$@" $^ $(LDLIBS)
