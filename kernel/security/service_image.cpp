#include <kernel/service_image.hpp>
#include <kernel/console.hpp>
#include <kernel/service_policy.hpp>

extern "C" {
extern const uint8_t tunix_storage_start[], tunix_storage_end[];
extern const uint8_t tunix_gpu_start[], tunix_gpu_end[];
extern const uint8_t tunix_service_storage_record_start[], tunix_service_storage_record_end[];
extern const uint8_t tunix_service_gpu_record_start[], tunix_service_gpu_record_end[];
extern const uint8_t tunix_user_start[], tunix_user_end[];
extern const uint8_t tunix_service_user_record_start[], tunix_service_user_record_end[];
extern const uint8_t tunix_network_start[], tunix_network_end[];
extern const uint8_t tunix_service_network_record_start[], tunix_service_network_record_end[];
extern const uint8_t tunix_stream_start[], tunix_stream_end[];
extern const uint8_t tunix_service_stream_record_start[], tunix_service_stream_record_end[];
extern const uint8_t tunix_compat_start[], tunix_compat_end[];
extern const uint8_t tunix_service_compat_record_start[], tunix_service_compat_record_end[];
extern const uint8_t tunix_input_start[], tunix_input_end[];
extern const uint8_t tunix_service_input_record_start[], tunix_service_input_record_end[];
extern const uint8_t tunix_terminal_start[], tunix_terminal_end[];
extern const uint8_t tunix_service_terminal_record_start[], tunix_service_terminal_record_end[];
extern const uint8_t tunix_init_start[], tunix_init_end[];
extern const uint8_t tunix_nic_driver_start[], tunix_nic_driver_end[];
extern const uint8_t tunix_service_nic_record_start[], tunix_service_nic_record_end[];
extern const uint8_t tunix_edu_driver_start[], tunix_edu_driver_end[];
extern const uint8_t tunix_service_trust_start[], tunix_service_trust_end[];
extern const uint8_t tunix_service_init_record_start[], tunix_service_init_record_end[];
extern const uint8_t tunix_service_edu_record_start[], tunix_service_edu_record_end[];
}

namespace kernel::service_image {
namespace {
struct Entry {
    const uint8_t *image, *end, *record, *record_end;
    Role role;
};

const Entry entries[] = {
    {tunix_gpu_start, tunix_gpu_end, tunix_service_gpu_record_start,
     tunix_service_gpu_record_end, Role::gpu_driver},
    {tunix_storage_start, tunix_storage_end, tunix_service_storage_record_start,
     tunix_service_storage_record_end, Role::storage},
    {tunix_user_start, tunix_user_end, tunix_service_user_record_start,
     tunix_service_user_record_end, Role::users},
    {tunix_network_start, tunix_network_end, tunix_service_network_record_start,
     tunix_service_network_record_end, Role::network},
    {tunix_stream_start, tunix_stream_end, tunix_service_stream_record_start,
     tunix_service_stream_record_end, Role::stream},
    {tunix_compat_start, tunix_compat_end, tunix_service_compat_record_start,
     tunix_service_compat_record_end, Role::compatibility},
    {tunix_input_start, tunix_input_end, tunix_service_input_record_start,
     tunix_service_input_record_end, Role::input},
    {tunix_terminal_start, tunix_terminal_end, tunix_service_terminal_record_start,
     tunix_service_terminal_record_end, Role::terminal},
    {tunix_init_start, tunix_init_end, tunix_service_init_record_start,
     tunix_service_init_record_end, Role::init},
    {tunix_edu_driver_start, tunix_edu_driver_end, tunix_service_edu_record_start,
     tunix_service_edu_record_end, Role::edu_driver},
    {tunix_nic_driver_start, tunix_nic_driver_end, tunix_service_nic_record_start,
     tunix_service_nic_record_end, Role::nic_driver},
};
bool ready = false;
}

bool initialize() {
    if (__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        return true;
    }
    // Single boot owner. Every pointer refers to permanent supervisor read-only
    // backing; later lookups never trust a pathname or mutable verification cache.
    if (!service_policy::validate_compiled()) {
        console::write("service-policy: rejected compiled profiles\n");
        return false;
    }
    for (const auto& entry : entries) {
        if (!service_policy::lookup(entry.role)) {
            console::write("service-policy: missing authenticated image role\n");
            return false;
        }
        const auto error = verify(entry.image, entry.end - entry.image, entry.record,
                                  entry.record_end - entry.record, tunix_service_trust_start,
                                  tunix_service_trust_end - tunix_service_trust_start, entry.role);
        if (error != Error::none) {
            console::printf("service-image: rejected role=%u reason=%u\n", uint64_t(entry.role),
                            uint64_t(error));
            return false;
        }
    }
    console::write("service-policy: compiled ceilings validated\n");
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    console::write("service-image: Ed25519/SHA-512 verified init and edu-drv; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified nic-drv; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified terminal-srv; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified input-srv; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified compatibility and stream services; identity only\n");
    console::write("service-image: Ed25519/SHA-512 verified network-srv; identity only\n");
    return true;
}

bool identify(const uint8_t* image, size_t bytes, Role& role) {
    role = Role::none;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        return false;
    }
    for (const auto& entry : entries) {
        if (image == entry.image) {
            if (bytes != size_t(entry.end - entry.image)) {
                return false;
            }
            role = entry.role;
            return true;
        }
    }
    return true; // Unsigned application, not an authenticated service image.
}

bool backing(Role role, const uint8_t*& image, size_t& bytes) {
    image = nullptr;
    bytes = 0;
    if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
        return false;
    }
    for (const auto& entry : entries) {
        if (entry.role == role) {
            image = entry.image;
            bytes = entry.end - entry.image;
            return true;
        }
    }
    return false;
}
}
