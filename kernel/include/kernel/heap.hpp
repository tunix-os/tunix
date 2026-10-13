#pragma once
#include <stddef.h>
namespace kernel::memory {
// IF clear, bootstrap CPU only. No exceptions or implicit global new/delete.
// Power-of-two alignment up to 4096; zero/overflow/OOM returns nullptr.
void* allocate(size_t bytes, size_t alignment = 16);
void* allocate_zeroed(size_t count, size_t bytes, size_t alignment = 16);
// Exact live pointers only; nullptr succeeds. Invalid/interior/double frees fail.
bool deallocate(void* pointer);
bool heap_self_test();
}
