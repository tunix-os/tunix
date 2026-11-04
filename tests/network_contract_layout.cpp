// N0 wire records must compile with both native and host header sets.
#include "userspace/services/network/nic_contract.hpp"
#include "userspace/services/network/socket_contract.hpp"
static_assert(sizeof(network::nic::Submission) == sizeof(network::nic::Completion));
static_assert(sizeof(network::socket::Request) == sizeof(network::socket::Reply));
