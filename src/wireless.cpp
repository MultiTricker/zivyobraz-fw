#include "wireless.h"

#include "improv_handler.h"
#include "logger.h"

#include <array>
#include <esp_wifi.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiManager.h>

#ifdef WIFI_ENTERPRISE
  #include <esp_wpa2.h>
#endif

extern const char *const NVS_NAMESPACE;

static WiFiManager wm;
static Preferences prefs;
static bool configPortalActive = false;

namespace Wireless
{

static void (*userlCallback)() = nullptr;

static const unsigned long FAST_CONNECT_TIMEOUT_MS = 4000;
static constexpr size_t BSSID_LEN = sizeof(wifi_sta_config_t::bssid);

struct WifiCache
{
  std::array<uint8_t, BSSID_LEN> bssid;
  uint8_t channel;

  bool isValid() const { return channel != 0; }

  bool operator==(const WifiCache &other) const { return channel == other.channel && bssid == other.bssid; }
};

static void formatBssid(const uint8_t *bssid, char *buffer, size_t bufferSize)
{
  snprintf(buffer, bufferSize, "%02X:%02X:%02X:%02X:%02X:%02X", bssid[0], bssid[1], bssid[2], bssid[3], bssid[4],
           bssid[5]);
}

static WifiCache loadWifiCache()
{
  WifiCache cache{};
  prefs.begin(NVS_NAMESPACE, true);
  cache.channel = prefs.getUChar("channel", 0);
  if (!cache.isValid())
  {
    prefs.end();
    return cache;
  }

  size_t len = prefs.getBytes("bssid", cache.bssid.data(), cache.bssid.size());
  prefs.end();

  if (len != cache.bssid.size())
    cache = {};
  return cache;
}

static void saveWifiCache(const WifiCache &cache)
{
  prefs.begin(NVS_NAMESPACE);
  prefs.putBytes("bssid", cache.bssid.data(), cache.bssid.size());
  prefs.putUChar("channel", cache.channel);
  prefs.end();
}

static void invalidateWifiCache()
{
  prefs.begin(NVS_NAMESPACE);
  prefs.remove("channel");
  prefs.remove("bssid");
  prefs.end();
}

void invalidateConnectionCache() { invalidateWifiCache(); }

// Enterprise logins (EAP handshake against a RADIUS server) need much longer than a PSK handshake.
// enterpriseActive stays false when built without WIFI_ENTERPRISE, so the PSK timeouts always apply then.
static constexpr unsigned long ENTERPRISE_FAST_CONNECT_TIMEOUT_MS = 15000;
static constexpr uint32_t ENTERPRISE_CONNECT_TIMEOUT_S = 20;
static constexpr uint32_t PSK_CONNECT_TIMEOUT_S = 5;
static bool enterpriseActive = false;

static unsigned long fastConnectTimeoutMs()
{
  return enterpriseActive ? ENTERPRISE_FAST_CONNECT_TIMEOUT_MS : FAST_CONNECT_TIMEOUT_MS;
}

static uint32_t connectTimeoutSeconds()
{
  return enterpriseActive ? ENTERPRISE_CONNECT_TIMEOUT_S : PSK_CONNECT_TIMEOUT_S;
}

#ifdef WIFI_ENTERPRISE
// ---------------------------------------------------------------------------------------------------------------
// WPA2-Enterprise (PEAP/MSCHAPv2, e.g. eduroam). Enabled with -D WIFI_ENTERPRISE.
//
// The IDF persists only SSID/PSK, so the EAP identity/username/password live in NVS and are re-applied before every
// connect path. Empty username/password means plain WPA2-PSK behaviour, exactly as without this feature.
//
// SECURITY: no CA certificate is configured, so the RADIUS server certificate is NOT validated. A rogue access point
// using the same SSID can capture the PEAP/MSCHAPv2 exchange. The password is stored in NVS in plaintext.
// PRIVACY: the outer identity is sent unprotected, before the TLS tunnel exists. Without an explicit (anonymous) outer
// identity it defaults to the real username, which then is visible to anyone in range.
// ---------------------------------------------------------------------------------------------------------------
static constexpr size_t EAP_FIELD_LEN = 64;
static const char *const NVS_EAP_IDENTITY = "eap_identity";
static const char *const NVS_EAP_USERNAME = "eap_username";
static const char *const NVS_EAP_PASSWORD = "eap_password";

static WiFiManagerParameter eapIdentityParam("eap_identity",
                                             "EAP outer identity (optional, e.g. anonymous@example.org)", "",
                                             EAP_FIELD_LEN);
static WiFiManagerParameter eapUsernameParam("eap_username", "EAP username (WPA2-Enterprise only, else leave empty)",
                                             "", EAP_FIELD_LEN);
static WiFiManagerParameter eapPasswordParam("eap_password", "EAP password", "", EAP_FIELD_LEN,
                                             "type=\"password\" autocomplete=\"off\"");
// HTML-only parameter (no id, no value): lets the user check what was typed, like the Wi-Fi password field
static WiFiManagerParameter eapShowPasswordParam(
  "<br/><input type='checkbox' id='eap_show' "
  "onclick=\"document.getElementById('eap_password').type=this.checked?'text':'password'\"> "
  "<label for='eap_show'>Show EAP password</label><br/>");

struct EnterpriseConfig
{
  String identity;
  String username;
  String password;

  bool isValid() const { return username.length() > 0 && password.length() > 0; }
};

static EnterpriseConfig loadEnterpriseConfig()
{
  EnterpriseConfig cfg;
  prefs.begin(NVS_NAMESPACE, true);
  // isKey() first: getString() on a missing key logs an NVS error on every boot
  if (prefs.isKey(NVS_EAP_USERNAME) && prefs.isKey(NVS_EAP_PASSWORD))
  {
    cfg.username = prefs.getString(NVS_EAP_USERNAME, "");
    cfg.password = prefs.getString(NVS_EAP_PASSWORD, "");
    if (prefs.isKey(NVS_EAP_IDENTITY))
      cfg.identity = prefs.getString(NVS_EAP_IDENTITY, "");
  }
  prefs.end();
  return cfg;
}

static void saveEnterpriseConfig(const EnterpriseConfig &cfg)
{
  prefs.begin(NVS_NAMESPACE);
  prefs.putString(NVS_EAP_IDENTITY, cfg.identity);
  prefs.putString(NVS_EAP_USERNAME, cfg.username);
  prefs.putString(NVS_EAP_PASSWORD, cfg.password);
  prefs.end();
}

static void removeEnterpriseConfig()
{
  prefs.begin(NVS_NAMESPACE);
  prefs.remove(NVS_EAP_IDENTITY);
  prefs.remove(NVS_EAP_USERNAME);
  prefs.remove(NVS_EAP_PASSWORD);
  prefs.end();
}

// Must be called after WiFi.mode(WIFI_STA) (driver initialised) and before every connect path.
// Disables enterprise mode when nothing is stored, so switching back to PSK works within the same boot.
static void applyEnterpriseConfig()
{
  EnterpriseConfig cfg = loadEnterpriseConfig();
  enterpriseActive = cfg.isValid();

  if (!enterpriseActive)
  {
    esp_wifi_sta_wpa2_ent_disable();
    return;
  }

  // Outer identity defaults to the username when none is given (see PRIVACY note above)
  const String &identity = cfg.identity.length() > 0 ? cfg.identity : cfg.username;
  esp_wifi_sta_wpa2_ent_set_identity(reinterpret_cast<const unsigned char *>(identity.c_str()), identity.length());
  esp_wifi_sta_wpa2_ent_set_username(reinterpret_cast<const unsigned char *>(cfg.username.c_str()),
                                     cfg.username.length());
  esp_wifi_sta_wpa2_ent_set_password(reinterpret_cast<const unsigned char *>(cfg.password.c_str()),
                                     cfg.password.length());
  esp_err_t err = esp_wifi_sta_wpa2_ent_enable();
  Logger::log<Logger::Level::INFO, Logger::Topic::WIFI>("WPA2-Enterprise enabled (result {})\n", static_cast<int>(err));

  // EAP failures are otherwise silent: log the IDF disconnect reason code (no credentials involved)
  static bool eventRegistered = false;
  if (!eventRegistered)
  {
    eventRegistered = true;
    WiFi.onEvent(
      [](arduino_event_id_t, arduino_event_info_t info)
      {
        Logger::log<Logger::Level::INFO, Logger::Topic::WIFI>("STA disconnected, reason {}\n",
                                                              static_cast<int>(info.wifi_sta_disconnected.reason));
      },
      ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  }
}

// WiFiManager calls this after the portal form values are read and before the post-save connect.
static void saveEnterpriseParams()
{
  EnterpriseConfig cfg;
  cfg.identity = eapIdentityParam.getValue();
  cfg.username = eapUsernameParam.getValue();
  cfg.password = eapPasswordParam.getValue();

  if (cfg.isValid())
  {
    saveEnterpriseConfig(cfg);
  }
  else
  {
    if (cfg.username.length() > 0 || cfg.password.length() > 0)
      Logger::log<Logger::Level::WARNING, Logger::Topic::WIFI>(
        "EAP username and password are both required, ignoring enterprise settings\n");
    removeEnterpriseConfig();
  }
  applyEnterpriseConfig();
  WiFi.setAutoReconnect(true); // APCallback may have disabled it for a failing enterprise login
  // The post-save connect runs right after this callback, so pick the timeout matching the new mode
  wm.setConnectTimeout(connectTimeoutSeconds());
  wm.setSaveConnectTimeout(connectTimeoutSeconds());

  // Do not keep the password in the portal's RAM buffer
  eapPasswordParam.setValue("", EAP_FIELD_LEN);
}

void clearEnterpriseConfig()
{
  removeEnterpriseConfig();
  enterpriseActive = false;
  if (WiFi.getMode() != WIFI_OFF)
    esp_wifi_sta_wpa2_ent_disable();
}

#else // !WIFI_ENTERPRISE

static void applyEnterpriseConfig() {}
void clearEnterpriseConfig() {}

#endif // WIFI_ENTERPRISE

// This is called if the WifiManager is in config mode (AP open)
void APCallback(WiFiManager *wm)
{
  configPortalActive = true;

#ifdef WIFI_ENTERPRISE
  // A failing saved enterprise network (e.g. rejected EAP login) makes the STA retry in a tight loop, scanning every
  // channel each time. That keeps pulling the radio off the soft-AP's channel and the portal becomes hard to see or
  // reach. Stop the background retries while the portal is open; a save in the portal connects explicitly.
  // Only for enterprise logins: PSK networks keep the stock behaviour (retry in the background, portal closes on
  // success).
  if (enterpriseActive)
  {
    WiFi.setAutoReconnect(false);
    WiFi.disconnect();
  }
#endif

  // Start Improv handler immediately when AP mode starts
  ImprovHandler::begin();

  if (userlCallback != nullptr)
    userlCallback();
}

#ifdef USE_EPDIY_DRIVER
// Reboot after saving WiFi credentials. The captive portal leaves the
// TPS65185 PMIC / I2C bus in an inconsistent state that causes epdiy
// display artefacts. A clean restart re-initialises everything correctly.
void saveConfigCallback()
{
  Logger::log<Logger::Topic::WIFI>("WiFi credentials saved, rebooting for clean display...\n");
  delay(500);
  ESP.restart();
}
#endif

static void clearPinnedBssid()
{
  wifi_config_t conf;
  esp_wifi_get_config(WIFI_IF_STA, &conf);
  if (!conf.sta.bssid_set)
  {
    Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("No BSSID pinned, nothing to clear\n");
    return;
  }

  const char *ssid = reinterpret_cast<const char *>(conf.sta.ssid);
  if (strlen(ssid) == 0)
  {
    Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("No stored SSID in NVS, skipping BSSID pin clear\n");
    return;
  }

  const char *pass = reinterpret_cast<const char *>(conf.sta.password);
  // channel=0, bssid=nullptr, connect=false: re-applies config with the pin cleared,
  // without triggering an immediate connection attempt.
  Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("Clearing pinned BSSID/channel before full scan\n");
  WiFi.begin(ssid, pass, 0, nullptr, false);
}

void init(const String &hostname, const String &password, void (*callback)())
{
  // Connecting to WiFi
  Logger::log<Logger::Topic::WIFI>("Connecting...\n");
  WiFi.mode(WIFI_STA);
  applyEnterpriseConfig();
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  clearPinnedBssid();

  wm.setWiFiAutoReconnect(true);
  wm.setConnectRetries(5);
  wm.setDarkMode(true);
  wm.setConnectTimeout(connectTimeoutSeconds());
  wm.setSaveConnectTimeout(connectTimeoutSeconds());

#ifdef WIFI_ENTERPRISE
  wm.addParameter(&eapIdentityParam);
  wm.addParameter(&eapUsernameParam);
  wm.addParameter(&eapPasswordParam);
  wm.addParameter(&eapShowPasswordParam);
  wm.setSaveParamsCallback(saveEnterpriseParams);
#endif

  // Redirect captive portal directly to WiFi setup page
  wm.setCustomHeadElement("<script>if(location.pathname==='/'){location.replace('/wifi');}</script>");

  // Non-blocking mode - allows Improv to process alongside portal
  wm.setConfigPortalBlocking(false);

  // Set callback
  userlCallback = callback;
  wm.setConfigPortalTimeout(240); // set portal time to 4 min, then sleep/try again.
  wm.setAPCallback(APCallback);

#ifdef USE_EPDIY_DRIVER
  // Reboot after saving credentials for clean display state
  wm.setSaveConfigCallback(saveConfigCallback);
#endif

  // Start autoConnect (non-blocking)
  if (wm.autoConnect(hostname.c_str(), password.c_str()))
    Logger::log<Logger::Topic::WIFI>("Connected to WiFi\n");
  else
    Logger::log<Logger::Topic::WIFI>("Config portal started (non-blocking)\n");
}

void process()
{
  // Process WiFiManager portal
  wm.process();

  // Process Improv handler if config portal is active
  if (configPortalActive)
  {
    ImprovHandler::loop();

    // Check if we got connected or portal closed (timeout, etc.)
    if (WiFi.status() == WL_CONNECTED || !wm.getConfigPortalActive())
    {
      configPortalActive = false;
      ImprovHandler::end();
      Logger::log<Logger::Topic::WIFI>("Config portal closed{}\n",
                                       WiFi.status() == WL_CONNECTED ? ", WiFi connected" : "");
    }
  }
}

bool isConfigPortalActive() { return configPortalActive; }

bool tryFastConnect()
{
  auto cached = loadWifiCache();
  if (!cached.isValid())
  {
    Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("No cached BSSID/channel, skipping fast connect\n");
    return false;
  }

  char bssidStr[18];
  formatBssid(cached.bssid.data(), bssidStr, sizeof(bssidStr));
  Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("Fast connect: channel {} BSSID {}\n", cached.channel,
                                                         bssidStr);

  // Initialize WiFi in STA mode and start the driver to access NVS credentials
  WiFi.mode(WIFI_STA);
  applyEnterpriseConfig();

  // Read stored SSID and password from NVS via ESP-IDF API
  wifi_config_t conf;
  esp_wifi_get_config(WIFI_IF_STA, &conf);

  const char *ssid = reinterpret_cast<const char *>(conf.sta.ssid);
  const char *pass = reinterpret_cast<const char *>(conf.sta.password);

  if (strlen(ssid) == 0)
  {
    Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("No stored SSID in NVS, skipping fast connect\n");
    invalidateWifiCache();
    return false;
  }

  // Attempt direct connection with cached BSSID and channel (skips scan)
  WiFi.begin(ssid, pass, cached.channel, cached.bssid.data());

  unsigned long start = millis();
  const unsigned long timeoutMs = fastConnectTimeoutMs();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeoutMs)
  {
    delay(10);
  }

  if (WiFi.status() == WL_CONNECTED)
  {
    Logger::log<Logger::Level::INFO, Logger::Topic::WIFI>("Fast connect successful in {} ms\n", millis() - start);
    return true;
  }

  // Fast connect failed — invalidate cache and let caller fall back to WiFiManager
  Logger::log<Logger::Level::WARNING, Logger::Topic::WIFI>("Fast connect failed after {} ms, invalidating cache\n",
                                                           millis() - start);
  WiFi.disconnect(true);
  invalidateWifiCache();
  return false;
}

void saveConnectionCache()
{
  if (WiFi.status() != WL_CONNECTED)
    return;

  const uint8_t *bssid = WiFi.BSSID();
  uint8_t channel = WiFi.channel();
  if (bssid == nullptr || channel == 0)
    return;

  // Create current cache
  WifiCache current;
  current.channel = channel;
  std::copy(bssid, bssid + BSSID_LEN, current.bssid.begin());

  // Compare with cached version
  auto cached = loadWifiCache();
  if (cached.isValid() && cached == current)
    return;

  saveWifiCache(current);
  char bssidStr[18];
  formatBssid(bssid, bssidStr, sizeof(bssidStr));
  Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("Saved BSSID/channel cache: ch {} BSSID {}\n", channel,
                                                         bssidStr);
}

String getSSID()
{
  String in = WiFi.SSID();
  Logger::log<Logger::Topic::WIFI>("SSID: {}\n", in);
  if (in.length() == 0)
    return in;

  String out;
  out.reserve(in.length() * 3);
  const char *hex = "0123456789ABCDEF";

  for (size_t i = 0; i < in.length(); ++i)
  {
    char c = in[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.' || c == '~')
    {
      out += c;
    }
    else
    {
      char buf[4];
      buf[0] = '%';
      buf[1] = hex[(c >> 4) & 0x0F];
      buf[2] = hex[c & 0x0F];
      buf[3] = '\0';
      out += buf;
    }
  }
  return out;
}

int8_t getStrength()
{
  int8_t rssi = WiFi.RSSI();
  Logger::log<Logger::Level::DEBUG, Logger::Topic::WIFI>("Strength: {} dB\n", rssi);
  return rssi;
}

String getMacAddress() { return WiFi.macAddress(); }

String getSoftAPSSID() { return WiFi.softAPSSID(); }

String getSoftAPIP() { return WiFi.softAPIP().toString(); }

String getIPAddress() { return WiFi.localIP().toString(); }

bool isConnected() { return WiFi.status() == WL_CONNECTED; }

void turnOff()
{
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(20);
  Logger::log<Logger::Topic::WIFI>("WiFi turned off\n");
}

void resetCredentialsAndReboot()
{
  // Disconnect WiFi
  turnOff();

  // Invalidate BSSID/channel cache
  invalidateWifiCache();

  // Remove WPA2-Enterprise credentials (no-op without WIFI_ENTERPRISE)
  clearEnterpriseConfig();

  // Reset WiFi settings (erase stored credentials)
  Logger::log<Logger::Topic::WIFI>("Erasing stored credentials...\n");
  wm.resetSettings();

  // Restart ESP to start configuration portal
  Logger::log<Logger::Topic::SYSTEM>("Rebooting ESP...\n");
  ESP.restart();
}
} // namespace Wireless
