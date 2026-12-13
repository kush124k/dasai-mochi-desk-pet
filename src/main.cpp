#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <math.h>

// --- Hardware Config ---
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDR 0x3C
#define SDA_PIN 21
#define SCL_PIN 22
#define BOOT_BTN 0
#define I2C_CLOCK_HZ 1000000

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

// --- Optional Phone Mood Remote (AP Mode) ---
const char* AP_SSID = "ESP32-MOCHI";
const char* AP_PASS = "12345678";
WebServer server(80);

// --- Moods & States ---
enum Mood {
  MOOD_CHILL = 0,
  MOOD_HAPPY,
  MOOD_LOVE,
  MOOD_HYPE,
  MOOD_ANGRY,
  MOOD_SHOCKED,
  MOOD_DIZZY,
  MOOD_SLEEPY,
  MOOD_COUNT
};

const char* moodNames[MOOD_COUNT] = {
  "CHILL", "HAPPY", "LOVE", "HYPE", "ANGRY", "SHOCKED", "DIZZY", "SLEEPY"
};

Mood currentMood = MOOD_CHILL;
bool autoPersonality = true; // Autonomous mood shifts & idle sleep
unsigned long moodBannerUntil = 0;
unsigned long lastInteractionMs = 0;
unsigned long nextAutoMoodMs = 0;

// --- Spring-Damped Eye Physics ---
struct EyeState {
  float x, y;         // Gaze offset from neutral center
  float w, h;         // Eye width & height
  float r;            // Corner radius
  float topLid;       // Flat top eyelid coverage (0..1)
  float botCurve;     // Happy bottom crescent curve (0..1)
  float angrySlant;   // Inner brow slant angle (0..1)
};

EyeState curEye  = { 0, 0, 28, 34, 8, 0, 0, 0 };
EyeState targEye = { 0, 0, 28, 34, 8, 0, 0, 0 };

// Gaze & Blink Timers
float gazeX = 0.0f, gazeY = 0.0f;
unsigned long nextGazeMs = 0;

bool isBlinking = false;
int blinksRemaining = 0;
unsigned long blinkStartMs = 0;
unsigned long nextBlinkMs = 0;

// Shake / Startle impulse
float shakeMag = 0.0f;

// Sleepy 'Z' particles
struct ZParticle { float x, y, speed; int size; };
ZParticle zzz[3] = {
  { 106, 28, 0.25f, 1 },
  { 114, 18, 0.32f, 2 },
  { 102,  8, 0.28f, 1 }
};

// Button handling (Single tap, Double tap, Long hold)
bool btnDown = false;
unsigned long btnDownMs = 0;
bool longPressFired = false;
int clickCount = 0;
unsigned long lastClickUpMs = 0;

// --- Web Remote HTML ---
const char REMOTE_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, user-scalable=no">
<title>ESP32 Mochi</title>
<style>
  body {
    margin: 0; background: #0d1117; color: #e6edf3; font-family: system-ui, sans-serif;
    display: flex; flex-direction: column; align-items: center; padding: 20px 16px;
  }
  h1 { margin: 4px 0 18px; font-size: 1.3rem; letter-spacing: 2px; color: #58a6ff; }
  .grid {
    display: grid; grid-template-columns: repeat(2, 1fr); gap: 12px;
    width: 100%; max-width: 340px;
  }
  button {
    padding: 16px 10px; border-radius: 14px; border: 2px solid #30363d;
    background: #161b22; color: #e6edf3; font-size: 1rem; font-weight: 700;
    letter-spacing: 1px; cursor: pointer;
  }
  button:active { background: #1f6feb; border-color: #58a6ff; transform: scale(0.97); }
  .poke {
    grid-column: span 2; background: #238636; border-color: #3fb950; font-size: 1.1rem;
  }
  .auto { grid-column: span 2; background: #21262d; color: #8b949e; }
</style>
</head>
<body>
  <h1>MOCHI REMOTE</h1>
  <div class="grid">
    <button class="poke" onclick="cmd('/poke')">POKE!</button>
    <button onclick="cmd('/m?v=0')">CHILL</button>
    <button onclick="cmd('/m?v=1')">HAPPY</button>
    <button onclick="cmd('/m?v=2')">LOVE</button>
    <button onclick="cmd('/m?v=3')">HYPE</button>
    <button onclick="cmd('/m?v=4')">ANGRY</button>
    <button onclick="cmd('/m?v=5')">SHOCKED</button>
    <button onclick="cmd('/m?v=6')">DIZZY</button>
    <button onclick="cmd('/m?v=7')">SLEEPY</button>
    <button class="auto" onclick="cmd('/auto')">TOGGLE AUTO-MOOD</button>
  </div>
<script>
  function cmd(url) { fetch(url).catch(()=>{}); }
</script>
</body>
</html>
)rawliteral";

// ==========================================
// Single-Burst 1MHz I2C Display Flush
// ==========================================
void flushOLED() {
  const uint8_t windowCmds[] = {
    0x00,
    0x21, 0x00, 0x7F,
    0x22, 0x00, 0x07
  };
  Wire.beginTransmission(OLED_ADDR);
  Wire.write(windowCmds, sizeof(windowCmds));
  Wire.endTransmission();

  Wire.beginTransmission(OLED_ADDR);
  Wire.write(0x40);
  Wire.write(display.getBuffer(), 1024);
  Wire.endTransmission();
}

// ==========================================
// Expression Helpers & Custom Shapes
// ==========================================
void setMood(Mood m, bool showBanner = true) {
  currentMood = m;
  lastInteractionMs = millis();
  if (showBanner) moodBannerUntil = millis() + 950;

  if (m == MOOD_SHOCKED || m == MOOD_ANGRY || m == MOOD_HYPE) {
    shakeMag = 3.5f;
  }
}

void triggerPoke() {
  autoPersonality = true;
  lastInteractionMs = millis();
  setMood(MOOD_SHOCKED, false);
  shakeMag = 5.0f;
  nextAutoMoodMs = millis() + 1800; // Stay shocked briefly, then return to chill/happy
}

void drawHeart(int cx, int cy, float r) {
  int ir = (int)r;
  int lobeOffset = (int)(r * 0.85f);
  int lobeY = cy - (int)(r * 0.35f);
  display.fillCircle(cx - lobeOffset, lobeY, ir, SSD1306_WHITE);
  display.fillCircle(cx + lobeOffset, lobeY, ir, SSD1306_WHITE);
  display.fillTriangle(
    cx - (int)(r * 1.82f), lobeY + (int)(r * 0.25f),
    cx + (int)(r * 1.82f), lobeY + (int)(r * 0.25f),
    cx, cy + (int)(r * 1.85f),
    SSD1306_WHITE
  );
}

void drawStar(int cx, int cy, float outerR, float innerR, float angle) {
  int vx[10], vy[10];
  for (int i = 0; i < 10; i++) {
    float r = (i & 1) ? innerR : outerR;
    float a = angle + i * (PI / 5.0f);
    vx[i] = cx + (int)(cosf(a) * r);
    vy[i] = cy + (int)(sinf(a) * r);
  }
  for (int i = 0; i < 10; i++) {
    int next = (i + 1) % 10;
    display.fillTriangle(cx, cy, vx[i], vy[i], vx[next], vy[next], SSD1306_WHITE);
  }
}

void drawSpiral(int cx, int cy, float maxR, float phase) {
  int prevX = cx, prevY = cy;
  for (float r = 1.0f; r <= maxR; r += 0.85f) {
    float theta = phase + r * 0.65f;
    int x = cx + (int)(cosf(theta) * r);
    int y = cy + (int)(sinf(theta) * r);
    display.drawLine(prevX, prevY, x, y, SSD1306_WHITE);
    prevX = x;
    prevY = y;
  }
}

void drawSingleEye(int baseCx, int baseCy, bool isLeft, float blinkAmt) {
  int cx = baseCx + (int)roundf(curEye.x);
  int cy = baseCy + (int)roundf(curEye.y);
  float t = millis() * 0.001f;

  // Special animated shapes for LOVE, HYPE, DIZZY
  if (currentMood == MOOD_LOVE) {
    float beat = 7.2f + 1.6f * powf(sinf(t * 5.2f), 4.0f);
    drawHeart(cx, cy, beat);
    return;
  }
  if (currentMood == MOOD_HYPE) {
    float pulse = 13.0f + 2.0f * sinf(t * 8.0f);
    drawStar(cx, cy, pulse, pulse * 0.45f, t * (isLeft ? 2.5f : -2.5f));
    return;
  }
  if (currentMood == MOOD_DIZZY) {
    float wobbleX = cosf(t * 7.0f + (isLeft ? 0 : PI)) * 2.5f;
    float wobbleY = sinf(t * 7.0f + (isLeft ? 0 : PI)) * 2.5f;
    drawSpiral(cx + (int)wobbleX, cy + (int)wobbleY, 13.5f, t * (isLeft ? 9.0f : -9.0f));
    return;
  }

  // Standard parametric Mochi squircle eye
  int w = (int)roundf(curEye.w + blinkAmt * 5.0f); // Slight horizontal squash on blink
  int h = (int)roundf(curEye.h * (1.0f - blinkAmt * 0.88f));
  if (h < 3) h = 3;
  int r = (int)roundf(curEye.r);
  if (r > h / 2) r = h / 2;
  if (r > w / 2) r = w / 2;

  int left = cx - w / 2;
  int top  = cy - h / 2;

  display.fillRoundRect(left, top, w, h, r, SSD1306_WHITE);

  // Carve flat top eyelid (SLEEPY)
  if (curEye.topLid > 0.02f) {
    int lidH = (int)(h * curEye.topLid);
    display.fillRect(left - 1, top - 1, w + 2, lidH, SSD1306_BLACK);
  }

  // Carve lower crescent arch (HAPPY '^ ^')
  if (curEye.botCurve > 0.02f) {
    int cutOffset = (int)(16.0f - curEye.botCurve * 9.0f);
    display.fillRoundRect(left - 2, top + cutOffset, w + 4, h, r + 2, SSD1306_BLACK);
  }

  // Carve sharp inner brow slant (ANGRY)
  if (curEye.angrySlant > 0.02f) {
    int slantH = (int)(h * 0.45f * curEye.angrySlant);
    if (isLeft) {
      display.fillTriangle(left + w + 1, top - 1, left - 1, top - 1, left + w + 1, top + slantH, SSD1306_BLACK);
    } else {
      display.fillTriangle(left - 1, top - 1, left + w + 1, top - 1, left - 1, top + slantH, SSD1306_BLACK);
    }
  }
}

// ==========================================
// Autonomous Personality & Physics Update
// ==========================================
void updateBehavior() {
  unsigned long now = millis();

  // Autonomous idle state machine
  if (autoPersonality) {
    // Drift into SLEEPY after 28 seconds of no button/web pokes
    if (currentMood != MOOD_SLEEPY && (now - lastInteractionMs > 28000)) {
      setMood(MOOD_SLEEPY, false);
    } else if (currentMood != MOOD_SLEEPY && now >= nextAutoMoodMs) {
      // Occasionally express a spontaneous emotion, mostly stay CHILL/HAPPY
      int roll = esp_random() % 10;
      if (roll < 6)      setMood(MOOD_CHILL, false);
      else if (roll < 8) setMood(MOOD_HAPPY, false);
      else if (roll == 8)setMood(MOOD_HYPE, false);
      else               setMood(MOOD_LOVE, false);
      nextAutoMoodMs = now + 4500 + (esp_random() % 5500);
    }
  }

  // Random natural gaze shifts
  if (now >= nextGazeMs) {
    if (currentMood == MOOD_SLEEPY) {
      gazeX = 0.0f;
      gazeY = 5.0f;
    } else if (currentMood == MOOD_SHOCKED) {
      gazeX = ((int)(esp_random() % 7) - 3);
      gazeY = -2.0f;
    } else {
      // 45% chance to look straight ahead, 55% chance to glance around
      if ((esp_random() % 100) < 45) {
        gazeX = 0.0f;
        gazeY = 0.0f;
      } else {
        gazeX = (float)((int)(esp_random() % 23) - 11);
        gazeY = (float)((int)(esp_random() % 15) - 7);
      }
    }
    nextGazeMs = now + 1100 + (esp_random() % 2400);
  }

  // Natural blinking scheduler (disabled in shapes that don't blink)
  bool canBlink = (currentMood == MOOD_CHILL || currentMood == MOOD_ANGRY || currentMood == MOOD_SLEEPY);
  if (canBlink && !isBlinking && now >= nextBlinkMs) {
    isBlinking = true;
    blinkStartMs = now;
    if (blinksRemaining == 0) {
      blinksRemaining = ((esp_random() % 5) == 0) ? 2 : 1; // 20% chance of double-blink
    }
  }

  // Set target eye geometry for active mood
  targEye.x = gazeX;
  targEye.y = gazeY + sinf(now * 0.0025f) * 1.2f; // Subtle alive breathing float
  targEye.w = 28.0f;
  targEye.h = 34.0f;
  targEye.r = 8.0f;
  targEye.topLid = 0.0f;
  targEye.botCurve = 0.0f;
  targEye.angrySlant = 0.0f;

  switch (currentMood) {
    case MOOD_HAPPY:
      targEye.w = 30.0f;
      targEye.h = 28.0f;
      targEye.r = 12.0f;
      targEye.botCurve = 1.0f;
      targEye.y -= 2.0f;
      break;
    case MOOD_ANGRY:
      targEye.w = 29.0f;
      targEye.h = 26.0f;
      targEye.r = 6.0f;
      targEye.angrySlant = 1.0f;
      break;
    case MOOD_SHOCKED:
      targEye.w = 32.0f;
      targEye.h = 44.0f;
      targEye.r = 11.0f;
      break;
    case MOOD_SLEEPY:
      targEye.w = 30.0f;
      targEye.h = 24.0f;
      targEye.r = 6.0f;
      targEye.topLid = 0.58f + 0.08f * sinf(now * 0.002f);
      targEye.y = 5.0f + sinf(now * 0.002f) * 1.5f;
      break;
    default:
      break;
  }

  // Smooth exponential spring damping
  const float k = 0.22f;
  curEye.x          += (targEye.x - curEye.x) * k;
  curEye.y          += (targEye.y - curEye.y) * k;
  curEye.w          += (targEye.w - curEye.w) * k;
  curEye.h          += (targEye.h - curEye.h) * k;
  curEye.r          += (targEye.r - curEye.r) * k;
  curEye.topLid     += (targEye.topLid - curEye.topLid) * k;
  curEye.botCurve   += (targEye.botCurve - curEye.botCurve) * k;
  curEye.angrySlant += (targEye.angrySlant - curEye.angrySlant) * k;

  shakeMag *= 0.86f;
}

void renderFace() {
  display.clearDisplay();

  // Compute blink envelope (140ms rapid close & open)
  float blinkAmt = 0.0f;
  if (isBlinking) {
    unsigned long dt = millis() - blinkStartMs;
    const unsigned long BLINK_MS = 140;
    if (dt >= BLINK_MS) {
      isBlinking = false;
      blinksRemaining--;
      if (blinksRemaining > 0) {
        nextBlinkMs = millis() + 90; // Quick follow-up blink
      } else {
        nextBlinkMs = millis() + 2200 + (esp_random() % 3800);
      }
    } else {
      float p = (float)dt / BLINK_MS;
      blinkAmt = sinf(p * PI);
    }
  }

  int sx = (shakeMag > 0.2f) ? (int)((esp_random() % 100 - 50) * 0.02f * shakeMag) : 0;
  int sy = (shakeMag > 0.2f) ? (int)((esp_random() % 100 - 50) * 0.02f * shakeMag) : 0;

  drawSingleEye(41 + sx, 32 + sy, true, blinkAmt);
  drawSingleEye(87 + sx, 32 + sy, false, blinkAmt);

  // Floating 'Z z z' animation when sleepy
  if (currentMood == MOOD_SLEEPY) {
    display.setTextColor(SSD1306_WHITE);
    for (int i = 0; i < 3; i++) {
      zzz[i].y -= zzz[i].speed;
      if (zzz[i].y < -8) {
        zzz[i].y = 34;
        zzz[i].x = 102 + (esp_random() % 14);
      }
      int driftX = (int)(sinf(zzz[i].y * 0.25f) * 3.0f);
      display.setTextSize(zzz[i].size);
      display.setCursor((int)zzz[i].x + driftX, (int)zzz[i].y);
      display.print(zzz[i].size > 1 ? "Z" : "z");
    }
  }

  // Brief mood badge in bottom-right on manual switch
  if (millis() < moodBannerUntil) {
    const char* label = moodNames[currentMood];
    int w = strlen(label) * 6 + 4;
    display.fillRect(SCREEN_WIDTH - w, SCREEN_HEIGHT - 10, w, 10, SSD1306_WHITE);
    display.setTextSize(1);
    display.setTextColor(SSD1306_BLACK);
    display.setCursor(SCREEN_WIDTH - w + 2, SCREEN_HEIGHT - 9);
    display.print(label);
  }
}

// ==========================================
// BOOT Button (Single Tap, Double Tap, Hold)
// ==========================================
void handleButton() {
  unsigned long now = millis();
  bool pressed = (digitalRead(BOOT_BTN) == LOW);

  if (pressed && !btnDown) {
    btnDown = true;
    btnDownMs = now;
    longPressFired = false;
  } else if (pressed && btnDown && !longPressFired) {
    if (now - btnDownMs > 650) {
      // Long press: toggle Auto-Personality mode
      autoPersonality = !autoPersonality;
      lastInteractionMs = now;
      moodBannerUntil = now + 950;
      shakeMag = 2.5f;
      longPressFired = true;
      clickCount = 0;
    }
  } else if (!pressed && btnDown) {
    if (!longPressFired && (now - btnDownMs > 35)) {
      clickCount++;
      lastClickUpMs = now;
    }
    btnDown = false;
  }

  // Resolve single vs double click after 240ms window
  if (clickCount > 0 && !btnDown && (now - lastClickUpMs > 240)) {
    if (clickCount >= 2) {
      triggerPoke();
    } else {
      autoPersonality = false; // Manual mood selection locks chosen expression
      setMood((Mood)((currentMood + 1) % MOOD_COUNT), true);
    }
    clickCount = 0;
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(BOOT_BTN, INPUT_PULLUP);

  Wire.setBufferSize(1030);
  Wire.begin(SDA_PIN, SCL_PIN);

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("SSD1306 init failed!");
    while (true) delay(100);
  }

  Wire.setClock(I2C_CLOCK_HZ);
  Wire.beginTransmission(OLED_ADDR);
  Wire.write(0x00);
  Wire.write(0xD5);
  Wire.write(0xF0);
  Wire.endTransmission();

  // Start lightweight Wi-Fi AP for optional phone mood remote
  WiFi.softAP(AP_SSID, AP_PASS);

  server.on("/", []() { server.send(200, "text/html", REMOTE_HTML); });
  server.on("/poke", []() { triggerPoke(); server.send(200, "text/plain", "OK"); });
  server.on("/auto", []() {
    autoPersonality = !autoPersonality;
    moodBannerUntil = millis() + 950;
    server.send(200, "text/plain", "OK");
  });
  server.on("/m", []() {
    if (server.hasArg("v")) {
      int v = constrain(server.arg("v").toInt(), 0, MOOD_COUNT - 1);
      autoPersonality = false;
      setMood((Mood)v, true);
    }
    server.send(200, "text/plain", "OK");
  });
  server.begin();

  // Brief boot greeting
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(22, 20); display.println("MOCHI READY :)");
  display.setCursor(10, 36); display.println("WiFi: ESP32-MOCHI");
  display.display();
  delay(1400);

  lastInteractionMs = millis();
  nextBlinkMs = millis() + 1500;
  nextAutoMoodMs = millis() + 4000;
}

void loop() {
  server.handleClient();
  handleButton();
  updateBehavior();
  renderFace();
  flushOLED();
}