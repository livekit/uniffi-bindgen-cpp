#pragma once

#include "async_test_support.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

#include "../../bindgen/src/bindings/cpp/runtime/async.hpp"

// Use the same future fragment as a generated binding header.
namespace uniffi {
#include "async.hpp"
}
