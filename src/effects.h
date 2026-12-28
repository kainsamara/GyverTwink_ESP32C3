#pragma once

#include <FastLED.h>
#include <stdint.h>

// Рендер эффектов гирлянды. Логика перенесена из firmware/effects.ino 1:1
// (22 эффекта: 0-10 диагональный градиент по калибровочной карте,
// 11-21 Perlin noise; плавная смена blend за 25 кадров).
// Без калибровочной карты работает виртуальная fallback-сетка: лента
// тянется линией через поле 255x255 (x распределен по диодам, y центр).
namespace effects {

// Инициализация ленты (вызывать один раз из setup): контроллер FastLED,
// стартовый RGB-тест как в оригинале, fallback-карта при отсутствии
// калибровки. Задержка внутри допустима: setup, не loop.
void begin();

// Кадр эффекта (раз в FRAME_MS). Вызывать из loop только при cfg.power.
void update();

// Погасить ленту (питание выключено, таймер сна)
void showBlack();

// Залить ленту цветом и показать с яркостью bright (статусная индикация
// WiFi: вызывается из wifimgr.cpp по своему таймингу; калибровочный
// диод - из calib.cpp)
void fillShow(const CRGB& color, uint8_t bright);

// Показать текущий буфер с яркостью bright (калибровочный диод)
void showLeds(uint8_t bright);

// Сменить число диодов: перенастройка контроллера + пересчет fallback-карты
void applyLedAm(uint16_t am);

}  // namespace effects
