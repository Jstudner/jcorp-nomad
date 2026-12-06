#pragma once
// NomadCaptive.h, lets a mac get past the sign in window on the hotspot
//
// apples check (captive.apple.com/hotspot-detect.html) always gets our portal page, so
// the os thinks it still needs to sign in. on iphone thats fine, cancel then "use without
// internet" keeps nomad on wifi and real internet on cellular. macos doesnt have that, the
// only way out that stays on wifi is "done" which only shows up once the check passes
//
// so the mac sign in page posts to /captive/release and its apple checks get the real
// success page after that. just that mac, never iphones (a passing check would push all
// their traffic over wifi and kill cellular). keyed by MAC address so a reused ip doesnt
// inherit it and cleared when it leaves the hotspot or nomad restarts

#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <esp_netif.h>

static const int NOMAD_CAPTIVE_RELEASE_MAX = 8;   // the hotspots own station limit 
struct NomadCaptiveRelease { uint8_t mac[6]; uint32_t ip; };
static NomadCaptiveRelease g_captiveRel[NOMAD_CAPTIVE_RELEASE_MAX];
static int g_captiveRelN = 0;
static portMUX_TYPE g_captiveRelMux = portMUX_INITIALIZER_UNLOCKED;

// the MAC of the hotspot station that holds this address, from the DHCP servers leases
static bool nomadCaptiveMacForIp(uint32_t ip, uint8_t mac[6]) {
  esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (!ap || ip == 0) return false;
  wifi_sta_list_t sta = {};
  if (esp_wifi_ap_get_sta_list(&sta) != ESP_OK || sta.num <= 0) return false;
  esp_netif_pair_mac_ip_t pairs[ESP_WIFI_MAX_CONN_NUM] = {};
  const int n = sta.num < ESP_WIFI_MAX_CONN_NUM ? sta.num : ESP_WIFI_MAX_CONN_NUM;
  for (int i = 0; i < n; i++) memcpy(pairs[i].mac, sta.sta[i].mac, 6);
  if (esp_netif_dhcps_get_clients_by_mac(ap, n, pairs) != ESP_OK) return false;
  for (int i = 0; i < n; i++) {
    if (pairs[i].ip.addr == ip) { memcpy(mac, pairs[i].mac, 6); return true; }
  }
  return false;
}

static void nomadCaptiveForgetMac(const uint8_t mac[6]) {
  portENTER_CRITICAL(&g_captiveRelMux);
  for (int i = 0; i < g_captiveRelN; ) {
    if (memcmp(g_captiveRel[i].mac, mac, 6) == 0) g_captiveRel[i] = g_captiveRel[--g_captiveRelN];
    else i++;
  }
  portEXIT_CRITICAL(&g_captiveRelMux);
}

// remember the station at this address, false if it isnt a station on our hotspot
static bool nomadCaptiveRelease(uint32_t ip) {
  uint8_t mac[6];
  if (!nomadCaptiveMacForIp(ip, mac)) return false;
  portENTER_CRITICAL(&g_captiveRelMux);
  int slot = -1;
  for (int i = 0; i < g_captiveRelN; i++) {
    if (memcmp(g_captiveRel[i].mac, mac, 6) == 0 || g_captiveRel[i].ip == ip) { slot = i; break; }
  }
  if (slot < 0) {
    if (g_captiveRelN < NOMAD_CAPTIVE_RELEASE_MAX) slot = g_captiveRelN++;
    else {   // full: the oldest goes
      memmove(&g_captiveRel[0], &g_captiveRel[1], sizeof(g_captiveRel[0]) * (NOMAD_CAPTIVE_RELEASE_MAX - 1));
      slot = NOMAD_CAPTIVE_RELEASE_MAX - 1;
    }
  }
  memcpy(g_captiveRel[slot].mac, mac, 6);
  g_captiveRel[slot].ip = ip;
  portEXIT_CRITICAL(&g_captiveRelMux);
  return true;
}

static bool nomadCaptiveIsReleased(uint32_t ip) {
  if (ip == 0) return false;
  bool hit = false;
  portENTER_CRITICAL(&g_captiveRelMux);
  for (int i = 0; i < g_captiveRelN && !hit; i++) hit = g_captiveRel[i].ip == ip;
  portEXIT_CRITICAL(&g_captiveRelMux);
  return hit;
}

static inline uint32_t nomadCaptiveClientIp(AsyncWebServerRequest *request) {
  return request->client() ? (uint32_t)request->client()->remoteIP() : 0;
}

// apples check answers when the device was released (same page as apple serves). returns false when the caller should send the portal page as before
static bool nomadCaptiveSendAppleSuccess(AsyncWebServerRequest *request) {
  if (!nomadCaptiveIsReleased(nomadCaptiveClientIp(request))) return false;
  AsyncWebServerResponse *r = request->beginResponse(
      200, "text/html", "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
  if (!r) { request->send(200, "text/html", "Success"); return true; }
  r->addHeader("Cache-Control", "no-cache, no-store");
  request->send(r);
  return true;
}

// once when the hotspot comes up, a station that leaves loses its release
static void nomadCaptiveInstall() {
  static bool installed = false;
  if (installed) return;
  installed = true;
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    nomadCaptiveForgetMac(info.wifi_ap_stadisconnected.mac);
  }, ARDUINO_EVENT_WIFI_AP_STADISCONNECTED);
}
