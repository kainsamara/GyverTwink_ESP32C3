#include "effects.h"

#include <Arduino.h>
#include <FastLED.h>

#include "calib.h"
#include "config.h"
#include "palettes.h"
#include "state.h"

namespace effects {

static CLEDController* strip = nullptr;

// Виртуальная fallback-карта: лента как линия по полю 255x255.
// x распределяется равномерно по всем диодам (0..255), y фиксируется
// в центре (127). Габариты mm подгоняются так, что градиент бежит
// вдоль ленты, а noise дает плавные волны по всей длине.
static void buildFallback() {
    const uint16_t am = (cfg.ledAm > 0 && cfg.ledAm <= LED_MAX) ? cfg.ledAm : 1;
    for (uint16_t i = 0; i < am; i++) {
        xy[i][0] = (uint8_t)((uint32_t)i * 255u / (am > 1 ? (am - 1) : 1));
        xy[i][1] = 127;
    }
    mm.minX = 0;
    mm.maxX = 255;
    mm.w = 255;
    mm.minY = 127;
    mm.maxY = 127;
    // h фиктивно 255 (как дефолт MM оригинала): реальные точки лежат на
    // одной линии, но формула градиента делит на h, поэтому ноль недопустим
    mm.h = 255;
}

// A13/A16: хвост за откалиброванной частью карты. Рост ledAm сверх
// calibCount оставляет в xy нули: все диоды хвоста брали бы одну точку
// поля - сплошной цвет. Хвост [calibCount, cfg.ledAm) достраивается той
// же формулой, что fallback-карта (линия по всему полю), диапазон
// [0, calibCount) не модифицируется вообще. calibCount вычислен один
// раз в settings::begin() по нетронутой карте из NVS, поэтому повторный
// рост (200 -> 300 -> 400) перестраивает весь синтетический хвост одним
// знаменателем - без изломов и сегментов со старыми. Новая калибровка
// перезапишет [0..ledAm) целиком, calibCount обновит finish (calib.cpp)
static void fillCalibTail() {
    const uint16_t denom = (cfg.ledAm > 1) ? (uint16_t)(cfg.ledAm - 1) : 1;
    for (uint16_t i = calibCount; i < cfg.ledAm; i++) {
        xy[i][0] = (uint8_t)((uint32_t)i * 255u / denom);
        xy[i][1] = 127;
    }
}

void begin() {
    strip = &FastLED.addLeds<WS2812, LED_PIN, LED_COLOR_ORDER>(leds, LED_MAX)
                 .setCorrection(LED_COLOR_CORRECTION);
    strip->setLeds(leds, cfg.ledAm);
    // очистка буфера; clearLeds() в FastLED 3.10.10 заодно показывает
    // нулевой кадр (в оригинале был clearLedData без показа)
    strip->clearLeds();

    // стартовый RGB-тест как в startStrip оригинала
    leds[0] = CRGB::Red;
    leds[1] = CRGB::Green;
    leds[2] = CRGB::Blue;
    strip->showLeds(50);
    delay(600);  // setup, не loop: краткая задержка допустима
    if (!cfg.power) strip->showLeds(0);

    if (!calibValid) buildFallback();
    else fillCalibTail();
}

void update() {
    static uint32_t effTmr = 0;
    // Счетчик фаз эффектов в float: скорость меньше 128 уводит его в
    // минус, uint16_t при отрицательном float насыщается нулем и обратный
    // ход замирает. Держим счетчик в диапазоне 0..65535 с wrap.
    static float countF = 0.0f;
    static uint8_t prevEff = 255;
    static uint8_t fadeCount = 0;

    const uint32_t now = millis();
    if ((now - effTmr) < FRAME_MS) return;
    effTmr = now;

    // эффект сменился - запускаем плавный переход
    if (prevEff != curEff) {
        prevEff = curEff;
        fadeCount = FADE_FRAMES;
    }

    const uint8_t scale = effs[curEff].scale;
    const uint8_t speed = effs[curEff].speed;
    uint8_t curPal = curEff;
    if (curPal >= ACTIVE_PALETTES) curPal -= ACTIVE_PALETTES;

    // защита от вырожденной калибровки (все точки на одной линии):
    // формула градиента делит на h, ноль недопустим
    const uint8_t mw = (mm.w != 0) ? mm.w : 1;
    const uint8_t mh = (mm.h != 0) ? mm.h : 1;

    const uint16_t countP = (uint16_t)countF;
    for (uint16_t i = 0; i < cfg.ledAm; i++) {
        uint8_t idx;

        if (curEff < ACTIVE_PALETTES) {
            // первые ACTIVE_PALETTES эффектов - диагональный градиент
            idx = countP + ((mw * xy[i][0] / mh) + xy[i][1]) * scale / 100;
        } else {
            // следующие - перлин нойс
            idx = inoise8(xy[i][0] * scale / 10, xy[i][1] * scale / 10, countP);
        }
        CRGB color = ColorFromPalette(paletteArr[curPal], idx, 255, LINEARBLEND);

        // плавная смена эффекта за 25 фреймов
        if (fadeCount) leds[i] = blend(leds[i], color, FADE_BLEND);
        else leds[i] = color;
    }
    if (fadeCount) fadeCount--;

    // шаг скорости (128 - стоп); один кадр не больше ~12.7, одного
    // прохода while на границе всегда достаточно
    countF += (speed - 128) / 10.0f;
    while (countF < 0) countF += 65536;
    while (countF >= 65536) countF -= 65536;
    strip->showLeds(cfg.bright);
}

void showBlack() {
    strip->showLeds(0);
}

void fillShow(const CRGB& color, uint8_t bright) {
    fill_solid(leds, cfg.ledAm, color);
    strip->showLeds(bright);
}

void showLeds(uint8_t bright) {
    strip->showLeds(bright);
}

void applyLedAm(uint16_t am) {
    if (am < 1) am = 1;
    if (am > LED_MAX) am = LED_MAX;
    // WS2812 защелкивает последний показанный кадр: после сужения
    // контроллера (setLeds) диоды за новой границей не обновляются и
    // горели бы старым кадром до снятия питания. При уменьшении до
    // setLeds физически показываем черный кадр СТАРОЙ длины (showLeds(0)
    // масштабирует весь буфер в ноль). На загрузке из NVS путь не
    // срабатывает: стартовое число применяется в begin() до первого show.
    // Путь смены при живой калибровке закрыт на уровне API/MQTT (409 в
    // /api/ledam, пропуск команды в mqtt.cpp), guard calib::active() -
    // последняя линия защиты
    if (am < cfg.ledAm && !calib::active()) {
        showBlack();
    }
    cfg.ledAm = am;
    strip->setLeds(leds, cfg.ledAm);
    if (!calibValid) buildFallback();
    else fillCalibTail();
}

}  // namespace effects
