// Time zone, NTP and host name through systemd's timedated and hostnamed;
// LTE through ModemManager (SDD-13). Both return JSON snapshots like the
// other pages; a daemon that is not running reads as absent, not as an error.

#pragma once

#include <memory>
#include <string>

#include <nlohmann/json.hpp>
#include <sdbus-c++/sdbus-c++.h>

namespace esca::settings {

class SystemSettings {
public:
    explicit SystemSettings(sdbus::IConnection &connection);

    /// {"hostname", "timezone", "ntp", "synced", "time"}
    nlohmann::json state();
    void setTimezone(const std::string &zone);
    void setNtp(bool on);
    void setHostname(const std::string &name);

private:
    std::unique_ptr<sdbus::IProxy> timedate_, hostname_;
};

class Modem {
public:
    explicit Modem(sdbus::IConnection &connection);

    /// {"present", "state", "operator", "signal", "path"}; present false
    /// when ModemManager is not running or sees no modem.
    nlohmann::json state();
    void connect(const std::string &apn, const std::string &user, const std::string &password);
    void disconnect();

private:
    std::string modemPath();
    sdbus::IConnection &connection_;
    std::unique_ptr<sdbus::IProxy> manager_;
};

/// ModemManager's MMModemState as a word.
std::string modemStateName(int state);

} // namespace esca::settings
