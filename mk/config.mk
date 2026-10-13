# Native x86_64 GCC works without host libc. Cross compilers are also supported.
ARCH ?= x86_64
ifneq ($(ARCH),x86_64)
$(error Only ARCH=x86_64 is currently implemented)
endif
CROSS ?=
ifeq ($(origin CC),default)
CC := $(CROSS)gcc
endif
ifeq ($(origin CXX),default)
CXX := $(CROSS)g++
endif
ifeq ($(origin LD),default)
LD := $(CROSS)ld
endif
PYTHON ?= python3
GRUB_FILE ?= grub-file
GRUB_MKIMAGE ?= grub-mkimage
GRUB_DIR ?= /usr/lib/grub/i386-pc
BUILD_DIR ?= build
DISK_SIZE_MB ?= 64

CPPFLAGS += -Iinclude -Ikernel/include
LOG_LEVEL ?= 2
SELF_TESTS ?= 1
FORCE_XAPIC ?= 0
FORCE_REFERENCE_CLOCK ?= 0
FORCE_COUNTDOWN ?= 0
ifeq ($(filter $(LOG_LEVEL),0 1 2 3 4),)
$(error LOG_LEVEL must be 0 (error) through 4 (trace))
endif
$(foreach option,SELF_TESTS FORCE_XAPIC FORCE_REFERENCE_CLOCK FORCE_COUNTDOWN,$(if $(filter $($(option)),0 1),,$(error $(option) must be 0 or 1)))
CPPFLAGS += -DTUNIX_LOG_LEVEL=$(LOG_LEVEL) -DTUNIX_SELF_TESTS=$(SELF_TESTS)
ifeq ($(FORCE_XAPIC),1)
CPPFLAGS += -DTUNIX_FORCE_XAPIC
endif
ifeq ($(FORCE_REFERENCE_CLOCK),1)
CPPFLAGS += -DTUNIX_FORCE_REFERENCE_CLOCK
endif
ifeq ($(FORCE_COUNTDOWN),1)
CPPFLAGS += -DTUNIX_FORCE_COUNTDOWN
endif
ifneq ($(MM_FAULT_TEST),)
CPPFLAGS += -DTUNIX_MM_FAULT_TEST=$(MM_FAULT_TEST)
endif
ifneq ($(INTERRUPT_FAULT_TEST),)
CPPFLAGS += -DTUNIX_INTERRUPT_FAULT_TEST=$(INTERRUPT_FAULT_TEST)
endif
COMMON_FLAGS := -m64 -mcmodel=kernel -march=x86-64 -mno-red-zone -ffreestanding -fno-pie -fno-pic \
  -fno-stack-protector -mno-sse -mno-sse2 -mno-mmx -msoft-float
CXXFLAGS += $(COMMON_FLAGS) -std=c++20 -O2 -g -Wall -Wextra -Werror \
  -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
ASFLAGS += $(COMMON_FLAGS) -g

KERNEL_ELF := $(BUILD_DIR)/kernel/tunix.elf
DISK_IMAGE := $(BUILD_DIR)/images/tunix.img
