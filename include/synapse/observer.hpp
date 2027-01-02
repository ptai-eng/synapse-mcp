#pragma once

#include <synapse/protocol.hpp>

#include <chrono>
#include <cstdint>
#include <string_view>

namespace synapse {

// Opaque declaration keeps observer.hpp free of a circular include with transport.hpp.
enum class close_reason;

struct request_started_event {
    std::string_view method;
    std::string_view tool_name;
    std::chrono::nanoseconds queue_wait{};
};

struct request_finished_event {
    std::string_view method;
    std::string_view tool_name;
    std::chrono::nanoseconds queue_wait{};
    std::chrono::nanoseconds duration{};
    int error_code = 0;
    bool is_tool_error = false;
    bool cancelled = false;
    bool timed_out = false;
};

struct notification_event {
    std::string_view method;
    bool delivered = false;
};

struct admission_rejected_event {
    std::string_view method;
    std::string_view tool_name;
    int error_code = 0;
    std::string_view reason;
};

struct registry_updated_event {
    std::uint64_t tools_generation = 0;
    std::uint64_t resources_generation = 0;
    std::uint64_t resource_templates_generation = 0;
    std::uint64_t prompts_generation = 0;
};

struct session_closed_event {
    close_reason reason{};
};

// All hooks execute outside internal SDK mutexes inside callback_scope.
// Escaping exceptions are contained; self-wait calls return invalid_state.
// Raw request arguments, secrets, and response payloads are never passed here.
class server_observer {
public:
    virtual ~server_observer() = default;
    virtual void on_request_started(const request_started_event&) noexcept {}
    virtual void on_request_finished(const request_finished_event&) noexcept {}
    virtual void on_notification(const notification_event&) noexcept {}
    virtual void on_admission_rejected(const admission_rejected_event&) noexcept {}
    virtual void on_registry_updated(const registry_updated_event&) noexcept {}
    virtual void on_session_closed(const session_closed_event&) noexcept {}
};

} // namespace synapse
