// NomadPack.h - a firmware update that brings its interface files with it.
//
// An update file can be a plain .nomadfw (the firmware alone) or a pack, which keeps the same
// extension so the admin page's picker and older pages take it:
//   "NOMADPK1" | header size (u32 LE, 64) | firmware size (u32 LE) | interface size (u32 LE)
//   | zero padding to 64 bytes
//   | the .nomadfw, exactly as on its own (none when the firmware size is 0)
//   | the interface: "NOMADUI1" | list size (u32 LE) | list JSON | each file's bytes, in list order
// The list: {"format":1,"build":"...","files":[{"path","size","sha256"}],"remove":["/path",...]}
//
// It arrives through the firmware upload, behind the admin sign-in (never through the WiFi Mode
// download, whose certificate isn't checked): NomadFirmware.h's writer hands every byte past the
// header to the firmware writer or to here. Each interface file is compared with the card's copy;
// only a missing or different one is written, beside the original as P.nomad-new (NomadUpdate.h's
// convention), and kept only if its SHA-256 matches the list. Nothing on the card changes until
// the whole pack has checked out.
//
// Then, with new firmware in the pack: nothing more until that firmware has restarted and kept
// itself (NomadFirmware.h fwKeep). If it rolls back, the old firmware keeps its old pages. With no
// firmware, or the firmware already running, the files go in at once. Going in runs on a task of
// its own (hundreds of swaps take a minute or more): the paths are journalled (NomadUpdate.h, so a
// power cut finishes the job at the next start), each file swapped in, the list's removals
// deleted, and /.system-index/interface.json says which build the card now holds. A file that
// couldn't go in leaves the list where it is, and the next start tries again. Only interface
// paths are ever written or removed (nomadUpdatablePath).
//
// Memory: the list is parsed with an allocator that keeps ArduinoJson's nodes and strings in PSRAM
// (ArduinoJson 7 always copies strings; it has no zero-copy mode), and the paths are copied into
// one PSRAM block the pack owns; hashes are 32 bytes each. ~900 small Strings would otherwise sit in
// internal RAM, which the WiFi driver and the films need.
//
// The interface isn't signed: each file has to match the list's hash, as with the admin page's
// interface update; the firmware inside keeps its own signature.

#ifndef NOMAD_PACK_H
#define NOMAD_PACK_H

#include <Arduino.h>
#include <ArduinoJson.h>
#include <mbedtls/sha256.h>
#include <vector>
#include "NomadSD.h"

static const uint32_t PK_HEADER = 64;
static const uint32_t PK_LIST_MAX = 1024 * 1024;   // the list JSON: ~110 bytes a file
static const uint32_t PK_CARD_WAIT_MS = 30000;     // not the network task: wait out a scan
static const char *const NOMAD_PACK_PENDING = "/.system-index/pack-pending.json";
static const char *const NOMAD_INTERFACE_FILE = "/.system-index/interface.json";

struct PkFile { const char *path; uint8_t sha[32]; uint32_t size; };

// ArduinoJson's memory in PSRAM (internal if PSRAM can't give it)
struct PkPsramAlloc : ArduinoJson::Allocator {
  void *allocate(size_t n) override {
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
  }
  void deallocate(void *p) override { free(p); }
  void *reallocate(void *p, size_t n) override {
    void *q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return q ? q : heap_caps_realloc(p, n, MALLOC_CAP_8BIT);
  }
};
static PkPsramAlloc g_pkJsonAlloc;

enum PkPhase : uint8_t { PK_HEAD, PK_FW, PK_UI_HEAD, PK_UI_LIST, PK_UI_FILES, PK_DONE };

struct PkState {
  bool active = false;                 // this upload is a pack
  PkPhase phase = PK_HEAD;
  uint32_t fwLen = 0, uiLen = 0;
  uint32_t partAt = 0;                 // bytes taken of the current part
  uint8_t head[PK_HEADER];
  uint32_t headHave = 0;
  uint8_t uiHead[12];
  uint32_t listLen = 0, listHave = 0;
  char *list = nullptr;                // PSRAM: the list as received, freed once parsed
  char *names = nullptr;               // PSRAM: every path, the build and removals, NUL-separated
  size_t namesUsed = 0;
  std::vector<PkFile> files;
  std::vector<const char *> remove;
  const char *build = "";
  size_t fi = 0;                       // the file being received
  uint32_t fileHave = 0;
  bool fileSkip = false;               // the card already has it
  File out;
  mbedtls_sha256_context ctx;
  bool ctxOn = false;
  std::vector<uint16_t> staged;        // indexes into files: checked P.nomad-new files
  uint32_t skipped = 0;
  bool fwSame = false;                 // the pack's firmware is the one running
};
static PkState g_pk;

// The last pack's result, for the admin page. Written by the PackCommit task and read on the
// network task, so a fixed buffer copied under a lock (a String could be freed mid-copy).
static char g_pkResultBuf[200] = "";
static portMUX_TYPE g_pkResultMux = portMUX_INITIALIZER_UNLOCKED;
static void pkSetResult(const String &s) {
  portENTER_CRITICAL(&g_pkResultMux);
  strlcpy(g_pkResultBuf, s.c_str(), sizeof g_pkResultBuf);
  portEXIT_CRITICAL(&g_pkResultMux);
}
static String nomadPackResult() {
  char b[sizeof g_pkResultBuf];
  portENTER_CRITICAL(&g_pkResultMux);
  memcpy(b, g_pkResultBuf, sizeof b);
  portEXIT_CRITICAL(&g_pkResultMux);
  return String(b);
}
static volatile bool g_pkCommitting = false;

static uint32_t pkU32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static bool pkLock() { return !sdMutex || xSemaphoreTake(sdMutex, pdMS_TO_TICKS(PK_CARD_WAIT_MS)) == pdTRUE; }
static void pkUnlock() { if (sdMutex) xSemaphoreGive(sdMutex); }

static int pkNibble(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static bool pkHex32(const char *hex, uint8_t out[32]) {
  if (!hex || strlen(hex) != 64) return false;
  for (int i = 0; i < 32; i++) {
    const int a = pkNibble(hex[2 * i]), b = pkNibble(hex[2 * i + 1]);
    if (a < 0 || b < 0) return false;
    out[i] = (uint8_t)(a << 4 | b);
  }
  return true;
}

static void pkCloseOut() {
  if (g_pk.out) { const bool l = pkLock(); g_pk.out.close(); if (l) pkUnlock(); }
  if (g_pk.ctxOn) { mbedtls_sha256_free(&g_pk.ctx); g_pk.ctxOn = false; }
}

// one card removal at a time, so films and pages get the card in between
static void pkRemoveStaged(const char *path) {
  if (!pkLock()) return;
  SD_MMC.remove(String(path) + NOMAD_STAGE_SUFFIX);
  pkUnlock();
  vTaskDelay(1);
}

// a pack that failed or was dropped: its staged files go, the card is as it was
static void pkReset(bool removeStaged) {
  pkCloseOut();
  if (removeStaged) {
    for (uint16_t i : g_pk.staged) pkRemoveStaged(g_pk.files[i].path);
    if (g_pk.fi < g_pk.files.size() && !g_pk.fileSkip && g_pk.fileHave) pkRemoveStaged(g_pk.files[g_pk.fi].path);
  }
  if (g_pk.list) { free(g_pk.list); g_pk.list = nullptr; }
  if (g_pk.names) { free(g_pk.names); g_pk.names = nullptr; }
  g_pk = PkState();
}

// the card's copy is the listed file: same size and SHA-256 (the card let go between chunks)
static bool pkCardHas(const PkFile &f) {
  static uint8_t *buf = nullptr;
  if (!buf) buf = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf || !pkLock()) return false;
  File c = SD_MMC.open(f.path, FILE_READ);
  bool same = c && !c.isDirectory() && (uint32_t)c.size() == f.size;
  pkUnlock();
  if (same) {
    mbedtls_sha256_context x;
    mbedtls_sha256_init(&x);
    mbedtls_sha256_starts(&x, 0);
    for (;;) {
      if (!pkLock()) { same = false; break; }
      const int n = c.read(buf, 4096);
      pkUnlock();
      if (n <= 0) break;
      mbedtls_sha256_update(&x, buf, n);
    }
    uint8_t d[32];
    mbedtls_sha256_finish(&x, d);
    mbedtls_sha256_free(&x);
    same = same && memcmp(d, f.sha, 32) == 0;
  }
  if (c) { const bool l = pkLock(); c.close(); if (l) pkUnlock(); }
  return same;
}

// a copy kept in the pack's names block (sized to the list, which holds every string once)
static const char *pkKeep(const char *src) {
  const size_t n = strlen(src) + 1;
  if (!g_pk.names || g_pk.namesUsed + n > g_pk.listLen + 1) return "";
  char *dst = g_pk.names + g_pk.namesUsed;
  memcpy(dst, src, n);
  g_pk.namesUsed += n;
  return dst;
}

// The list is in: parse it (ArduinoJson's memory in PSRAM), keep the strings, check it
static bool pkTakeList(String &why) {
  g_pk.names = (char *)heap_caps_malloc(g_pk.listLen + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_pk.names) { why = "Not enough memory for the interface list."; return false; }
  g_pk.namesUsed = 0;
  JsonDocument d(&g_pkJsonAlloc);
  if (deserializeJson(d, g_pk.list, g_pk.listLen)) { why = "The interface list in the update file is unreadable."; return false; }
  free(g_pk.list); g_pk.list = nullptr;   // parsed: the document holds its own copy
  if ((d["format"] | 0) != 1) { why = "The update file's interface is a newer format than this firmware reads."; return false; }
  g_pk.build = pkKeep(d["build"] | "");
  JsonArray files = d["files"].as<JsonArray>();
  g_pk.files.reserve(files.size());
  uint64_t bytes = 0;
  for (JsonObject f : files) {
    PkFile p;
    const char *path = f["path"] | "";
    p.size = f["size"] | 0u;
    if (!nomadUpdatablePath(String(path)) || !pkHex32(f["sha256"] | "", p.sha)) { why = String("The update file names a file it can't write (") + path + ")."; return false; }
    p.path = pkKeep(path);
    bytes += p.size;
    g_pk.files.push_back(p);
  }
  for (JsonVariant v : d["remove"].as<JsonArray>()) {
    const char *p = v | "";
    if (nomadUpdatablePath(String(p))) g_pk.remove.push_back(pkKeep(p));
  }
  if (bytes + 12 + g_pk.listLen != g_pk.uiLen) { why = "The update file's interface doesn't add up. It may be cut short."; return false; }
  // room for every file staged beside its original, with a little to spare
  if (cachedTotalBytes && cachedTotalBytes > cachedUsedBytes &&
      cachedTotalBytes - cachedUsedBytes < bytes + 8ULL * 1024 * 1024) {
    why = "The card needs " + String((unsigned long)((bytes >> 20) + 8)) + " MB free for the interface files.";
    return false;
  }
  return true;
}

// the next file starts: is it already on the card, else open its staged copy
static bool pkStartFile(String &why) {
  const PkFile &f = g_pk.files[g_pk.fi];
  g_pk.fileHave = 0;
  g_pk.fileSkip = pkCardHas(f);
  if (g_pk.fileSkip) return true;
  if (!pkLock()) { why = "The card was busy too long."; return false; }
  const String path(f.path);
  const int slash = path.lastIndexOf('/');
  if (slash > 0 && !SD_MMC.exists(path.substring(0, slash))) SD_MMC.mkdir(path.substring(0, slash));
  SD_MMC.remove(path + NOMAD_STAGE_SUFFIX);
  g_pk.out = SD_MMC.open(path + NOMAD_STAGE_SUFFIX, FILE_WRITE);
  pkUnlock();
  if (!g_pk.out) { why = "Couldn't write " + path + " on the card."; return false; }
  mbedtls_sha256_init(&g_pk.ctx);
  mbedtls_sha256_starts(&g_pk.ctx, 0);
  g_pk.ctxOn = true;
  return true;
}

static bool pkEndFile(String &why) {
  const PkFile &f = g_pk.files[g_pk.fi];
  if (g_pk.fileSkip) { g_pk.skipped++; }
  else {
    uint8_t d[32];
    mbedtls_sha256_finish(&g_pk.ctx, d);
    pkCloseOut();
    g_pk.staged.push_back((uint16_t)g_pk.fi);   // listed first, so a failure below removes it too
    if (memcmp(d, f.sha, 32) != 0) { why = String(f.path) + " in the update file is damaged."; return false; }
  }
  g_pk.fi++;
  return true;
}

static bool pkNextFiles(String &why) {
  while (g_pk.fi < g_pk.files.size() && g_pk.files[g_pk.fi].size == 0) {   // empty files: no bytes to wait for
    if (!pkStartFile(why) || !pkEndFile(why)) return false;
  }
  return g_pk.fi >= g_pk.files.size() || pkStartFile(why);
}

// Bytes of the interface part, in order. False with *why set on a failure.
static bool pkFeedUi(const uint8_t *data, size_t len, String &why) {
  while (len) {
    if (g_pk.phase == PK_UI_HEAD) {
      const size_t n = min((size_t)(12 - g_pk.partAt), len);
      memcpy(g_pk.uiHead + g_pk.partAt, data, n);
      g_pk.partAt += n; data += n; len -= n;
      if (g_pk.partAt < 12) continue;
      if (memcmp(g_pk.uiHead, "NOMADUI1", 8) != 0) { why = "The update file's interface part is damaged."; return false; }
      g_pk.listLen = pkU32(g_pk.uiHead + 8);
      if (!g_pk.listLen || g_pk.listLen > PK_LIST_MAX) { why = "The update file's interface list is the wrong size."; return false; }
      g_pk.list = (char *)heap_caps_malloc(g_pk.listLen + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!g_pk.list) { why = "Not enough memory for the interface list."; return false; }
      g_pk.listHave = 0;
      g_pk.phase = PK_UI_LIST;
    } else if (g_pk.phase == PK_UI_LIST) {
      const size_t n = min((size_t)(g_pk.listLen - g_pk.listHave), len);
      memcpy(g_pk.list + g_pk.listHave, data, n);
      g_pk.listHave += n; data += n; len -= n;
      if (g_pk.listHave < g_pk.listLen) continue;
      g_pk.list[g_pk.listLen] = 0;
      if (!pkTakeList(why)) return false;
      g_pk.phase = PK_UI_FILES;
      g_pk.fi = 0;
      if (!pkNextFiles(why)) return false;
    } else if (g_pk.phase == PK_UI_FILES) {
      if (g_pk.fi >= g_pk.files.size()) { why = "The update file is longer than its interface list."; return false; }
      const PkFile &f = g_pk.files[g_pk.fi];
      const size_t n = min((size_t)(f.size - g_pk.fileHave), len);
      if (!g_pk.fileSkip) {
        mbedtls_sha256_update(&g_pk.ctx, data, n);
        if (!pkLock()) { why = "The card was busy too long."; return false; }
        const size_t w = g_pk.out.write(data, n);
        pkUnlock();
        if (w != n) { why = String("Writing ") + f.path + " failed. The card may be full."; return false; }
      }
      g_pk.fileHave += n; data += n; len -= n;
      if (g_pk.fileHave < f.size) continue;
      if (!pkEndFile(why) || !pkNextFiles(why)) return false;
    } else {
      why = "The update file is longer than it says.";
      return false;
    }
  }
  return true;
}

// a JSON string, for the hand-written files below (paths are clean, but quotes and backslashes
// are escaped all the same)
static void pkJsonStr(File &f, const char *s) {
  f.write('"');
  for (; *s; s++) { if (*s == '"' || *s == '\\') f.write('\\'); f.write((uint8_t)*s); }
  f.write('"');
}

// The whole interface checked out: write down what goes in, for now or after the restart.
// forFirmware: the version that puts it in ("" = whoever is running, now). Written by hand, so no
// JSON document holds hundreds of paths.
enum { PK_PENDING_NONE = 0, PK_PENDING_OK = 1, PK_PENDING_BAD = -1, PK_PENDING_UNREAD = -2 };
static int pkReadPending(char **buf, JsonDocument &d);
static bool pkWritePendingFile(const char *forFirmware);
static bool pkWritePending(const char *forFirmware) {
  if (!pkWritePendingFile(forFirmware)) return false;
  // read it back: File::write never reports a short write (getWriteError stays 0)
  char *buf = nullptr;
  JsonDocument d(&g_pkJsonAlloc);
  const bool ok = pkReadPending(&buf, d) == PK_PENDING_OK && d["files"].as<JsonArray>().size() == g_pk.staged.size() &&
                  d["remove"].as<JsonArray>().size() == g_pk.remove.size();
  if (buf) free(buf);
  return ok;
}
static bool pkWritePendingFile(const char *forFirmware) {
  if (!pkLock()) return false;
  if (!SD_MMC.exists("/.system-index")) SD_MMC.mkdir("/.system-index");
  SD_MMC.remove(NOMAD_PACK_PENDING);
  File f = SD_MMC.open(NOMAD_PACK_PENDING, FILE_WRITE);
  bool ok = (bool)f;
  if (f) {
    f.print("{\"build\":"); pkJsonStr(f, g_pk.build);
    f.print(",\"for\":"); pkJsonStr(f, forFirmware);
    f.print(",\"files\":[");
    for (size_t i = 0; i < g_pk.staged.size(); i++) { if (i) f.write(','); pkJsonStr(f, g_pk.files[g_pk.staged[i]].path); }
    f.print("],\"remove\":[");
    for (size_t i = 0; i < g_pk.remove.size(); i++) { if (i) f.write(','); pkJsonStr(f, g_pk.remove[i]); }
    f.print("]}");
    f.close();
  }
  pkUnlock();
  return ok;
}

static String nomadInterfaceBuild() {
  String b;
  if (!nomadUpdLock()) return b;   // asked by the admin page on the network task: its short wait
  File f = SD_MMC.open(NOMAD_INTERFACE_FILE, FILE_READ);
  if (f) {
    JsonDocument d;
    if (!deserializeJson(d, f)) b = String((const char *)(d["build"] | ""));
    f.close();
  }
  if (sdMutex) xSemaphoreGive(sdMutex);
  return b;
}

// The pending file, read into PSRAM and parsed (ArduinoJson copies what it needs; the caller frees *buf).
// PK_PENDING_BAD only for a file read whole that isn't a list (cut short by a power cut while it
// was written); a busy card, a short read or no memory is PK_PENDING_UNREAD and keeps the file.
static int pkReadPending(char **buf, JsonDocument &d) {
  *buf = nullptr;
  if (!pkLock()) return PK_PENDING_UNREAD;
  File pf = SD_MMC.open(NOMAD_PACK_PENDING, FILE_READ);
  const size_t n = pf ? pf.size() : 0;
  int r = PK_PENDING_NONE;
  if (pf && n >= PK_LIST_MAX) r = PK_PENDING_BAD;
  else if (pf && n) {
    *buf = (char *)heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!*buf) r = PK_PENDING_UNREAD;
    else if (pf.read((uint8_t *)*buf, n) != (int)n) { (*buf)[0] = 0; r = PK_PENDING_UNREAD; }
    else { (*buf)[n] = 0; r = PK_PENDING_OK; }
  }
  if (pf) pf.close();
  pkUnlock();
  if (r != PK_PENDING_OK) return r;
  const DeserializationError e = deserializeJson(d, *buf);
  if (e == DeserializationError::NoMemory) return PK_PENDING_UNREAD;
  return e ? PK_PENDING_BAD : PK_PENDING_OK;
}

static void pkRemovePending() {
  if (!pkLock()) return;
  SD_MMC.remove(NOMAD_PACK_PENDING);
  pkUnlock();
}

// A pack left from an earlier upload that never went in (dropped, or replaced by a new upload):
// its staged files and its list go, but only one written down for a firmware that isn't
// running. One for the running firmware (proving, or a power cut beat it in) or for "now" is
// put in by the next commit, never thrown away.
static void nomadPackDropStale() {
  if (g_pkCommitting) return;
  char *buf = nullptr;
  JsonDocument d(&g_pkJsonAlloc);
  if (pkReadPending(&buf, d) == PK_PENDING_OK) {
    const char *forFw = d["for"] | "";
    if (*forFw && strcmp(forFw, NOMAD_FW_VERSION) != 0) {
      for (JsonVariant v : d["files"].as<JsonArray>()) { const char *p = v | ""; if (nomadUpdatablePath(String(p))) pkRemoveStaged(p); }
      pkRemovePending();
    }
  }
  if (buf) free(buf);
}

// Put a written-down interface in. Its own task (nomadPackCommitStart): hundreds of swaps take a
// minute or more, too long for loop()'s heartbeat or the firmware lock.
static void nomadPackCommitWork() {
  char *buf = nullptr;
  JsonDocument d(&g_pkJsonAlloc);
  const int got = pkReadPending(&buf, d);
  if (got != PK_PENDING_OK) {
    // not a list (cut short before the swaps began, so nothing to finish): it goes. Unread (busy
    // card, short read, no memory): it stays for the next start.
    if (got == PK_PENDING_BAD) pkRemovePending();
    if (got == PK_PENDING_UNREAD) webLogf("warning", "Couldn't read the update's file list; Nomad tries again at the next start.");
    if (buf) free(buf);
    return;
  }
  const String forFw = String((const char *)(d["for"] | ""));
  const String build = String((const char *)(d["build"] | ""));
  JsonArray files = d["files"].as<JsonArray>(), removes = d["remove"].as<JsonArray>();
  // staged for a firmware that isn't the one running (it rolled back, or another came after):
  // those pages aren't for this firmware, so they go and the card keeps what it has
  if (forFw.length() && forFw != NOMAD_FW_VERSION) {
    for (JsonVariant v : files) { const char *p = v | ""; if (nomadUpdatablePath(String(p))) pkRemoveStaged(p); }
    pkRemovePending();
    free(buf);
    webLogf("info", "Interface %s was for firmware %s, not this %s: left out", build.c_str(), forFw.c_str(), NOMAD_FW_VERSION);
    return;
  }
  // the journal first, written straight from the list: a power cut from here on is finished by
  // nomadUpdateRecover at the next start
  if (pkLock()) {
    File j = SD_MMC.open(NOMAD_UPDATE_JOURNAL, FILE_WRITE);
    if (j) { for (JsonVariant v : files) { j.print((const char *)(v | "")); j.print('\n'); } j.close(); }
    pkUnlock();
  }
  g_pkUnsettled = true;   // tagged scripts aren't cached for good until every file is in
  int put = 0, already = 0, failed = 0, gone = 0;
  // scripts, styles and the rest before the pages: a page that goes in only finds new files
  for (int pages = 0; pages < 2; pages++) {
    for (JsonVariant v : files) {
      const String p = String((const char *)(v | ""));
      if (!nomadUpdatablePath(p) || p.endsWith(".html") != (bool)pages) continue;
      if (!pkLock()) { failed++; continue; }
      if (nomadSwapIn(p)) put++;
      else if (!SD_MMC.exists(p + NOMAD_STAGE_SUFFIX) && SD_MMC.exists(p)) already++;   // in place before (a re-run)
      else failed++;
      pkUnlock();
      vTaskDelay(1);
    }
  }
  for (JsonVariant v : removes) {
    const String p = String((const char *)(v | ""));
    if (!nomadUpdatablePath(p) || !pkLock()) continue;
    if (SD_MMC.exists(p) && SD_MMC.remove(p)) gone++;
    pkUnlock();
  }
  if (pkLock()) {
    SD_MMC.remove(NOMAD_UPDATE_JOURNAL);
    if (!failed) {
      SD_MMC.remove(NOMAD_INTERFACE_FILE);
      File f = SD_MMC.open(NOMAD_INTERFACE_FILE, FILE_WRITE);
      if (f) { f.print("{\"build\":"); pkJsonStr(f, build.c_str()); f.print(",\"firmware\":\"" NOMAD_FW_VERSION "\"}"); f.close(); }
      SD_MMC.remove(NOMAD_PACK_PENDING);   // a failure keeps it: the next start tries again
    }
    pkUnlock();
  }
  free(buf);
  auto nFiles = [](int n) { return String(n) + (n == 1 ? " file" : " files"); };
  const String result = failed ? "Interface " + build + ": " + nFiles(put + already) + " updated, " + String(failed) + " couldn't be. Nomad tries again at the next start."
                               : "Interface " + build + ": " + nFiles(put + already) + " updated" + (gone ? ", " + String(gone) + " removed" : "");
  if (!failed) g_pkUnsettled = false;
  pkSetResult(result);
  webLogf(failed ? "warning" : "success", "%s", result.c_str());
}

static void nomadPackCommitTask(void *) {
  nomadPackCommitWork();
  g_pkCommitting = false;
  nomadTaskExit();
}

// start putting the written-down interface in, on its own task (a no-op when there is none)
static void nomadPackCommitStart() {
  if (g_pkCommitting) return;
  g_pkCommitting = true;
  if (nomadCreateTask(nomadPackCommitTask, "PackCommit", 8 * 1024, nullptr, 1, nullptr, 1) != pdPASS) g_pkCommitting = false;
}

// setup(), after nomadUpdateRecover(): an interface written down for the firmware now running,
// which kept itself but lost power before putting it in
static void nomadPackBoot(bool proving) {
  if (!proving) nomadPackCommitStart();
}

#endif  // NOMAD_PACK_H
