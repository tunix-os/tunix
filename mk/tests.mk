HOST_CXX ?= g++
.PHONY: test test-faults test-interrupts
# Host tests exercise the production parser and allocator with synthetic maps.
test: $(BUILD_DIR)/tests/xstate_test $(BUILD_DIR)/tests/memory_test $(BUILD_DIR)/tests/heap_test $(BUILD_DIR)/tests/acpi_test $(BUILD_DIR)/tests/deferred_test $(BUILD_DIR)/tests/timer_test
	$(BUILD_DIR)/tests/xstate_test
	$(BUILD_DIR)/tests/memory_test
	$(BUILD_DIR)/tests/heap_test
	$(BUILD_DIR)/tests/acpi_test
	$(BUILD_DIR)/tests/deferred_test
	$(BUILD_DIR)/tests/timer_test

$(BUILD_DIR)/tests/timer_test: tests/timer_test.cpp kernel/irq/timer_queue.cpp kernel/include/kernel/timer.hpp kernel/include/kernel/deferred.hpp kernel/include/kernel/clock.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/timer_test.cpp kernel/irq/timer_queue.cpp -o "$@"

.PHONY: test-platform
test-platform: disk
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --cpus 4
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --machine q35 --cpus 4 --cpu Skylake-Client
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --machine pc,hpet=off --cpus 4 --cpu EPYC --memory 5G
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --topology 6,sockets=2,cores=3,threads=1

$(BUILD_DIR)/tests/acpi_test: tests/acpi_test.cpp kernel/firmware/acpi.cpp kernel/include/kernel/acpi.hpp kernel/include/kernel/memory.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/acpi_test.cpp kernel/firmware/acpi.cpp -o "$@"

$(BUILD_DIR)/tests/deferred_test: tests/deferred_test.cpp kernel/irq/deferred.cpp kernel/include/kernel/deferred.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/deferred_test.cpp kernel/irq/deferred.cpp -o "$@"

$(BUILD_DIR)/tests/heap_test: tests/heap_test.cpp kernel/mm/heap.cpp \
  kernel/include/kernel/heap.hpp kernel/include/kernel/virtual_memory.hpp kernel/include/kernel/memory.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=address,undefined -fno-sanitize-recover=all \
	  tests/heap_test.cpp kernel/mm/heap.cpp -o "$@"

$(BUILD_DIR)/tests/memory_test: tests/memory_test.cpp kernel/mm/boot_info.cpp \
  kernel/mm/page_allocator.cpp kernel/include/kernel/memory.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all \
	  tests/memory_test.cpp kernel/mm/boot_info.cpp kernel/mm/page_allocator.cpp -pthread -o "$@"

# Separate output directories keep deliberate faults out of the normal kernel.
test-faults:
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-null" MM_FAULT_TEST=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-null/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-write" MM_FAULT_TEST=2
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-write/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000003'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-nx" MM_FAULT_TEST=3
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-nx/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000011'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-guard" MM_FAULT_TEST=4
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-guard/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-alias" MM_FAULT_TEST=5
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-alias/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000003'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-unmapped" MM_FAULT_TEST=6
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-unmapped/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-protect" MM_FAULT_TEST=7
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-protect/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000e error=0x0000000000000003'

test-interrupts: smoke
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-double" INTERRUPT_FAULT_TEST=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-double/images/tunix.img" \
	  --expect 'stack=IST1'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-gp" INTERRUPT_FAULT_TEST=2
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-gp/images/tunix.img" \
	  --expect 'tunix: exception vector=0x000000000000000d error=0x000000000000fffc'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-ud" INTERRUPT_FAULT_TEST=3
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-ud/images/tunix.img" \
	  --expect 'tunix: exception vector=0x0000000000000006 error=0x0000000000000000'
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fault-unhandled" INTERRUPT_FAULT_TEST=4
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fault-unhandled/images/tunix.img" \
	  --expect 'tunix: exception vector=0x00000000000000f1 error=0x0000000000000000'

$(BUILD_DIR)/tests/xstate_test: tests/xstate_test.cpp kernel/include/kernel/xstate.hpp
	@mkdir -p "$(@D)"
	$(HOST_CXX) -std=c++20 -O2 -g -Wall -Wextra -Werror -Ikernel/include \
	  -fsanitize=undefined -fno-sanitize-recover=all tests/xstate_test.cpp -o "$@"

.PHONY: test-xstate
test-xstate: disk
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --cpus 4 --cpu Skylake-Client
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(DISK_IMAGE)" --cpus 4 --cpu EPYC
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/plain-xsave" FORCE_XSAVE=1 FORCE_FXSAVE=0 FORCE_MSR_TLS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/plain-xsave/images/tunix.img" --cpus 4 --cpu Skylake-Client
	$(MAKE) disk BUILD_DIR="$(BUILD_DIR)/fxsave" FORCE_FXSAVE=1 FORCE_XSAVE=0 FORCE_MSR_TLS=1
	$(PYTHON) tools/smoke.py --qemu "$(QEMU)" --disk "$(BUILD_DIR)/fxsave/images/tunix.img" --cpus 4 --cpu EPYC
