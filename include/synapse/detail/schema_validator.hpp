#pragma once

#include <synapse/detail/utf8.hpp>
#include <synapse/errors.hpp>
#include <synapse/protocol.hpp>
#include <nlohmann/json.hpp>
#include <jsoncons/json.hpp>
#include <jsoncons_ext/jsonschema/jsonschema.hpp>

#ifndef JSONCONS_HAS_STD_REGEX
#error "Synapse schema validation requires JSONCONS_HAS_STD_REGEX"
#endif

#include <cmath>
#include <cstddef>
#include <expected>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace synapse::detail {
using schema_catalog = ::synapse::schema_catalog;
enum class validation_failure_kind { instance_mismatch, invalid_instance, engine_failure };
struct validation_failure {
    validation_failure_kind kind;
    std::string instance_pointer;
    std::string schema_pointer;
};

namespace schema_backend {
using json = jsoncons::json;
using evaluator = jsoncons::jsonschema::json_schema<json>;
namespace engine = jsoncons::jsonschema;

// A query (including URN r/q components) belongs to resource identity.
// jsoncons::uri::base() removes both query and fragment.
inline jsoncons::uri resource_uri(const jsoncons::uri& uri) {
    return jsoncons::uri(jsoncons::uri_encoded_part,uri.scheme(),uri.encoded_userinfo(),
        uri.host(),uri.port(),uri.encoded_path(),uri.encoded_query(),"");
}
inline engine::evaluation_options options() {
    engine::evaluation_options result;
    result.default_version(engine::schema_version::draft202012())
          .require_format_validation(false).compatibility_mode(false);
    return result;
}
inline bool representable(const nlohmann::json& value) {
    std::vector<const nlohmann::json*> stack;
    stack.push_back(&value);
    while (!stack.empty()) {
        const nlohmann::json* cur = stack.back();
        stack.pop_back();
        if (cur->is_binary() || cur->is_discarded()) return false;
        if (cur->is_number_float() && !std::isfinite(cur->get<double>())) return false;
        if (cur->is_structured()) {
            for (const auto& child : *cur) stack.push_back(&child);
        }
    }
    return true;
}
class policy_error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
// Direct iterative nlohmann::json -> jsoncons::json converter (bypasses dump() -> parse()).
// Preserves exact integer/unsigned/double storage types (including -0.0 bits),
// preserves embedded NULs, rejects binary/discarded/non-finite/invalid-UTF-8,
// and caps nesting depth at 1024 to match jsoncons::json_options::max_nesting_depth
// with O(1) C++ call-stack usage (safe on Windows Debug 1 MB default stacks).
inline std::expected<json, validation_failure_kind> try_convert(
    const nlohmann::json& value, std::size_t max_depth = 1024) {
    auto convert_scalar = [](const nlohmann::json& v) -> std::expected<json, validation_failure_kind> {
        switch (v.type()) {
            case nlohmann::json::value_t::null:
                return json::null();
            case nlohmann::json::value_t::boolean:
                return json(v.get<bool>());
            case nlohmann::json::value_t::number_integer:
                return json(v.get<std::int64_t>());
            case nlohmann::json::value_t::number_unsigned:
                return json(v.get<std::uint64_t>());
            case nlohmann::json::value_t::number_float: {
                const double d = v.get<double>();
                if (!std::isfinite(d)) return std::unexpected(validation_failure_kind::invalid_instance);
                return json(d);
            }
            case nlohmann::json::value_t::string: {
                const auto& s = v.get_ref<const std::string&>();
                if (!valid_utf8(s)) return std::unexpected(validation_failure_kind::invalid_instance);
                return json(std::string_view(s.data(), s.size()));
            }
            case nlohmann::json::value_t::array:
            case nlohmann::json::value_t::object:
            case nlohmann::json::value_t::binary:
            case nlohmann::json::value_t::discarded:
                return std::unexpected(validation_failure_kind::invalid_instance);
        }
        return std::unexpected(validation_failure_kind::invalid_instance);
    };

    if (!value.is_array() && !value.is_object()) {
        return convert_scalar(value);
    }
    if (max_depth == 0) {
        return std::unexpected(validation_failure_kind::invalid_instance);
    }

    struct frame {
        bool is_object;
        std::size_t depth;
        nlohmann::json::const_iterator it;
        nlohmann::json::const_iterator end;
        json out;
        std::string_view pending_key;
    };

    auto attach = [](frame& parent, json&& child) {
        if (parent.is_object) {
            parent.out.try_emplace(parent.pending_key, std::move(child));
        } else {
            parent.out.push_back(std::move(child));
        }
    };

    std::vector<frame> stack;
    {
        const bool root_obj = value.is_object();
        json root_out = root_obj ? json(json::object()) : json(json::array());
        root_out.reserve(value.size());
        stack.push_back(frame{root_obj, 0, value.begin(), value.end(), std::move(root_out), {}});
    }

    while (!stack.empty()) {
        auto& top = stack.back();
        if (top.it == top.end) {
            json done = std::move(top.out);
            stack.pop_back();
            if (stack.empty()) return done;
            attach(stack.back(), std::move(done));
            continue;
        }
        const auto cur_it = top.it;
        ++top.it;
        const bool parent_obj = top.is_object;
        if (parent_obj) {
            const auto& k = cur_it.key();
            if (!valid_utf8(k)) return std::unexpected(validation_failure_kind::invalid_instance);
            top.pending_key = std::string_view(k.data(), k.size());
        }
        const auto& child = parent_obj ? cur_it.value() : *cur_it;
        if (child.is_array() || child.is_object()) {
            const std::size_t next_depth = top.depth + 1;
            if (next_depth >= max_depth) {
                return std::unexpected(validation_failure_kind::invalid_instance);
            }
            const bool child_obj = child.is_object();
            json child_out = child_obj ? json(json::object()) : json(json::array());
            child_out.reserve(child.size());
            const auto cbegin = child.begin();
            const auto cend = child.end();
            stack.push_back(frame{child_obj, next_depth, cbegin, cend, std::move(child_out), {}});
        } else {
            auto converted = convert_scalar(child);
            if (!converted) return std::unexpected(converted.error());
            attach(top, std::move(*converted));
        }
    }
    return std::unexpected(validation_failure_kind::invalid_instance);
}
inline json convert(const nlohmann::json& value) {
    auto result = try_convert(value);
    if (!result) throw policy_error("Invalid schema document");
    return std::move(*result);
}
inline const json& bundled_metaschema() {
    static const json value = engine::meta_resolver<json>(
        jsoncons::uri(engine::schema_version::draft202012()));
    return value;
}
inline const evaluator& metaschema_validator() {
    static const evaluator value = engine::make_json_schema(bundled_metaschema(),options());
    return value;
}
inline const std::map<std::string,json>& builtin_resources() {
    static const auto resources = [] {
        std::map<std::string,json> result;
        const auto& root = bundled_metaschema();
        result.emplace(root.at("$id").as<std::string>(),root);
        for (const auto& component : root.at("allOf").array_range())
            result.emplace(component.at("$id").as<std::string>(),component);
        return result;
    }();
    return resources;
}

// Registration-only state: compiled evaluators own their resources, and never
// retain a reference to the application's catalog or to this resolver.
class registration {
    struct resource { const nlohmann::json* value; std::string base; };
    const schema_catalog& catalog_;
    std::map<jsoncons::uri,resource> resources_;
    std::map<jsoncons::uri,const nlohmann::json*> anchors_;
    std::map<std::string,json> converted_;
    std::set<const nlohmann::json*> inspected_;
    std::set<std::string> checked_dialects_,active_dialects_;
    std::vector<jsoncons::uri> references_;

    static bool supported_vocabulary(std::string_view uri) {
        constexpr std::string_view prefix = "https://json-schema.org/draft/2020-12/vocab/";
        if (!uri.starts_with(prefix)) return false;
        const auto suffix = uri.substr(prefix.size());
        for (const std::string_view name : {"core","applicator","unevaluated","validation",
                                            "meta-data","format-annotation","content"})
            if (suffix == name) return true;
        return false;
    }
    void check_dialect(const std::string& identifier) {
        const jsoncons::uri uri(identifier);
        if (!uri.is_absolute() || !uri.fragment().empty())
            throw policy_error("Unsupported schema dialect");
        const auto key = resource_uri(uri).string();
        if (key == engine::schema_version::draft202012() || checked_dialects_.contains(key)) return;
        if (!active_dialects_.insert(key).second)
            throw policy_error("Cyclic schema dialect declaration");
        const auto& meta = load_resource(key);
        if (!meta.is_object() || !meta.contains("$schema"))
            throw policy_error("Unsupported schema dialect");
        check_dialect(meta.at("$schema").get<std::string>());
        active_dialects_.erase(key);
        checked_dialects_.insert(key);
    }
    void inspect(const nlohmann::json& schema,std::string base) {
        if (!schema.is_object() || !inspected_.insert(&schema).second) return;
        if (schema.contains("$id")) {
            base = resource_uri(jsoncons::uri(base).resolve(
                jsoncons::uri(schema.at("$id").get<std::string>()))).string();
            // Retrieval aliases share the canonical resource's anchor namespace.
            for (auto& entry : resources_)
                if (entry.second.value == &schema) entry.second.base = base;
            const auto [position,inserted] = resources_.emplace(jsoncons::uri(base),resource{&schema,base});
            if (!inserted && position->second.value != &schema)
                throw policy_error("Duplicate schema resource identifier");
        }
        if (schema.contains("$schema")) check_dialect(schema.at("$schema").get<std::string>());
        if (schema.contains("$vocabulary")) {
            for (const auto& [uri,required] : schema.at("$vocabulary").items())
                if (required.get<bool>() && !supported_vocabulary(uri))
                    throw policy_error("Unsupported required schema vocabulary");
        }
        for (const auto name : {"$anchor","$dynamicAnchor"})
            if (schema.contains(name))
                anchors_.emplace(jsoncons::uri(base+"#"+schema.at(name).get<std::string>()),&schema);
        for (const auto name : {"$ref","$dynamicRef"})
            if (schema.contains(name))
                references_.push_back(jsoncons::uri(base).resolve(jsoncons::uri(schema.at(name).get<std::string>())));
        // Literal const/enum/default/annotation objects are instance data.
        for (const auto name : {"$defs","definitions","properties","patternProperties","dependentSchemas"})
            if (schema.contains(name))
                for (const auto& child : schema.at(name)) inspect(child,base);
        for (const auto name : {"additionalProperties","unevaluatedProperties","propertyNames",
                "items","contains","unevaluatedItems","not","if","then","else","contentSchema"})
            if (schema.contains(name)) inspect(schema.at(name),base);
        for (const auto name : {"prefixItems","allOf","anyOf","oneOf"})
            if (schema.contains(name))
                for (const auto& child : schema.at(name)) inspect(child,base);
        if (schema.contains("dependencies"))
            for (const auto& child : schema.at("dependencies"))
                if (!child.is_array()) inspect(child,base);
    }
    void validate_schema(const nlohmann::json& schema) {
        if (!representable(schema) || !metaschema_validator().is_valid(convert(schema)))
            throw policy_error("Invalid schema document");
    }
    const nlohmann::json& load_resource(const std::string& key) {
        if (auto found = resources_.find(jsoncons::uri(key)); found != resources_.end()) return *found->second.value;
        const auto found = catalog_.find(key);
        if (found == catalog_.end()) throw policy_error("Unregistered offline schema resource");
        validate_schema(found->second);
        resources_.emplace(jsoncons::uri(key),resource{&found->second,key});
        converted_.emplace(key,convert(found->second));
        inspect(found->second,key);
        return found->second;
    }
    void inspect_reference(const jsoncons::uri& uri) {
        const auto key = resource_uri(uri).string();
        if (builtin_resources().contains(key)) return;
        const auto& document = load_resource(key);
        const auto fragment = uri.fragment();
        if (fragment.empty()) return;
        if (fragment.front() != '/') {
            if (!anchors_.contains(jsoncons::uri(resources_.at(jsoncons::uri(key)).base+"#"+fragment)))
                throw policy_error("Unregistered schema anchor");
            return;
        }
        // JSON Pointer references can turn unknown keyword values into schemas.
        const auto& target = document.at(nlohmann::json::json_pointer(fragment));
        if (!inspected_.contains(&target)) {
            validate_schema(target);
            inspect(target,resources_.at(jsoncons::uri(key)).base);
        }
    }
public:
    registration(const nlohmann::json& root,const schema_catalog& catalog) : catalog_(catalog) {
        validate_schema(root);
        const auto base = options().default_base_uri();
        resources_.emplace(jsoncons::uri(base),resource{&root,base});
        inspect(root,base);
        for (std::size_t index=0; index<references_.size(); ++index) {
            // Inspection may append references and reallocate the vector.
            const auto uri = references_[index];
            inspect_reference(uri);
        }
    }
    json resolve(const jsoncons::uri& uri) const {
        const auto key = resource_uri(uri).string();
        if (const auto found = builtin_resources().find(key); found != builtin_resources().end()) return found->second;
        if (const auto found = converted_.find(key); found != converted_.end()) return found->second;
        if (const auto found = resources_.find(jsoncons::uri(key)); found != resources_.end()) return convert(*found->second.value);
        return json::null();
    }
};
inline constexpr std::size_t max_diagnostic_pointer_bytes = 256;
inline std::string diagnostic_pointer(std::string pointer) {
    if (pointer.size() > max_diagnostic_pointer_bytes) return {};
    if (!pointer.empty() && pointer.front() != '/') return {};
    for (const unsigned char ch : pointer) if (ch < 0x20 || ch == 0x7f) return {};
    return pointer;
}
} // namespace schema_backend

class compiled_schema {
    std::unique_ptr<const schema_backend::evaluator> evaluator_;
    explicit compiled_schema(schema_backend::evaluator&& evaluator)
        : evaluator_(std::make_unique<const schema_backend::evaluator>(std::move(evaluator))) {}
    friend std::expected<compiled_schema,sdk_error>
    compile_schema(const nlohmann::json&,const schema_catalog&);
public:
    compiled_schema(compiled_schema&&) noexcept = default;
    compiled_schema& operator=(compiled_schema&&) noexcept = default;
    compiled_schema(const compiled_schema&) = delete;
    compiled_schema& operator=(const compiled_schema&) = delete;

    std::expected<void,validation_failure> validate(const nlohmann::json& instance) const {
        using kind = validation_failure_kind;
        if (!evaluator_) return std::unexpected(validation_failure{kind::engine_failure,{},{}});
        try {
            auto converted = schema_backend::try_convert(instance);
            if (!converted)
                return std::unexpected(validation_failure{converted.error(),{},{}});
            bool mismatch = false;
            validation_failure failure{kind::instance_mismatch,{},{}};
            evaluator_->validate(*converted,[&](const jsoncons::jsonschema::validation_message& message) {
                mismatch = true;
                failure.instance_pointer = schema_backend::diagnostic_pointer(message.instance_location().string());
                auto schema_pointer = message.schema_location().fragment();
                // The pinned type validator reports the parent schema location.
                if (message.keyword() == "type") schema_pointer += "/type";
                failure.schema_pointer = schema_backend::diagnostic_pointer(std::move(schema_pointer));
                return jsoncons::jsonschema::walk_state::abort;
            });
            if (mismatch) return std::unexpected(std::move(failure));
            return {};
        } catch (const std::exception&) {
            return std::unexpected(validation_failure{kind::engine_failure,{},{}});
        }
    }
};

inline std::expected<compiled_schema,sdk_error>
compile_schema(const nlohmann::json& schema,const schema_catalog& catalog) {
    try {
        schema_backend::registration registration(schema,catalog);
        auto resolver = [&](const jsoncons::uri& uri) -> schema_backend::json { return registration.resolve(uri); };
        return compiled_schema(jsoncons::jsonschema::make_json_schema(
            schema_backend::convert(schema),resolver,schema_backend::options()));
    } catch (const schema_backend::policy_error& error) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema,error.what()});
    } catch (const std::exception&) {
        return std::unexpected(sdk_error{sdk_errc::invalid_schema,"Schema registration failed"});
    }
}
} // namespace synapse::detail
