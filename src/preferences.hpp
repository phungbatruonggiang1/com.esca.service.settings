// Settings more than one process reads (SDD-13): theme, language, volume,
// assistant and Android options. Each key has a type, a default and
// optionally allowed values or a range, from a schema file; only values that
// differ from the default are stored.
//
// schema: [{"key": "ui.theme", "type": "string", "default": "dark", "enum": ["dark", "light"]},
//          {"key": "audio.volume", "type": "int", "default": 70, "min": 0, "max": 100}, ...]

#pragma once

#include <map>
#include <string>

#include <nlohmann/json.hpp>

namespace esca::settings {

class Preferences {
public:
    /// Throws std::runtime_error when the schema cannot be read.
    Preferences(const std::string &schemaFile, std::string valuesFile);

    /// The value, or the default. Throws std::out_of_range for an unknown key.
    nlohmann::json get(const std::string &key) const;

    /// Validates and stores; throws std::invalid_argument with the reason.
    /// Returns false when the value did not change.
    bool set(const std::string &key, const nlohmann::json &value);

    /// Back to the default; returns false if it already was.
    bool reset(const std::string &key);

    /// Every key starting with `prefix`, with its current value.
    nlohmann::json list(const std::string &prefix) const;

    /// The schema entries, for the Settings app.
    nlohmann::json schema() const;

private:
    void save() const;

    std::map<std::string, nlohmann::json> schema_;
    std::map<std::string, nlohmann::json> values_;
    std::string valuesFile_;
};

} // namespace esca::settings
