// NomadGzCache.h - gzipped copies of the library indexes, kept in PSRAM (S3 and P4).
//
// An index is newline-delimited JSON and gzips to 9-18% of its size (Music 682 KB -> 118 KB,
// Shows 288 KB -> 44 KB, measured on the 1 TB card 2026-12-01). Every phone that opens a
// library page pulls the whole index, so with several phones and films playing that is the
// difference between megabytes and a few hundred kilobytes of airtime.
//
// The S3's and P4's ROMs carry miniz's deflate encoder (tdefl_*, esp32s3/esp32p4.rom.ld), so
// this costs no flash. A background task reads the index off the card in 16 KB aligned pieces, compresses it
// into PSRAM and keeps it under the file's path and ETag; the index route serves that copy to
// any browser that accepts gzip. Until the copy exists the route serves the plain file and
// queues the job. A changed index has a new ETag and simply misses. Hot indexes are then
// answered from RAM, without touching the card the films are reading.

#ifndef NOMAD_GZ_CACHE_H
#define NOMAD_GZ_CACHE_H

#if CONFIG_IDF_TARGET_ESP32S3

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_rom_crc.h>
#include <miniz.h>
#include <map>
#include <memory>
#include "NomadSD.h"

#ifndef NOMAD_GZ_CACHE_MAX
#define NOMAD_GZ_CACHE_MAX (1536u * 1024u)   // the archive reader keeps most of its 8 MB
#endif
#ifndef NOMAD_GZ_MAX_SOURCE
#define NOMAD_GZ_MAX_SOURCE (8u * 1024u * 1024u)  // an index bigger than this is served plain
#endif

struct NomadGzBlob {
  uint8_t *data = nullptr;
  size_t len = 0;
  size_t plain = 0;
  ~NomadGzBlob() { if (data) heap_caps_free(data); }
};

struct NomadGzSlot {
  String etag;
  std::shared_ptr<NomadGzBlob> blob;
  uint32_t lastUse = 0;
};

static std::map<String, NomadGzSlot> s_gzCache;   // by card path
static size_t s_gzBytes = 0;
static SemaphoreHandle_t s_gzMutex = nullptr;
static QueueHandle_t s_gzQueue = nullptr;
static volatile uint32_t g_gzServed = 0, g_gzBuilt = 0, g_gzFailed = 0, g_gzSavedBytes = 0;

struct NomadGzJob {
  char path[160];
  char etag[64];
};

// The copy for `path` if it was made from the index whose ETag is `etag`.
static std::shared_ptr<NomadGzBlob> nomadGzGet(const String &path, const String &etag) {
  if (!s_gzMutex || !etag.length()) return nullptr;
  std::shared_ptr<NomadGzBlob> out;
  xSemaphoreTake(s_gzMutex, portMAX_DELAY);
  auto it = s_gzCache.find(path);
  if (it != s_gzCache.end() && it->second.etag == etag) {
    it->second.lastUse = millis();
    out = it->second.blob;
  }
  xSemaphoreGive(s_gzMutex);
  return out;
}

// Ask for a copy. Cheap and safe to call on every miss: a full queue just drops the request.
// Builds asked for and not finished, and builds that failed in the last minute. A page load
// asks for the same file several times, and a failed build (card busy for 2 s, no memory) used
// to be queued again by every request: each one a full card re-read while films play
// (review, 2026-12-02). 16 entries, by path+ETag hash; a full table forgets the oldest.
struct NomadGzRecent { uint32_t key; uint32_t ms; bool failed; };
static NomadGzRecent s_gzRecent[16];
static portMUX_TYPE s_gzRecentMux = portMUX_INITIALIZER_UNLOCKED;
static const uint32_t NOMAD_GZ_RETRY_MS = 60000;
static uint32_t nomadGzKey(const char *path, const char *etag) {
  uint32_t h = 2166136261u;
  for (const char *c = path; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
  h = (h ^ '|') * 16777619u;
  for (const char *c = etag; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
  return h ? h : 1;
}
// true: go ahead and queue it (and it is now marked as asked for)
static bool nomadGzRecentClaim(uint32_t key) {
  const uint32_t now = millis();
  int slot = 0;
  bool go = true;
  portENTER_CRITICAL(&s_gzRecentMux);
  for (int i = 0; i < 16; i++) {
    if (s_gzRecent[i].key == key) {
      if (now - s_gzRecent[i].ms < NOMAD_GZ_RETRY_MS) go = false;
      slot = i;
      break;
    }
    if (now - s_gzRecent[i].ms > now - s_gzRecent[slot].ms || !s_gzRecent[i].key) slot = i;
  }
  if (go) s_gzRecent[slot] = {key, now, false};
  portEXIT_CRITICAL(&s_gzRecentMux);
  return go;
}
static void nomadGzRecentDone(uint32_t key, bool ok) {
  portENTER_CRITICAL(&s_gzRecentMux);
  for (int i = 0; i < 16; i++)
    if (s_gzRecent[i].key == key) {
      if (ok) s_gzRecent[i].key = 0;   // cached now: nomadGzGet answers from here on
      else { s_gzRecent[i].ms = millis(); s_gzRecent[i].failed = true; }
      break;
    }
  portEXIT_CRITICAL(&s_gzRecentMux);
}
static volatile uint32_t g_gzSkipped = 0;   // asks dropped: already queued or failed lately

static void nomadGzWant(const String &path, const String &etag) {
  if (!s_gzQueue || !etag.length() || path.length() >= sizeof(NomadGzJob::path) ||
      etag.length() >= sizeof(NomadGzJob::etag)) return;
  NomadGzJob job;
  strlcpy(job.path, path.c_str(), sizeof job.path);
  strlcpy(job.etag, etag.c_str(), sizeof job.etag);
  const uint32_t key = nomadGzKey(job.path, job.etag);
  if (!nomadGzRecentClaim(key)) { g_gzSkipped++; return; }
  if (xQueueSend(s_gzQueue, &job, 0) != pdTRUE) nomadGzRecentDone(key, false);
}

struct NomadGzOut {
  uint8_t *buf;
  size_t len, cap;
  bool failed;
};

static mz_bool nomadGzPut(const void *p, int n, void *user) {
  NomadGzOut *o = (NomadGzOut *)user;
  if (o->failed) return MZ_FALSE;
  if (o->len + (size_t)n > o->cap) {
    size_t cap = o->cap * 2;
    while (cap < o->len + (size_t)n) cap *= 2;
    uint8_t *b = (uint8_t *)heap_caps_realloc(o->buf, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) { o->failed = true; return MZ_FALSE; }
    o->buf = b;
    o->cap = cap;
  }
  memcpy(o->buf + o->len, p, n);
  o->len += n;
  return MZ_TRUE;
}

static void nomadGzEvictTo(size_t room) {
  // oldest first, until `room` more bytes fit
  while (s_gzBytes + room > NOMAD_GZ_CACHE_MAX && !s_gzCache.empty()) {
    auto oldest = s_gzCache.begin();
    for (auto it = s_gzCache.begin(); it != s_gzCache.end(); ++it)
      if (it->second.lastUse < oldest->second.lastUse) oldest = it;
    s_gzBytes -= oldest->second.blob ? oldest->second.blob->len : 0;
    s_gzCache.erase(oldest);
  }
}

// Compress one index into a new blob. False on any failure; nothing is cached then.
static bool nomadGzBuild(const NomadGzJob &job) {
  {
    // already made from this ETag (two pages asked at once)
    if (nomadGzGet(String(job.path), String(job.etag))) return true;
  }
  NomadFile64 f;
  uint64_t size = 0;
  if (sdMutex && xSemaphoreTake(sdMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
  const bool opened = f.open(job.path);
  if (opened) size = f.size();
  if (sdMutex) xSemaphoreGive(sdMutex);
  if (!opened) return false;
  bool ok = size > 0 && size <= NOMAD_GZ_MAX_SOURCE;
  // the S3's SDMMC can't DMA into PSRAM: whole sectors into a small internal buffer, only while building
  // and only with room to spare above the film fills' reserve; otherwise fail now and try again
  // in a minute (nomadGzRecentDone)
  const size_t CHUNK = 4096;
  if (ok && heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) < g_fillDmaReserve + 8192 + CHUNK) ok = false;
  uint8_t *in = ok ? (uint8_t *)heap_caps_aligned_alloc(64, CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) : nullptr;
  tdefl_compressor *d = ok ? (tdefl_compressor *)heap_caps_malloc(sizeof(tdefl_compressor), MALLOC_CAP_SPIRAM) : nullptr;
  NomadGzOut out = {nullptr, 0, 0, false};
  if (in && d) {
    out.cap = (size_t)size / 4 + 1024;
    out.buf = (uint8_t *)heap_caps_malloc(out.cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
  ok = ok && in && d && out.buf;
  uint32_t crc = 0;
  if (ok) {
    static const uint8_t hdr[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3};   // gzip, deflate, no name, Unix
    nomadGzPut(hdr, sizeof hdr, &out);
    // 128 probes is miniz's level 6; raw deflate, gzip framing is ours
    ok = tdefl_init(d, nomadGzPut, &out, 128) == TDEFL_STATUS_OKAY;
  }
  uint64_t pos = 0;
  while (ok && pos < size) {
    if (sdMutex && xSemaphoreTake(sdMutex, pdMS_TO_TICKS(2000)) != pdTRUE) { ok = false; break; }
    const size_t got = f.readAt(pos, in, CHUNK);
    if (sdMutex) xSemaphoreGive(sdMutex);
    if (got == 0) { ok = false; break; }
    pos += got;
    crc = esp_rom_crc32_le(crc, in, got);
    const tdefl_status st = tdefl_compress_buffer(d, in, got, pos >= size ? TDEFL_FINISH : TDEFL_NO_FLUSH);
    if (pos >= size ? st != TDEFL_STATUS_DONE : st != TDEFL_STATUS_OKAY) ok = false;
    vTaskDelay(1);   // let the card and the web server in between pieces
  }
  if (sdMutex) xSemaphoreTake(sdMutex, portMAX_DELAY);
  f.close();
  if (sdMutex) xSemaphoreGive(sdMutex);
  if (ok && !out.failed) {
    const uint32_t isize = (uint32_t)size;
    const uint8_t tail[8] = {(uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24),
                             (uint8_t)isize, (uint8_t)(isize >> 8), (uint8_t)(isize >> 16), (uint8_t)(isize >> 24)};
    nomadGzPut(tail, sizeof tail, &out);
  }
  if (in) heap_caps_free(in);
  if (d) heap_caps_free(d);
  if (!ok || out.failed) {
    if (out.buf) heap_caps_free(out.buf);
    return false;
  }
  // give back what the doubling left over, so the cache cap counts what is really held
  if (out.cap > out.len + 256) {
    uint8_t *b = (uint8_t *)heap_caps_realloc(out.buf, out.len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (b) { out.buf = b; out.cap = out.len; }
  }
  auto blob = std::make_shared<NomadGzBlob>();
  blob->data = out.buf;
  blob->len = out.len;
  blob->plain = (size_t)size;
  xSemaphoreTake(s_gzMutex, portMAX_DELAY);
  auto old = s_gzCache.find(String(job.path));
  if (old != s_gzCache.end()) { s_gzBytes -= old->second.blob ? old->second.blob->len : 0; s_gzCache.erase(old); }
  nomadGzEvictTo(blob->len);
  NomadGzSlot slot;
  slot.etag = job.etag;
  slot.blob = blob;
  slot.lastUse = millis();
  s_gzCache[String(job.path)] = slot;
  s_gzBytes += blob->len;
  xSemaphoreGive(s_gzMutex);
  return true;
}

String indexEtag(const String &fullPath);   // JcorpNomadProject.ino
extern const char *INDEX_DIR;

// The bucket indexes, made once the boot has settled, so the first visitor gets them gzipped too.
static void nomadGzWarm() {
  static const char *const kBuckets[] = {"Movies", "Shows", "Music", "Books", "Gallery", "Files",
                                         "Games", "Cookbook", "Workshop"};
  for (const char *b : kBuckets) {
    NomadGzJob job;
    const String path = String(INDEX_DIR) + "/" + b + ".index.ndjson";
    const String etag = indexEtag(path);
    if (!etag.length() || path.length() >= sizeof job.path || etag.length() >= sizeof job.etag) continue;
    strlcpy(job.path, path.c_str(), sizeof job.path);
    strlcpy(job.etag, etag.c_str(), sizeof job.etag);
    if (nomadGzBuild(job)) g_gzBuilt++; else g_gzFailed++;
  }
}

static void nomadGzTask(void *) {
  NomadGzJob job;
  if (xQueueReceive(s_gzQueue, &job, pdMS_TO_TICKS(30000)) == pdTRUE) {   // a visitor first
    const bool ok = nomadGzBuild(job);
    if (ok) g_gzBuilt++; else g_gzFailed++;
    nomadGzRecentDone(nomadGzKey(job.path, job.etag), ok);
  }
  nomadGzWarm();
  for (;;) {
    if (xQueueReceive(s_gzQueue, &job, portMAX_DELAY) != pdTRUE) continue;
    const bool ok = nomadGzBuild(job);
    if (ok) g_gzBuilt++; else g_gzFailed++;
    nomadGzRecentDone(nomadGzKey(job.path, job.etag), ok);
  }
}

static void nomadGzBegin() {
  if (s_gzMutex) return;
  s_gzMutex = xSemaphoreCreateMutex();
  // in PSRAM: 32 jobs of 224 B would hold 7 KB of internal RAM for good (review, 2026-12-02)
  s_gzQueue = xQueueCreateWithCaps(32, sizeof(NomadGzJob), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   // a page load asks for about ten files
  if (!s_gzMutex || !s_gzQueue) return;
  // 16 KB, in PSRAM (nomadCreateTask): the ROM deflate keeps its Huffman tables on the stack
  // (6 KB overflowed, 2026-12-01)
  nomadCreateTask(nomadGzTask, "gzidx", 16384, nullptr, 1, nullptr, 0);
}

// Serve the gzipped copy if the browser takes gzip and one exists for this ETag; otherwise ask
// for one and return false so the caller serves the plain file.
static bool nomadGzServe(AsyncWebServerRequest *request, const String &path, const String &etag,
                         const char *mime, const char *cacheControl, bool cors = false) {
  if (!etag.length()) return false;
  if (!request->hasHeader("Accept-Encoding") || request->header("Accept-Encoding").indexOf("gzip") < 0) return false;
  std::shared_ptr<NomadGzBlob> blob = nomadGzGet(path, etag);
  if (!blob) { nomadGzWant(path, etag); return false; }
  AsyncWebServerResponse *r = request->beginResponse(mime, blob->len,
    [blob](uint8_t *buf, size_t maxLen, size_t index) -> size_t {
      if (index >= blob->len) return 0;
      size_t n = blob->len - index;
      if (n > maxLen) n = maxLen;
      memcpy(buf, blob->data + index, n);
      return n;
    });
  if (!r) return false;
  r->addHeader("Content-Encoding", "gzip");
  r->addHeader("Vary", "Accept-Encoding");
  if (cors) r->addHeader("Access-Control-Allow-Origin", "*");   // /assets: same as the plain reply
  r->addHeader("Cache-Control", cacheControl);
  r->addHeader("ETag", etag);
  g_gzServed++;
  g_gzSavedBytes += (uint32_t)(blob->plain - blob->len);
  request->send(r);
  return true;
}

static String nomadGzJson() {
  size_t n = 0, bytes = 0;
  if (s_gzMutex) {
    xSemaphoreTake(s_gzMutex, portMAX_DELAY);
    n = s_gzCache.size();
    bytes = s_gzBytes;
    xSemaphoreGive(s_gzMutex);
  }
  return String("{\"copies\":") + n + ",\"bytes\":" + bytes + ",\"built\":" + g_gzBuilt + ",\"failed\":" + g_gzFailed + ",\"skipped\":" + g_gzSkipped +
         ",\"served\":" + g_gzServed + ",\"savedBytes\":" + g_gzSavedBytes + "}";
}

#endif  // CONFIG_IDF_TARGET_ESP32S3
#endif  // NOMAD_GZ_CACHE_H
