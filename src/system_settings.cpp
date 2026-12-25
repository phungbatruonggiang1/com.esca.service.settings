#include "system_settings.hpp"

#include <chrono>
#include <stdexcept>

namespace esca::settings {

using nlohmann::json;

namespace {

constexpr const char *kTimedate = "org.freedesktop.timedate1";
constexpr const char *kHostname = "org.freedesktop.hostname1";
constexpr const char *kMM = "org.freedesktop.ModemManager1";
constexpr const char *kModemIface = "org.freedesktop.ModemManager1.Modem";

template <typename T> T prop(sdbus::IProxy &p, const char *iface, const char *name, T fallback)
{
    try {
        return p.getProperty(name).onInterface(iface).get<T>();
    } catch (const sdbus::Error &) {
        return fallback;
    }
}

} // namespace

SystemSettings::SystemSettings(sdbus::IConnection &connection)
    : timedate_(sdbus::createProxy(connection, sdbus::ServiceName { kTimedate }, sdbus::ObjectPath { "/org/freedesktop/timedate1" })),
      hostname_(sdbus::createProxy(connection, sdbus::ServiceName { kHostname }, sdbus::ObjectPath { "/org/freedesktop/hostname1" }))
{
}

json SystemSettings::state()
{
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return { { "hostname", prop<std::string>(*hostname_, kHostname, "StaticHostname", "") },
             { "timezone", prop<std::string>(*timedate_, kTimedate, "Timezone", "") },
             { "ntp", prop<bool>(*timedate_, kTimedate, "NTP", false) },
             { "synced", prop<bool>(*timedate_, kTimedate, "NTPSynchronized", false) },
             { "time", now } };
}

void SystemSettings::setTimezone(const std::string &zone)
{
    if (zone.empty() || zone.find("..") != std::string::npos)
        throw std::invalid_argument("not a time zone: " + zone);
    timedate_->callMethod("SetTimezone").onInterface(kTimedate).withArguments(zone, false);
}

void SystemSettings::setNtp(bool on) { timedate_->callMethod("SetNTP").onInterface(kTimedate).withArguments(on, false); }

void SystemSettings::setHostname(const std::string &name)
{
    if (name.empty() || name.size() > 63)
        throw std::invalid_argument("a host name has 1 to 63 characters");
    for (char c : name)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-'))
            throw std::invalid_argument("a host name has letters, digits and '-' only");
    hostname_->callMethod("SetStaticHostname").onInterface(kHostname).withArguments(name, false);
}

std::string modemStateName(int s)
{
    switch (s) {
    case -1: return "failed";
    case 0: return "unknown";
    case 1: return "initializing";
    case 2: return "locked";
    case 3: return "disabled";
    case 4: return "disabling";
    case 5: return "enabling";
    case 6: return "enabled";
    case 7: return "searching";
    case 8: return "registered";
    case 9: return "disconnecting";
    case 10: return "connecting";
    case 11: return "connected";
    }
    return "unknown";
}

Modem::Modem(sdbus::IConnection &connection)
    : connection_(connection),
      manager_(sdbus::createProxy(connection, sdbus::ServiceName { kMM }, sdbus::ObjectPath { "/org/freedesktop/ModemManager1" }))
{
}

std::string Modem::modemPath()
{
    std::map<sdbus::ObjectPath, std::map<std::string, std::map<std::string, sdbus::Variant>>> objects;
    try {
        manager_->callMethod("GetManagedObjects").onInterface("org.freedesktop.DBus.ObjectManager").storeResultsTo(objects);
    } catch (const sdbus::Error &) {
        return {};
    }
    for (const auto &[path, ifaces] : objects)
        if (ifaces.count(kModemIface))
            return path;
    return {};
}

json Modem::state()
{
    const std::string path = modemPath();
    if (path.empty())
        return { { "present", false }, { "state", "absent" } };
    auto modem = sdbus::createProxy(connection_, sdbus::ServiceName { kMM }, sdbus::ObjectPath { path });
    const int st = prop<int32_t>(*modem, kModemIface, "State", 0);
    const auto quality = prop<sdbus::Struct<uint32_t, bool>>(*modem, kModemIface, "SignalQuality", { 0u, false });
    return { { "present", true },
             { "state", modemStateName(st) },
             { "operator", prop<std::string>(*modem, "org.freedesktop.ModemManager1.Modem.Modem3gpp", "OperatorName", "") },
             { "signal", std::get<0>(quality) },
             { "path", path } };
}

void Modem::connect(const std::string &apn, const std::string &user, const std::string &password)
{
    const std::string path = modemPath();
    if (path.empty())
        throw std::runtime_error("no LTE modem");
    if (apn.empty())
        throw std::invalid_argument("the APN is required");
    auto modem = sdbus::createProxy(connection_, sdbus::ServiceName { kMM }, sdbus::ObjectPath { path });
    modem->callMethod("Enable").onInterface(kModemIface).withArguments(true);
    std::map<std::string, sdbus::Variant> props { { "apn", sdbus::Variant(apn) } };
    if (!user.empty())
        props["user"] = sdbus::Variant(user);
    if (!password.empty())
        props["password"] = sdbus::Variant(password);
    sdbus::ObjectPath bearer;
    modem->callMethod("Connect").onInterface("org.freedesktop.ModemManager1.Modem.Simple")
        .withTimeout(std::chrono::seconds(60)).withArguments(props).storeResultsTo(bearer);
}

void Modem::disconnect()
{
    const std::string path = modemPath();
    if (path.empty())
        return;
    auto modem = sdbus::createProxy(connection_, sdbus::ServiceName { kMM }, sdbus::ObjectPath { path });
    modem->callMethod("Disconnect").onInterface("org.freedesktop.ModemManager1.Modem.Simple")
        .withArguments(sdbus::ObjectPath { "/" });
}

} // namespace esca::settings
