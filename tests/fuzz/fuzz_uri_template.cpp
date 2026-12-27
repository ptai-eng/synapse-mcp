#include <synapse/detail/uri.hpp>
#include <synapse/detail/uri_template.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>

namespace {

inline void fuzz_check(bool condition) noexcept {
    if (!condition) {
        std::abort();
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view input(reinterpret_cast<const char*>(data), size);
    const std::size_t nul = input.find('\0');
    std::string_view tmpl;
    std::string_view uri;
    if (nul != std::string_view::npos) {
        tmpl = input.substr(0, nul);
        uri = input.substr(nul + 1);
    } else {
        const std::size_t mid = size / 2;
        tmpl = input.substr(0, mid);
        uri = input.substr(mid);
    }

    const auto compiled1 = synapse::detail::compile_uri_template(tmpl);
    const auto compiled2 = synapse::detail::compile_uri_template(tmpl);
    fuzz_check(compiled1.has_value() == compiled2.has_value());

    if (!compiled1.has_value()) {
        fuzz_check(compiled1.error().code == synapse::sdk_errc::invalid_schema);
        fuzz_check(compiled2.error().code == synapse::sdk_errc::invalid_schema);
        return 0;
    }

    const auto& compiled = *compiled1;
    fuzz_check(compiled.raw() == tmpl);
    fuzz_check(compiled2->raw() == tmpl);
    fuzz_check(compiled.variable_names() == compiled2->variable_names());
    fuzz_check(compiled.variable_names().size() <= synapse::detail::max_uri_template_variables);

    std::set<std::string_view> unique_vars;
    for (const auto& name : compiled.variable_names()) {
        fuzz_check(!name.empty());
        fuzz_check(unique_vars.insert(name).second);
        fuzz_check(compiled.has_variable(name));
    }
    // Syntactically impossible RFC 6570 variable names must never match.
    fuzz_check(!compiled.has_variable(""));
    fuzz_check(!compiled.has_variable("not/a{valid}var"));
    if (!unique_vars.contains("__synapse_nonexistent_var__")) {
        fuzz_check(!compiled.has_variable("__synapse_nonexistent_var__"));
    }

    const auto match1 = compiled.match(uri);
    const auto match2 = compiled.match(uri);
    fuzz_check(match1.has_value() == match2.has_value());

    if (match1.has_value()) {
        fuzz_check(*match1 == *match2);
        fuzz_check(uri.size() <= synapse::detail::max_uri_template_match_bytes);
        fuzz_check(synapse::detail::valid_resource_uri(uri));
        for (const auto& entry : *match1) {
            fuzz_check(compiled.has_variable(entry.first));
        }
    }

    return 0;
}
