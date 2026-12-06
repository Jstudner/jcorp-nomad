// usb_mode.cpp
#include "boot_mode.h"      // for set_boot_mode()/MEDIA_MODE
#include <USB.h>
#include <USBMSC.h>
#include "NomadSD.h"
#include <esp_heap_caps.h>
#include "soc/rtc_cntl_reg.h"
#define BOOT_BUTTON_PIN 0

// TinyUSB soft connect/disconnect (compiled into the prebuilt core lib).
// Used to re-enumerate once the disk is actually ready, see usb_setup().
extern "C" {
  bool tud_disconnect(void);
  bool tud_connect(void);
}

// USB Mass Storage Class (MSC) object
USBMSC msc;

// SDMMC pin configuration
int clk = 14;
int cmd = 15;
int d0  = 16;
int d1  = 18;
int d2  = 17;
int d3  = 21;
bool onebit = false; // using full 4-bit wiring

// true once the host writes a sector this session. on exit it tells us the card
// changed and needs a rescan (read-only browsing doesnt)
static volatile bool s_usbWroteData = false;

// Callbacks.
// The host moves data in chunks of CFG_TUD_MSC_BUFSIZE (4 KB = 8 sectors, fixed in the core's
// prebuilt TinyUSB). Each chunk is one multi-sector SD command. 8 single-sector commands would
// spend more time on command overhead than on data.
//
// Reads: a card command costs about as much to start as 4 KB costs to move, and the next chunk
// isn't asked for until this one has gone out over USB (12 Mbit/s here). So a read that carries on
// where the last one ended (a file copy) reads 64 KB at once and the next chunks come from RAM.
// A read anywhere else (the FAT, a directory, the bitmap) reads exactly what was asked. Any write
// drops the read-ahead, so a sector is never served older than the card.
#ifndef NOMAD_USB_READ_AHEAD
#define NOMAD_USB_READ_AHEAD 128                  // sectors: 64 KB
#endif
static const uint32_t READ_AHEAD_SECTORS = NOMAD_USB_READ_AHEAD;
static uint8_t *s_ra = nullptr;                   // DMA-capable, allocated in usb_setup()
static uint32_t s_raLba = 0, s_raCount = 0;       // what it holds
static uint32_t s_nextLba = UINT32_MAX;           // where a sequential read would carry on
static uint32_t s_numSectors = 0;
// The computer ejected the drive (SCSI START STOP UNIT with LoEj): back to Media once the
// reply has gone. Windows' "Eject", macOS's Eject and Linux's eject all send it.
static volatile uint32_t s_ejectAt = 0;

static int32_t onWrite(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
  uint32_t secSize = NomadSD.sectorSize();
  if (!secSize || offset != 0 || (bufsize % secSize) != 0) {
    return -1;  // disk error / partial-sector op we don't support
  }
  s_usbWroteData = true;
  s_raCount = 0;
  s_nextLba = UINT32_MAX;
  if (!NomadSD.writeRAWMulti(buffer, lba, bufsize / secSize)) {
    return -1;
  }
  return bufsize;
}

static int32_t onRead(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
  uint32_t secSize = NomadSD.sectorSize();
  if (!secSize || offset != 0 || (bufsize % secSize) != 0) {
    return -1;
  }
  const uint32_t ns = bufsize / secSize;
  const bool sequential = lba == s_nextLba;
  s_nextLba = lba + ns;
  if (s_raCount && lba >= s_raLba && lba + ns <= s_raLba + s_raCount) {
    memcpy(buffer, s_ra + (size_t)(lba - s_raLba) * secSize, bufsize);
    return bufsize;
  }
  if (sequential && s_ra && secSize == 512 && lba < s_numSectors) {
    uint32_t n = READ_AHEAD_SECTORS;
    if (s_numSectors && lba + n > s_numSectors) n = s_numSectors - lba;
    if (n >= ns && NomadSD.readRAWMulti(s_ra, lba, n)) {
      s_raLba = lba;
      s_raCount = n;
      memcpy(buffer, s_ra, bufsize);
      return bufsize;
    }
    s_raCount = 0;   // fall back to reading just this chunk
  }
  if (!NomadSD.readRAWMulti((uint8_t *)buffer, lba, ns)) {
    return -1;
  }
  return bufsize;
}

static bool onStartStop(uint8_t power_condition, bool start, bool load_eject) {
  log_i("Start/Stop power: %u\tstart: %d\teject: %d",
        power_condition, start, load_eject);
  if (load_eject && !start && !s_ejectAt) s_ejectAt = millis() | 1;
  return true;
}

static void usbExitToMedia();
static void usbEventCallback(void*, esp_event_base_t event_base,
                             int32_t event_id, void*) {
  if (event_base == ARDUINO_USB_EVENTS) {
    switch (event_id) {
      case ARDUINO_USB_STOPPED_EVENT:
        // the computer let the drive go (unmounted it, powered it off) > back to Media
        usbExitToMedia();
        break;
      default:
        break;
    }
  }
}

// Back to Media mode. USB mode moved the S3's USB pins to the OTG controller (TinyUSB), and that
// choice sits in RTC_CNTL_USB_CONF_REG, which a restart doesn't clear: a plain esp_restart() left
// the built-in USB serial/JTAG port disconnected until the board lost power, so nothing could
// flash or log over USB after USB mode. This hands the pins back the way the core does before
// download mode (usb_switch_to_cdc_jtag, esp32-hal-tinyusb.c) and restarts.
static void usbExitToMedia() {
  if (s_usbWroteData) {
    set_needs_reindex_flag();
  }
  set_boot_mode(MEDIA_MODE);
  tud_disconnect();
  delay(20);
  CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG, (RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_PAD_ENABLE));
  esp_restart();
}

// USB mode entry points

void usb_setup() {
  Serial.println(">>> USB mode: mounting SD & starting MSC");

  NomadSD.setPins(clk, cmd, d0, d1, d2, d3);
  // raw card init only: MSC shuttles sectors and the host interprets the filesystem, so
  // USB mode works whatever format the card holds, and can never trigger a
  // mount-failure auto-format like SD_MMC could
  if (!NomadSD.beginRaw(false, SDMMC_FREQ_HIGHSPEED)) {
    Serial.println("ERROR: SD card init failed!");
    return;
  }

  s_numSectors = NomadSD.numSectors();
  s_ra = READ_AHEAD_SECTORS ? (uint8_t *)heap_caps_malloc(READ_AHEAD_SECTORS * 512, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) : nullptr;
  if (READ_AHEAD_SECTORS && !s_ra) Serial.println("USB mode: no RAM for read-ahead, reading chunk by chunk");

  // What the computer shows: the drive's SCSI name (8 + 16 characters) and the USB device's
  msc.vendorID("Jcorp");
  msc.productID("Nomad");
  msc.productRevision("1.0");
  USB.manufacturerName("Jcorp");
  USB.productName("Nomad");
  msc.onRead(onRead);
  msc.onWrite(onWrite);
  msc.onStartStop(onStartStop);
  msc.mediaPresent(true);
  msc.begin(NomadSD.numSectors(), NomadSD.sectorSize());

  USB.begin();
  USB.onEvent(usbEventCallback);

  // With CDC-on-boot the USB stack enumerates before setup() runs, when this LUN has no
  // media, geometry or callbacks yet. The host sees an empty card reader and takes its
  // time re-polling, so drop off the bus and come back now that the disk is real.
  tud_disconnect();
  delay(150);
  tud_connect();

  Serial.println("USB Mass Storage ready, waiting for the host.");
}

void usb_loop() {
  delay(25);  // feed WDT; button poll needs no more than this

  // Store "the computer changed the card" as soon as it happens. Pulling the stick out of
  // the computer is a power cut: neither the eject event nor the button below gets to run.
  static bool flagStored = false;
  if (s_usbWroteData && !flagStored) {
    set_needs_reindex_flag();
    flagStored = true;
  }

  // ejected: give the reply ~0.5 s to leave, then back to Media
  if (s_ejectAt && millis() - s_ejectAt > 500) usbExitToMedia();
  if (digitalRead(BOOT_BUTTON_PIN) == LOW) usbExitToMedia();
}
