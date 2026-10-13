KERNEL_CPP := $(sort $(wildcard kernel/*.cpp kernel/*/*.cpp kernel/arch/$(ARCH)/*.cpp))
KERNEL_ASM := $(sort $(wildcard kernel/arch/$(ARCH)/*.S))
KERNEL_OBJS := $(patsubst %.cpp,$(BUILD_DIR)/%.o,$(KERNEL_CPP)) \
  $(patsubst %.S,$(BUILD_DIR)/%.o,$(KERNEL_ASM))

.PHONY: kernel force-kernel-flags
$(BUILD_DIR)/kernel/flags: force-kernel-flags
	@mkdir -p "$(@D)"
	@printf '%s\n' '$(CPPFLAGS) $(CXXFLAGS) $(ASFLAGS)' > "$@.tmp"
	@cmp -s "$@.tmp" "$@" || cp "$@.tmp" "$@"
kernel: $(KERNEL_ELF)

$(KERNEL_ELF): $(KERNEL_OBJS) kernel/arch/$(ARCH)/linker.ld
	@mkdir -p "$(@D)"
	$(LD) -m elf_x86_64 -nostdlib -T kernel/arch/$(ARCH)/linker.ld \
	  -Map "$(BUILD_DIR)/kernel/tunix.map" -o "$@" $(KERNEL_OBJS)
	$(GRUB_FILE) --is-x86-multiboot2 "$@"

# State enable/save/restore plumbing cannot itself use the state it manages.
$(BUILD_DIR)/kernel/%.o: kernel/%.cpp mk/config.mk mk/kernel.mk $(BUILD_DIR)/kernel/flags
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(if $(filter kernel/arch/x86_64/xstate.cpp,$<),-mgeneral-regs-only) -MMD -MP -c "$<" -o "$@"

$(BUILD_DIR)/kernel/%.o: kernel/%.S mk/config.mk $(BUILD_DIR)/kernel/flags
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -MP -c "$<" -o "$@"

-include $(KERNEL_OBJS:.o=.d)
