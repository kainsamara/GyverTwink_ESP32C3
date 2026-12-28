#include "button.h"

#include <Arduino.h>

#include "config.h"
#include "effects.h"
#include "mqtt.h"
#include "settings.h"
#include "state.h"
#include "switcher.h"

namespace button {

static bool s_lastRaw = false;       // сырой уровень
static bool s_stable = false;        // уровень после дебаунса
static uint32_t s_rawChangeMs = 0;
static uint32_t s_pressMs = 0;
static uint32_t s_releaseMs = 0;
static uint32_t s_stepMs = 0;
static uint8_t s_clicks = 0;
static bool s_holdFired = false;
static bool s_dir = true;            // направление изменения яркости

void begin() {
    // Кнопка между пином и GND, подтяжка внутренняя, активный уровень низкий
    pinMode(BTN_PIN, INPUT_PULLUP);
    // пауза на стабилизацию подтяжки перед первым чтением (setup, не loop)
    delay(BTN_BEGIN_SETTLE_MS);
    s_lastRaw = (digitalRead(BTN_PIN) == LOW);
    s_stable = s_lastRaw;
}

// 1 клик - питание (как button.ino оригинала)
static void togglePower() {
    cfg.power = !cfg.power;
    if (!cfg.power) {
        effects::showBlack();
    } else {
        switcher::onPowerOn();
    }
    settings::saveCfg();
    mqtt().markDirty();
    Serial.println("[btn] питание");
}

// 2 клика - следующий эффект (ручной путь: безусловный шаг, без
// fav-фильтра)
static void nextEffect() {
    switcher::manualNext();
}

// удержание - шаг яркости (как btn.step() оригинала), направление
// переключается при отпускании после удержания
static void brightStep() {
    if (!cfg.power) {
        return;
    }
    int bri = (int)cfg.bright + (s_dir ? BTN_BRIGHT_STEP : -BTN_BRIGHT_STEP);
    bri = constrain(bri, 0, 255);
    cfg.bright = (uint8_t)bri;
    settings::saveCfg();
    mqtt().markDirty();
}

void update() {
    const uint32_t now = millis();
    const bool raw = (digitalRead(BTN_PIN) == LOW);

    // дебаунс: следим за сменами сырого уровня
    if (raw != s_lastRaw) {
        s_lastRaw = raw;
        s_rawChangeMs = now;
    }

    // уровень держится дольше дебаунса и отличается от устойчивого
    if (raw != s_stable && (now - s_rawChangeMs) >= BTN_DEBOUNCE_MS) {
        s_stable = raw;
        if (s_stable) {
            // начало устойчивого нажатия
            s_pressMs = now;
            s_holdFired = false;
        } else {
            if (s_holdFired) {
                // отпускание после удержания - смена направления яркости
                // (как btn.releaseStep() оригинала)
                s_dir = !s_dir;
                s_clicks = 0;
                Serial.println("[btn] направление яркости");
            } else {
                // короткое отпускание - копим клики
                s_clicks++;
                s_releaseMs = now;
            }
        }
    }

    // удержание: первый шаг в момент достижения порога
    if (s_stable && !s_holdFired && (now - s_pressMs) >= BTN_HOLD_MS) {
        s_holdFired = true;
        s_clicks = 0;  // удержание отменяет цепочку кликов
        brightStep();
        s_stepMs = now;
        Serial.println("[btn] яркость");
    }

    // повторные шаги при удержании
    if (s_stable && s_holdFired && (now - s_stepMs) >= BTN_STEP_MS) {
        brightStep();
        s_stepMs = now;
    }

    // цепочка кликов закрыта: новых нажатий нет в течение окна
    if (s_clicks > 0 && !s_stable && (now - s_releaseMs) >= BTN_CLICK_GAP_MS) {
        if (s_clicks == 1) {
            togglePower();
        } else if (s_clicks == 2) {
            nextEffect();
        }
        s_clicks = 0;
    }
}

}  // namespace button
