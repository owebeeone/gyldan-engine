// Validate the closed, canonical runtime-manifest schema before using its digest.
#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <gyldan/core/migration_encoding.h>
#include <gyldan/json/json.h>

namespace gyldan::engine::migration {
inline constexpr auto manifest_modules_limit = json::ElementCount::elements(256);

inline bool manifest_digest_text(std::string_view text) {
    constexpr auto hex_digest_size = core::MigrationDigest{}.size() * 2;
    return text.size() == hex_digest_size && std::ranges::all_of(text, [](char byte) {
               return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
           });
}

inline std::string manifest_modules(json::Array modules) {
    if (modules.size() > manifest_modules_limit) {
        throw core::ValueError(core::ValueFault::value_too_large);
    }
    std::string_view previous;
    std::string result = "[";
    for (const auto item : modules) {
        const auto pair = item.as_array();
        if (pair.size() != json::ElementCount::elements(2)) {
            throw core::ValueError(core::ValueFault::invalid_migration);
        }
        auto entry = pair.begin();
        const auto name = (*entry).as_string();
        const auto digest = (*++entry).as_string();
        if (name <= previous || !manifest_digest_text(digest)) {
            throw core::ValueError(core::ValueFault::invalid_migration);
        }
        if (!previous.empty()) {
            result += ',';
        }
        result += '[' + core::migration_encoding::quoted(name) + ',' +
                  core::migration_encoding::quoted(digest) + ']';
        previous = name;
    }
    result += ']';
    return result;
}

struct ManifestRuntimeIdentity {
    std::string runner;
    std::string implementation;
    std::string python_version;
    std::string cache_tag;

    friend bool operator==(const ManifestRuntimeIdentity &,
                           const ManifestRuntimeIdentity &) = default;
};

struct ValidatedManifest {
    ManifestRuntimeIdentity runtime;
    core::MigrationDigest digest;
};

inline ValidatedManifest validate_manifest(std::string_view text) {
    using core::ValueError;
    using core::ValueFault;
    using core::migration_encoding::quoted;
    using namespace std::string_view_literals;
    constexpr std::array names{"cache_tag"sv, "environment_digest"sv, "implementation"sv,
                               "modules"sv,   "python_version"sv,     "runner"sv};
    constexpr auto manifest_depth = json::NestingDepth::levels(3);
    try {
        const auto document = json::Document::parse(text, {.max_depth = manifest_depth});
        const auto object = document.root().as_object();
        if (object.size() != json::MemberCount::members(names.size())) {
            throw ValueError(ValueFault::invalid_migration);
        }
        std::string canonical = "{";
        for (const auto field : names) {
            const auto value = object.find(field);
            if (!value) {
                throw ValueError(ValueFault::invalid_migration);
            }
            if (canonical.size() > 1) {
                canonical += ',';
            }
            canonical += quoted(field) + ':';
            if (field == "modules") {
                canonical += manifest_modules(value->as_array());
                continue;
            }
            const auto content = value->as_string();
            if (content.empty() ||
                (field == "environment_digest" && !manifest_digest_text(content)) ||
                (field == "runner" && content != "gyldan.python_migration.v1")) {
                throw ValueError(ValueFault::invalid_migration);
            }
            canonical += quoted(content);
        }
        canonical += '}';
        if (canonical != text) {
            throw ValueError(ValueFault::invalid_migration);
        }
        const auto read = [&](std::string_view field) {
            return std::string(object.find(field)->as_string());
        };
        return {{read("runner"), read("implementation"), read("python_version"), read("cache_tag")},
                core::migration_encoding::digest(text)};
    } catch (const json::KindMismatch &) {
        throw ValueError(ValueFault::invalid_migration);
    } catch (const json::ParseError &) {
        throw ValueError(ValueFault::invalid_migration);
    }
}
} // namespace gyldan::engine::migration
