#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <JPEGDEC.h>

// ---------- USER SETTINGS ----------
const char* WIFI_SSID = "YOUR_SSID";
const char* WIFI_PASS = "YOUR_PASSWORD";
const uint16_t UDP_PORT = 5005;

// ---------- PINS (VSPI) ----------
constexpr int PIN_SCK  = 18;
constexpr int PIN_MOSI = 23;
constexpr int PIN_MISO = 19;
constexpr int PIN_CS   = 15;
constexpr int PIN_DC   = 2;
constexpr int PIN_RST  = 4;
constexpr int PIN_BLK  = 27;

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 _panel;
  lgfx::Bus_SPI _bus;
public:
  LGFX() {
    {
      auto cfg = _bus.config();
      cfg.spi_host    = VSPI_HOST;
      cfg.spi_mode    = 0;
      cfg.freq_write  = 40000000;
      cfg.freq_read   = 16000000;
      cfg.spi_3wire   = false;
      cfg.use_lock    = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = PIN_SCK;
      cfg.pin_mosi = PIN_MOSI;
      cfg.pin_miso = PIN_MISO;
      cfg.pin_dc   = PIN_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs   = PIN_CS;
      cfg.pin_rst  = PIN_RST;
      cfg.pin_busy = -1;
      cfg.panel_width  = 240;
      cfg.panel_height = 320;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable   = true;
      cfg.invert     = false;   // keep whatever worked in Milestone 1
      cfg.rgb_order  = false;   // keep whatever worked in Milestone 1
      cfg.dlen_16bit = false;
      cfg.bus_shared = true;
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

LGFX tft;
JPEGDEC jpeg;
uint16_t* strip[2];     // two 320x16 RGB565 strips (DMA-capable)
int stripCur = 0;

int jpegDraw(JPEGDRAW* d) {
  uint16_t* dst = strip[stripCur];
  for (int r = 0; r < d->iHeight; r++)
    memcpy(dst + r * 320 + d->x, d->pPixels + r * d->iWidth, d->iWidthUsed * 2);
  if (d->x + d->iWidthUsed >= 320) {          // MCU row complete: send it
    tft.waitDMA();                            // previous strip must be done
    tft.pushImageDMA(0, d->y, 320, d->iHeight, (const lgfx::swap565_t*)dst);
    stripCur ^= 1;                            // decode next row into the other strip
  }
  return 1;
}

bool showJpeg(const uint8_t* data, uint32_t len) {
  stripCur = 0;
  if (!jpeg.openRAM((uint8_t*)data, len, jpegDraw)) return false;
  jpeg.setPixelType(RGB565_BIG_ENDIAN);
  tft.startWrite();
  int rc = jpeg.decode(0, 0, 0);
  tft.waitDMA();
  tft.endWrite();
  jpeg.close();
  return rc == 1;
}

WiFiUDP udp;

// ---------- Stream protocol ----------
constexpr int CHUNK      = 1400;
constexpr int HDR        = 6;
constexpr int MAX_CHUNKS = 16;
constexpr int MAX_JPEG   = CHUNK * MAX_CHUNKS;   // 22,400 bytes

// Three frame buffers: one being assembled, one ready, one being displayed
uint8_t* bufs[3];
uint32_t lens[3] = {0, 0, 0};
int idxRx = 0, idxReady = -1, idxDisp = -1;
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

// Stats (written by one task each, read by loop)
volatile uint32_t statComplete = 0;   // frames fully reassembled
volatile uint32_t statSuperseded = 0; // complete frames replaced before display
volatile uint32_t statBadPkt = 0;
volatile uint32_t statHighestId = 0;
volatile uint32_t statShown = 0;
volatile uint32_t statDecodeFail = 0;
volatile uint32_t statDecodeUs = 0;
volatile uint32_t statRecovered = 0;

void rxTask(void*) {
  static uint8_t pkt[HDR + CHUNK + 16];
  alignas(4) static uint8_t parity[CHUNK];
  uint32_t curId = 0, mask = 0;
  bool have = false, done = false, haveParity = false;
  int lastLen = 0;
  uint16_t totalLen = 0;

  for (;;) {
    int n = udp.parsePacket();
    if (n <= HDR) { vTaskDelay(1); continue; }
    int len = udp.read(pkt, sizeof(pkt));
    if (len <= HDR) { statBadPkt++; continue; }

    uint32_t fid;
    memcpy(&fid, pkt, 4);
    uint8_t idx = pkt[4], cnt = pkt[5];
    int plen = len - HDR;
    bool isParity = (idx == cnt);

    if (cnt == 0 || cnt > MAX_CHUNKS || idx > cnt) { statBadPkt++; continue; }
    if (isParity) {
      if (plen != CHUNK + 2) { statBadPkt++; continue; }
    } else if (plen > CHUNK || (idx < cnt - 1 && plen != CHUNK)) {
      statBadPkt++; continue;
    }

    if (!have || (int32_t)(fid - curId) > 0) {       // newer frame: start over
      curId = fid; mask = 0; lastLen = 0; have = true; done = false; haveParity = false;
      statHighestId = fid;
    } else if (fid != curId || done) {
      continue;                                       // stale or duplicate
    }

    if (isParity) {
      memcpy(&totalLen, pkt + HDR, 2);
      memcpy(parity, pkt + HDR + 2, CHUNK);
      haveParity = true;
    } else {
      uint8_t* dst = bufs[idxRx] + (size_t)idx * CHUNK;
      memcpy(dst, pkt + HDR, plen);
      if (plen < CHUNK) memset(dst + plen, 0, CHUNK - plen);   // zero-pad for XOR
      if (idx == cnt - 1) lastLen = plen;
      mask |= (1u << idx);
    }

    uint32_t full = (1u << cnt) - 1;
    bool recovered = false;
    if (mask != full && haveParity && __builtin_popcount(full & ~mask) == 1) {
      int miss = __builtin_ctz(full & ~mask);
      uint32_t* d = (uint32_t*)(bufs[idxRx] + (size_t)miss * CHUNK);
      memcpy(d, parity, CHUNK);
      for (int i = 0; i < cnt; i++) {
        if (i == miss) continue;
        const uint32_t* s = (const uint32_t*)(bufs[idxRx] + (size_t)i * CHUNK);
        for (int w = 0; w < CHUNK / 4; w++) d[w] ^= s[w];
      }
      mask = full;
      recovered = true;
      statRecovered++;
    }

    if (mask == full) {                               // frame complete
      done = true;
      lens[idxRx] = recovered ? totalLen : (uint32_t)(cnt - 1) * CHUNK + lastLen;
      portENTER_CRITICAL(&mux);
      if (idxReady != -1) statSuperseded++;
      idxReady = idxRx;
      for (int i = 0; i < 3; i++) {
        if (i != idxReady && i != idxDisp) { idxRx = i; break; }
      }
      portEXIT_CRITICAL(&mux);
      statComplete++;
    }
  }
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED) {
    delay(250);
    if (millis() - t0 > 20000) ESP.restart();
  }
  Serial.printf("Connected. IP: %s  RSSI: %d dBm\n",
                WiFi.localIP().toString().c_str(), WiFi.RSSI());
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BLK, OUTPUT);
  digitalWrite(PIN_BLK, HIGH);

  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_WHITE);
  tft.setTextSize(2);

  for (int i = 0; i < 3; i++) {
    bufs[i] = (uint8_t*)malloc(MAX_JPEG);
    if (!bufs[i]) { Serial.println("malloc failed"); while (1) delay(1000); }
  }
    for (int i = 0; i < 2; i++) {
    strip[i] = (uint16_t*)heap_caps_malloc(320 * 16 * 2, MALLOC_CAP_DMA);
    if (!strip[i]) { Serial.println("strip malloc failed"); while (1) delay(1000); }
  }

  tft.setCursor(10, 10); tft.print("Connecting Wi-Fi...");
  connectWiFi();
  udp.begin(UDP_PORT);

  tft.fillScreen(TFT_BLACK);
  tft.setCursor(10, 10);  tft.printf("IP: %s", WiFi.localIP().toString().c_str());
  tft.setCursor(10, 40);  tft.print("Waiting for stream...");

  xTaskCreatePinnedToCore(rxTask, "rx", 4096, nullptr, 2, nullptr, 0);
}

void loop() {
  
  static uint32_t lastStat = millis();
  static uint32_t lastFrameMs = millis();
  static bool noSignal = false;
  static uint32_t pComplete = 0, pShown = 0, pSuper = 0, pHighest = 0, pDecUs = 0, pBad = 0;

  int b = -1;
  uint32_t len = 0;
  portENTER_CRITICAL(&mux);
  if (idxReady != -1) {
    idxDisp = idxReady;
    idxReady = -1;
    b = idxDisp;
    len = lens[b];
  }
  portEXIT_CRITICAL(&mux);

  if (b >= 0) {
    uint32_t t0 = micros();
    bool ok = showJpeg(bufs[b], len);
    statDecodeUs += micros() - t0;
    if (ok) { statShown++; lastFrameMs = millis(); noSignal = false; }
    else statDecodeFail++;    
    portENTER_CRITICAL(&mux);
    idxDisp = -1;
    portEXIT_CRITICAL(&mux);  } 
    else {
    vTaskDelay(1);
    if (!noSignal && millis() - lastFrameMs > 2000) {
      tft.setTextColor(TFT_WHITE, TFT_BLACK);
      tft.setCursor(10, 10);
      tft.print(" No signal ");
      noSignal = true;
    }
  }







  uint32_t now = millis();
  if (now - lastStat >= 1000) {
    float secs = (now - lastStat) / 1000.0f;
    lastStat = now;
    uint32_t complete = statComplete, shown = statShown, super = statSuperseded;
    uint32_t highest = statHighestId, decUs = statDecodeUs, bad = statBadPkt;
    uint32_t expected = highest - pHighest;
    uint32_t dShown = shown - pShown;
    Serial.printf("expected %3lu | complete %3lu | shown %5.1f fps | superseded %lu | "
                  "decode avg %.1f ms | bad pkts %lu | decode fails %lu | RSSI %d\n",
                  expected, complete - pComplete, dShown / secs, super - pSuper,
                  dShown ? (decUs - pDecUs) / 1000.0f / dShown : 0.0f,
                  bad - pBad, (unsigned long)statDecodeFail, WiFi.RSSI());
    pComplete = complete; pShown = shown; pSuper = super;
    pHighest = highest; pDecUs = decUs; pBad = bad;
  }
}