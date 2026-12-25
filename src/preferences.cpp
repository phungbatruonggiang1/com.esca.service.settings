#include "preferences.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace esca::settings {

using nlohmann::json;
namespace fs = std::filesystem;

Preferences::Preferences(const std::string &schemaFile, std::string valuesFile) : valuesFile_(std::move(valuesFile))
{
    std::ifstream in(schemaFile);
    if (!in)
        throw std::runtime_error("cannot read the preference schema " + schemaFile);
    const json schema = json::parse(in);
    for (const auto &e : schema)
        schema_[e.at("key").get<std::string>()] = e;
    std::ifstream vin(valuesFile_);
    if (vin) {
        const json stored = json::parse(vin, nullptr, false);
        if (stored.is_object())
            for (const auto &[k, v] : stored.items())
                if (schema_.count(k)) // keys no longer in the schema are dropped
                    values_[k] = v;
    }
}

json Preferences::get(const std::string &key) const
{
    const auto s = schema_.find(key);
    if (s == schema_.end())
        throw std::out_of_range("no preference " + key);
    const auto v = values_.find(key);
    return v != values_.end() ? v->second : s->second.at("default");
}

bool Preferences::set(const std::string &key, const json &value)
{
    const auto s = schema_.find(key);
    if (s == schema_.end())
        throw std::invalid_argument("no preference " + key);
    const json &e = s->second;
    const std::string type = e.value("type", "string");
    const bool ok = (type == "string" && value.is_string()) || (type == "bool" && value.is_boolean()) ||
                    (type == "int" && value.is_number_integer()) || (type == "double" && value.is_number());
    if (!ok)
        throw std::invalid_argument(key + " must be a " + type);
    if (e.contains("enum")) {
        bool found = false;
        for (const auto &allowed : e["enum"])
            found = found || allowed == value;
        if (!found)
            throw std::invalid_argument(key + " must be one of " + e["enum"].dump());
    }
    if (value.is_number() && e.contains("min") && value.get<double>() < e["min"].get<double>())
        throw std::invalid_argument(key + " must be at least " + e["min"].dump());
    if (value.is_number() && e.contains("max") && value.get<double>() > e["max"].get<double>())
        throw std::invalid_argument(key + " must be at most " + e["max"].dump());
    if (get(key) == value)
        return false;
    if (value == e.at("default"))
        values_.erase(key);
    else
        values_[key] = value;
    save();
    return true;
}

bool Preferences::reset(const std::string &key)
{
    if (!schema_.count(key))
        throw std::invalid_argument("no preference " + key);
    if (!values_.erase(key))
        return false;
    save();
    return true;
}

json Preferences::list(const std::string &prefix) const
{
    json out = json::object();
    for (const auto &[k, e] : schema_)
        if (k.rfind(prefix, 0) == 0)
            out[k] = get(k);
    return out;
}

json Preferences::schema() const
{
    json out = json::array();
    for (const auto &[k, e] : schema_)
        out.push_back(e);
    return out;
}

void Preferences::save() const
{
    if (valuesFile_.empty())
        return;
    std::error_code ec;
    fs::create_directories(fs::path(valuesFile_).parent_path(), ec);
    json j = json::object();
    for (const auto &[k, v] : values_)
        j[k] = v;
    // Written by rename, so a power cut leaves the old or the new file, never half.
    const std::string tmp = valuesFile_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << j.dump(2) << '\n';
        out.flush();
        if (!out)
            throw std::runtime_error("cannot write " + tmp);
    }
    fs::rename(tmp, valuesFile_);
}

} // namespace esca::settings
