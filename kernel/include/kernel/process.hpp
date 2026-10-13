#pragma once
#include <stdint.h>
#include <stddef.h>
namespace kernel::thread { struct Thread; }
namespace kernel::process {
struct Process;
struct Id { uint64_t value; };
// An address-space identity, deliberately distinct from a process identity.
// All current processes use the shared kernel space; isolation comes in stage 6.
struct AddressSpace { enum class Kind { kernel }; Kind kind; };
Process& kernel_process();
Process* create_kernel(const char* name); // Any CPU, process/boot context.
Id id(const Process& process);
const char* name(const Process& process); // Valid while holding a reference.
const AddressSpace& address_space(const Process& process);
size_t thread_count(Process& process);
// Creation returns an owning reference. Retain/release manage additional
// references; destroy consumes the sole owning reference, only with no threads.
// A reference must already be owned when retaining, never revive a raw pointer.
void retain(Process& process);
void release(Process& process);
bool destroy(Process& process); // False while referenced or nonempty.
}
