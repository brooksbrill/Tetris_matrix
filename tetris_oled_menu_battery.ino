/*
  Handheld Tetris on an 8x32 MAX7219 LED matrix + 128x64 SSD1306 OLED menu
  ESP32-S3, powered by an 18650 (TP4056 charger + 5V boost converter)

  Controls
    Menu   : pot = move highlight, button click = select
    Manual : pot = move piece, click = rotate, hold = soft drop
    Any time: hold button 5 s = back to the menu

  Battery level
    Voltage divider (two equal resistors) from battery + to GND,
    middle point -> GPIO 6. Shown at the top right of the OLED.
    Shows "USB" when no battery voltage is detected.

  Libraries: Adafruit SSD1306, Adafruit GFX Library
*/

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ---------------- Pins ----------------
const int DIN_PIN = 13;
const int CLK_PIN = 14;
const int CS_PIN  = 15;
const int POT_PIN = 4;
const int BTN_PIN = 5;
const int BATT_PIN = 6;     // middle of the battery voltage divider

// OLED (I2C)
const int OLED_SDA = 8;
const int OLED_SCL = 9;
const uint8_t OLED_ADDR = 0x3C;

// ---------------- Battery ----------------
// Two equal resistors (10k + 10k, or 100k + 100k) halve the voltage.
// If the displayed voltage is slightly off vs. a multimeter, nudge this
// number (e.g. 2.03).
const float BATT_DIVIDER = 2.0f;
const unsigned long BATT_MS = 10000;   // re-check the battery every 10 s
int battPct = -1;                      // -1 = no battery detected (USB power)
unsigned long lastBatt = 0;

// ---------------- Orientation ----------------
const bool FLIP_X               = true;
const bool FLIP_Y               = true;
const bool MODULE_BITS_REVERSED = false;
const bool TRANSPOSE            = false;
const bool POT_REVERSED         = false;

// Fraction of the pot's rotation that covers the full range (menu and game).
const float POT_TRAVEL = 0.5f;

// Game-over screen: true = dark DEAD letters cut out of the lit screen.
const bool DEAD_LETTERS_DARK = true;

const uint8_t BRIGHTNESS = 3;   // 0..15

// ---------------- Timing (ms) ----------------
const unsigned long DROP_MS_START = 550;
const unsigned long DROP_MS_MIN   = 90;
const unsigned long SPEEDUP_EVERY_MS = 8000;
const unsigned long SPEEDUP_STEP_MS  = 50;
const unsigned long LINE_STEP_MS     = 80;
const unsigned long SOFT_DROP_MS  = 20;
const unsigned long MOVE_MS       = 35;
const unsigned long HOLD_MS       = 220;    // longer than this = hold (soft drop)
const unsigned long AUTOPLAY_HOLD_MS = 5000; // hold this long = back to menu
const unsigned long AI_DROP_MS    = 30;
const unsigned long AI_RESTART_MS = 3000;
const unsigned long DEBOUNCE_MS   = 25;
const unsigned long FRAME_MS      = 20;

// ---------------- OLED ----------------
Adafruit_SSD1306 oled(128, 64, &Wire, -1);
bool oledOk = false;

// ---------------- Display (matrix) ----------------
const int W = 8, H = 32, NUM_DEV = 4;
uint8_t fb[NUM_DEV][8];

void maxWriteAll(uint8_t reg, uint8_t val) {
  digitalWrite(CS_PIN, LOW);
  for (int i = 0; i < NUM_DEV; i++) {
    shiftOut(DIN_PIN, CLK_PIN, MSBFIRST, reg);
    shiftOut(DIN_PIN, CLK_PIN, MSBFIRST, val);
  }
  digitalWrite(CS_PIN, HIGH);
}

void maxFlush() {
  for (int d = 0; d < 8; d++) {
    digitalWrite(CS_PIN, LOW);
    for (int dev = NUM_DEV - 1; dev >= 0; dev--) {
      shiftOut(DIN_PIN, CLK_PIN, MSBFIRST, d + 1);
      shiftOut(DIN_PIN, CLK_PIN, MSBFIRST, fb[dev][d]);
    }
    digitalWrite(CS_PIN, HIGH);
  }
}

void fbClear() { memset(fb, 0, sizeof(fb)); }

void maxInit() {
  pinMode(DIN_PIN, OUTPUT);
  pinMode(CLK_PIN, OUTPUT);
  pinMode(CS_PIN, OUTPUT);
  digitalWrite(CS_PIN, HIGH);
  maxWriteAll(0x0F, 0x00);
  maxWriteAll(0x09, 0x00);
  maxWriteAll(0x0B, 0x07);
  maxWriteAll(0x0A, BRIGHTNESS);
  maxWriteAll(0x0C, 0x01);
  fbClear();
  maxFlush();
}

// Game coordinates: x = 0..7 left to right, y = 0..31 top to bottom
void setPixel(int x, int y, bool on) {
  if (x < 0 || x >= W || y < 0 || y >= H) return;
  if (FLIP_X) x = W - 1 - x;
  if (FLIP_Y) y = H - 1 - y;
  int dev = y / 8;
  int ly  = y % 8;
  if (MODULE_BITS_REVERSED) ly = 7 - ly;
  uint8_t *cell = TRANSPOSE ? &fb[dev][ly] : &fb[dev][x];
  uint8_t bit   = TRANSPOSE ? (1 << x) : (1 << ly);
  if (on) *cell |= bit; else *cell &= ~bit;
}

void plot(int x, int y) { setPixel(x, y, true); }

// ---------------- Tetrominoes ----------------
const uint16_t PIECES[7][4] = {
  { 0x0F00, 0x2222, 0x00F0, 0x4444 },  // I
  { 0x6600, 0x6600, 0x6600, 0x6600 },  // O
  { 0x4E00, 0x4C40, 0x0E40, 0x4640 },  // T
  { 0x6C00, 0x4620, 0x06C0, 0x8C40 },  // S
  { 0xC600, 0x2640, 0x0C60, 0x4C80 },  // Z
  { 0x8E00, 0x6440, 0x0E20, 0x44C0 },  // J
  { 0x2E00, 0x4460, 0x0E80, 0xC440 },  // L
};

inline bool cellSet(uint16_t m, int r, int c) { return m & (0x8000 >> (r * 4 + c)); }

// ---------------- App state ----------------
enum AppState { APP_MENU, APP_PLAYING };
AppState appState = APP_MENU;

const int MENU_COUNT = 2;                        // 0 = AUTO, 1 = MANUAL
const char *MENU_ITEMS[MENU_COUNT] = { "AUTO", "MANUAL" };
int menuSel = 0;
int menuDrawn = -1;

// ---------------- Game state ----------------
uint8_t board[H];
int  pType, pRot, pX, pY;
int  targetX;
int  linesCleared;
bool gameOver;
bool softDrop;

unsigned long lastFall, lastMove, lastFrame, gameStart;

// autoplay
bool autoplay = false;
bool aiPlanned = false;
bool aiReady   = false;
int  aiRot, aiX;

int bag[7], bagIdx = 7;

void drawPlayingScreen();   // defined in the OLED section

int nextFromBag() {
  if (bagIdx >= 7) {
    for (int i = 0; i < 7; i++) bag[i] = i;
    for (int i = 6; i > 0; i--) {
      int j = esp_random() % (i + 1);
      int t = bag[i]; bag[i] = bag[j]; bag[j] = t;
    }
    bagIdx = 0;
  }
  return bag[bagIdx++];
}

bool fits(int type, int rot, int x, int y) {
  uint16_t m = PIECES[type][rot];
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++) {
      if (!cellSet(m, r, c)) continue;
      int bx = x + c, by = y + r;
      if (bx < 0 || bx >= W || by >= H) return false;
      if (by >= 0 && (board[by] & (1 << bx))) return false;
    }
  return true;
}

void pieceBounds(int &minC, int &maxC, int &minR) {
  uint16_t m = PIECES[pType][pRot];
  minC = 4; maxC = -1; minR = 4;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++)
      if (cellSet(m, r, c)) {
        if (c < minC) minC = c;
        if (c > maxC) maxC = c;
        if (r < minR) minR = r;
      }
}

void spawn() {
  pType = nextFromBag();
  pRot  = 0;
  int minC, maxC, minR;
  pieceBounds(minC, maxC, minR);
  pY = -minR;
  pX = 2;
  targetX = pX;
  softDrop = false;
  aiPlanned = false;
  aiReady = false;
  if (!fits(pType, pRot, pX, pY)) gameOver = true;
}

unsigned long dropInterval() {
  long elapsedSteps = (millis() - gameStart) / SPEEDUP_EVERY_MS;
  long ms = (long)DROP_MS_START
          - elapsedSteps * (long)SPEEDUP_STEP_MS
          - (linesCleared / 4) * (long)LINE_STEP_MS;
  if (ms < (long)DROP_MS_MIN) ms = DROP_MS_MIN;
  return (unsigned long)ms;
}

// ---------------- Rendering ----------------
void drawBoard(bool hideFullRows, bool showFullRows) {
  fbClear();
  for (int y = 0; y < H; y++) {
    bool full = (board[y] == 0xFF);
    if (full && hideFullRows) continue;
    if (full && showFullRows) { for (int x = 0; x < W; x++) plot(x, y); continue; }
    for (int x = 0; x < W; x++)
      if (board[y] & (1 << x)) plot(x, y);
  }
}

void render() {
  drawBoard(false, false);
  uint16_t m = PIECES[pType][pRot];
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++)
      if (cellSet(m, r, c)) plot(pX + c, pY + r);
  maxFlush();
}

// ---------------- Line clearing ----------------
void clearLines() {
  int n = 0;
  for (int y = 0; y < H; y++) if (board[y] == 0xFF) n++;
  if (n == 0) return;

  for (int k = 0; k < 4; k++) {
    drawBoard(k % 2 == 0, k % 2 == 1);
    maxFlush();
    delay(70);
  }

  int dst = H - 1;
  for (int src = H - 1; src >= 0; src--)
    if (board[src] != 0xFF) board[dst--] = board[src];
  while (dst >= 0) board[dst--] = 0;

  linesCleared += n;
  drawPlayingScreen();      // update the OLED line counter
}

void lockPiece() {
  uint16_t m = PIECES[pType][pRot];
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++) {
      if (!cellSet(m, r, c)) continue;
      int by = pY + r, bx = pX + c;
      if (by < 0) { gameOver = true; continue; }
      board[by] |= (1 << bx);
    }
  clearLines();
  if (!gameOver) spawn();
}

// ---------------- Input ----------------
bool btnRaw = false, btnState = false, holding = false, rotateRequest = false;
bool longHoldDone = false;
bool backRequest = false;           // set by a 5 s hold
unsigned long lastBounce = 0, pressStart = 0;

void updateButton(unsigned long now) {
  bool raw = (digitalRead(BTN_PIN) == LOW);
  if (raw != btnRaw) { btnRaw = raw; lastBounce = now; }
  if (now - lastBounce >= DEBOUNCE_MS && raw != btnState) {
    btnState = raw;
    if (btnState) {                 // pressed
      pressStart = now;
      holding = false;
      longHoldDone = false;
    } else {                        // released
      if (!holding) rotateRequest = true;   // short press = click
      softDrop = false;
    }
  }
  if (btnState && !holding && now - pressStart >= HOLD_MS) {
    holding = true;                 // long press = soft drop
    softDrop = true;
  }
  if (btnState && !longHoldDone && now - pressStart >= AUTOPLAY_HOLD_MS) {
    longHoldDone = true;            // very long press = back to menu
    softDrop = false;
    backRequest = true;
  }
}

// Clears all button bookkeeping (used when changing screens)
void resetButtonState() {
  btnRaw = false;
  btnState = false;
  holding = false;
  longHoldDone = false;
  rotateRequest = false;
  backRequest = false;
  softDrop = false;
}

int readPot() {
  long sum = 0;
  for (int i = 0; i < 8; i++) sum += analogRead(POT_PIN);
  int v = sum / 8;
  if (POT_REVERSED) v = 4095 - v;
  return v;
}

// Pot position as 0.0 .. 1.0, using only the middle POT_TRAVEL of the knob
float potNormalized() {
  float lo = 2048.0f * (1.0f - POT_TRAVEL);
  float hi = 4096.0f - lo;
  float norm = (readPot() - lo) / (hi - lo);
  if (norm < 0.0f) norm = 0.0f;
  if (norm > 1.0f) norm = 1.0f;
  return norm;
}

int potSlot = 0, lastSlots = -1;

void updateTarget() {
  int minC, maxC, minR;
  pieceBounds(minC, maxC, minR);
  int width = maxC - minC + 1;
  int slots = W - width + 1;

  float norm = potNormalized();
  float pos = norm * slots;
  if (pos >= slots) pos = slots - 0.001f;
  int cand = (int)pos;

  if (slots != lastSlots) {
    potSlot = cand;
    lastSlots = slots;
  } else if (cand != potSlot) {
    float frac = pos - cand;
    if (cand > potSlot ? frac > 0.2f : frac < 0.8f) potSlot = cand;
  }
  if (potSlot > slots - 1) potSlot = slots - 1;
  targetX = potSlot - minC;
}

void tryRotate() {
  int nr = (pRot + 1) % 4;
  const int kicks[] = { 0, -1, 1, -2, 2 };
  for (int k : kicks) {
    if (fits(pType, nr, pX + k, pY)) { pRot = nr; pX += k; return; }
  }
}

// ---------------- Battery ----------------
// Approximate Li-ion state of charge from resting voltage.
int voltageToPercent(float v) {
  static const float V[] = {3.30, 3.50, 3.60, 3.70, 3.75, 3.80, 3.90, 4.00, 4.10, 4.20};
  static const int   P[] = {0,    5,    10,   20,   30,   40,   60,   80,   90,   100};
  const int N = 10;
  if (v <= V[0]) return 0;
  if (v >= V[N - 1]) return 100;
  for (int i = 1; i < N; i++) {
    if (v <= V[i]) {
      float t = (v - V[i - 1]) / (V[i] - V[i - 1]);
      return (int)(P[i - 1] + t * (P[i] - P[i - 1]) + 0.5f);
    }
  }
  return 100;
}

// Reads the battery. Returns true if the number shown on screen should change.
bool updateBattery(bool force = false) {
  long sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BATT_PIN);
  float v = (sum / 16.0f) * BATT_DIVIDER / 1000.0f;

  int newPct = (v < 2.5f) ? -1 : voltageToPercent(v);   // < 2.5 V = no battery (USB)

  // small hysteresis so the display does not flicker between neighbouring values
  if (!force && battPct >= 0 && newPct >= 0 && abs(newPct - battPct) < 2) return false;

  bool changed = (newPct != battPct);
  battPct = newPct;
  return changed;
}

// ---------------- Autoplay AI ----------------
const uint8_t GLYPH_A[7] = { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 };
const uint8_t GLYPH_D[7] = { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E };
const uint8_t GLYPH_E[7] = { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F };

void drawGlyph(const uint8_t *g, int x0, int y0, bool on) {
  for (int r = 0; r < 7; r++)
    for (int c = 0; c < 5; c++)
      if (g[r] & (0x10 >> c)) setPixel(x0 + c, y0 + r, on);
}

float evaluateBoard(const uint8_t *b, int cleared) {
  int heights[W];
  int aggregate = 0, holes = 0, bump = 0;
  for (int x = 0; x < W; x++) {
    int h = 0;
    bool found = false;
    for (int y = 0; y < H; y++) {
      bool filled = b[y] & (1 << x);
      if (filled && !found) { found = true; h = H - y; }
      else if (!filled && found) holes++;
    }
    heights[x] = h;
    aggregate += h;
  }
  for (int x = 0; x < W - 1; x++) bump += abs(heights[x] - heights[x + 1]);
  return 0.76f * cleared - 0.51f * aggregate - 0.36f * holes - 0.18f * bump;
}

void planMove() {
  float best = -1e9f;
  aiRot = pRot;
  aiX = pX;
  for (int rot = 0; rot < 4; rot++) {
    uint16_t m = PIECES[pType][rot];
    int minR = 4;
    for (int r = 0; r < 4; r++)
      for (int c = 0; c < 4; c++)
        if (cellSet(m, r, c) && r < minR) minR = r;
    int startY = -minR;
    for (int x = -3; x < W; x++) {
      if (!fits(pType, rot, x, startY)) continue;
      int y = startY;
      while (fits(pType, rot, x, y + 1)) y++;

      uint8_t sim[H];
      memcpy(sim, board, sizeof(sim));
      for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
          if (cellSet(m, r, c) && y + r >= 0) sim[y + r] |= (1 << (x + c));

      int cleared = 0, dst = H - 1;
      for (int src = H - 1; src >= 0; src--) {
        if (sim[src] == 0xFF) cleared++;
        else sim[dst--] = sim[src];
      }
      while (dst >= 0) sim[dst--] = 0;

      float score = evaluateBoard(sim, cleared);
      if (score > best) { best = score; aiRot = rot; aiX = x; }
    }
  }
  aiPlanned = true;
}

void autoplayStep() {
  if (!aiPlanned) planMove();
  if (pRot != aiRot) {
    int before = pRot;
    tryRotate();
    if (pRot == before) aiRot = pRot;
    return;
  }
  if (pX < aiX && fits(pType, pRot, pX + 1, pY)) { pX++; return; }
  if (pX > aiX && fits(pType, pRot, pX - 1, pY)) { pX--; return; }
  aiReady = true;
}

// ---------------- OLED screens ----------------
void oledCentered(const char *text, int y, int size) {
  int16_t x1, y1;
  uint16_t w, h;
  oled.setTextSize(size);
  oled.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((128 - (int)w) / 2, y);
  oled.print(text);
}

// Battery percentage, top right corner ("USB" when no battery is detected)
void oledBattery() {
  char b[8];
  if (battPct < 0) snprintf(b, sizeof(b), "USB");
  else snprintf(b, sizeof(b), "%d%%", battPct);
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(128 - (int)strlen(b) * 6, 0);
  oled.print(b);
}

void drawMenu() {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  oled.print("TETRIS for Kaia");
  oledBattery();
  oled.drawFastHLine(0, 10, 128, SSD1306_WHITE);

  for (int i = 0; i < MENU_COUNT; i++) {
    int y = 14 + i * 24;
    if (i == menuSel) {
      oled.fillRoundRect(4, y, 120, 20, 3, SSD1306_WHITE);
      oled.setTextColor(SSD1306_BLACK);
    } else {
      oled.setTextColor(SSD1306_WHITE);
    }
    oledCentered(MENU_ITEMS[i], y + 3, 2);
  }
  oled.display();
}

void drawPlayingScreen() {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oledCentered(autoplay ? "AUTO" : "MANUAL", 2, 2);
  oledBattery();
  oled.drawFastHLine(0, 22, 128, SSD1306_WHITE);

  char buf[24];
  snprintf(buf, sizeof(buf), "Lines: %d", linesCleared);
  oledCentered(buf, 30, 2);

  oledCentered("Hold 5s = menu", 55, 1);
  oled.display();
}

void drawGameOverScreen() {
  if (!oledOk) return;
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  oledCentered("GAME OVER", 2, 2);
  oled.drawFastHLine(0, 22, 128, SSD1306_WHITE);

  char buf[24];
  snprintf(buf, sizeof(buf), "Lines: %d", linesCleared);
  oledCentered(buf, 28, 2);

  oledCentered(autoplay ? "Restarting..." : "Click: retry", 48, 1);
  oledCentered("Hold 5s = menu", 56, 1);
  oled.display();
}

// ---------------- Menu logic ----------------
void updateMenuSelection(bool force) {
  float pos = potNormalized() * MENU_COUNT;
  if (pos >= MENU_COUNT) pos = MENU_COUNT - 0.001f;
  int cand = (int)pos;
  if (force) {
    menuSel = cand;
  } else if (cand != menuSel) {
    float frac = pos - cand;               // hysteresis against pot noise
    if (cand > menuSel ? frac > 0.2f : frac < 0.8f) menuSel = cand;
  }
}

void goToMenu() {
  appState = APP_MENU;
  fbClear();
  maxFlush();                              // matrix idles blank
  resetButtonState();
  updateMenuSelection(true);
  drawMenu();
  menuDrawn = menuSel;
}

void resetGame() {
  memset(board, 0, sizeof(board));
  linesCleared = 0;
  gameOver = false;
  softDrop = false;
  rotateRequest = false;
  bagIdx = 7;
  lastSlots = -1;
  spawn();
  lastFall = lastMove = lastFrame = gameStart = millis();
}

void startGame(bool auto_mode) {
  autoplay = auto_mode;
  resetGame();
  appState = APP_PLAYING;
  drawPlayingScreen();
}

void runMenu() {
  // periodic battery check (menu only redraws if the number changed)
  if (millis() - lastBatt >= BATT_MS) {
    lastBatt = millis();
    if (updateBattery()) {
      drawMenu();
      menuDrawn = menuSel;
    }
  }

  updateMenuSelection(false);
  if (menuSel != menuDrawn) {
    drawMenu();
    menuDrawn = menuSel;
  }
  backRequest = false;                     // nothing to go back to from the menu
  if (rotateRequest) {
    rotateRequest = false;
    startGame(menuSel == 0);               // 0 = AUTO, 1 = MANUAL
  }
  delay(10);
}

// ---------------- Game over ----------------
void drawDeadScreen() {
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++) setPixel(x, y, DEAD_LETTERS_DARK);
  const uint8_t *letters[4] = { GLYPH_D, GLYPH_E, GLYPH_A, GLYPH_D };
  for (int g = 0; g < 4; g++) drawGlyph(letters[g], 1, g * 8, !DEAD_LETTERS_DARK);
  maxFlush();
}

// Returns true if the player held the button to go back to the menu,
// false if the game should simply restart in the same mode.
bool gameOverSequence() {
  for (int y = H - 1; y >= 0; y--) {
    for (int x = 0; x < W; x++) plot(x, y);
    maxFlush();
    delay(15);
  }
  delay(600);
  drawDeadScreen();
  drawGameOverScreen();

  // if the button is still held from soft drop, wait for release first
  while (digitalRead(BTN_PIN) == LOW) delay(10);
  delay(50);

  unsigned long shown = millis();
  bool toMenu = false;
  while (true) {
    if (digitalRead(BTN_PIN) == LOW) {
      unsigned long t0 = millis();
      while (digitalRead(BTN_PIN) == LOW) {
        if (!toMenu && millis() - t0 >= AUTOPLAY_HOLD_MS) toMenu = true;
        delay(10);
      }
      delay(50);
      break;                               // released: click = retry, long hold = menu
    }
    if (autoplay && millis() - shown >= AI_RESTART_MS) break;
    delay(10);
  }
  resetButtonState();
  return toMenu;
}

// ---------------- Boot orientation test ----------------
void orientationTest() {
  for (int y = 0; y < H; y++) { fbClear(); plot(0, y); maxFlush(); delay(20); }
  for (int x = 0; x < W; x++) { fbClear(); plot(x, 0); maxFlush(); delay(60); }
  fbClear(); maxFlush();
}

// ---------------- Arduino ----------------
void setup() {
  Serial.begin(115200);
  pinMode(BTN_PIN, INPUT_PULLUP);
  analogReadResolution(12);
  analogSetPinAttenuation(BATT_PIN, ADC_11db);   // measure up to ~3.1 V on the pin

  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.setClock(400000);
  oledOk = oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (!oledOk) Serial.println("OLED not found (check wiring / address)");

  updateBattery(true);                           // first reading before the menu draws
  lastBatt = millis();

  maxInit();
  orientationTest();
  goToMenu();
}

void loop() {
  unsigned long now = millis();
  updateButton(now);

  // ----- Menu -----
  if (appState == APP_MENU) {
    runMenu();
    return;
  }

  // ----- Playing -----
  if (backRequest) {
    goToMenu();
    return;
  }

  // periodic battery check (redraws only if the number changed)
  if (now - lastBatt >= BATT_MS) {
    lastBatt = now;
    if (updateBattery()) drawPlayingScreen();
  }

  if (autoplay) {
    rotateRequest = false;              // manual controls are ignored
    if (now - lastMove >= MOVE_MS) {
      lastMove = now;
      autoplayStep();
    }
  } else {
    updateTarget();
    if (rotateRequest) { rotateRequest = false; tryRotate(); }
    if (now - lastMove >= MOVE_MS) {
      lastMove = now;
      if (pX < targetX && fits(pType, pRot, pX + 1, pY)) pX++;
      else if (pX > targetX && fits(pType, pRot, pX - 1, pY)) pX--;
    }
  }

  unsigned long interval = dropInterval();
  if (softDrop) interval = SOFT_DROP_MS;
  if (autoplay && aiReady) interval = AI_DROP_MS;
  if (now - lastFall >= interval) {
    lastFall = now;
    if (fits(pType, pRot, pX, pY + 1)) pY++;
    else lockPiece();
  }

  if (gameOver) {
    render();
    delay(400);
    if (gameOverSequence()) goToMenu();
    else startGame(autoplay);
    return;
  }

  if (now - lastFrame >= FRAME_MS) {
    lastFrame = now;
    render();
  }
}
