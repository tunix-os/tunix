#pragma once
#include <typeinfo>

namespace gnu_probe {
struct Tag {};
inline int shared_counter;
struct Identity {
    int* counter;
    const std::type_info* type;
};
}
