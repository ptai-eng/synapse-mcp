#include <catch2/catch_test_macros.hpp>

#include <synapse/detail/schema_validator.hpp>
#include <nlohmann/json.hpp>

#include <bit>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>

namespace {

using jc_json = jsoncons::json;

bool exact_jsoncons_equal(const jc_json& a, const jc_json& b) {
    if (a.type() != b.type()) return false;
    if (a.is_null()) return true;
    if (a.is_bool()) return a.as<bool>() == b.as<bool>();
    if (a.is_int64()) return a.as<std::int64_t>() == b.as<std::int64_t>();
    if (a.is_uint64()) return a.as<std::uint64_t>() == b.as<std::uint64_t>();
    if (a.is_double()) {
        return std::bit_cast<std::uint64_t>(a.as<double>()) ==
               std::bit_cast<std::uint64_t>(b.as<double>());
    }
    if (a.is_string()) {
        return a.as_string_view() == b.as_string_view();
    }
    if (a.is_array()) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (!exact_jsoncons_equal(a[i], b[i])) return false;
        }
        return true;
    }
    if (a.is_object()) {
        if (a.size() != b.size()) return false;
        auto ia = a.object_range().begin();
        auto ib = b.object_range().begin();
        for (; ia != a.object_range().end(); ++ia, ++ib) {
            if (ia->key() != ib->key()) return false;
            if (!exact_jsoncons_equal(ia->value(), ib->value())) return false;
        }
        return true;
    }
    return false;
}

std::expected<jc_json, synapse::detail::validation_failure_kind> legacy_convert(const nlohmann::json& v) {
    if (!synapse::detail::schema_backend::representable(v)) {
        return std::unexpected(synapse::detail::validation_failure_kind::invalid_instance);
    }
    try {
        return jc_json::parse(v.dump());
    } catch (...) {
        return std::unexpected(synapse::detail::validation_failure_kind::invalid_instance);
    }
}

nlohmann::json random_json(std::mt19937_64& rng, int depth) {
    std::uniform_int_distribution<int> kind_dist(0, depth >= 4 ? 5 : 7);
    switch (kind_dist(rng)) {
        case 0: return nullptr;
        case 1: return (rng() & 1ULL) != 0;
        case 2: {
            std::uniform_int_distribution<std::int64_t> d(-1000, -1);
            return d(rng);
        }
        case 3: {
            std::uniform_int_distribution<std::uint64_t> d(0, 1000);
            return d(rng);
        }
        case 4: {
            const int choice = static_cast<int>(rng() % 5);
            if (choice == 0) return -0.0;
            if (choice == 1) return 0.0;
            if (choice == 2) return 1.0;
            if (choice == 3) return -123.456;
            return 3.141592653589793;
        }
        case 5: {
            const int choice = static_cast<int>(rng() % 5);
            if (choice == 0) return std::string("a\0b", 3);
            if (choice == 1) return std::string("\t\n\r\"\\");
            if (choice == 2) return std::string("\xF0\x9F\x98\x80");
            if (choice == 3) return std::string("");
            return "val_" + std::to_string(rng() % 100);
        }
        case 6: {
            nlohmann::json arr = nlohmann::json::array();
            const std::size_t n = rng() % 5;
            for (std::size_t i = 0; i < n; ++i) arr.push_back(random_json(rng, depth + 1));
            return arr;
        }
        default: {
            nlohmann::json obj = nlohmann::json::object();
            const std::size_t n = rng() % 5;
            for (std::size_t i = 0; i < n; ++i) {
                std::string k = (i == 0 && (rng() % 4 == 0))
                    ? std::string("k\0z", 3)
                    : ("k" + std::to_string(i));
                obj[k] = random_json(rng, depth + 1);
            }
            return obj;
        }
    }
}

} // namespace

TEST_CASE("v070.oracle.json_convert.types_negzero_nul_and_rejections", "[v070][oracle][json_convert]") {
    const nlohmann::json sample = {
        {"null", nullptr},
        {"bool_t", true},
        {"bool_f", false},
        {"neg_min", std::numeric_limits<std::int64_t>::min()},
        {"int_one", std::int64_t{1}},
        {"uint_one", std::uint64_t{1}},
        {"uint_max", std::numeric_limits<std::uint64_t>::max()},
        {"dbl_one", 1.0},
        {"pos_zero", 0.0},
        {"neg_zero", -0.0},
        {"nul_str", std::string("left\0right", 10)},
        {std::string("nul\0key", 7), "ok"},
    };

    auto fast = synapse::detail::schema_backend::try_convert(sample);
    auto oracle = legacy_convert(sample);
    REQUIRE(fast.has_value());
    REQUIRE(oracle.has_value());

    // Exact signed vs unsigned vs double checks on 1 vs 1.0 and -0.0 vs +0.0.
    CHECK(fast->at("int_one").is_int64());
    CHECK(fast->at("uint_one").is_uint64());
    CHECK(fast->at("dbl_one").is_double());
    CHECK(fast->at("int_one").type() != fast->at("dbl_one").type());
    CHECK(fast->at("int_one").type() != fast->at("uint_one").type());
    CHECK(std::bit_cast<std::uint64_t>(fast->at("neg_zero").as<double>()) !=
          std::bit_cast<std::uint64_t>(fast->at("pos_zero").as<double>()));
    CHECK(std::bit_cast<std::uint64_t>(fast->at("neg_zero").as<double>()) ==
          std::bit_cast<std::uint64_t>(-0.0));
    CHECK(fast->at("nul_str").as_string_view() == std::string_view("left\0right", 10));
    CHECK(fast->at(std::string_view("nul\0key", 7)).as_string_view() == "ok");

    // Non-finite floats, binary, discarded, invalid UTF-8 string & key all fail cleanly.
    CHECK_FALSE(synapse::detail::schema_backend::try_convert(
        nlohmann::json(std::numeric_limits<double>::quiet_NaN())).has_value());
    CHECK_FALSE(synapse::detail::schema_backend::try_convert(
        nlohmann::json(std::numeric_limits<double>::infinity())).has_value());
    CHECK_FALSE(synapse::detail::schema_backend::try_convert(
        nlohmann::json::binary({1, 2, 3})).has_value());
    CHECK_FALSE(synapse::detail::schema_backend::try_convert(
        nlohmann::json(nlohmann::json::value_t::discarded)).has_value());
    CHECK_FALSE(synapse::detail::schema_backend::try_convert(
        nlohmann::json(std::string("\xED\xA0\x80"))).has_value());
    nlohmann::json bad_key = nlohmann::json::object();
    bad_key[std::string("\xFF\xFE")] = 1;
    CHECK_FALSE(synapse::detail::schema_backend::try_convert(bad_key).has_value());
}

TEST_CASE("v070.oracle.json_convert.depth_1024_pass_vs_1025_fail", "[v070][oracle][json_convert]") {
    auto make_nested = [](std::size_t depth) {
        nlohmann::json v = 42;
        for (std::size_t i = 0; i < depth; ++i) {
            nlohmann::json arr = nlohmann::json::array();
            arr.push_back(std::move(v));
            v = std::move(arr);
        }
        return v;
    };

    const auto d1024 = make_nested(1024);
    const auto d1025 = make_nested(1025);
    CHECK(synapse::detail::schema_backend::try_convert(d1024).has_value());
    CHECK_FALSE(synapse::detail::schema_backend::try_convert(d1025).has_value());
}

TEST_CASE("v070.oracle.json_convert.ten_thousand_random_trees_and_verdicts", "[v070][oracle][json_convert]") {
    const nlohmann::json schema = {
        {"type", "object"},
        {"properties", {
            {"k0", {{"type", "number"}}},
            {"k1", {{"type", "string"}}}
        }}
    };
    auto compiled = synapse::detail::compile_schema(schema, {});
    REQUIRE(compiled.has_value());

    std::mt19937_64 rng(0xBADC'0FFE'0700ULL);
    for (int i = 0; i < 10'000; ++i) {
        const auto doc = random_json(rng, 0);
        const auto fast = synapse::detail::schema_backend::try_convert(doc);
        const auto oracle = legacy_convert(doc);
        REQUIRE(fast.has_value() == oracle.has_value());
        if (fast.has_value()) {
            // Note: nlohmann::json(uint64_t 0..1000) parses back as uint64 in jsoncons.
            if (fast->type() == oracle->type() && fast->is_object()) {
                CHECK(exact_jsoncons_equal(*fast, *oracle));
            } else {
                // Compare values directly while guaranteeing -0.0 bit-identity.
                CHECK(exact_jsoncons_equal(*fast, *oracle));
            }
            const auto fast_ok = compiled->validate(doc).has_value();
            const auto oracle_res = [&] {
                try {
                    auto eval = synapse::detail::schema_backend::engine::make_json_schema(
                        *legacy_convert(schema), synapse::detail::schema_backend::options());
                    return !eval.is_valid(*oracle) ? false : true;
                } catch (...) {
                    return false;
                }
            }();
            CHECK(fast_ok == oracle_res);
        }
    }
}
