#include "../../../bindgen/src/bindings/cpp/runtime/async.hpp"

namespace executor_tests {

uniffi::runtime::AsyncExecutor &executor_from_peer() {
    return uniffi::runtime::async_executor();
}

} // namespace executor_tests
