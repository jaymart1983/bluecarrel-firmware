#include "CpuDoze.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <driver/gpio.h>
#include <esp_sleep.h>
#include <esp_timer.h>

namespace cpu_doze {
namespace {

// After this many refusals from the platform, stop asking. A build or a board
// that cannot light sleep should cost one log line, not a failed syscall per
// loop pass for the rest of the session.
constexpr uint8_t MAX_FAILURES = 3;
constexpr int64_t MIN_USEFUL_US = 2000;
constexpr uint32_t SLICE_TOUCH_FALLBACK_MS = 250;
constexpr uint32_t SLICE_LONG_MS = 15000;

bool armed = false;
bool givenUp = false;
uint8_t failures = 0;
uint8_t shortGpioWakes = 0;
bool touchIrqConfirmed = false;
uint64_t dozedUs = 0;
uint32_t dozeCount = 0;

// The touch interrupt and its resting level. Light sleep only offers a level
// wake, and this board's GT911 interrupt polarity is not documented, so the
// resting level is sampled once at boot and the wake is whatever it is not.
gpio_num_t touchIrq = GPIO_NUM_NC;
int touchIdleLevel = 1;

// Every pin armed as a wake source, so disarmForDeepSleep() can hand them back.
constexpr size_t MAX_WAKE_PINS = 4;
gpio_num_t wakePins[MAX_WAKE_PINS] = {GPIO_NUM_NC, GPIO_NUM_NC, GPIO_NUM_NC, GPIO_NUM_NC};
size_t wakePinCount = 0;

void rememberWakePin(const gpio_num_t gpio) {
  if (wakePinCount < MAX_WAKE_PINS) wakePins[wakePinCount++] = gpio;
}

// A pressed button holds its pin at the active level, which is the only thing
// light sleep can wake on.
void armButton(const int8_t pin, const bool activeHigh) {
  if (pin < 0) return;
  const auto gpio = static_cast<gpio_num_t>(pin);
  const gpio_int_type_t level = activeHigh ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL;
  if (gpio_wakeup_enable(gpio, level) != ESP_OK) {
    LOG_ERR("DOZE", "GPIO%d refused as a wake source", pin);
    return;
  }
  rememberWakePin(gpio);
}

}  // namespace

void begin() {
  const auto& buttons = BoardConfig::ACTIVE.input;
  armButton(buttons.power, buttons.powerActiveHigh);
  // The side keys are plain active-low GPIO on every board that has them.
  armButton(buttons.up, false);
  armButton(buttons.down, false);

  const auto& touch = BoardConfig::ACTIVE.touch;
  if (touch.irq >= 0) {
    touchIrq = static_cast<gpio_num_t>(touch.irq);
    touchIdleLevel = gpio_get_level(touchIrq);
    const gpio_int_type_t level = touchIdleLevel == 0 ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL;
    if (gpio_wakeup_enable(touchIrq, level) == ESP_OK) {
      rememberWakePin(touchIrq);
    } else {
      LOG_ERR("DOZE", "touch IRQ GPIO%d refused as a wake source", touch.irq);
      touchIrq = GPIO_NUM_NC;
    }
  }

  if (esp_sleep_enable_gpio_wakeup() != ESP_OK) {
    LOG_ERR("DOZE", "GPIO wake unavailable; the core will not doze");
    return;
  }
  armed = true;
  LOG_INF("DOZE", "armed: power/up/down + touch IRQ GPIO%d idle=%d", static_cast<int>(touchIrq), touchIdleLevel);
}

uint32_t recommendedSliceMs(const bool touchEnabled) {
  if (!touchEnabled || touchIrqConfirmed) return SLICE_LONG_MS;
  return SLICE_TOUCH_FALLBACK_MS;
}

bool doze(const uint32_t ms, const Preconditions& pre) {
  if (!armed || givenUp || ms == 0) return false;
  if (!pre.radioParked || pre.usbPresent || !pre.inputIdle || !pre.renderIdle) return false;
  // Already asserted: there is a touch report waiting, so the doze would return
  // immediately and the poll should just run.
  if (touchIrq != GPIO_NUM_NC && gpio_get_level(touchIrq) != touchIdleLevel) return false;

  if (esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(ms) * 1000ULL) != ESP_OK) return false;
  const int64_t startUs = esp_timer_get_time();
  const esp_err_t slept = esp_light_sleep_start();
  // Disarm immediately so an unexpected path to deep sleep cannot inherit it.
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  if (slept != ESP_OK) {
    if (++failures >= MAX_FAILURES) {
      givenUp = true;
      LOG_ERR("DOZE", "light sleep refused %u times; giving up for this session", failures);
    }
    return false;
  }
  failures = 0;
  const int64_t sleptUs = esp_timer_get_time() - startUs;
  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  if (cause == ESP_SLEEP_WAKEUP_GPIO) {
    if (!touchIrqConfirmed && touchIrq != GPIO_NUM_NC && gpio_get_level(touchIrq) != touchIdleLevel) {
      touchIrqConfirmed = true;
      LOG_INF("DOZE", "touch IRQ wake confirmed on GPIO%d; extending doze slice to %lums", static_cast<int>(touchIrq),
              static_cast<unsigned long>(SLICE_LONG_MS));
    }
    if (sleptUs < MIN_USEFUL_US) {
      // One immediate return avoids a 50 ms wait after a real press; consecutive
      // sub-2 ms wakes still fall back so a stuck pin cannot spin the CPU.
      return ++shortGpioWakes == 1;
    }
  } else if (sleptUs < MIN_USEFUL_US) {
    return false;
  }
  shortGpioWakes = 0;
  dozedUs += static_cast<uint64_t>(sleptUs);
  dozeCount++;
  return true;
}

void disarmForDeepSleep() {
  // Deep sleep must wake on the power button and nothing else. The power button
  // is armed separately by PowerManager::armPowerButtonWakeup() through ext1, so
  // dropping the timer and GPIO sources here does not take it away.
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  for (size_t i = 0; i < wakePinCount; i++) {
    if (wakePins[i] != GPIO_NUM_NC) gpio_wakeup_disable(wakePins[i]);
  }
  armed = false;
  LOG_INF("DOZE", "wake sources handed back before deep sleep");
}

Counters counters() { return Counters{static_cast<uint32_t>(dozedUs / 1000ULL), dozeCount}; }

}  // namespace cpu_doze
