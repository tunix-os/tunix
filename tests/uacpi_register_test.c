// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise the pinned production register mapper, including atomic lookup.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../third_party/uacpi/source/registers.c"

struct uacpi_runtime_context g_uacpi_rt_ctx;
static unsigned maps, unmaps, locks;
static uacpi_bool reject;

uacpi_handle uacpi_kernel_create_spinlock(void) {
    return &locks;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) {
    assert(handle == &locks);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
    assert(handle == &locks);
    ++locks;
    return 0;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
    assert(handle == &locks && !flags && locks);
    --locks;
}

uacpi_status uacpi_map_gas_noalloc(const struct acpi_gas* gas, uacpi_mapped_gas* out) {
    (void)out;
    assert(!locks && gas->address);
    if (reject)
        return UACPI_STATUS_MAPPING_FAILED;
    ++maps;
    return UACPI_STATUS_OK;
}

void uacpi_unmap_gas_nofree(uacpi_mapped_gas* gas) {
    (void)gas;
    ++unmaps;
}

extern void test_event_split(void);

int main(void) {
    test_event_split();
    g_uacpi_rt_ctx.fadt.x_pm1a_cnt_blk.address = 0xfed01000;
    g_uacpi_rt_ctx.fadt.x_pm1a_cnt_blk.address_space_id = UACPI_ADDRESS_SPACE_SYSTEM_MEMORY;
    assert(uacpi_initialize_registers() == UACPI_STATUS_OK);
    assert(maps == 1); // Absent SMI command must not map port zero.
    for (unsigned i = 0; i <= UACPI_REGISTER_MAX; ++i) {
        assert(g_register_mappings[i].states[0] != REGISTER_MAPPING_STATE_NONE);
        assert(g_register_mappings[i].states[1] != REGISTER_MAPPING_STATE_NONE);
        ++locks; // Simulate an IRQ caller that cannot map/allocate.
        assert(ensure_register_mapped(&g_registers[i], &g_register_mappings[i]) == UACPI_STATUS_OK);
        --locks;
    }
    assert(maps == 1);
    uacpi_deinitialize_registers();
    assert(unmaps == maps);
    reject = UACPI_TRUE;
    assert(uacpi_initialize_registers() == UACPI_STATUS_MAPPING_FAILED);
    uacpi_deinitialize_registers();
    puts("uACPI eager register mapping and event GAS split passed");
}
