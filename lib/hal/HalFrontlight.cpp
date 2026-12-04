#include "HalFrontlight.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <driver/gpio.h>

HalFrontlight HalFrontlight::instance;

#ifndef FREEINK_FRONTLIGHT_LS
namespace {
// The LEDC-driven frontlight pads, or -1. Boards whose light is behind a PMIC
// or on I2C have no ESP pad to park.
void ledPads(int8_t& cool, int8_t& warm) {
  const auto& fl = BoardConfig::ACTIVE.frontlight;
  cool = fl.viaPm1Pwm ? BoardConfig::PIN_UNASSIGNED : fl.gpio;
  warm = fl.viaPm1Pwm ? BoardConfig::PIN_UNASSIGNED : fl.gpioWarm;
}
}  // namespace
#endif

void HalFrontlight::begin(const uint8_t brightness, const uint8_t warmth, const bool on) {
  if (!manager.present()) return;

#ifdef FREEINK_FRONTLIGHT_LS
  manager.releaseOnWake();
#else
  // parkForDeepSleep() left the pads held, and a held pad ignores the LEDC
  // drive. Released unconditionally: nothing in RAM survives the wake reset to
  // say whether they were parked, and releasing an unheld pad is a no-op.
  int8_t cool = BoardConfig::PIN_UNASSIGNED;
  int8_t warm = BoardConfig::PIN_UNASSIGNED;
  ledPads(cool, warm);
  for (const int8_t pin : {cool, warm}) {
    if (pin >= 0) gpio_hold_dis(static_cast<gpio_num_t>(pin));
  }
#endif

  manager.begin();
  lastBrightness = brightness > 100 ? 100 : brightness;
  manager.setColorTemperature(warmth > 100 ? 100 : warmth);
  lit = on;
  manager.setBrightness(lit ? lastBrightness : 0);
  energyPercentMs = 0;
  energyLitMs = 0;
  energySinceMs = millis();
  LOG_INF("LIGHT", "Frontlight up: %u%% warm=%u%% %s", lastBrightness, manager.colorTemperature(), lit ? "on" : "off");
}

void HalFrontlight::closeEnergySegment() {
  const uint32_t now = millis();
  const uint32_t elapsed = now - energySinceMs;
  energySinceMs = now;
  if (!lit) return;
  energyPercentMs += static_cast<uint64_t>(lastBrightness) * elapsed;
  energyLitMs += elapsed;
}

HalFrontlight::Energy HalFrontlight::energySinceBoot() const {
  Energy energy{energyPercentMs, energyLitMs};
  if (lit) {
    const uint32_t elapsed = millis() - energySinceMs;
    energy.percentMs += static_cast<uint64_t>(lastBrightness) * elapsed;
    energy.litMs += elapsed;
  }
  return energy;
}

void HalFrontlight::setBrightness(const uint8_t percent) {
  // Closed at the OLD level: the time just spent belongs to the brightness that
  // was actually on the panel for it.
  closeEnergySegment();
  lastBrightness = percent > 100 ? 100 : percent;
  if (lit) manager.setBrightness(lastBrightness);
}

void HalFrontlight::setWarmth(const uint8_t warmPercent) {
  manager.setColorTemperature(warmPercent > 100 ? 100 : warmPercent);
}

void HalFrontlight::setOn(const bool on) {
  if (on == lit) return;
  closeEnergySegment();
  lit = on;
  manager.setBrightness(lit ? lastBrightness : 0);
}

void HalFrontlight::parkForDeepSleep() {
  if (!manager.present()) return;
  closeEnergySegment();
  lit = false;
  manager.setBrightness(0);
#ifdef FREEINK_FRONTLIGHT_LS
  // Stops both IDF LEDC KEEP_ALIVE channels, releases the RC_FAST sleep
  // refcount, and latches both pads LOW through deep sleep.
  manager.park();
  LOG_INF("LIGHT", "Frontlight parked for deep sleep (LEDC stopped, pads held low)");
#else
  const bool activeHigh = BoardConfig::ACTIVE.frontlight.activeHigh;
  int8_t cool = BoardConfig::PIN_UNASSIGNED;
  int8_t warm = BoardConfig::PIN_UNASSIGNED;
  ledPads(cool, warm);
  for (const int8_t pin : {cool, warm}) {
    if (pin < 0) continue;
    const auto g = static_cast<gpio_num_t>(pin);
    // pinMode() detaches the LEDC channel from the pad (Arduino-ESP32 3.x
    // peripheral manager), so the level below is the GPIO's, not the PWM's.
    gpio_hold_dis(g);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, activeHigh ? LOW : HIGH);
    // Survives deep sleep through gpio_deep_sleep_hold_en() in
    // freeink::PowerManager::deepSleep().
    gpio_hold_en(g);
  }
  LOG_INF("LIGHT", "Frontlight parked for deep sleep (pads %d/%d held off)", cool, warm);
#endif
}
