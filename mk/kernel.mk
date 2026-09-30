KERNEL_CPP := $(sort $(wildcard kernel/*.cpp kernel/*/*.cpp kernel/arch/$(ARCH)/*.cpp))
KERNEL_ASM := $(sort $(wildcard kernel/arch/$(ARCH)/*.S))
KERNEL_OBJS := $(patsubst %.cpp,$(BUILD_DIR)/%.o,$(KERNEL_CPP)) \
  $(patsubst %.S,$(BUILD_DIR)/%.o,$(KERNEL_ASM))

.PHONY: kernel
kernel: $(KERNEL_ELF)

$(KERNEL_ELF): $(KERNEL_OBJS) kernel/arch/$(ARCH)/linker.ld
	@mkdir -p "$(@D)"
	$(LD) -m elf_x86_64 -nostdlib -T kernel/arch/$(ARCH)/linker.ld \
	  -Map "$(BUILD_DIR)/kernel/tunix.map" -o "$@" $(KERNEL_OBJS)
	$(GRUB_FILE) --is-x86-multiboot2 "$@"

$(BUILD_DIR)/kernel/%.o: kernel/%.cpp
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c "$<" -o "$@"

$(BUILD_DIR)/kernel/%.o: kernel/%.S
	@mkdir -p "$(@D)"
	$(CC) $(CPPFLAGS) $(ASFLAGS) -MMD -MP -c "$<" -o "$@"

-include $(KERNEL_OBJS:.o=.d)
