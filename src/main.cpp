#include <Arduino.h>
#include <esp_system.h>

#include "config.h"
#include "button.h"
#include "calib.h"
#include "effects.h"
#include "mqtt.h"
#include "net.h"
#include "settings.h"
#include "state.h"
#include "switcher.h"
#include "wifimgr.h"

// Точка входа прошивки gyvertwink v2.0. Здесь только запуск и
// неблокирующий цикл: кнопка, WiFi с индикацией, WebServer, MQTT,
// HTTPS-сервер калибровки, автосмена и кадр эффектов (30 мс) при
// включенном питании.

// Единственные экземпляры; остальные модули получают их через net()
// и mqtt().
static Net s_net;
static Mqtt s_mqtt;

Net& net() {
    return s_net;
}

Mqtt& mqtt() {
    return s_mqtt;
}

// Определение общего состояния (владелец - main, читают через state.h)
Cfg cfg;
EffCfg effs[EFFECT_COUNT];
MM mm;
uint8_t xy[LED_MAX][2];
CRGB leds[LED_MAX];
uint8_t curEff = 0;
bool calibValid = false;

void setup() {
    Serial.begin();

    // Частота ядра - в самом начале, до WiFi и ленты. Значение задано
    // константой CPU_FREQ_MHZ в config.h; вызов при совпадающей текущей
    // частоте безвреден (esp32-hal-cpu.h просто перезапишет то же значение)
    if (!setCpuFrequencyMhz(CPU_FREQ_MHZ)) {
        Serial.println("[main] смена частоты CPU не удалась");
    }

    settings::begin();

    // сон не переносится через рестарт (как setup оригинала 1.2)
    cfg.turnOff = false;

    randomSeed(esp_random());

    effects::begin();
    button::begin();
    switcher::begin();

    // Порядок обязателен: сначала инициализация сетевого стека
    // (wifi::begin -> WiFi.mode), затем net().begin -> server.begin()
    // открывает слушающие сокеты
    wifi::begin();
    s_net.begin();

    // MQTT: настройки из NVS, подключение начнется после появления STA
    s_mqtt.begin();

    // HTTPS-сервер калибровки (порт 443): нужен в обоих режимах сети,
    // сертификат из NVS или генерация при первом старте
    calib::begin();

    // фиксируем сброс turnOff в NVS
    settings::saveCfg();

    // Дата сборки - препроцессорный макрос __DATE__ ("Mmm dd yyyy",
    // локаль компилятора): версия берется из FW_VERSION, по дате видно,
    // какой билд реально стоит на плате
    Serial.print("[main] gyvertwink v");
    Serial.print(FW_VERSION);
    Serial.print(", сборка: ");
    Serial.println(__DATE__);
}

void loop() {
    button::update();
    wifi::update();
    net().update();
    s_mqtt.update();
    calib::update();
    switcher::update();

    // Лента: статусная индикация WiFi и режим калибровки (диодами
    // управляет calib) важнее эффектов; при активной записи образа
    // веб-аплоадом рендер запрещен (flash-кэш гаснет на время
    // Update.write - риск крэша); при свободной ленте и включенном
    // питании рисуем эффект
    if (!wifi::ledsBusy() && !calib::active() && !otaActive &&
        cfg.power) {
        effects::update();
    }

    // Короткая уступка планировщику FreeRTOS: опрос кнопки и обработка
    // WebServer идут каждый проход
    delay(1);
}
