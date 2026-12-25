#include "service.hpp"

#include <algorithm>
#include <fstream>
#include <stdexcept>

#include "logger.hpp"

namespace esca::settings {

using nlohmann::json;

namespace {

constexpr const char *kWifi = "vn.sparc.esca.Settings1.Wifi";
constexpr const char *kEthernet = "vn.sparc.esca.Settings1.Ethernet";
constexpr const char *kBluetooth = "vn.sparc.esca.Settings1.Bluetooth";
constexpr const char *kModem = "vn.sparc.esca.Settings1.Modem";
constexpr const char *kSystem = "vn.sparc.esca.Settings1.System";
constexpr const char *kPreferences = "vn.sparc.esca.Settings1.Preferences";

// Ethernet first when both have a default route.
constexpr int kEthernetMetric = 100;
constexpr int kWifiMetric = 600;
// LTE is the last resort; field and service ports carry no default route.
constexpr int kModemMetric = 700;

std::vector<std::string> split_list(const std::string &s)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t comma = s.find(',', start);
        std::string item = s.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t a = item.find_first_not_of(" \t"), b = item.find_last_not_of(" \t");
        if (a != std::string::npos)
            out.push_back(item.substr(a, b - a + 1));
        if (comma == std::string::npos)
            break;
        start = comma + 1;
    }
    return out;
}

sdbus::Error error(const std::string &name, const std::string &message)
{
    return sdbus::Error(sdbus::Error::Name { std::string("vn.sparc.esca.Settings1.Error.") + name }, message);
}

/// Handler failures as typed D-Bus errors instead of sdbus's generic one.
template <typename F>
auto guarded(F &&f) -> decltype(f())
{
    try {
        return f();
    } catch (const sdbus::Error &e) {
        throw error("Failed", e.getMessage());
    } catch (const std::invalid_argument &e) {
        throw error("InvalidArgument", e.what());
    } catch (const std::exception &e) {
        throw error("Unavailable", e.what());
    }
}

template <typename R>
std::shared_ptr<R> share(R &&r)
{
    return std::make_shared<R>(std::move(r));
}

/// A Done callback that answers a pending method call.
std::function<void(const std::string &, const std::string &)> reply_to(std::shared_ptr<sdbus::Result<>> r)
{
    return [r](const std::string &err, const std::string &msg) {
        if (err.empty())
            r->returnResults();
        else
            r->returnError(error(err, msg));
    };
}

IpConfig parse_ip_config(const std::string &text)
{
    const json j = json::parse(text, nullptr, false);
    if (!j.is_object())
        throw std::invalid_argument("the IP configuration is not a JSON object");
    return ip_config_from_json(j);
}

std::string trim(const std::string &s)
{
    const size_t a = s.find_first_not_of(" \t\r");
    const size_t b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

} // namespace

bool Config::load(const std::string &path, std::string &err)
{
    std::ifstream in(path);
    if (!in)
        return true; // defaults
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        line = trim(line.substr(0, line.find('#')));
        if (line.empty())
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            err = path + ":" + std::to_string(n) + ": expected key = value";
            return false;
        }
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        if (key == "wifi_interface") wifi_interface = value;
        else if (key == "ethernet_interface") ethernet_interface = value;
        else if (key == "ethernet_interfaces") ethernet_interfaces = split_list(value);
        else if (key == "modem_interface") modem_interface = value;
        else if (key == "preference_schema") preference_schema = value;
        else if (key == "preference_values") preference_values = value;
        else if (key == "confirm_seconds") confirm_seconds = std::stoi(value);
        else if (key == "wifi_country") wifi_country = value;
        else if (key == "wpa_config") wpa_config = value;
        else if (key == "network_dir") network_dir = value;
        else if (key == "log_level") log_level = value;
        else ESCA_LOG_WARN("%s:%d: unknown key \"%s\"", path.c_str(), n, key.c_str());
    }
    return true;
}

SettingsService::SettingsService(sdbus::IConnection &connection, Loop &loop, Config config)
    : connection_(connection), loop_(loop), config_(std::move(config)),
      networkd_(connection, config_.network_dir),
      wifi_(connection, loop, networkd_, config_.wifi_interface, config_.wpa_config, config_.wifi_country),
      bluetooth_(connection, loop, std::string(kPath) + "/BluetoothAgent"), system_(connection), modem_(connection)
{
    if (config_.ethernet_interfaces.empty())
        config_.ethernet_interfaces = { config_.ethernet_interface };
    try {
        prefs_ = std::make_unique<Preferences>(config_.preference_schema, config_.preference_values);
    } catch (const std::exception &e) {
        ESCA_LOG_WARN("preferences unavailable: %s", e.what());
    }
}

int SettingsService::metricFor(const std::string &link, const IpConfig &config) const
{
    (void)config;
    if (link == config_.wifi_interface)
        return kWifiMetric;
    if (link == config_.modem_interface)
        return kModemMetric;
    // Ports in board order, so eth0 is preferred over eth1 among uplinks.
    for (size_t i = 0; i < config_.ethernet_interfaces.size(); ++i)
        if (config_.ethernet_interfaces[i] == link)
            return kEthernetMetric + static_cast<int>(i);
    return kEthernetMetric;
}

void SettingsService::setLinkConfig(const std::string &link, const IpConfig &config)
{
    const bool known = std::find(config_.ethernet_interfaces.begin(), config_.ethernet_interfaces.end(), link) !=
                       config_.ethernet_interfaces.end();
    if (!known)
        throw std::invalid_argument("no Ethernet port " + link);
    const IpConfig previous = networkd_.saved(link);
    networkd_.apply(link, config, metricFor(link, config));
    // A wrong address on the only reachable port must not need a reflash:
    // unless the app confirms, the previous configuration comes back.
    if (auto it = unconfirmed_.find(link); it != unconfirmed_.end())
        loop_.cancel(it->second.second);
    const IpConfig keep = unconfirmed_.count(link) ? unconfirmed_[link].first : previous;
    const uint64_t timer = loop_.after(std::chrono::seconds(config_.confirm_seconds), [this, link, keep] {
        ESCA_LOG_WARN("%s: change not confirmed, restoring the previous configuration", link.c_str());
        try {
            networkd_.apply(link, keep, metricFor(link, keep));
        } catch (const std::exception &e) {
            ESCA_LOG_ERROR("%s: cannot restore: %s", link.c_str(), e.what());
        }
        unconfirmed_.erase(link);
        object_->emitSignal("Changed").onInterface(kEthernet);
    });
    unconfirmed_[link] = { keep, timer };
}

void SettingsService::checkUplink()
{
    // The uplink is the routable link with the lowest metric among those
    // allowed a default route.
    std::string best;
    int bestMetric = 1 << 30;
    std::vector<std::string> links = config_.ethernet_interfaces;
    links.push_back(config_.wifi_interface);
    links.push_back(config_.modem_interface);
    for (const auto &l : links) {
        const LinkInfo info = networkd_.link(l);
        if (!info.present || info.oper_state != "routable" || info.gateway.empty())
            continue;
        const IpConfig c = networkd_.saved(l);
        if (c.role != "uplink" && !c.role.empty())
            continue;
        const int m = metricFor(l, c);
        if (m < bestMetric) {
            bestMetric = m;
            best = l;
        }
    }
    if (best == uplink_)
        return;
    uplink_ = best;
    ESCA_LOG_INFO("uplink is now %s", best.empty() ? "(none)" : best.c_str());
    object_->emitSignal("UplinkChanged").onInterface(kEthernet).withArguments(best);
}

void SettingsService::start()
{
    register_object();

    // Wi-Fi has no .network file in the image: give it DHCP, once.
    networkd_.ensure(config_.wifi_interface, IpConfig {}, kWifiMetric);

    auto emit = [this](const char *iface, const char *signal) {
        return [this, iface, signal] { object_->emitSignal(signal).onInterface(iface); };
    };
    wifi_.on_change(emit(kWifi, "Changed"));
    wifi_.on_networks(emit(kWifi, "NetworksChanged"));
    bluetooth_.on_change(emit(kBluetooth, "Changed"));
    bluetooth_.on_devices(emit(kBluetooth, "DevicesChanged"));
    bluetooth_.on_pairing_request([this](const json &request) {
        object_->emitSignal("PairingRequest").onInterface(kBluetooth).withArguments(request.dump());
    });
    // Addresses and carrier come from networkd, for both pages.
    networkd_.on_change([this, wifi = emit(kWifi, "Changed"), eth = emit(kEthernet, "Changed")] {
        loop_.coalesce("net-wifi", std::chrono::milliseconds(300), wifi);
        loop_.coalesce("net-eth", std::chrono::milliseconds(300), eth);
        loop_.coalesce("uplink", std::chrono::milliseconds(500), [this] { checkUplink(); });
    });

    wifi_.start();
    bluetooth_.start();
    loop_.after(std::chrono::seconds(1), [this] { checkUplink(); });
    // And now and then anyway: on the DX-U2100 a DHCP lease on eth1 came
    // after the first check and no networkd signal followed it, which left
    // the board showing no uplink for good.
    recheckUplink();
}

void SettingsService::recheckUplink()
{
    loop_.after(std::chrono::seconds(15), [this] {
        checkUplink();
        recheckUplink();
    });
}

void SettingsService::register_object()
{
    object_ = sdbus::createObject(connection_, sdbus::ObjectPath(kPath));

    // --- Wi-Fi ----------------------------------------------------------------
    object_->addVTable(
        sdbus::registerMethod("GetState").withOutputParamNames("state").implementedAs([this] {
            return guarded([&] { return wifi_.state().dump(); });
        }),
        sdbus::registerMethod("GetNetworks").withOutputParamNames("networks").implementedAs([this] {
            return guarded([&] { return wifi_.networks().dump(); });
        }),
        sdbus::registerMethod("SetEnabled").withInputParamNames("enabled").implementedAs([this](bool on) {
            guarded([&] { wifi_.set_enabled(on); });
        }),
        sdbus::registerMethod("Scan").implementedAs([this] { guarded([&] { wifi_.scan(); }); }),
        sdbus::registerMethod("Connect")
            .withInputParamNames("ssid", "passphrase", "hidden")
            .implementedAs([this](sdbus::Result<> &&r, std::string ssid, std::string passphrase, bool hidden) {
                wifi_.connect(ssid, passphrase, hidden, reply_to(share(std::move(r))));
            }),
        sdbus::registerMethod("Disconnect").implementedAs([this] { guarded([&] { wifi_.disconnect(); }); }),
        sdbus::registerMethod("Forget").withInputParamNames("ssid").withOutputParamNames("forgotten")
            .implementedAs([this](std::string ssid) { return guarded([&] { return wifi_.forget(ssid); }); }),
        sdbus::registerMethod("SetIpConfig").withInputParamNames("config").implementedAs([this](std::string text) {
            guarded([&] { networkd_.apply(config_.wifi_interface, parse_ip_config(text), kWifiMetric); });
        }),
        sdbus::registerSignal("Changed"),
        sdbus::registerSignal("NetworksChanged"))
        .forInterface(kWifi);

    // --- Ethernet -----------------------------------------------------------------
    object_->addVTable(
        sdbus::registerMethod("GetState").withOutputParamNames("state").implementedAs([this] {
            return guarded([&] {
                const LinkInfo l = networkd_.link(config_.ethernet_interface);
                json s = { { "present", l.present }, { "interface", config_.ethernet_interface }, { "link", l.to_json() },
                           { "ipConfig", to_json(networkd_.saved(config_.ethernet_interface)) } };
                return s.dump();
            });
        }),
        sdbus::registerMethod("SetIpConfig").withInputParamNames("config").implementedAs([this](std::string text) {
            guarded([&] { setLinkConfig(config_.ethernet_interface, parse_ip_config(text)); });
        }),
        // DX-U2100: every port, with its role.
        sdbus::registerMethod("ListLinks").withOutputParamNames("links").implementedAs([this] {
            return guarded([&] {
                json links = json::array();
                for (const auto &name : config_.ethernet_interfaces) {
                    const LinkInfo l = networkd_.link(name);
                    links.push_back({ { "interface", name }, { "present", l.present }, { "link", l.to_json() },
                                      { "ipConfig", to_json(networkd_.saved(name)) },
                                      { "unconfirmed", unconfirmed_.count(name) > 0 },
                                      { "uplink", name == uplink_ } });
                }
                return links.dump();
            });
        }),
        sdbus::registerMethod("SetLinkConfig").withInputParamNames("link", "config")
            .implementedAs([this](std::string link, std::string text) {
                guarded([&] { setLinkConfig(link, parse_ip_config(text)); });
            }),
        sdbus::registerMethod("ConfirmIpConfig").withInputParamNames("link").implementedAs([this](std::string link) {
            const auto it = unconfirmed_.find(link);
            if (it == unconfirmed_.end())
                throw error("NotFound", "no unconfirmed change on " + link);
            loop_.cancel(it->second.second);
            unconfirmed_.erase(it);
        }),
        sdbus::registerMethod("GetUplink").withOutputParamNames("link").implementedAs([this] { return uplink_; }),
        sdbus::registerSignal("Changed"),
        sdbus::registerSignal("UplinkChanged").withParameters<std::string>("link"))
        .forInterface(kEthernet);

    // --- Modem (LTE) -----------------------------------------------------------------
    object_->addVTable(
        sdbus::registerMethod("GetState").withOutputParamNames("state").implementedAs([this] {
            return guarded([&] { return modem_.state().dump(); });
        }),
        sdbus::registerMethod("Connect").withInputParamNames("apn", "user", "password")
            .implementedAs([this](std::string apn, std::string user, std::string password) {
                guarded([&] { modem_.connect(apn, user, password); });
                object_->emitSignal("Changed").onInterface(kModem);
            }),
        sdbus::registerMethod("Disconnect").implementedAs([this] {
            guarded([&] { modem_.disconnect(); });
            object_->emitSignal("Changed").onInterface(kModem);
        }),
        sdbus::registerSignal("Changed"))
        .forInterface(kModem);

    // --- System ------------------------------------------------------------------------
    object_->addVTable(
        sdbus::registerMethod("GetState").withOutputParamNames("state").implementedAs([this] {
            return guarded([&] { return system_.state().dump(); });
        }),
        sdbus::registerMethod("SetTimezone").withInputParamNames("zone").implementedAs([this](std::string zone) {
            guarded([&] { system_.setTimezone(zone); });
        }),
        sdbus::registerMethod("SetNtp").withInputParamNames("on").implementedAs([this](bool on) {
            guarded([&] { system_.setNtp(on); });
        }),
        sdbus::registerMethod("SetHostname").withInputParamNames("name").implementedAs([this](std::string name) {
            guarded([&] { system_.setHostname(name); });
        }))
        .forInterface(kSystem);

    // --- Preferences -------------------------------------------------------------------
    auto prefs = [this]() -> Preferences & {
        if (!prefs_)
            throw error("Unavailable", "the preference schema could not be read");
        return *prefs_;
    };
    object_->addVTable(
        sdbus::registerMethod("Get").withInputParamNames("key").withOutputParamNames("value")
            .implementedAs([this, prefs](std::string key) {
                return guarded([&] {
                    try {
                        return prefs().get(key).dump();
                    } catch (const std::out_of_range &e) {
                        throw error("NotFound", e.what());
                    }
                });
            }),
        sdbus::registerMethod("Set").withInputParamNames("key", "value")
            .implementedAs([this, prefs](std::string key, std::string value) {
                const json v = json::parse(value, nullptr, false);
                if (v.is_discarded())
                    throw error("InvalidArgument", "the value is not JSON");
                const bool changed = guarded([&] { return prefs().set(key, v); });
                if (changed)
                    object_->emitSignal("PreferenceChanged").onInterface(kPreferences).withArguments(key, v.dump());
            }),
        sdbus::registerMethod("Reset").withInputParamNames("key").implementedAs([this, prefs](std::string key) {
            if (guarded([&] { return prefs().reset(key); }))
                object_->emitSignal("PreferenceChanged").onInterface(kPreferences).withArguments(key, prefs().get(key).dump());
        }),
        sdbus::registerMethod("List").withInputParamNames("prefix").withOutputParamNames("values")
            .implementedAs([this, prefs](std::string prefix) { return guarded([&] { return prefs().list(prefix).dump(); }); }),
        sdbus::registerMethod("GetSchema").withOutputParamNames("schema")
            .implementedAs([this, prefs] { return guarded([&] { return prefs().schema().dump(); }); }),
        sdbus::registerSignal("PreferenceChanged").withParameters<std::string, std::string>("key", "value"))
        .forInterface(kPreferences);

    // --- Bluetooth -----------------------------------------------------------------
    object_->addVTable(
        sdbus::registerMethod("GetState").withOutputParamNames("state").implementedAs([this] {
            return guarded([&] { return bluetooth_.state().dump(); });
        }),
        sdbus::registerMethod("GetDevices").withOutputParamNames("devices").implementedAs([this] {
            return guarded([&] { return bluetooth_.devices().dump(); });
        }),
        sdbus::registerMethod("SetPowered").withInputParamNames("powered").implementedAs([this](bool on) {
            guarded([&] { bluetooth_.set_powered(on); });
        }),
        sdbus::registerMethod("SetDiscoverable").withInputParamNames("discoverable").implementedAs([this](bool on) {
            guarded([&] { bluetooth_.set_discoverable(on); });
        }),
        sdbus::registerMethod("StartDiscovery").implementedAs([this] { guarded([&] { bluetooth_.start_discovery(); }); }),
        sdbus::registerMethod("StopDiscovery").implementedAs([this] { guarded([&] { bluetooth_.stop_discovery(); }); }),
        sdbus::registerMethod("Pair").withInputParamNames("address").implementedAs(
            [this](sdbus::Result<> &&r, std::string address) { bluetooth_.pair(address, reply_to(share(std::move(r)))); }),
        sdbus::registerMethod("Connect").withInputParamNames("address").implementedAs(
            [this](sdbus::Result<> &&r, std::string address) { bluetooth_.connect(address, reply_to(share(std::move(r)))); }),
        sdbus::registerMethod("Disconnect").withInputParamNames("address").implementedAs(
            [this](sdbus::Result<> &&r, std::string address) {
                bluetooth_.disconnect(address, reply_to(share(std::move(r))));
            }),
        sdbus::registerMethod("Remove").withInputParamNames("address").withOutputParamNames("removed")
            .implementedAs([this](std::string address) { return guarded([&] { return bluetooth_.remove(address); }); }),
        sdbus::registerMethod("AnswerPairing").withInputParamNames("address", "accept", "value")
            .withOutputParamNames("answered")
            .implementedAs([this](std::string address, bool accept, std::string value) {
                return guarded([&] { return bluetooth_.answer(address, accept, value); });
            }),
        sdbus::registerSignal("Changed"),
        sdbus::registerSignal("DevicesChanged"),
        sdbus::registerSignal("PairingRequest").withParameters<std::string>("request"))
        .forInterface(kBluetooth);
}

} // namespace esca::settings
