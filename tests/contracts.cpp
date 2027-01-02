#include <catch2/catch_test_macros.hpp>

#include <synapse/errors.hpp>
#include <synapse/handlers.hpp>
#include <synapse/protocol.hpp>
#include <synapse/server_options.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace std::chrono_literals;

using tool_handler_signature = std::function<std::expected<synapse::tool_result, synapse::handler_error>(
    const nlohmann::json&, const synapse::request_context&)>;
using resource_handler_signature = std::function<std::expected<synapse::resource_result, synapse::handler_error>(
    const synapse::request_context&)>;
using resource_template_handler_signature = std::function<std::expected<synapse::resource_result, synapse::handler_error>(
    const std::string&, const std::map<std::string, std::string>&, const synapse::request_context&)>;
using prompt_handler_signature = std::function<std::expected<synapse::prompt_result, synapse::handler_error>(
    const std::map<std::string, std::string>&, const synapse::request_context&)>;
using completion_handler_signature = std::function<std::expected<synapse::completion_result, synapse::handler_error>(
    const synapse::completion_request&, const synapse::request_context&)>;
using allow_tool_signature = std::function<bool(std::string_view, const synapse::request_context&)>;
using filter_output_signature = std::function<std::expected<std::string, synapse::handler_error>(
    std::string_view, std::string_view, const synapse::request_context&)>;

// Existing M1 handler & option contracts.
static_assert(std::is_same_v<decltype(synapse::request_context::id), synapse::json_rpc_id>);
static_assert(std::is_same_v<decltype(synapse::request_context::stop), std::stop_token>);
static_assert(std::is_same_v<synapse::tool_handler, tool_handler_signature>);
static_assert(std::is_same_v<synapse::resource_handler, resource_handler_signature>);
static_assert(std::is_same_v<synapse::resource_template_handler, resource_template_handler_signature>);
static_assert(std::is_same_v<synapse::prompt_handler, prompt_handler_signature>);
static_assert(std::is_same_v<synapse::completion_handler, completion_handler_signature>);
static_assert(std::is_same_v<decltype(synapse::server_options::allow_tool), allow_tool_signature>);
static_assert(std::is_same_v<decltype(synapse::server_options::filter_output), filter_output_signature>);
static_assert(std::is_same_v<decltype(synapse::server_options::now),
                             std::function<std::chrono::steady_clock::time_point()>>);

// v0.5.0 server_options & request_context v2 members.
static_assert(std::is_same_v<decltype(synapse::server_options::instructions), std::optional<std::string>>);
static_assert(std::is_same_v<decltype(synapse::server_options::list_page_size), std::optional<std::size_t>>);
static_assert(std::is_same_v<decltype(synapse::server_options::max_binary_content_bytes), std::size_t>);
static_assert(std::is_same_v<decltype(synapse::server_options::max_icon_data_bytes), std::size_t>);
static_assert(std::is_same_v<synapse::progress_token,
                             std::variant<std::string, std::int64_t, std::uint64_t>>);
static_assert(std::is_same_v<decltype(synapse::request_context::progress),
                             std::optional<synapse::progress_token>>);
static_assert(std::is_same_v<decltype(synapse::request_context::deadline),
                             std::optional<std::chrono::steady_clock::time_point>>);
static_assert(std::is_same_v<decltype(synapse::request_context::sinks),
                             synapse::detail::request_sink_handle>);

// v0.6.0 server_options members.
static_assert(std::is_same_v<decltype(synapse::server_options::enable_tools_list_changed), bool>);
static_assert(std::is_same_v<decltype(synapse::server_options::enable_resources_list_changed), bool>);
static_assert(std::is_same_v<decltype(synapse::server_options::enable_prompts_list_changed), bool>);
static_assert(std::is_same_v<decltype(synapse::server_options::enable_resource_subscriptions), bool>);
static_assert(std::is_same_v<decltype(synapse::server_options::enable_logging), bool>);
static_assert(std::is_same_v<decltype(synapse::server_options::default_log_level), synapse::log_level>);
static_assert(std::is_same_v<decltype(synapse::server_options::max_resource_subscriptions), std::size_t>);

// v0.5.0 rich content & result types.
static_assert(std::is_same_v<synapse::prompt_role, synapse::role>);
static_assert(std::is_same_v<synapse::content_block,
                             std::variant<synapse::text_content,
                                          synapse::image_content,
                                          synapse::audio_content,
                                          synapse::resource_link,
                                          synapse::embedded_resource>>);
static_assert(std::is_same_v<decltype(synapse::tool_result::content), std::vector<synapse::content_block>>);
static_assert(std::is_same_v<decltype(synapse::tool_result::structured_content), std::optional<nlohmann::json>>);
static_assert(std::is_same_v<decltype(synapse::resource_result::contents), std::vector<synapse::resource_contents>>);
static_assert(std::is_same_v<decltype(synapse::prompt_message::role), synapse::prompt_role>);
static_assert(std::is_same_v<decltype(synapse::prompt_message::content), synapse::content_block>);
static_assert(std::is_same_v<decltype(synapse::prompt_result::messages), std::vector<synapse::prompt_message>>);
static_assert(std::is_same_v<decltype(synapse::prompt_result::description), std::optional<std::string>>);
static_assert(std::is_same_v<decltype(synapse::sdk_error::code), synapse::sdk_errc>);
static_assert(std::is_same_v<decltype(synapse::sdk_error::message), std::string>);
static_assert(std::is_same_v<decltype(synapse::handler_error::public_message), std::string>);

// Aggregate invariants for all v0.5.0 public structs (designated-initializer safe).
static_assert(std::is_aggregate_v<synapse::icon>);
static_assert(std::is_aggregate_v<synapse::content_annotations>);
static_assert(std::is_aggregate_v<synapse::tool_annotations>);
static_assert(std::is_aggregate_v<synapse::server_info>);
static_assert(std::is_aggregate_v<synapse::tool>);
static_assert(std::is_aggregate_v<synapse::resource>);
static_assert(std::is_aggregate_v<synapse::resource_template>);
static_assert(std::is_aggregate_v<synapse::prompt_argument>);
static_assert(std::is_aggregate_v<synapse::prompt>);
static_assert(std::is_aggregate_v<synapse::request_context>);
static_assert(std::is_aggregate_v<synapse::text_content>);
static_assert(std::is_aggregate_v<synapse::image_content>);
static_assert(std::is_aggregate_v<synapse::audio_content>);
static_assert(std::is_aggregate_v<synapse::resource_link>);
static_assert(std::is_aggregate_v<synapse::resource_contents>);
static_assert(std::is_aggregate_v<synapse::embedded_resource>);
static_assert(std::is_aggregate_v<synapse::tool_result>);
static_assert(std::is_aggregate_v<synapse::resource_result>);
static_assert(std::is_aggregate_v<synapse::prompt_message>);
static_assert(std::is_aggregate_v<synapse::prompt_result>);
static_assert(std::is_aggregate_v<synapse::completion_request>);
static_assert(std::is_aggregate_v<synapse::completion_result>);
static_assert(std::is_aggregate_v<synapse::server_options>);
static_assert(std::is_aggregate_v<synapse::stdio_options>);

// v0.7.0 aggregate & option invariants (ADR-008).
static_assert(std::is_aggregate_v<synapse::tool_rate_limit>);
static_assert(std::is_aggregate_v<synapse::tool_policy>);
static_assert(std::is_aggregate_v<synapse::execution_request>);
static_assert(std::is_aggregate_v<synapse::request_started_event>);
static_assert(std::is_aggregate_v<synapse::request_finished_event>);
static_assert(std::is_aggregate_v<synapse::notification_event>);
static_assert(std::is_aggregate_v<synapse::admission_rejected_event>);
static_assert(std::is_aggregate_v<synapse::registry_updated_event>);
static_assert(std::is_aggregate_v<synapse::session_closed_event>);
static_assert(std::is_same_v<decltype(synapse::server_options::executor), std::shared_ptr<synapse::executor>>);
static_assert(std::is_same_v<decltype(synapse::server_options::observer), std::shared_ptr<synapse::server_observer>>);
static_assert(std::is_same_v<decltype(synapse::server_options::default_tool_deadline),
                             std::optional<std::chrono::milliseconds>>);

} // namespace

TEST_CASE("M1.contract.defaults", "[M1][contract]") {
    const synapse::stdio_options stdio;
    REQUIRE(stdio.max_frame_bytes == 1'048'576);
    REQUIRE(stdio.max_json_depth == 64);
    REQUIRE(stdio.max_outbound_bytes == 4'194'304);
    REQUIRE(stdio.flush_budget == 250ms);

    const synapse::server_options server;
    REQUIRE(server.max_pending_requests == 16);
    REQUIRE(server.tool_burst == 16);
    REQUIRE(server.tool_requests_per_second == 16);
    REQUIRE_FALSE(server.allow_tool);
    REQUIRE_FALSE(server.filter_output);
    REQUIRE(static_cast<bool>(server.now));
    REQUIRE(server.instructions == std::nullopt);
    REQUIRE(server.list_page_size == std::nullopt);
    REQUIRE(server.max_binary_content_bytes == 524'288);
    REQUIRE(server.max_icon_data_bytes == 65'536);
    REQUIRE_FALSE(server.enable_tools_list_changed);
    REQUIRE_FALSE(server.enable_resources_list_changed);
    REQUIRE_FALSE(server.enable_prompts_list_changed);
    REQUIRE_FALSE(server.enable_resource_subscriptions);
    REQUIRE_FALSE(server.enable_logging);
    REQUIRE(server.default_log_level == synapse::log_level::info);
    REQUIRE(server.max_resource_subscriptions == 256);
    REQUIRE(server.executor == nullptr);
    REQUIRE(server.observer == nullptr);
    REQUIRE(server.default_tool_deadline == std::nullopt);

    const synapse::server_info info;
    REQUIRE(info.name == "synapse-mcp-server");
    REQUIRE(info.version == "0.7.0");

    const synapse::request_context ctx{.id = std::int64_t{1}, .stop = {}};
    REQUIRE_FALSE(ctx.stop_requested());
    REQUIRE_FALSE(ctx.has_progress_token());
    REQUIRE_FALSE(ctx.can_report_progress());
    REQUIRE_FALSE(ctx.can_log());
    REQUIRE_FALSE(ctx.report_progress(0.5, 1.0, "half"));
    REQUIRE_FALSE(ctx.log(synapse::log_level::info, "test", nlohmann::json{{"k", "v"}}));
}

TEST_CASE("M1.contract.error_domains", "[M1][contract]") {
    const synapse::sdk_error local{synapse::sdk_errc::io_error, "local diagnostic"};
    const synapse::handler_error application{"public failure"};
    const synapse::error wire{synapse::error_code::internal_error, "wire failure"};
    REQUIRE(local.message == "local diagnostic");
    REQUIRE(application.public_message == "public failure");
    REQUIRE(wire.code == -32603);
}
