// CST816S touch, read by its own task.
//
// The chip announces each sample with a very short LOW pulse on INT.  Polling
// the pin from loop() misses most of them while a frame is being pushed, so a
// hardware interrupt wakes a task that outranks loop() and reads every sample.
#pragma once
#include <Wire.h>

#define TOUCH_SDA    4
#define TOUCH_SCL    5
#define TOUCH_INT    0
#define TOUCH_RST    1
#define CST816S_ADDR 0x15
#define GEST_SWIPE_LEFT  0x03
#define GEST_SWIPE_RIGHT 0x04

enum TouchType : uint8_t { T_DOWN, T_MOVE, T_UP, T_FLICK };
struct TouchEvent { TouchType type; uint8_t gest; int16_t x, y; uint32_t ms; };

static QueueHandle_t touchQ    = nullptr;
static TaskHandle_t  touchTask = nullptr;

static void IRAM_ATTR touchISR() {
  BaseType_t woke = pdFALSE;
  vTaskNotifyGiveFromISR(touchTask, &woke);
  portYIELD_FROM_ISR(woke);
}

static bool touchRead(uint8_t* buf) {               // gesture, points, xh, xl, yh, yl
  Wire.beginTransmission(CST816S_ADDR);
  Wire.write(0x01);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)CST816S_ADDR, (uint8_t)6) != 6) return false;
  for (int i = 0; i < 6; i++) buf[i] = Wire.read();
  return true;
}
static void touchWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(CST816S_ADDR);
  Wire.write(reg); Wire.write(val);
  Wire.endTransmission();
}

static void touchLoop(void*) {
  bool     down = false;
  uint8_t  zeros = 0, gest0 = 0, gest = 0;
  int16_t  x = 0, y = 0;
  uint32_t lastGood = 0, lastIrq = 0, lastUp = 0;
  auto send = [&](TouchType t) {
    TouchEvent e = { t, gest, x, y, (uint32_t)millis() };
    xQueueSend(touchQ, &e, t == T_MOVE ? 0 : pdMS_TO_TICKS(50));
  };
  for (;;) {
    // Asleep until the chip speaks; while a finger is down also check every 10 ms
    uint32_t irq = ulTaskNotifyTake(pdTRUE, down ? pdMS_TO_TICKS(10) : portMAX_DELAY);
    uint32_t now = millis();
    if (irq) lastIrq = now;
    uint8_t b[6];
    bool ok = touchRead(b);
    int  nx = ((b[2] & 0x0F) << 8) | b[3], ny = ((b[4] & 0x0F) << 8) | b[5];
    if (ok && b[1] >= 1 && b[1] <= 2 && nx < 300 && ny < 300) {
      nx = min(nx, 239); ny = min(ny, 239);         // the round edge can read slightly past 239
      zeros = 0; lastGood = now;
      if (!down) {
        if (!irq) continue;                         // only a fresh interrupt starts a touch
        down = true; x = nx; y = ny; gest0 = b[0]; gest = 0;
        send(T_DOWN);
      } else if (nx != x || ny != y) {
        x = nx; y = ny;
        send(T_MOVE);
      }
      if (b[0] != gest0) gest = b[0];
    } else if (down) {
      if (ok && b[0] != gest0) gest = b[0];
      if (ok) zeros++;
    } else if (ok && irq && now - lastUp > 400 &&
               (b[0] == GEST_SWIPE_LEFT || b[0] == GEST_SWIPE_RIGHT)) {
      gest = b[0]; lastUp = now;                    // flick too quick to leave any points
      send(T_FLICK);
    }
    if (down && (zeros >= 2 || now - lastGood > 80 || now - lastIrq > 300)) {
      down = false; zeros = 0; lastUp = now;
      send(T_UP);
    }
  }
}

static void touchBegin() {
  pinMode(TOUCH_RST, OUTPUT);
  digitalWrite(TOUCH_RST, LOW);  delay(20);
  digitalWrite(TOUCH_RST, HIGH); delay(100);        // chip needs ~50 ms to come out of reset
  pinMode(TOUCH_INT, INPUT_PULLUP);
  Wire.begin(TOUCH_SDA, TOUCH_SCL, 400000);
  touchWrite(0xFE, 0x01);                           // stay awake - no sluggish first touch
  touchWrite(0xFA, 0x60);                           // pulse INT while touched and on change
  touchQ = xQueueCreate(32, sizeof(TouchEvent));
  xTaskCreate(touchLoop, "touch", 3072, nullptr, 5, &touchTask);
  attachInterrupt(digitalPinToInterrupt(TOUCH_INT), touchISR, FALLING);
}
