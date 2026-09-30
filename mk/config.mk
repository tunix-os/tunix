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
COMMON_FLAGS := -m64 -march=x86-64 -mno-red-zone -ffreestanding -fno-pie -fno-pic \
  -fno-stack-protector -mno-sse -mno-sse2 -mno-mmx -msoft-float
CXXFLAGS += $(COMMON_FLAGS) -std=c++20 -O2 -g -Wall -Wextra -Werror \
  -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
ASFLAGS += $(COMMON_FLAGS) -g

KERNEL_ELF := $(BUILD_DIR)/kernel/tunix.elf
DISK_IMAGE := $(BUILD_DIR)/images/tunix.img
