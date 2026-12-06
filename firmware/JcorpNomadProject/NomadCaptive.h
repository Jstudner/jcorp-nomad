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
#include "src/AsyncWebServer/ESPAsyncWebServer.h"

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

// --- Every connectivity check, on any OS ---------------------------------------------------
// NomadDNS.cpp answers the checks' hostnames with our address, so a check arrives here under a
// name that isn't ours (captive.apple.com, connectivitycheck.gstatic.com, www.msftconnecttest.com,
// ...). All of them get a 302 to http://<our address>/?portal: every OS reads a redirect as "sign
// in to this network" and opens its sign-in sheet there, at the address people should keep
// (Android's "Continue anyway via browser" opens the browser at it too). A 200 with the page
// would leave the sheet on the checker's hostname, where links, the release request and a copied
// address all carry the wrong name. ?portal tells the page it was opened by a check.
// Only a released Mac's Apple checks pass (above). Android can never pass (its second check is
// HTTPS) and a half-passed check ("limited connectivity") would hide the sheet.

// Nomad's own names, and any address typed as numbers (a bookmark, the screen, an old lease)
static bool nomadCaptiveOwnHost(String host) {
  const int colon = host.lastIndexOf(':');
  if (colon > 0 && host.indexOf(']') < 0) host = host.substring(0, colon);
  host.toLowerCase();
  if (host.length() == 0 || host.startsWith("[")) return true;
  bool dotted = true;
  for (size_t i = 0; i < host.length() && dotted; i++) dotted = isdigit((unsigned char)host[i]) || host[i] == '.';
  if (dotted) return true;
  if (host.startsWith("www.")) host = host.substring(4);
  return host == "nomad" || host == "nomad.local" || host == "nomad.lan" || host == "nomad.home";
}

static bool nomadCaptiveAppleProbePath(const String &url) {
  return url == "/hotspot-detect.html" || url == "/library/test/success.html";
}

// a check's answer: Success for a released Mac's Apple check, otherwise the redirect
static void nomadCaptiveAnswer(AsyncWebServerRequest *request) {
  if (nomadCaptiveAppleProbePath(request->url()) && nomadCaptiveSendAppleSuccess(request)) return;
  const String to = "http://" + WiFi.softAPIP().toString() + "/?portal";
  AsyncWebServerResponse *r = request->beginResponse(302, "text/html", "<a href=\"" + to + "\">Nomad</a>");
  if (!r) { request->redirect(to); return; }
  r->addHeader("Location", to);
  r->addHeader("Cache-Control", "no-store");
  request->send(r);
}

// Server middleware, ahead of the guard: in the hotspot, any request under a name that isn't
// Nomad's is a connectivity check (or a browser sent to one) and gets nomadCaptiveAnswer, whatever
// route it would have hit. On a home network (WiFi Mode) the router owns DNS and this never acts.
static bool (*g_captiveStaMode)() = nullptr;
static void nomadCaptiveMiddleware(AsyncWebServerRequest *request, ArMiddlewareNext next) {
  if (g_captiveStaMode && !g_captiveStaMode() && !nomadCaptiveOwnHost(request->host())) {
    nomadCaptiveAnswer(request);
    return;
  }
  next();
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
